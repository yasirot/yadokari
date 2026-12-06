// win32-gpu-rail の試し: Mesa を通さずに、Linux の D3D12 で描いたテクスチャを Wayland の ydk_gpu_v1 で Weston に渡す
// (読み戻さない。internal/gui.md)。共有のテクスチャを 3 枚と共有のフェンス (acquire、release) を作り、窓
// (xdg_toplevel、題は wlgpubuf) に、毎回違う色で塗った絵を frame の知らせに合わせて出す。最後の色で止めて待つ。
//   X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml; G=src/weston-win32/ydk-gpu-v1.xml
//   wayland-scanner client-header $X xdg-shell-client-protocol.h; wayland-scanner private-code $X xdg-shell-protocol.c
//   wayland-scanner client-header $G ydk-gpu-v1-client-protocol.h; wayland-scanner private-code $G ydk-gpu-v1-protocol.c
//   gcc -c xdg-shell-protocol.c ydk-gpu-v1-protocol.c
//   g++ -O2 -I. -I/usr/include/wsl/stubs wlgpubuf.cpp xdg-shell-protocol.o ydk-gpu-v1-protocol.o
//       -L/usr/lib/wsl/lib -ldxcore -ld3d12 -lwayland-client
//   wlgpubuf [枚数 [幅 高さ [待つ秒]]]   最後の色は B 0xe0 G 0x80 R 0x20 (不透明)
// Wayland のヘッダーを先に読む (WSL の winadapter.h が interface をマクロにし、Wayland の引数の名前とぶつかる)
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "ydk-gpu-v1-client-protocol.h"
#include <wsl/winadapter.h>
#include <directx/dxcore.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>

static const GUID attr_graphics = {0x8c47866b, 0x7583, 0x450d, {0xf0, 0xf0, 0x6b, 0xad, 0xa8, 0x95, 0xaf, 0x4b}};
#define NBUF 3

#define CHECK(x)                                                                                                       \
	do {                                                                                                           \
		HRESULT hr_ = (x);                                                                                     \
		if (FAILED(hr_)) {                                                                                     \
			printf("FAIL %s = 0x%08x\n", #x, (unsigned)hr_);                                               \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static struct wl_compositor *comp;
static struct xdg_wm_base *wm;
static struct ydk_gpu_v1 *gpu;
static uint32_t luid_hi, luid_lo;
static int got_adapter, failed, configured, closed;
static int cfg_w, cfg_h;

struct buf {
	ID3D12Resource *tex;
	int fd;
	struct wl_buffer *wb;
	int busy;          /* Weston が持っている (wl_buffer.release を待つ) */
	UINT64 point;      /* 最後に出したときの値 (release がここまで来たら描ける) */
};
static struct buf bufs[NBUF];
static int frame_done = 1;
static double now_s(void);
static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void on_adapter(void *d, struct ydk_gpu_v1 *g, uint32_t hi, uint32_t lo)
{
	luid_hi = hi, luid_lo = lo, got_adapter = 1;
}
static void on_failed(void *d, struct ydk_gpu_v1 *g, struct wl_buffer *b)
{
	failed++;
}
static const struct ydk_gpu_v1_listener gpu_listener = {on_adapter, on_failed};

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t serial)
{
	xdg_wm_base_pong(w, serial);
}
static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static struct wl_shm *shm;
static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, wl_compositor_interface.name))
		comp = (struct wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name))
		shm = (struct wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm = (struct xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm, &wm_listener, NULL);
	} else if (!strcmp(iface, ydk_gpu_v1_interface.name)) {
		gpu = (struct ydk_gpu_v1 *)wl_registry_bind(r, name, &ydk_gpu_v1_interface, 1);
		ydk_gpu_v1_add_listener(gpu, &gpu_listener, NULL);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
	xdg_surface_ack_configure(xs, serial);
	configured = 1;
}
static const struct xdg_surface_listener xs_listener = {xs_configure};
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
	cfg_w = w, cfg_h = h;
}
static void tl_close(void *d, struct xdg_toplevel *t)
{
	closed = 1;
}
static const struct xdg_toplevel_listener tl_listener = {tl_configure, tl_close};

static void buf_release(void *d, struct wl_buffer *b)
{
	((struct buf *)d)->busy = 0;
}
static const struct wl_buffer_listener buf_listener = {buf_release};

static double last_cb, gap_sum, gap_max;
static int gaps, gaps_long;
static void frame_cb(void *d, struct wl_callback *cb, uint32_t t)
{
	frame_done = 1;
	wl_callback_destroy(cb);
	double n = now_s();
	if (last_cb > 0) {
		double g = n - last_cb;
		gap_sum += g, gaps++;
		if (g > gap_max)
			gap_max = g;
		if (g > 0.020)
			gaps_long++;
	}
	last_cb = n;
}
static const struct wl_callback_listener frame_listener = {frame_cb};

/* 比べるため: 同じ回し方で、CPU で塗った wl_shm の絵を出す (WLGPUBUF_SHM=1) */
static int run_shm(struct wl_display *dpy, int frames, int W, int H)
{
	struct wl_surface *s = wl_compositor_create_surface(comp);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, s);
	xdg_surface_add_listener(xs, &xs_listener, NULL);
	struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(tl, &tl_listener, NULL);
	xdg_toplevel_set_title(tl, "wlgpubuf");
	wl_surface_commit(s);
	uint32_t *px[NBUF];
	for (int i = 0; i < NBUF; i++) {
		int size = W * H * 4;
		int fd = memfd_create("wlgpubuf", MFD_CLOEXEC);
		if (fd < 0 || ftruncate(fd, size) < 0)
			return 1;
		px[i] = (uint32_t *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
		bufs[i].wb = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
		wl_shm_pool_destroy(pool);
		close(fd);
		wl_buffer_add_listener(bufs[i].wb, &buf_listener, &bufs[i]);
	}
	while (!configured && wl_display_dispatch(dpy) >= 0)
		;
	double t0 = now_s();
	for (int f = 0; f < frames && !closed; f++) {
		while (!frame_done && wl_display_dispatch(dpy) >= 0)
			;
		int bi = -1;
		while (bi < 0) {
			for (int i = 0; i < NBUF && bi < 0; i++)
				if (!bufs[i].busy)
					bi = i;
			if (bi < 0 && wl_display_dispatch(dpy) < 0)
				return 1;
		}
		uint32_t c = f == frames - 1 ? 0xff2080e0u : 0xff000000u | (uint32_t)((f % 60) * 4) << 16 | 0x4d00 | (uint32_t)(255 - (f % 60) * 4);
		for (int i = 0; i < W * H; i++)
			px[bi][i] = c;
		bufs[bi].busy = 1;
		wl_surface_attach(s, bufs[bi].wb, 0, 0);
		wl_surface_damage_buffer(s, 0, 0, W, H);
		struct wl_callback *cb = wl_surface_frame(s);
		wl_callback_add_listener(cb, &frame_listener, NULL);
		frame_done = 0;
		wl_surface_commit(s);
		wl_display_flush(dpy);
	}
	double dt = now_s() - t0;
	printf("ok   wl_shm: %d 枚を %.2f 秒で出した (%.1f FPS)\n", frames, dt, frames / dt);
	if (gaps)
		printf("     frame の知らせの間隔 平均 %.1fms 最大 %.1fms 20ms を超えた %d 回\n", gap_sum / gaps * 1e3,
		       gap_max * 1e3, gaps_long);
	return 0;
}

int main(int argc, char **argv)
{
	int frames = argc > 1 ? atoi(argv[1]) : 120;
	int W = argc > 3 ? atoi(argv[2]) : 320, H = argc > 3 ? atoi(argv[3]) : 240;
	int hold = argc > 4 ? atoi(argv[4]) : 3;
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		printf("FAIL Wayland につなげない\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	wl_display_roundtrip(dpy);
	const char *shm_mode = getenv("WLGPUBUF_SHM");
	if (shm_mode && *shm_mode == '1')
		return run_shm(dpy, frames, W, H);
	if (!gpu || !got_adapter) {
		printf("FAIL ydk_gpu_v1 が無い (win32-gpu-rail の Weston でない)\n");
		return 1;
	}
	printf("ok   ydk_gpu_v1 (アダプター %08x:%08x)\n", luid_hi, luid_lo);

	/* Weston と同じアダプター */
	IDXCoreAdapterFactory *factory = nullptr;
	CHECK(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory)));
	IDXCoreAdapterList *list = nullptr;
	CHECK(factory->CreateAdapterList(1, &attr_graphics, IID_PPV_ARGS(&list)));
	IDXCoreAdapter *ad = nullptr;
	for (unsigned i = 0; i < list->GetAdapterCount() && !ad; i++) {
		IDXCoreAdapter *a = nullptr;
		LUID l = {};
		if (SUCCEEDED(list->GetAdapter(i, IID_PPV_ARGS(&a))) &&
		    SUCCEEDED(a->GetProperty(DXCoreAdapterProperty::InstanceLuid, sizeof l, &l)) &&
		    (uint32_t)l.HighPart == luid_hi && l.LowPart == luid_lo)
			ad = a;
	}
	if (!ad) {
		printf("FAIL Weston のアダプターが D3D12 に無い\n");
		return 1;
	}
	ID3D12Device *dev = nullptr;
	CHECK(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
	D3D12_COMMAND_QUEUE_DESC qd = {};
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ID3D12CommandQueue *q = nullptr;
	CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
	ID3D12CommandAllocator *alloc[NBUF];
	ID3D12GraphicsCommandList *cl = nullptr;
	for (int i = 0; i < NBUF; i++)
		CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i])));
	CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr, IID_PPV_ARGS(&cl)));
	CHECK(cl->Close());
	D3D12_DESCRIPTOR_HEAP_DESC hd = {};
	hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	hd.NumDescriptors = NBUF;
	ID3D12DescriptorHeap *rtvh = nullptr;
	CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvh)));
	UINT rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	ID3D12Fence *acq = nullptr, *rel = nullptr, *cpu = nullptr;
	CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&acq)));
	CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&rel)));
	CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cpu)));

	struct wl_surface *s = wl_compositor_create_surface(comp);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, s);
	xdg_surface_add_listener(xs, &xs_listener, NULL);
	struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(tl, &tl_listener, NULL);
	xdg_toplevel_set_title(tl, "wlgpubuf");
	struct ydk_gpu_surface_v1 *gs = ydk_gpu_v1_get_surface(gpu, s);
	HANDLE ha = nullptr, hrl = nullptr;
	CHECK(dev->CreateSharedHandle(acq, nullptr, GENERIC_ALL, nullptr, &ha));
	CHECK(dev->CreateSharedHandle(rel, nullptr, GENERIC_ALL, nullptr, &hrl));
	ydk_gpu_surface_v1_set_fences(gs, (int)(intptr_t)ha, (int)(intptr_t)hrl);
	wl_surface_commit(s);

	D3D12_HEAP_PROPERTIES hp = {};
	hp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC rd = {};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = W;
	rd.Height = H;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	for (int i = 0; i < NBUF; i++) {
		CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
						   IID_PPV_ARGS(&bufs[i].tex)));
		D3D12_CPU_DESCRIPTOR_HANDLE h = rtvh->GetCPUDescriptorHandleForHeapStart();
		h.ptr += i * rtv_inc;
		dev->CreateRenderTargetView(bufs[i].tex, nullptr, h);
		HANDLE fh = nullptr;
		CHECK(dev->CreateSharedHandle(bufs[i].tex, nullptr, GENERIC_ALL, nullptr, &fh));
		bufs[i].fd = (int)(intptr_t)fh;
		bufs[i].wb = ydk_gpu_v1_create_buffer(gpu, bufs[i].fd, W, H, WL_SHM_FORMAT_XRGB8888);
		wl_buffer_add_listener(bufs[i].wb, &buf_listener, &bufs[i]);
	}
	while (!configured && wl_display_dispatch(dpy) >= 0)
		;
	wl_display_roundtrip(dpy);
	if (failed) {
		printf("FAIL Weston がテクスチャを開けなかった (%d 枚)\n", failed);
		return 1;
	}
	printf("ok   テクスチャ %d 枚と フェンス 2 つを渡した (%dx%d)\n", NBUF, W, H);

	double t0 = now_s();
	UINT64 point = 0, cpu_v = 0;
	int waited = 0;
	for (int f = 0; f < frames && !closed; f++) {
		while (!frame_done && wl_display_dispatch(dpy) >= 0)
			;
		/* 空いている絵 (wl_buffer.release を受けたもの) */
		struct buf *b = nullptr;
		while (!b) {
			for (int i = 0; i < NBUF && !b; i++)
				if (!bufs[i].busy)
					b = &bufs[i];
			if (!b && wl_display_dispatch(dpy) < 0)
				return 1;
		}
		int bi = (int)(b - bufs);
		/* 前の CPU のフェンス (コマンドのアロケーターを使い回す) */
		if (cpu_v >= NBUF)
			while (cpu->GetCompletedValue() < cpu_v - NBUF + 1) {
				struct timespec ts = {0, 200000};
				nanosleep(&ts, nullptr);
			}
		CHECK(alloc[f % NBUF]->Reset());
		CHECK(cl->Reset(alloc[f % NBUF], nullptr));
		/* Weston がこの絵を読み終えるまで GPU で待つ */
		if (b->point) {
			if (rel->GetCompletedValue() < b->point)
				waited++;
			CHECK(q->Wait(rel, b->point));
		}
		D3D12_RESOURCE_BARRIER br = {};
		br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		br.Transition.pResource = b->tex;
		br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		br.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
		br.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
		cl->ResourceBarrier(1, &br);
		float c[4];
		if (f == frames - 1) {
			c[0] = 0x20 / 255.0f, c[1] = 0x80 / 255.0f, c[2] = 0xe0 / 255.0f, c[3] = 1.0f;
		} else {
			c[0] = (f % 60) / 60.0f, c[1] = 0.3f, c[2] = 1.0f - (f % 60) / 60.0f, c[3] = 1.0f;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE h = rtvh->GetCPUDescriptorHandleForHeapStart();
		h.ptr += bi * rtv_inc;
		cl->ClearRenderTargetView(h, c, 0, nullptr);
		br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		br.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
		cl->ResourceBarrier(1, &br);
		CHECK(cl->Close());
		ID3D12CommandList *l = cl;
		q->ExecuteCommandLists(1, &l);
		point++;
		CHECK(q->Signal(acq, point));
		CHECK(q->Signal(cpu, ++cpu_v));
		b->point = point;
		b->busy = 1;
		ydk_gpu_surface_v1_set_point(gs, (uint32_t)(point >> 32), (uint32_t)point);
		wl_surface_attach(s, b->wb, 0, 0);
		wl_surface_damage_buffer(s, 0, 0, W, H);
		struct wl_callback *cb = wl_surface_frame(s);
		wl_callback_add_listener(cb, &frame_listener, NULL);
		frame_done = 0;
		wl_surface_commit(s);
		wl_display_flush(dpy);
	}
	double dt = now_s() - t0;
	printf("ok   %d 枚を %.2f 秒で出した (%.1f FPS、release を GPU で待った %d 回)\n", frames, dt, frames / dt, waited);
	if (gaps)
		printf("     frame の知らせの間隔 平均 %.1fms 最大 %.1fms 20ms を超えた %d 回\n", gap_sum / gaps * 1e3,
		       gap_max * 1e3, gaps_long);
	/* 最後の絵を Weston が写すまで (release が最後の値の 1 つ前まで来るのは、最後の絵を付けたときなので、ここでは
	 * frame の知らせを 1 つ待つ) */
	while (!frame_done && wl_display_dispatch(dpy) >= 0)
		;
	printf("ready (release %llu / acquire %llu)\n", (unsigned long long)rel->GetCompletedValue(),
	       (unsigned long long)acq->GetCompletedValue());
	fflush(stdout);
	double end = now_s() + hold;
	while (now_s() < end && !closed) {
		wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		struct timespec ts = {0, 50000000};
		nanosleep(&ts, nullptr);
	}
	printf("done (release %llu)\n", (unsigned long long)rel->GetCompletedValue());
	return 0;
}
