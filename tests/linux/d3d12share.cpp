// GPU の絵を読み戻さずに渡す段の試し (作り手。internal/gui.md)。Linux の D3D12 (WSL の libd3d12.so) で共有の
// テクスチャとフェンスを作り、色で塗って共有の fd (yadokari では ydkd が預かる NT ハンドルを表す fd) にする。
//   d3d12share [秒]   受け手 (Windows のプロセス、tests/probe/d3d11open.cpp) がハンドルを開いて色とフェンスを確かめる間待つ
//   d3d12share fork   子 (exec した自分) が fd を受け継いで開き直し、色とフェンスと YDK_DXG_IOC_NTHANDLE を確かめる
//                     (ほかのプロセスでの開き直し。ydkd の仲立ち)
//   g++ -O2 -I/usr/include/wsl/stubs d3d12share.cpp -L/usr/lib/wsl/lib -ldxcore -ld3d12
#include <wsl/winadapter.h>
#include <directx/dxcore.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

static const GUID attr_graphics = {0x8c47866b, 0x7583, 0x450d, {0xf0, 0xf0, 0x6b, 0xad, 0xa8, 0x95, 0xaf, 0x4b}};

#define CHECK(x)                                                                                                       \
	do {                                                                                                           \
		HRESULT hr_ = (x);                                                                                     \
		if (FAILED(hr_)) {                                                                                     \
			printf("FAIL %s = 0x%08x\n", #x, (unsigned)hr_);                                               \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static ID3D12Device *dev;
static ID3D12CommandQueue *q;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *cl;
static ID3D12Resource *tex;
static ID3D12DescriptorHeap *rtvh;
static ID3D12Fence *fence;

static void wait_fence(UINT64 v)
{
	for (int k = 0; k < 5000 && fence->GetCompletedValue() < v; k++) {
		struct timespec ts = {0, 1000000};
		nanosleep(&ts, nullptr);
	}
}

/* テクスチャを色で塗り、フェンスに v を送る (CPU は待たない) */
static int paint(const float *rgba, UINT64 v)
{
	CHECK(alloc->Reset());
	CHECK(cl->Reset(alloc, nullptr));
	D3D12_RESOURCE_BARRIER b = {};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = tex;
	b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
	cl->ResourceBarrier(1, &b);
	cl->ClearRenderTargetView(rtvh->GetCPUDescriptorHandleForHeapStart(), rgba, 0, nullptr);
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	cl->ResourceBarrier(1, &b);
	CHECK(cl->Close());
	ID3D12CommandList *l = cl;
	q->ExecuteCommandLists(1, &l);
	CHECK(q->Signal(fence, v));
	return 0;
}

/* fork の子: 親の共有の fd を自分のデバイスで開き直し (yadokari では ydkd の仲立ち)、色とフェンスを確かめる */
static int child_check(IDXCoreAdapter *ad, HANDLE ht, HANDLE hf)
{
	ID3D12Device *d = nullptr;
	CHECK(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)));
	ID3D12Resource *r = nullptr;
	ID3D12Fence *f = nullptr;
	HRESULT hr = d->OpenSharedHandle(ht, IID_PPV_ARGS(&r));
	printf("%s 子: tex を開く 0x%08x\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned)hr);
	if (FAILED(hr))
		return 1;
	hr = d->OpenSharedHandle(hf, IID_PPV_ARGS(&f));
	printf("%s 子: fence を開く 0x%08x (値 %llu)\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned)hr,
	       SUCCEEDED(hr) ? (unsigned long long)f->GetCompletedValue() : 0ull);
	if (FAILED(hr))
		return 1;
	/* 読み戻して真ん中の点を見る */
	D3D12_RESOURCE_DESC rd = r->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
	UINT64 total = 0;
	d->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
	D3D12_HEAP_PROPERTIES hp = {};
	hp.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = total;
	bd.Height = 1;
	bd.DepthOrArraySize = 1;
	bd.MipLevels = 1;
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ID3D12Resource *rb = nullptr;
	CHECK(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
					 IID_PPV_ARGS(&rb)));
	D3D12_COMMAND_QUEUE_DESC qd = {};
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ID3D12CommandQueue *cq = nullptr;
	ID3D12CommandAllocator *ca = nullptr;
	ID3D12GraphicsCommandList *l = nullptr;
	CHECK(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq)));
	CHECK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)));
	CHECK(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&l)));
	D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
	src.pResource = r;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.pResource = rb;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = fp;
	l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	CHECK(l->Close());
	ID3D12CommandList *ll = l;
	cq->ExecuteCommandLists(1, &ll);
	ID3D12Fence *done = nullptr;
	CHECK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
	CHECK(cq->Signal(done, 1));
	for (int k = 0; k < 5000 && done->GetCompletedValue() < 1; k++) {
		struct timespec ts = {0, 1000000};
		nanosleep(&ts, nullptr);
	}
	unsigned char *p = nullptr;
	CHECK(rb->Map(0, nullptr, (void **)&p));
	unsigned char *px = p + fp.Footprint.RowPitch * 128 + 128 * 4;
	int good = px[0] == 191 && px[1] == 128 && px[2] == 64 && px[3] == 255;
	printf("%s 子: 色 B %u G %u R %u A %u\n", good ? "ok  " : "FAIL", px[0], px[1], px[2], px[3]);
	rb->Unmap(0, nullptr);
	/* Weston が使う ioctl (NT ハンドルの値) */
	unsigned long long v = 0;
	int ir = ioctl((int)(intptr_t)ht, 0x80084770ul, &v);
	printf("%s 子: YDK_DXG_IOC_NTHANDLE = %d (値 0x%llx)\n", ir == 0 && v ? "ok  " : "FAIL", ir, v);
	return good && ir == 0 && v ? 0 : 1;
}

int main(int argc, char **argv)
{
	int fork_mode = argc > 1 && !strcmp(argv[1], "fork");
	int hold = argc > 1 && !fork_mode ? atoi(argv[1]) : 20;
	IDXCoreAdapterFactory *factory = nullptr;
	CHECK(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory)));
	IDXCoreAdapterList *list = nullptr;
	CHECK(factory->CreateAdapterList(1, &attr_graphics, IID_PPV_ARGS(&list)));
	IDXCoreAdapter *ad = nullptr;
	for (unsigned i = 0; i < list->GetAdapterCount() && !ad; i++) {
		IDXCoreAdapter *a = nullptr;
		bool hw = false;
		if (SUCCEEDED(list->GetAdapter(i, IID_PPV_ARGS(&a))) &&
		    SUCCEEDED(a->GetProperty(DXCoreAdapterProperty::IsHardware, &hw)) && hw)
			ad = a;
	}
	if (!ad) {
		printf("FAIL ハードウェアのアダプターが無い\n");
		return 1;
	}
	if (argc > 3 && !strcmp(argv[1], "open"))
		return child_check(ad, (HANDLE)(intptr_t)atol(argv[2]), (HANDLE)(intptr_t)atol(argv[3]));
	CHECK(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
	LUID luid = dev->GetAdapterLuid();
	printf("luid %08x:%08x\n", (unsigned)luid.HighPart, (unsigned)luid.LowPart);

	D3D12_COMMAND_QUEUE_DESC qd = {};
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
	CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
	CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl)));
	CHECK(cl->Close());

	D3D12_HEAP_PROPERTIES hp = {};
	hp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC rd = {};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = 256;
	rd.Height = 256;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
					   IID_PPV_ARGS(&tex)));
	D3D12_DESCRIPTOR_HEAP_DESC hd = {};
	hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	hd.NumDescriptors = 1;
	CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvh)));
	dev->CreateRenderTargetView(tex, nullptr, rtvh->GetCPUDescriptorHandleForHeapStart());
	CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));

	/* 1 回目の色 (B 191、G 128、R 64) を塗り、CPU で待ってから共有する */
	static const float c1[4] = {0.25f, 0.5f, 0.75f, 1.0f};
	if (paint(c1, 1))
		return 1;
	wait_fence(1);
	printf("fence %llu\n", (unsigned long long)fence->GetCompletedValue());

	HANDLE ht = nullptr, hf = nullptr;
	CHECK(dev->CreateSharedHandle(tex, nullptr, GENERIC_ALL, nullptr, &ht));
	printf("tex の共有の fd %ld\n", (long)(intptr_t)ht);
	HRESULT hr = dev->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &hf);
	printf("%s fence の共有の fd %ld (0x%08x)\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (long)(intptr_t)hf, (unsigned)hr);
	printf("ready\n");
	fflush(stdout);
	if (fork_mode) {
		/* 子は新しいプログラムにする (D3D12 のデバイスはアダプターごとに 1 つで、fork の子に親のものが残る) */
		pid_t c = fork();
		if (c == 0) {
			fcntl((int)(intptr_t)ht, F_SETFD, 0);
			fcntl((int)(intptr_t)hf, F_SETFD, 0);
			char a1[16], a2[16];
			snprintf(a1, sizeof a1, "%ld", (long)(intptr_t)ht);
			snprintf(a2, sizeof a2, "%ld", (long)(intptr_t)hf);
			execl("/proc/self/exe", argv[0], "open", a1, a2, (char *)nullptr);
			_exit(127);
		}
		int st = 0;
		waitpid(c, &st, 0);
		printf("%s fork の子の終わり %d\n", WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "ok  " : "FAIL",
		       WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		close((int)(intptr_t)ht);
		close((int)(intptr_t)hf);
		printf("closed\n");
		fflush(stdout);
		sleep(hold);
		return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 1;
	}

	/* 受け手が 1 回目を読む間待ち、2 回目の色 (B 0、G 255、R 255) を塗ってフェンスに 2 を送る */
	sleep(hold / 2);
	static const float c2[4] = {1.0f, 1.0f, 0.0f, 1.0f};
	if (paint(c2, 2))
		return 1;
	wait_fence(2);
	printf("painted 2, fence %llu\n", (unsigned long long)fence->GetCompletedValue());
	fflush(stdout);
	sleep(hold - hold / 2);
	printf("done\n");
	return 0;
}
