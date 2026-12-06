/*
 * 共有の D3D12 のテクスチャを開いては閉じるときの、プロセスの GPU のメモリの 2 つの数え方を比べる (2026-12-01)。
 *
 * 結論: Windows の性能カウンター "GPU Process Memory\Dedicated Usage" (タスクマネージャーの「専用 GPU メモリ」) は、
 * 同じ共有の資源を、前に開いたものを持ったまま開き直すと、開くたびにその大きさだけ増え、閉じても減らない。
 * QueryVideoMemoryInfo (DXCore の AdapterMemoryBudget。予算に使う値) は正しい。AMD でも NVIDIA でも同じ (Intel は
 * 専用のメモリが無いので 0)。Android の Mesa の EGL はフレームごとに描画先のバッファを取り込み直すので、Waydroid の
 * bootanimation が「19GB」に見えた (本物の VRAM も予算も使っていない)。
 *
 *   gcc -O1 -D_WIN32_WINNT=0x0A00 -o gpushare.exe gpushare.c -ld3d12 -ldxgi -ldxguid   (MinGW)
 *   gpushare.exe AMD 600 spawn sim slow ring    (子のプロセスで開く。ring で 4 個持ったまま開き直す)
 * 外から子のプロセスの性能カウンターを読み、子の出す QueryVideoMemoryInfo の値と比べる。ほかの引数: fac (デバイス
 * ファクトリ)、cast (キャストの一覧付きで作る)、fresh (毎回別の RTV の枠)、hold (1 つ開いたまま)、gpuwait /
 * gpuwaitopen (共有のフェンスを GPU で待つ)、spawnac (子を AppContainer yadokari.ydkproc で動かす)
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <wchar.h>

static IDXGIAdapter3 *ad3;
static const GUID CLSID_D3D12DeviceFactory = {0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};

static double usage_mb(void)
{
	DXGI_QUERY_VIDEO_MEMORY_INFO mi = {0};
	IDXGIAdapter3_QueryVideoMemoryInfo(ad3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi);
	return mi.CurrentUsage / 1048576.0;
}

int main(int argc, char **argv)
{
	wchar_t want[64] = L"AMD";
	if (argc > 1)
		mbstowcs(want, argv[1], 63);
	IDXGIFactory4 *f;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&f)))
		return 1;
	IDXGIAdapter1 *ad = NULL;
	for (UINT i = 0; IDXGIFactory4_EnumAdapters1(f, i, &ad) == S_OK; i++) {
		DXGI_ADAPTER_DESC1 d;
		IDXGIAdapter1_GetDesc1(ad, &d);
		if (wcsstr(d.Description, want)) {
			wprintf(L"adapter: %ls\n", d.Description);
			break;
		}
		IDXGIAdapter1_Release(ad);
		ad = NULL;
	}
	if (!ad)
		return 2;
	IDXGIAdapter1_QueryInterface(ad, &IID_IDXGIAdapter3, (void **)&ad3);
	ID3D12Device *dev;
	int fac = 0;
	for (int i = 1; i < argc; i++)
		fac |= !strcmp(argv[i], "fac");
	if (fac) {
		/* Mesa (Linux / Android) と同じく、デバイスファクトリ (D3D12GetInterface(CLSID_D3D12DeviceFactory)) から作る */
		ID3D12DeviceFactory *df;
		typedef HRESULT(WINAPI * gi_t)(REFCLSID, REFIID, void **);
		gi_t gi = (gi_t)(void *)GetProcAddress(LoadLibraryA("d3d12.dll"), "D3D12GetInterface");
		if (!gi || FAILED(gi(&CLSID_D3D12DeviceFactory, &IID_ID3D12DeviceFactory, (void **)&df)))
			return printf("D3D12GetInterface に失敗\n"), 9;
		if (FAILED(ID3D12DeviceFactory_CreateDevice(df, (IUnknown *)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev)))
			return 3;
		printf("デバイスファクトリから作りました\n");
	} else if (FAILED(D3D12CreateDevice((IUnknown *)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev)))
		return 3;
	printf("device: %.1f MB\n", usage_mb());

	D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
	D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2559, 1440, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
				  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
	/* sim: Mesa (yadokari) の共有のテクスチャと同じく、同時アクセスにする */
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "sim"))
			rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
	printf("flags 0x%x\n", rd.Flags);
	ID3D12Resource *tex;
	int cast = 0;
	for (int i = 1; i < argc; i++)
		cast |= !strcmp(argv[i], "cast");
	HRESULT hr;
	if (cast) {
		/* Mesa の d3d12 (RelaxedFormatCasting のとき) と同じく、CreateCommittedResource3 で 32bpp のキャストの一覧を付ける */
		static const DXGI_FORMAT casts[] = {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
						    DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
						    DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
						    DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SINT,
						    DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_UINT,
						    DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
						    DXGI_FORMAT_R10G10B10A2_UINT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP};
		ID3D12Device10 *d10;
		if (FAILED(ID3D12Device_QueryInterface(dev, &IID_ID3D12Device10, (void **)&d10)))
			return printf("ID3D12Device10 がありません\n"), 10;
		D3D12_RESOURCE_DESC1 rd1 = {rd.Dimension, rd.Alignment, rd.Width, rd.Height, rd.DepthOrArraySize, rd.MipLevels,
					    rd.Format, rd.SampleDesc, rd.Layout, rd.Flags};
		hr = ID3D12Device10_CreateCommittedResource3(d10, &hp, D3D12_HEAP_FLAG_SHARED, &rd1, D3D12_BARRIER_LAYOUT_COMMON, NULL,
							     NULL, sizeof casts / sizeof casts[0], casts, &IID_ID3D12Resource,
							     (void **)&tex);
		printf("CreateCommittedResource3 (キャストの一覧 %u 個) 0x%lx\n", (unsigned)(sizeof casts / sizeof casts[0]), hr);
	} else
		hr = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, NULL,
							  &IID_ID3D12Resource, (void **)&tex);
	if (FAILED(hr))
		return printf("CreateCommittedResource 0x%lx\n", hr), 4;
	HANDLE h;
	if (FAILED(ID3D12Device_CreateSharedHandle(dev, (ID3D12DeviceChild *)tex, NULL, GENERIC_ALL, NULL, &h)))
		return 5;
	printf("1 枚作った: %.1f MB\n", usage_mb());
	if (argc > 3 && (!strcmp(argv[3], "spawn") || !strcmp(argv[3], "spawnac"))) {
		/* 別のプロセス (子) に開かせる: ハンドルを継承させて、子は自分のテクスチャを作らずに開いて描いて Release する。
		 * spawnac なら子を ydkproc と同じ AppContainer (yadokari.ydkproc) で動かす */
		HANDLE ih;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &ih, 0, TRUE, DUPLICATE_SAME_ACCESS);
		char cmd[512], self[MAX_PATH];
		GetModuleFileNameA(NULL, self, sizeof self);
		snprintf(cmd, sizeof cmd, "\"%s\" %s %s child %llu %s %s %s %s %s", self, argv[1], argv[2], (unsigned long long)(uintptr_t)ih,
			 argc > 4 ? argv[4] : "", argc > 5 ? argv[5] : "", argc > 6 ? argv[6] : "", argc > 7 ? argv[7] : "",
			 argc > 8 ? argv[8] : "");
		STARTUPINFOEXA si = {{sizeof si}};
		PROCESS_INFORMATION pi;
		DWORD flags = 0;
		SECURITY_CAPABILITIES sc = {0};
		if (!strcmp(argv[3], "spawnac")) {
			typedef HRESULT(WINAPI * derive_t)(PCWSTR, PSID *);
			derive_t derive = (derive_t)(void *)GetProcAddress(LoadLibraryA("userenv.dll"), "DeriveAppContainerSidFromAppContainerName");
			if (!derive || FAILED(derive(L"yadokari.ydkproc", &sc.AppContainerSid)))
				return printf("AppContainer の SID を作れません\n"), 8;
			SIZE_T sz = 0;
			InitializeProcThreadAttributeList(NULL, 2, 0, &sz);
			si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, sz);
			InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &sz);
			UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &sc, sizeof sc, NULL, NULL);
			UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &ih, sizeof ih, NULL, NULL);
			flags = EXTENDED_STARTUPINFO_PRESENT;
			printf("子は AppContainer yadokari.ydkproc で動かします\n");
		}
		if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, flags, NULL, NULL, &si.StartupInfo, &pi))
			return printf("CreateProcess %lu\n", GetLastError()), 7;
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		printf("子の終了コード %lu\n", code);
		return 0;
	}
	if (argc > 4 && !strcmp(argv[3], "child")) {
		/* 親が作ったテクスチャのハンドル。自分で作ったもの (tex、h) は使わない */
		ID3D12Resource_Release(tex);
		CloseHandle(h);
		h = (HANDLE)(uintptr_t)_strtoui64(argv[4], NULL, 10);
		printf("[子] 自分のテクスチャを捨てた: %.1f MB\n", usage_mb());
	}

	/* 開いては Release (Mesa の取り込みと破棄と同じ形) */
	for (int i = 0; i < 300; i++) {
		ID3D12Resource *o;
		HANDLE d;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
		if (FAILED(ID3D12Device_OpenSharedHandle(dev, d, &IID_ID3D12Resource, (void **)&o)))
			return 6;
		CloseHandle(d);
		ID3D12Resource_Release(o);
	}
	printf("300 回 開いて Release: %.1f MB\n", usage_mb());

	/* 開いたまま 100 回 */
	static ID3D12Resource *keep[100];
	for (int i = 0; i < 100; i++) {
		HANDLE d;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
		ID3D12Device_OpenSharedHandle(dev, d, &IID_ID3D12Resource, (void **)&keep[i]);
		CloseHandle(d);
	}
	int slow = 0;
	for (int i = 1; i < argc; i++)
		slow |= !strcmp(argv[i], "slow");
	printf("100 回 開いたまま: %.1f MB\n", usage_mb());
	fflush(stdout);
	if (slow)
		Sleep(4000);
	for (int i = 0; i < 100; i++)
		ID3D12Resource_Release(keep[i]);
	printf("その 100 個を Release: %.1f MB\n", usage_mb());
	fflush(stdout);
	if (slow)
		Sleep(6000);

	/* 開いて Release するが、開くのに使った NT ハンドル (複製) は閉じない */
	for (int i = 0; i < 100; i++) {
		ID3D12Resource *o;
		HANDLE d;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
		ID3D12Device_OpenSharedHandle(dev, d, &IID_ID3D12Resource, (void **)&o);
		ID3D12Resource_Release(o);
	}
	printf("100 回 開いて Release (NT ハンドルは閉じない): %.1f MB\n", usage_mb());

	/* 開いて、GPU で描き込み先に使って (RTV をクリア)、終わるのを待ってから Release する (Mesa のフレームと同じ形) */
	ID3D12CommandQueue *q;
	D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
	ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q);
	ID3D12CommandAllocator *al;
	ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&al);
	ID3D12GraphicsCommandList *cl;
	ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl);
	ID3D12GraphicsCommandList_Close(cl);
	ID3D12DescriptorHeap *rh;
	/* fresh: 毎回ちがう RTV の枠を使う (前の記述子を上書きしない。Mesa の記述子のプールと同じ) */
	int fresh = 0;
	for (int i = 1; i < argc; i++)
		fresh |= !strcmp(argv[i], "fresh");
	D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, fresh ? 4096 : 1};
	UINT rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&rh);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv;
	rh->lpVtbl->GetCPUDescriptorHandleForHeapStart(rh, &rtv);
	ID3D12Fence *fe;
	ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fe);
	HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
	UINT64 fv = 0;
	int n = argc > 2 ? atoi(argv[2]) : 300;
	/* hold: 先に 1 つ開いて、最後まで持っておく (gralloc のマッパーが取り込んだまま持つのと同じ) */
	int hold = 0;
	for (int i = 1; i < argc; i++)
		hold |= !strcmp(argv[i], "hold");
	/* gpuwait: 描く前に、共有のフェンス (別に開いたもの) を GPU で待つ (Android の EGL がバッファの取得のフェンスを待つのと
	 * 同じ)。gpuwaitopen: そのフェンスを毎回開き直して、待った後で Release する */
	int gw = 0;
	for (int i = 1; i < argc; i++)
		gw = !strcmp(argv[i], "gpuwait") ? 1 : !strcmp(argv[i], "gpuwaitopen") ? 2 : gw;
	ID3D12Fence *sfence = NULL, *ofence = NULL;
	HANDLE sfh = NULL;
	UINT64 sfv = 0;
	if (gw) {
		ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_SHARED, &IID_ID3D12Fence, (void **)&sfence);
		ID3D12Device_CreateSharedHandle(dev, (ID3D12DeviceChild *)sfence, NULL, GENERIC_ALL, NULL, &sfh);
		if (gw == 1)
			ID3D12Device_OpenSharedHandle(dev, sfh, &IID_ID3D12Fence, (void **)&ofence);
		printf("GPU で共有のフェンスを待ちます (%s)\n", gw == 1 ? "開いたまま" : "毎回開き直す");
	}
	ID3D12Resource *held = NULL;
	if (hold) {
		HANDLE d;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
		ID3D12Device_OpenSharedHandle(dev, d, &IID_ID3D12Resource, (void **)&held);
		CloseHandle(d);
		printf("1 つ開いたまま持つ: %.1f MB\n", usage_mb());
	}
	for (int i = 0; i < n; i++) {
		ID3D12Resource *o;
		HANDLE d;
		DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
		ID3D12Device_OpenSharedHandle(dev, d, &IID_ID3D12Resource, (void **)&o);
		CloseHandle(d);
		D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtv;
		if (fresh)
			rtv.ptr = rtv0.ptr + (SIZE_T)(i % 4096) * rtv_inc;
		ID3D12Device_CreateRenderTargetView(dev, o, NULL, rtv);
		ID3D12CommandAllocator_Reset(al);
		ID3D12GraphicsCommandList_Reset(cl, al, NULL);
		D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
		b.Transition.pResource = o;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
		ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
		const float col[4] = {0.1f * (i % 10), 0, 0, 1};
		ID3D12GraphicsCommandList_ClearRenderTargetView(cl, rtv, col, 0, NULL);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
		ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
		ID3D12GraphicsCommandList_Close(cl);
		ID3D12Fence *wf = NULL;
		if (gw) {
			/* 相手 (別のプロセスの合成) が出したフェンスのつもり: CPU から進めておき、GPU で待つ */
			ID3D12Fence_Signal(sfence, ++sfv);
			if (gw == 2)
				ID3D12Device_OpenSharedHandle(dev, sfh, &IID_ID3D12Fence, (void **)&wf);
			ID3D12CommandQueue_Wait(q, gw == 1 ? ofence : wf, sfv);
		}
		ID3D12CommandQueue_ExecuteCommandLists(q, 1, (ID3D12CommandList **)&cl);
		if (wf)
			ID3D12Fence_Release(wf);
		ID3D12CommandQueue_Signal(q, fe, ++fv);
		ID3D12Fence_SetEventOnCompletion(fe, fv, ev);
		WaitForSingleObject(ev, INFINITE);
		/* ring: Mesa のように、開いたものを RING 個 (4) 持ったまま次を開き、いちばん古いものを Release する */
		static ID3D12Resource *ringv[8];
		int ring = 0;
		for (int a = 1; a < argc; a++)
			ring |= !strcmp(argv[a], "ring");
		if (ring) {
			if (ringv[i % 4])
				ID3D12Resource_Release(ringv[i % 4]);
			ringv[i % 4] = o;
		} else
			ID3D12Resource_Release(o);
		rtv = rtv0;
		if ((i + 1) % 100 == 0) {
			printf("  %d 回 開いて描いて Release: %.1f MB\n", i + 1, usage_mb());
			fflush(stdout);
		}
		if (slow)
			Sleep(16); /* 60fps くらい */
	}
	Sleep(2000);
	printf("2 秒待った: %.1f MB\n", usage_mb());
	return 0;
}
