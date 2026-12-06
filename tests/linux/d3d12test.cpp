// DXCore と D3D12 の試験 (Phase 4-3)。WSL2 の libdxcore.so / libd3d12.so (/usr/lib/wsl/lib) を使い、
// アダプターを数えて名前を出し、D3D12 のデバイスを作って、コマンドキューとフェンスで GPU を1回待つ。
//   g++ -O2 -I/usr/include/wsl/stubs d3d12test.cpp -L/usr/lib/wsl/lib -ldxcore -ld3d12 (directx-headers-dev)
#include <wsl/winadapter.h>
#include <directx/dxcore.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#include <cstdio>
#include <time.h>
#include <vector>

/* DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS (ヘッダでは宣言だけ) */
static const GUID attr_graphics = {0x8c47866b, 0x7583, 0x450d, {0xf0, 0xf0, 0x6b, 0xad, 0xa8, 0x95, 0xaf, 0x4b}};

int main()
{
	IDXCoreAdapterFactory *factory = nullptr;
	HRESULT hr = DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory));
	printf("%s DXCoreCreateAdapterFactory 0x%08x\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned)hr);
	if (FAILED(hr))
		return 1;
	IDXCoreAdapterList *list = nullptr;
	hr = factory->CreateAdapterList(1, &attr_graphics, IID_PPV_ARGS(&list));
	unsigned n = SUCCEEDED(hr) ? list->GetAdapterCount() : 0;
	printf("%s D3D12 のグラフィックスのアダプター %u 個 (0x%08x)\n", n ? "ok  " : "FAIL", n, (unsigned)hr);
	int fails = n ? 0 : 1;
	for (unsigned i = 0; i < n; i++) {
		IDXCoreAdapter *ad = nullptr;
		if (FAILED(list->GetAdapter(i, IID_PPV_ARGS(&ad))))
			continue;
		size_t sz = 0;
		ad->GetPropertySize(DXCoreAdapterProperty::DriverDescription, &sz);
		std::vector<char> name(sz + 1);
		ad->GetProperty(DXCoreAdapterProperty::DriverDescription, sz, name.data());
		bool hw = false;
		ad->GetProperty(DXCoreAdapterProperty::IsHardware, &hw);
		printf("     %u: %s%s\n", i, name.data(), hw ? "" : " (ソフトウェア)");
		ID3D12Device *dev = nullptr;
		hr = D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
		printf("%s D3D12CreateDevice 0x%08x\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned)hr);
		if (FAILED(hr)) {
			fails++;
			continue;
		}
		D3D12_COMMAND_QUEUE_DESC qd = {};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ID3D12CommandQueue *q = nullptr;
		ID3D12Fence *fence = nullptr;
		hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
		if (SUCCEEDED(hr))
			hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
		if (SUCCEEDED(hr))
			hr = q->Signal(fence, 1);
		for (int k = 0; SUCCEEDED(hr) && k < 2000 && fence->GetCompletedValue() < 1; k++) {
			struct timespec ts = {0, 1000000};
			nanosleep(&ts, nullptr);
		}
		bool done = SUCCEEDED(hr) && fence->GetCompletedValue() >= 1;
		printf("%s コマンドキューの Signal を GPU が終える (0x%08x)\n", done ? "ok  " : "FAIL", (unsigned)hr);
		if (!done)
			fails++;
		if (fence)
			fence->Release();
		if (q)
			q->Release();
		dev->Release();
		ad->Release();
		break; /* 最初のハードウェアのアダプターだけ */
	}
	printf("%s: %d 件失敗\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
