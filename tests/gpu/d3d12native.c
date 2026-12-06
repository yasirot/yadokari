/*
 * Windows の d3d12.dll を Linux のプログラムから直接呼ぶ試し (ydk.conf の native_gpu。internal/android.md)。
 *
 * /dev/dxg の ioctl (YDK_DXG_IOC_NATIVE) で Windows の D3D12CreateDevice を受け取り、COM のメソッドを Windows の呼び出し
 * 規約 (ms_abi) で呼ぶ。WSL の D3D12 のヘッダ (directx-headers-dev) は型の大きさが Windows と同じで、違うのは呼び出し
 * 規約 (STDMETHODCALLTYPE が空、つまり SysV) と WCHAR (4 バイト) だけなので、STDMETHODCALLTYPE を ms_abi にして使う
 * (文字列を渡すメソッドは使わない)。
 *
 * 256x256 の描画先を塗りつぶして読み戻し、色を確かめる。続けて「塗りつぶし、実行、フェンスを待つ」を繰り返して、1 回の
 * 時間を測る。
 *   要るもの: gcc、libc6-dev、directx-headers-dev
 *   gcc -O2 $(pkg-config --cflags DirectX-Headers) -o d3d12native d3d12native.c
 * 比べるために -DWSL を付けると、WSL の libd3d12.so (Linux の Mesa の d3d12 が使うもの。/dev/dxg の D3DKMT を ydkproc が
 * 変換する道) を SysV の呼び出し規約で使う (-ldl)
 */
#define INITGUID
#include <wsl/winadapter.h>
#ifndef WSL
#undef STDMETHODCALLTYPE
#define STDMETHODCALLTYPE __attribute__((ms_abi))
#endif
#include <directx/d3d12.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define YDK_DXG_IOC_NATIVE 0xc0404771u
#ifdef WSL
#define MS
#else
#define MS __attribute__((ms_abi))
#endif
#define N 256

typedef HRESULT(MS *create_device_fn)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
/* 構造体を返すメソッドは、Windows (MSVC) では隠れた引数で返す (ヘッダの Linux 向けの宣言は値で返す形なので使わない) */
typedef D3D12_CPU_DESCRIPTOR_HANDLE *(MS *cpu_handle_fn)(ID3D12DescriptorHeap *, D3D12_CPU_DESCRIPTOR_HANDLE *);

static void *native(int fd, const char *name)
{
#ifdef WSL
	(void)fd;
	void *l = dlopen(!strncmp(name, "dxcore", 6) ? "/usr/lib/wsl/lib/libdxcore.so" : "/usr/lib/wsl/lib/libd3d12.so", RTLD_NOW);
	void *f = l ? dlsym(l, strchr(name, '!') + 1) : NULL;
	if (!f)
		fprintf(stderr, "%s: %s\n", name, dlerror());
	return f;
#endif
	struct {
		char name[56];
		unsigned long long fn;
	} a = {{0}, 0};
	strncpy(a.name, name, sizeof a.name - 1);
	if (ioctl(fd, YDK_DXG_IOC_NATIVE, &a) < 0) {
		perror(name);
		return NULL;
	}
	return (void *)(unsigned long)a.fn;
}

/*
 * DXCore で D3D12 の描画のできるアダプターの最初のもの (Mesa の d3d12 と同じ。WSL の D3D12 はアダプターを省けない)。
 * DXCore のヘッダは C++ だけなので、GUID と vtable の番号 (IUnknown の 3 つの次) で呼ぶ
 */
static const GUID iid_factory = {0x78ee5945, 0xc36e, 0x4b13, {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
static const GUID iid_list = {0x526c7776, 0x40e9, 0x459b, {0xb7, 0x11, 0xf3, 0x2a, 0xd7, 0x6d, 0xfc, 0x28}};
static const GUID iid_adapter = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
static const GUID attr_d3d12 = {0x0c9ece4d, 0x2f6e, 0x4f01, {0x8c, 0x96, 0xe8, 0x9e, 0x33, 0x1b, 0x47, 0xb1}};
typedef HRESULT(MS *dxcore_create_fn)(REFIID, void **);
typedef HRESULT(MS *create_list_fn)(void *, uint32_t, const GUID *, REFIID, void **);
typedef HRESULT(MS *get_adapter_fn)(void *, uint32_t, REFIID, void **);
typedef ULONG(MS *release_fn)(void *);

typedef uint32_t(MS *count_fn)(void *);
typedef HRESULT(MS *get_property_fn)(void *, uint32_t, size_t, void *);

/* アダプターを出す (LUID と名前。DXCoreAdapterProperty の InstanceLuid 0、DriverDescription 2)。ADAPTER=n で n 番目を使う */
static IUnknown *pick_adapter(int fd)
{
	dxcore_create_fn f = native(fd, "dxcore.dll!DXCoreCreateAdapterFactory");
	void *fac = NULL, *list = NULL, *ad = NULL;
	if (!f || FAILED(f(&iid_factory, &fac)))
		return NULL;
	void **vt = *(void ***)fac;
	const char *want = getenv("ADAPTER");
	if (SUCCEEDED(((create_list_fn)vt[3])(fac, 1, &attr_d3d12, &iid_list, &list))) {
		void **lv = *(void ***)list;
		uint32_t n = ((count_fn)lv[4])(list);
		for (uint32_t i = 0; i < n; i++) {
			void *a = NULL;
			if (FAILED(((get_adapter_fn)lv[3])(list, i, &iid_adapter, &a)))
				continue;
			void **av = *(void ***)a;
			LUID luid = {0, 0};
			char desc[256] = "";
			((get_property_fn)av[6])(a, 0, sizeof luid, &luid);
			((get_property_fn)av[6])(a, 2, sizeof desc - 1, desc);
			printf("アダプター %u: LUID %08x:%08x %s\n", i, (unsigned)luid.HighPart, (unsigned)luid.LowPart, desc);
			if (!ad && (want ? (uint32_t)atoi(want) == i : i == 0))
				ad = a;
			else
				((release_fn)av[2])(a);
		}
		((release_fn)lv[2])(list);
	}
	((release_fn)vt[2])(fac);
	return ad;
}

#define CHECK(what, hr)                                                                                              \
	do {                                                                                                           \
		HRESULT h_ = (hr);                                                                                     \
		if (FAILED(h_)) {                                                                                      \
			fprintf(stderr, "%s: 0x%08x\n", what, (unsigned)h_);                                           \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
	int iters = argc > 1 ? atoi(argv[1]) : 1000;
	/* FORK=1: fork した子で D3D12 を使う (親は使わない)。FORK=2: 親が先に入口を引いて (DLL を読み込んで) から fork する。
	 * Android のアプリは zygote を fork したもの (yadokari では RtlCloneUserProcess) */
	const char *fk = getenv("FORK");
	if (fk && *fk == '2') {
		int pfd = open("/dev/dxg", O_RDWR | O_CLOEXEC);
		native(pfd, "d3d12.dll!D3D12CreateDevice");
		native(pfd, "dxcore.dll!DXCoreCreateAdapterFactory");
		close(pfd);
	}
	if (fk) {
		pid_t pid = fork();
		if (pid > 0) {
			int st = 0;
			waitpid(pid, &st, 0);
			printf("fork の子の終わり方: 0x%x\n", st);
			return st != 0;
		}
		/* FORKWAIT=秒: 子は D3D12 を使う前に待つ (その間に親と子の Windows のメモリの配置を外から比べる) */
		const char *fw = getenv("FORKWAIT");
		if (fw)
			sleep(atoi(fw));
	}
	int fd = open("/dev/dxg", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("/dev/dxg");
		return 1;
	}
	create_device_fn create = native(fd, "d3d12.dll!D3D12CreateDevice");
	if (!create)
		return 1;
	printf("D3D12CreateDevice = %p\n", (void *)create);

	ID3D12Device *dev = NULL;
	double t0 = now();
	IUnknown *adapter = pick_adapter(fd);
	if (!adapter)
		fprintf(stderr, "DXCore でアダプターを選べません。既定のアダプターにします\n");
	CHECK("D3D12CreateDevice", create(adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
	printf("デバイスを作りました (%.1f ms)。ノードの数 %u\n", (now() - t0) * 1000, dev->lpVtbl->GetNodeCount(dev));

	D3D12_FEATURE_DATA_D3D12_OPTIONS opt = {0};
	if (SUCCEEDED(dev->lpVtbl->CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof opt)))
		printf("ResourceBindingTier %d、TiledResourcesTier %d\n", opt.ResourceBindingTier, opt.TiledResourcesTier);

	D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
	ID3D12CommandQueue *q;
	CHECK("CreateCommandQueue", dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
	ID3D12CommandAllocator *alloc;
	CHECK("CreateCommandAllocator", dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
									    &IID_ID3D12CommandAllocator, (void **)&alloc));
	D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
	ID3D12DescriptorHeap *heap;
	CHECK("CreateDescriptorHeap", dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));

	D3D12_HEAP_PROPERTIES hp_def = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
	D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, N, N, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
				  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
	ID3D12Resource *tex;
	CHECK("CreateCommittedResource (描画先)",
	      dev->lpVtbl->CreateCommittedResource(dev, &hp_def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
						   NULL, &IID_ID3D12Resource, (void **)&tex));
	D3D12_HEAP_PROPERTIES hp_rb = {D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
	D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, N * N * 4, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
				  D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
	ID3D12Resource *rb;
	CHECK("CreateCommittedResource (読み戻し)",
	      dev->lpVtbl->CreateCommittedResource(dev, &hp_rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
						   &IID_ID3D12Resource, (void **)&rb));

	D3D12_CPU_DESCRIPTOR_HANDLE rtv;
#ifdef WSL
	rtv = heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap);
#else
	((cpu_handle_fn)(void *)heap->lpVtbl->GetCPUDescriptorHandleForHeapStart)(heap, &rtv);
#endif
	dev->lpVtbl->CreateRenderTargetView(dev, tex, NULL, rtv);

	ID3D12GraphicsCommandList *list;
	CHECK("CreateCommandList", dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
								  &IID_ID3D12GraphicsCommandList, (void **)&list));
	const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
	list->lpVtbl->ClearRenderTargetView(list, rtv, color, 0, NULL);
	D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
				    .Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						   D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE}};
	list->lpVtbl->ResourceBarrier(list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = rb, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, N, N, 1, N * 4}}};
	D3D12_TEXTURE_COPY_LOCATION src = {.pResource = tex, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
					   .SubresourceIndex = 0};
	list->lpVtbl->CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
	CHECK("Close", list->lpVtbl->Close(list));

	ID3D12Fence *fence;
	CHECK("CreateFence", dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
	q->lpVtbl->ExecuteCommandLists(q, 1, (ID3D12CommandList **)&list);
	CHECK("Signal", q->lpVtbl->Signal(q, fence, 1));
	/* イベントを渡さなければ、届くまで待つ */
	CHECK("SetEventOnCompletion", fence->lpVtbl->SetEventOnCompletion(fence, 1, NULL));

	D3D12_RANGE r = {0, N * N * 4};
	unsigned char *px;
	CHECK("Map", rb->lpVtbl->Map(rb, 0, &r, (void **)&px));
	int bad = 0;
	for (int i = 0; i < N * N; i++)
		if (px[i * 4] != 0x40 || px[i * 4 + 1] != 0x80 || px[i * 4 + 2] != 0xbf || px[i * 4 + 3] != 0xff)
			bad++;
	printf("読み戻し: 先頭 %02x %02x %02x %02x、違う画素 %d / %d\n", px[0], px[1], px[2], px[3], bad, N * N);
	D3D12_RANGE none = {0, 0};
	rb->lpVtbl->Unmap(rb, 0, &none);

	/* 塗りつぶし → 実行 → フェンスを待つ、を繰り返す (呼ぶたびの手間と、GPU との往復) */
	unsigned long long v = 1;
	t0 = now();
	for (int i = 0; i < iters; i++) {
		alloc->lpVtbl->Reset(alloc);
		list->lpVtbl->Reset(list, alloc, NULL);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
		list->lpVtbl->ResourceBarrier(list, 1, &b);
		list->lpVtbl->ClearRenderTargetView(list, rtv, color, 0, NULL);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		list->lpVtbl->ResourceBarrier(list, 1, &b);
		list->lpVtbl->Close(list);
		q->lpVtbl->ExecuteCommandLists(q, 1, (ID3D12CommandList **)&list);
		q->lpVtbl->Signal(q, fence, ++v);
		fence->lpVtbl->SetEventOnCompletion(fence, v, NULL);
	}
	double dt = now() - t0;
	printf("塗りつぶし、実行、待ち: %d 回で %.1f ms (1 回 %.1f µs)。フェンスの値 %llu\n", iters, dt * 1000, dt * 1e6 / iters,
	       (unsigned long long)fence->lpVtbl->GetCompletedValue(fence));

	/*
	 * SHARE=n: 共有のテクスチャ (Mesa の d3d12 の dmabuf と同じく共有のヒープ、同時アクセス、2559x1440) を作り、
	 * 「OpenSharedHandle → 描画先にして塗る → 待つ → Release」を n 回繰り返して、このプロセスの GPU のメモリ (DXCore の
	 * AdapterMemoryBudget の currentUsage) を出す。2026-12-01: Android の bootanimation では取り込みのたびに 15MB ずつ増え、
	 * Mesa は全部 Release しているのに減らなかった。Windows のプログラムでは増えない
	 */
	const char *sh = getenv("SHARE");
	if (sh && adapter) {
		int ns = atoi(sh);
		void **av = *(void ***)adapter;
		typedef HRESULT(MS * query_state_fn)(void *, uint32_t, size_t, const void *, size_t, void *);
		struct {
			uint32_t node, group;
		} in = {0, 0};
		struct {
			uint64_t budget, usage, avail, resv;
		} mb;
#define USAGE_MB()                                                                                                     \
	(((query_state_fn)av[9])(adapter, 1 /* AdapterMemoryBudget */, sizeof in, &in, sizeof mb, &mb) == 0 ? mb.usage / 1048576.0 : -1.0)
		printf("共有: 始め %.1f MB\n", USAGE_MB());
		D3D12_RESOURCE_DESC sd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2559, 1440, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
					  D3D12_TEXTURE_LAYOUT_UNKNOWN,
					  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
		ID3D12Resource *st;
		CHECK("CreateCommittedResource (共有)",
		      dev->lpVtbl->CreateCommittedResource(dev, &hp_def, D3D12_HEAP_FLAG_SHARED, &sd, D3D12_RESOURCE_STATE_COMMON, NULL,
							   &IID_ID3D12Resource, (void **)&st));
		HANDLE shh = NULL;
		CHECK("CreateSharedHandle", dev->lpVtbl->CreateSharedHandle(dev, (ID3D12DeviceChild *)st, NULL, 0x10000000u, NULL, &shh));
		printf("共有: 1 枚作った %.1f MB\n", USAGE_MB());
		for (int i = 0; i < ns; i++) {
			ID3D12Resource *o = NULL;
			CHECK("OpenSharedHandle", dev->lpVtbl->OpenSharedHandle(dev, shh, &IID_ID3D12Resource, (void **)&o));
			dev->lpVtbl->CreateRenderTargetView(dev, o, NULL, rtv);
			alloc->lpVtbl->Reset(alloc);
			list->lpVtbl->Reset(list, alloc, NULL);
			D3D12_RESOURCE_BARRIER sb = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
						     .Transition = {o, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
								    D3D12_RESOURCE_STATE_RENDER_TARGET}};
			list->lpVtbl->ResourceBarrier(list, 1, &sb);
			list->lpVtbl->ClearRenderTargetView(list, rtv, color, 0, NULL);
			sb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			sb.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
			list->lpVtbl->ResourceBarrier(list, 1, &sb);
			list->lpVtbl->Close(list);
			q->lpVtbl->ExecuteCommandLists(q, 1, (ID3D12CommandList **)&list);
			q->lpVtbl->Signal(q, fence, ++v);
			fence->lpVtbl->SetEventOnCompletion(fence, v, NULL);
			o->lpVtbl->Release(o);
			if ((i + 1) % 100 == 0)
				printf("共有: %d 回 開いて描いて Release: %.1f MB\n", i + 1, USAGE_MB());
		}
		sleep(2);
		printf("共有: 2 秒待った %.1f MB\n", USAGE_MB());
		st->lpVtbl->Release(st);
	}

	fence->lpVtbl->Release(fence);
	list->lpVtbl->Release(list);
	rb->lpVtbl->Release(rb);
	tex->lpVtbl->Release(tex);
	heap->lpVtbl->Release(heap);
	alloc->lpVtbl->Release(alloc);
	q->lpVtbl->Release(q);
	printf("デバイスの参照の残り %u\n", dev->lpVtbl->Release(dev));
	return bad != 0;
}
