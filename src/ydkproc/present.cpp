/*
 * win32-gpu-rail: Weston (win32-backend.so) の窓を、DirectComposition で GPU に出す (internal/gui.md)。
 *
 * Weston の win32 のバックエンドは Linux の ELF で、COM を呼ぶのは手間なので、ydkproc.exe の中のこのファイルが
 * D3D11 と DirectComposition を持ち、C の関数 (ydk_present_*) を出す。バックエンドは ydkproc.exe のエクスポートを
 * 引いて呼ぶ (Windows の呼び出し規約、Weston の主のスレッドから)。
 * - 窓ごとに DirectComposition の target (HWND) と root の visual を持ち、Weston のビュー (主のサーフェスと
 *   サブサーフェス) ごとに visual と合成用のスワップチェーン (CreateSwapChainForComposition) を 1 つずつ持つ。段は
 *   0 が下。visual は root の子に下から順に並べる
 * - 絵はバックエンドが渡す premultiplied ARGB (Wayland の ARGB8888 と同じ並び = DXGI の B8G8R8A8) を、スワップチェーンの
 *   後ろのバッファに UpdateSubresource で上げて Present する。合成は DWM が GPU で行う。IDCompositionSurface に上げて
 *   毎回 Commit する形は、1920x1080 で Commit が 1 回 40ms ほど止まった (12 FPS。スワップチェーンは Present が 0.1ms
 *   で 50 FPS。画面のロック中に測った)。Commit は visual の並びと位置と中身 (スワップチェーン) が変わったときだけ
 * - どの ydkproc も同じ ydkproc.exe なので、d3d11 と dcomp は使うときに LoadLibrary で読む (インポートに足すと、
 *   win32k を切った ydkproc が起動できなくなる)
 * - 読み込んだ DLL (d3d11、dxgi、dcomp、GPU のドライバ) のスレッドの通知は止める (gdi32 などの DLL_THREAD_DETACH が
 *   Linux のスレッドの終わりに走って落ちた。src/runtime/dxg.c の gdi_load)
 * - アプリの GPU の絵 (Wayland の ydk_gpu_v1。src/weston-win32/gpubuf.c): アプリの共有のテクスチャとフェンスを
 *   ydk_present_open_* で開き、ydk_present_layer_gpu で acquire のフェンスを待ってからスワップチェーンに GPU で写し、
 *   release のフェンスを鳴らす。CPU には読み戻さない
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <string.h>
#include <tlhelp32.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <dcomp.h>

#define MAX_LAYERS 32

extern "C" void lkr_log(const char *fmt, ...);

namespace {

struct layer {
	IDCompositionVisual *v;
	IDXGISwapChain1 *sc;
	int w, h, opaque;
	DXGI_FORMAT fmt; /* スワップチェーンの形式 (B8G8R8A8_UNORM か、RGBA の絵なら R8G8B8A8_UNORM) */
	float x, y;   /* 窓の中の置き場 (prepare_layer が決め、set_scale が行列に入れる) */
	float sx, sy; /* visual の拡大 (絵がサーフェスと違う大きさのとき) */
	float ax, ay; /* 行列に入れた置き場 */
	int placed;   /* 行列を付けた */
};

struct pwin {
	IDCompositionTarget *t;
	IDCompositionVisual *root;
	layer L[MAX_LAYERS];
	int n;           /* 使っている段の数 */
	int order_dirty; /* 段を足したか減らした (root の子を並べ直す) */
};

ID3D11Device *dev;
ID3D11DeviceContext *ctx;
ID3D11Device5 *dev5;         /* 共有のフェンス (無ければアプリの GPU の絵は受けない) */
ID3D11DeviceContext4 *ctx4;
IDXGIFactory2 *factory;
IDCompositionDevice *dc;
LUID luid;                   /* 出している GPU */
int tree_dirty; /* visual の木を変えた (Commit が要る) */

typedef HRESULT(WINAPI *d3d11create_t)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT,
				       ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT(WINAPI *dcompcreate_t)(IDXGIDevice *, REFIID, void **);

/* 今読み込まれている DLL のベース (DLL のスレッドの通知を止めるもの探し) */
int modules(HMODULE *out, int max)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
	if (snap == INVALID_HANDLE_VALUE)
		return 0;
	MODULEENTRY32W me;
	me.dwSize = sizeof me;
	int n = 0;
	for (BOOL ok = Module32FirstW(snap, &me); ok && n < max; ok = Module32NextW(snap, &me))
		out[n++] = me.hModule;
	CloseHandle(snap);
	return n;
}

void release_layer(layer *l)
{
	if (l->sc)
		l->sc->Release();
	if (l->v)
		l->v->Release();
	*l = layer{};
}

/* visual を拡大し (1 なら元の大きさ)、prepare_layer で決めた (x, y) に置く。位置は SetOffsetX/Y でなく行列の平行移動に
 * 入れる (オフセットと変換の掛かる順に頼らない。拡大した段も窓の中の位置が倍率で動かない)。変わったときだけ */
void set_scale(layer *l, float sx, float sy)
{
	if (l->placed && l->sx == sx && l->sy == sy && l->ax == l->x && l->ay == l->y)
		return;
	D2D_MATRIX_3X2_F m = {};
	m._11 = sx;
	m._22 = sy;
	m._31 = l->x;
	m._32 = l->y;
	l->v->SetTransform(m);
	l->sx = sx, l->sy = sy, l->ax = l->x, l->ay = l->y;
	l->placed = 1;
	tree_dirty = 1;
}

void reorder(pwin *w)
{
	w->root->RemoveAllVisuals();
	for (int i = 0; i < w->n; i++)
		w->root->AddVisual(w->L[i].v, TRUE, i ? w->L[i - 1].v : NULL);
	w->order_dirty = 0;
	tree_dirty = 1;
}

/*
 * テクスチャの形式の並び: 0 は B8G8R8A8 (Wayland の ARGB8888)、1 は R8G8B8A8 (ABGR8888。Android の RGBA_8888 の
 * dmabuf)、-1 は受けない。Mesa の d3d12 は UAV にできる形式を TYPELESS で作る (同じ並びの UNORM に CopyResource できる)
 */
int rgba_order(DXGI_FORMAT f)
{
	if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS)
		return 0;
	if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_TYPELESS)
		return 1;
	return -1;
}

/* その並びの UNORM (スワップチェーンと、読み戻しの置き場の形式) */
DXGI_FORMAT unorm_of(DXGI_FORMAT f)
{
	return rgba_order(f) == 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
}

/* RGBA の並びの画素 n 個を、その場で BGRA (0xAARRGGBB) に */
void swap_rb(void *p, size_t n)
{
	unsigned *q = (unsigned *)p;
	for (size_t i = 0; i < n; i++)
		q[i] = (q[i] & 0xff00ff00u) | ((q[i] & 0xffu) << 16) | ((q[i] >> 16) & 0xffu);
}

/* DXCore がその LUID のアダプターを知っているか (dxcore.h は mingw に無いので、vtable を直に引く) */
bool dxcore_knows(LUID l)
{
	static const GUID iid_factory = {0x78ee5945, 0xc36e, 0x4b13, {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
	static const GUID iid_adapter = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
	typedef HRESULT(WINAPI * create_t)(REFIID, void **);
	typedef HRESULT(STDMETHODCALLTYPE * byluid_t)(void *, const LUID &, REFIID, void **);
	HMODULE m = LoadLibraryExW(L"dxcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	create_t create = m ? (create_t)(void *)GetProcAddress(m, "DXCoreCreateAdapterFactory") : NULL;
	IUnknown *f = NULL, *a = NULL;
	if (!create || FAILED(create(iid_factory, (void **)&f)))
		return false;
	bool ok = SUCCEEDED(((byluid_t)(*(void ***)f)[4])(f, l, iid_adapter, (void **)&a)); /* GetAdapterByLuid */
	if (a)
		a->Release();
	f->Release();
	return ok;
}

/*
 * D3D11 のデバイスを作るアダプター。ふつうは既定 (NULL)。リモートデスクトップのセッションでは、DXGI が同じ GPU を
 * 2 つの LUID で見せ、既定 (1 つ目) はセッションの代わりのもので、DXCore は知らない。DXCore で選んだアダプター
 * (native_gpu の Mesa の d3d12。Android の SurfaceFlinger やアプリ) が作った共有のテクスチャは、その代わりのものでは
 * 開けない (逆は開ける。調べた)。そこで既定を DXCore が知らなければ、同じ GPU (ベンダーとデバイスとサブシステムの ID が
 * 同じ) で DXCore が知っているものにする
 */
IDXGIAdapter *pick_adapter(void)
{
	typedef HRESULT(WINAPI * factory_t)(REFIID, void **);
	HMODULE m = LoadLibraryExW(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	factory_t create = m ? (factory_t)(void *)GetProcAddress(m, "CreateDXGIFactory1") : NULL;
	IDXGIFactory1 *f = NULL;
	if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void **)&f)))
		return NULL;
	IDXGIAdapter1 *a0 = NULL, *pick = NULL;
	DXGI_ADAPTER_DESC1 d0;
	if (SUCCEEDED(f->EnumAdapters1(0, &a0)) && SUCCEEDED(a0->GetDesc1(&d0)) && !dxcore_knows(d0.AdapterLuid)) {
		for (UINT i = 1; !pick; i++) {
			IDXGIAdapter1 *a = NULL;
			DXGI_ADAPTER_DESC1 d;
			if (f->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND)
				break;
			if (SUCCEEDED(a->GetDesc1(&d)) && d.VendorId == d0.VendorId && d.DeviceId == d0.DeviceId &&
			    d.SubSysId == d0.SubSysId && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && dxcore_knows(d.AdapterLuid))
				pick = a;
			else
				a->Release();
		}
	}
	if (a0)
		a0->Release();
	f->Release();
	return pick;
}

} // namespace

extern "C" {

/* D3D11 (ハードウェア) と DirectComposition のデバイスを作る。0 か、失敗の HRESULT */
__declspec(dllexport) long ydk_present_init(void)
{
	if (dc)
		return 0;
	static HMODULE before[512], after[512];
	int nb = modules(before, 512);
	HMODULE d3d = LoadLibraryW(L"d3d11.dll"), dcm = LoadLibraryW(L"dcomp.dll");
	d3d11create_t create = d3d ? (d3d11create_t)(void *)GetProcAddress(d3d, "D3D11CreateDevice") : NULL;
	dcompcreate_t dcreate = dcm ? (dcompcreate_t)(void *)GetProcAddress(dcm, "DCompositionCreateDevice") : NULL;
	if (!create || !dcreate)
		return (long)HRESULT_FROM_WIN32(GetLastError() ? GetLastError() : ERROR_PROC_NOT_FOUND);
	IDXGIAdapter *pick = pick_adapter();
	HRESULT hr = create(pick, pick ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL,
			    D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
	if (FAILED(hr) && pick)
		hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
			    &dev, NULL, &ctx);
	if (pick)
		pick->Release();
	if (FAILED(hr))
		return (long)hr;
	IDXGIDevice *dx = NULL;
	IDXGIAdapter *ad = NULL;
	hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dx);
	if (SUCCEEDED(hr))
		hr = dx->GetAdapter(&ad);
	if (SUCCEEDED(hr)) {
		DXGI_ADAPTER_DESC ad_desc;
		if (SUCCEEDED(ad->GetDesc(&ad_desc)))
			luid = ad_desc.AdapterLuid;
		hr = ad->GetParent(__uuidof(IDXGIFactory2), (void **)&factory);
	}
	if (SUCCEEDED(hr))
		hr = dcreate(dx, __uuidof(IDCompositionDevice), (void **)&dc);
	if (ad)
		ad->Release();
	if (dx)
		dx->Release();
	if (FAILED(hr)) {
		if (factory)
			factory->Release();
		ctx->Release(), dev->Release();
		ctx = NULL, dev = NULL, dc = NULL, factory = NULL;
		return (long)hr;
	}
	if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5)) ||
	    FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4))) {
		if (dev5)
			dev5->Release();
		dev5 = NULL, ctx4 = NULL;
	}
	/* 新しく読み込まれた DLL のスレッドの通知を止める */
	int na = modules(after, 512);
	for (int i = 0; i < na; i++) {
		int old = 0;
		for (int k = 0; k < nb && !old; k++)
			old = after[i] == before[k];
		if (!old)
			DisableThreadLibraryCalls(after[i]);
	}
	return 0;
}

/* 窓 (HWND。WS_EX_NOREDIRECTIONBITMAP で作ったもの) に出す用意。NULL なら失敗 */
__declspec(dllexport) void *ydk_present_window(void *hwnd)
{
	if (!dc)
		return NULL;
	pwin *w = (pwin *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *w);
	if (!w)
		return NULL;
	if (FAILED(dc->CreateTargetForHwnd((HWND)hwnd, TRUE, &w->t)) || FAILED(dc->CreateVisual(&w->root)) ||
	    FAILED(w->t->SetRoot(w->root))) {
		if (w->root)
			w->root->Release();
		if (w->t)
			w->t->Release();
		HeapFree(GetProcessHeap(), 0, w);
		return NULL;
	}
	tree_dirty = 1;
	return w;
}

/*
 * 段 idx (0 が下) に、窓の中の (x, y) に置く width x height の絵を出す。bits は premultiplied ARGB で、stride は
 * 1 行のバイト数。opaque なら不透明として扱う。大きさか不透明かが変わったらスワップチェーンを作り直す。
 * 0 か、失敗の HRESULT
 */
static HRESULT prepare_layer(pwin *w, int idx, int x, int y, int width, int height, int opaque, layer **out,
			     DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM);

__declspec(dllexport) long ydk_present_layer(void *pw, int idx, int x, int y, int width, int height, int opaque,
					      const void *bits, int stride)
{
	layer *l;
	HRESULT hr = prepare_layer((pwin *)pw, idx, x, y, width, height, opaque, &l);
	if (FAILED(hr))
		return (long)hr;
	set_scale(l, 1.0f, 1.0f);
	ID3D11Texture2D *bb = NULL;
	if (FAILED(hr = l->sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb)))
		return (long)hr;
	ctx->UpdateSubresource(bb, 0, NULL, bits, (UINT)stride, 0);
	bb->Release();
	return (long)l->sc->Present(0, 0);
}

/*
 * ydk_present_layer と同じだが、絵 (bw x bh) を窓の中の width x height に伸び縮みさせて出す (HiDPI。整数の倍率で
 * 描いたアプリや X のアプリの絵)。スワップチェーンは絵の大きさにし、visual の拡大で合わせる (DWM が合成のときに
 * 伸び縮みさせる。CPU で伸び縮みさせない)
 */
__declspec(dllexport) long ydk_present_layer_scaled(void *pw, int idx, int x, int y, int width, int height, int opaque,
						     const void *bits, int bw, int bh, int stride)
{
	if (width <= 0 || height <= 0)
		return (long)E_INVALIDARG;
	layer *l;
	HRESULT hr = prepare_layer((pwin *)pw, idx, x, y, bw, bh, opaque, &l);
	if (FAILED(hr))
		return (long)hr;
	set_scale(l, (float)width / (float)bw, (float)height / (float)bh);
	ID3D11Texture2D *bb = NULL;
	if (FAILED(hr = l->sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb)))
		return (long)hr;
	ctx->UpdateSubresource(bb, 0, NULL, bits, (UINT)stride, 0);
	bb->Release();
	return (long)l->sc->Present(0, 0);
}

/*
 * アプリの GPU の絵 (ydk_present_open_texture で開いたテクスチャ tex) を、段 idx に出す。acquire (NULL でもよい) が
 * acq_value に届いていなければ何もせず 1 を返す (アプリの GPU がまだ描いている。Weston の GPU を待たせない)。届いて
 * いれば GPU でスワップチェーンに写し、release (NULL でもよい) を rel_value で鳴らして Present する。0 か、失敗の
 * HRESULT
 */
__declspec(dllexport) long ydk_present_layer_gpu(void *pw, int idx, int x, int y, int width, int height, int opaque,
						  void *tex, void *acquire, unsigned long long acq_value, void *release,
						  unsigned long long rel_value)
{
	if (!tex)
		return (long)E_INVALIDARG;
	ID3D11Fence *acq = (ID3D11Fence *)acquire, *rel = (ID3D11Fence *)release;
	if (acq && acq->GetCompletedValue() < acq_value) {
		/* アプリはコミットの直後に GPU の仕事を終えることが多いので、少しだけ待つ (同じ値では 1 度だけ。止まったアプリの
		 * 出し直しのたびに Weston を待たせない)。待ちきれなければ後でもう一度 (Weston の GPU を待たせない)。イベントには
		 * 前に待ちきれなかった値の知らせが残ることがあるので、起きたら値を見直す */
		static HANDLE ev;
		static ID3D11Fence *timed_out;
		static unsigned long long timed_out_value;
		if (!ev)
			ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		bool tried = timed_out == acq && timed_out_value == acq_value;
		if (!tried && ev && SUCCEEDED(acq->SetEventOnCompletion(acq_value, ev)))
			WaitForSingleObject(ev, 6);
		if (acq->GetCompletedValue() < acq_value) {
			timed_out = acq, timed_out_value = acq_value;
			return 1;
		}
	}
	ID3D11Texture2D *src = (ID3D11Texture2D *)tex;
	D3D11_TEXTURE2D_DESC sd;
	src->GetDesc(&sd);
	/* スワップチェーンはテクスチャの大きさにして、サーフェスの大きさ (width x height) との違い (buffer_scale や
	 * wp_viewport) は visual の拡大で合わせる (DWM が合成のときに伸び縮みさせる) */
	layer *l;
	HRESULT hr = prepare_layer((pwin *)pw, idx, x, y, (int)sd.Width, (int)sd.Height, opaque, &l, unorm_of(sd.Format));
	if (FAILED(hr))
		return (long)hr;
	set_scale(l, (float)width / (float)sd.Width, (float)height / (float)sd.Height);
	ID3D11Texture2D *bb = NULL;
	if (FAILED(hr = l->sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb)))
		return (long)hr;
	if (acq && ctx4)
		ctx4->Wait(acq, acq_value);
	ctx->CopyResource(bb, src);
	if (rel && ctx4)
		ctx4->Signal(rel, rel_value);
	bb->Release();
	return (long)l->sc->Present(0, 0);
}

/* アプリの共有のテクスチャ (NT ハンドル nt。閉じる) を開く。大きさを返す。B8G8R8A8 か R8G8B8A8 の 2D のものだけ。
 * 失敗なら NULL */
__declspec(dllexport) void *ydk_present_open_texture(void *nt, int *width, int *height)
{
	ID3D11Texture2D *t = NULL;
	ID3D11Device1 *d1 = NULL;
	HRESULT hr = E_NOINTERFACE;
	if (dev && dev5 && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&d1))) {
		if (FAILED(hr = d1->OpenSharedResource1((HANDLE)nt, __uuidof(ID3D11Texture2D), (void **)&t)))
			t = NULL;
		d1->Release();
	}
	static int logged;
	if (!t && !logged++)
		lkr_log("win32-gpu-rail: アプリの共有のテクスチャを開けません (OpenSharedResource1 0x%08lx。E_INVALIDARG は、"
			"別のアダプターで作ったもの)",
			(unsigned long)hr);
	CloseHandle((HANDLE)nt);
	if (!t)
		return NULL;
	D3D11_TEXTURE2D_DESC d;
	t->GetDesc(&d);
	if (rgba_order(d.Format) < 0 || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1) {
		if (!logged++)
			lkr_log("win32-gpu-rail: アプリの共有のテクスチャを受けません (形式 %u、%ux%u、mip %u、配列 %u、標本 %u)",
				(unsigned)d.Format, d.Width, d.Height, d.MipLevels, d.ArraySize, d.SampleDesc.Count);
		t->Release();
		return NULL;
	}
	*width = (int)d.Width;
	*height = (int)d.Height;
	return t;
}

/* アプリの共有のフェンス (NT ハンドル nt。閉じる) を開く。失敗なら NULL */
__declspec(dllexport) void *ydk_present_open_fence(void *nt)
{
	ID3D11Fence *f = NULL;
	if (!dev5 || FAILED(dev5->OpenSharedFence((HANDLE)nt, __uuidof(ID3D11Fence), (void **)&f)))
		f = NULL;
	CloseHandle((HANDLE)nt);
	return f;
}

/*
 * DirectComposition を使えない窓 (layered window に戻ったもの) のため: アプリの GPU の絵を CPU に読む。bits は
 * テクスチャの大きさ (幅 x 高さ、stride バイト/行) の premultiplied ARGB。acquire が届いていなければ 1 を返す。読んだら
 * release を鳴らす。0 か、失敗の HRESULT
 */
__declspec(dllexport) long ydk_present_read(void *tex, void *acquire, unsigned long long acq_value, void *release,
					    unsigned long long rel_value, void *bits, int stride)
{
	if (!tex || !dev || !bits)
		return (long)E_INVALIDARG;
	ID3D11Fence *acq = (ID3D11Fence *)acquire, *rel = (ID3D11Fence *)release;
	if (acq && acq->GetCompletedValue() < acq_value)
		return 1;
	ID3D11Texture2D *src = (ID3D11Texture2D *)tex;
	D3D11_TEXTURE2D_DESC sd;
	src->GetDesc(&sd);
	D3D11_TEXTURE2D_DESC td = sd;
	td.Format = unorm_of(sd.Format);
	td.Usage = D3D11_USAGE_STAGING;
	td.BindFlags = 0;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	td.MiscFlags = 0;
	ID3D11Texture2D *st = NULL;
	HRESULT hr = dev->CreateTexture2D(&td, NULL, &st);
	if (FAILED(hr))
		return (long)hr;
	ctx->CopyResource(st, src);
	if (rel && ctx4)
		ctx4->Signal(rel, rel_value);
	D3D11_MAPPED_SUBRESOURCE m;
	hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
	if (SUCCEEDED(hr)) {
		for (UINT y = 0; y < sd.Height; y++) {
			memcpy((char *)bits + (size_t)y * stride, (char *)m.pData + (size_t)y * m.RowPitch, (size_t)sd.Width * 4);
			if (rgba_order(sd.Format) == 1)
				swap_rb((char *)bits + (size_t)y * stride, sd.Width);
		}
		ctx->Unmap(st, 0);
	}
	st->Release();
	return (long)hr;
}

/* 確かめ用: テクスチャの 4 分の 1 ごとの真ん中の点 (左上、右上、左下、右下) を 0xAARRGGBB で読む (GPU を待つ。
 * Weston が最初の 1 枚だけログに出す) */
__declspec(dllexport) long ydk_present_probe(void *tex, unsigned *out)
{
	if (!tex || !dev)
		return (long)E_INVALIDARG;
	ID3D11Texture2D *src = (ID3D11Texture2D *)tex;
	D3D11_TEXTURE2D_DESC d;
	src->GetDesc(&d);
	D3D11_TEXTURE2D_DESC sd = {};
	sd.Width = 4;
	sd.Height = 1;
	sd.MipLevels = 1;
	sd.ArraySize = 1;
	sd.Format = unorm_of(d.Format);
	sd.SampleDesc.Count = 1;
	sd.Usage = D3D11_USAGE_STAGING;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D *st = NULL;
	HRESULT hr = dev->CreateTexture2D(&sd, NULL, &st);
	if (FAILED(hr))
		return (long)hr;
	UINT xs[4] = {d.Width / 4, d.Width * 3 / 4, d.Width / 4, d.Width * 3 / 4};
	UINT ys[4] = {d.Height / 4, d.Height / 4, d.Height * 3 / 4, d.Height * 3 / 4};
	for (UINT i = 0; i < 4; i++) {
		D3D11_BOX box = {xs[i], ys[i], 0, xs[i] + 1, ys[i] + 1, 1};
		ctx->CopySubresourceRegion(st, 0, i, 0, 0, src, 0, &box);
	}
	D3D11_MAPPED_SUBRESOURCE m;
	hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
	if (SUCCEEDED(hr)) {
		memcpy(out, m.pData, 16);
		if (rgba_order(d.Format) == 1)
			swap_rb(out, 4);
		ctx->Unmap(st, 0);
	}
	st->Release();
	return (long)hr;
}

/* ydk_present_open_* で開いたものを閉じる */
__declspec(dllexport) void ydk_present_close(void *obj)
{
	if (obj)
		((IUnknown *)obj)->Release();
}

/* フェンスを GPU の上で value にする (それまでに積んだ写しの後) */
__declspec(dllexport) long ydk_present_signal(void *fence, unsigned long long value)
{
	if (!fence || !ctx4)
		return (long)E_INVALIDARG;
	HRESULT hr = ctx4->Signal((ID3D11Fence *)fence, value);
	ctx->Flush();
	return (long)hr;
}

/* 出している GPU の LUID。アプリの GPU の絵を受けられない (共有のフェンスが無い) なら失敗の HRESULT */
__declspec(dllexport) long ydk_present_adapter(unsigned *luid_high, unsigned *luid_low)
{
	if (!dev5 || !ctx4)
		return (long)E_NOINTERFACE;
	*luid_high = (unsigned)luid.HighPart;
	*luid_low = (unsigned)luid.LowPart;
	return 0;
}

} /* extern "C" */

/* 段 idx を用意する: 段を足し、大きさか不透明か形式が変わったらスワップチェーンを作り直し、位置を合わせる */
static HRESULT prepare_layer(pwin *w, int idx, int x, int y, int width, int height, int opaque, layer **out,
			     DXGI_FORMAT fmt)
{
	if (!w || idx < 0 || idx >= MAX_LAYERS || width <= 0 || height <= 0)
		return E_INVALIDARG;
	HRESULT hr;
	while (w->n <= idx) {
		if (FAILED(hr = dc->CreateVisual(&w->L[w->n].v)))
			return hr;
		/* 伸び縮みさせるとき (set_scale) はバイリニア (決めないと親から受け継ぎ、root では最近傍のことがある) */
		w->L[w->n].v->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
		w->n++;
		w->order_dirty = 1;
	}
	layer *l = &w->L[idx];
	if (!l->sc || l->w != width || l->h != height || l->opaque != !!opaque || l->fmt != fmt) {
		if (l->sc)
			l->sc->Release();
		l->sc = NULL;
		DXGI_SWAP_CHAIN_DESC1 d = {};
		d.Width = (UINT)width;
		d.Height = (UINT)height;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		d.BufferCount = 2;
		d.Scaling = DXGI_SCALING_STRETCH;
		d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		d.AlphaMode = opaque ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
		if (FAILED(hr = factory->CreateSwapChainForComposition(dev, &d, NULL, &l->sc)))
			return hr;
		l->w = width, l->h = height, l->opaque = !!opaque, l->fmt = fmt;
		l->v->SetContent(l->sc);
		tree_dirty = 1;
	}
	/* 置き場は覚えるだけ (呼び出し側が続けて set_scale で行列に入れる) */
	l->x = (float)x, l->y = (float)y;
	*out = l;
	return S_OK;
}

extern "C" {

/* 段を n 個にする (上の余りを外す) */
__declspec(dllexport) void ydk_present_trim(void *pw, int n)
{
	pwin *w = (pwin *)pw;
	if (!w || n < 0)
		return;
	while (w->n > n) {
		w->n--;
		w->root->RemoveVisual(w->L[w->n].v);
		release_layer(&w->L[w->n]);
		w->order_dirty = 1;
	}
	if (w->order_dirty)
		reorder(w);
}

/* visual の木の変更をまとめて DWM に渡す (変えていなければ何もしない)。0 か、失敗の HRESULT */
__declspec(dllexport) long ydk_present_commit(void)
{
	if (!dc)
		return (long)E_UNEXPECTED;
	if (!tree_dirty)
		return 0;
	tree_dirty = 0;
	return (long)dc->Commit();
}

__declspec(dllexport) void ydk_present_window_destroy(void *pw)
{
	pwin *w = (pwin *)pw;
	if (!w)
		return;
	if (w->root)
		w->root->RemoveAllVisuals();
	for (int i = 0; i < w->n; i++)
		release_layer(&w->L[i]);
	if (w->t) {
		w->t->SetRoot(NULL);
		w->t->Release();
	}
	if (w->root)
		w->root->Release();
	HeapFree(GetProcessHeap(), 0, w);
	if (dc)
		dc->Commit();
}

} /* extern "C" */
