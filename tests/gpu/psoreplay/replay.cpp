// Mesa (yadokari の Android の d3d12) が書き出した、失敗したパイプライン (fail_<pid>_<n>_*) を Windows でそのまま作り直す。
//   replay.exe <dir> <pid> <n> [GPU の名前の一部]
// ルートシグネチャは rs_<pid>_<ポインタ>.bin (info.txt の rootsig のポインタ)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <psapi.h>
static void print_mods()
{
	HMODULE m[512];
	DWORD n = 0;
	EnumProcessModules(GetCurrentProcess(), m, sizeof m, &n);
	for (DWORD i = 0; i < n / sizeof m[0]; i++) {
		char nm[MAX_PATH];
		GetModuleBaseNameA(GetCurrentProcess(), m[i], nm, sizeof nm);
		printf("MOD %s\n", nm);
	}
}

/*
 * yadokari の Linux のスレッドのまね: 別に確保したスタックに rsp を移し、TEB の StackBase をそのスタックの終わり、
 * StackLimit を 0x10000 にして (src/runtime/thread.c の set_stack_bounds、trap.c の kstack_enter) fn を呼ぶ。
 * DeallocationStack は元の Windows のスタックのまま
 */
struct call {
	ID3D12Device *dev;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC *d;
	ID3D12PipelineState *pso;
	HRESULT hr;
};
static void do_create(void *arg)
{
	call *c = (call *)arg;
	c->hr = c->dev->CreateGraphicsPipelineState(c->d, IID_PPV_ARGS(&c->pso));
}
static void call_on_stack(void (*fn)(void *), void *arg, void *top)
{
	__asm__ volatile("mov %%rsp, %%rbx\n"
			 "mov %2, %%rsp\n"
			 "sub $32, %%rsp\n"
			 "mov %1, %%rcx\n"
			 "call *%0\n"
			 "mov %%rbx, %%rsp\n"
			 :
			 : "r"(fn), "r"(arg), "r"(top)
			 : "rbx", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "memory");
}
static HRESULT create_like_ydk(ID3D12Device *dev, D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, int teb, size_t kb)
{
	size_t sz = kb << 10;
	char *mem = (char *)VirtualAlloc(NULL, sz + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	DWORD old;
	VirtualProtect(mem, 4096, PAGE_NOACCESS, &old); /* bionic のガードページ */
	char *top = mem + 4096 + sz;
	NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
	void *base = tib->StackBase, *limit = tib->StackLimit;
	if (teb) {
		tib->StackBase = top;
		tib->StackLimit = (void *)0x10000;
	}
	call c = {dev, d, NULL, E_FAIL};
	call_on_stack(do_create, &c, (void *)(((uintptr_t)top - 64) & ~(uintptr_t)15));
	tib->StackBase = base;
	tib->StackLimit = limit;
	if (c.pso)
		c.pso->Release();
	return c.hr;
}

static std::vector<char> load(const std::string &p)
{
	std::vector<char> v;
	FILE *f = fopen(p.c_str(), "rb");
	if (!f)
		return v;
	char b[65536];
	size_t n;
	while ((n = fread(b, 1, sizeof b, f)) > 0)
		v.insert(v.end(), b, b + n);
	fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "replay <dir> <pid> <n> [gpu]\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	std::string dir = argv[1], pre = dir + "\\fail_" + argv[2] + "_" + argv[3] + "_";
	const char *want = argc > 4 ? argv[4] : "AMD";
	std::vector<char> info = load(pre + "info.txt");
	info.push_back(0);
	char rsptr[64] = "";
	sscanf(info.data(), "rootsig %63s", rsptr);
	std::vector<char> rs = load(dir + "\\rs_" + argv[2] + "_" + rsptr + ".bin");
	std::vector<char> desc = load(pre + "desc.bin");
	if (desc.size() != sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC) || rs.empty()) {
		fprintf(stderr, "desc %zu (want %zu) rs %zu\n", desc.size(), sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC), rs.size());
		return 2;
	}
	std::vector<char> vs = load(pre + "vs.bin"), ps = load(pre + "ps.bin"), gs = load(pre + "gs.bin"), hs = load(pre + "hs.bin"),
			  ds = load(pre + "ds.bin"), il = load(pre + "il.bin");
	// 入力レイアウトの意味の名前 (info.txt の "sem i NAME")
	std::vector<std::string> sem;
	for (char *line = strtok(info.data(), "\n"); line; line = strtok(NULL, "\n")) {
		unsigned i;
		char name[128];
		if (sscanf(line, "sem %u %127s", &i, name) == 2)
			sem.push_back(name);
	}

	/* REPLAY_OCCUPY=<地図>: yadokari のプロセスと同じ範囲を予約してふさぐ (Windows の DLL の並ぶ 0x7ff0... より上は除く) */
	if (const char *occ = getenv("REPLAY_OCCUPY")) {
		FILE *f = fopen(occ, "r");
		unsigned long long b, s;
		int ok = 0, ng = 0;
		unsigned long long okmb = 0;
		while (f && fscanf(f, "%llx %llx", &b, &s) == 2) {
			if (b >= 0x7ff000000000ull)
				continue;
			if (VirtualAlloc((void *)b, s, MEM_RESERVE, PAGE_NOACCESS)) {
				ok++;
				okmb += s >> 20;
			} else {
				ng++;
			}
		}
		if (f)
			fclose(f);
		printf("occupy: %d 個 (%llu MB) を予約、%d 個はできず\n", ok, okmb, ng);
	}
	IDXGIFactory4 *fac = NULL;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))))
		return 3;
	IDXGIAdapter1 *ad = NULL, *pick = NULL;
	for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
		DXGI_ADAPTER_DESC1 d;
		ad->GetDesc1(&d);
		char nm[128];
		WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, nm, sizeof nm, NULL, NULL);
		if (!pick && strstr(nm, want)) {
			pick = ad;
			printf("GPU: %s\n", nm);
		} else {
			ad->Release();
		}
	}
	if (!pick)
		return 4;
	/* REPLAY_DXCORE=1: Mesa と同じく DXCore のアダプター (名前が合うもの。D3D12_GRAPHICS の属性) でデバイスを作る */
	if (getenv("REPLAY_DXCORE")) {
		typedef HRESULT(WINAPI * cf_fn)(REFIID, void **);
		cf_fn cf = (cf_fn)(void *)GetProcAddress(LoadLibraryA("dxcore.dll"), "DXCoreCreateAdapterFactory");
		static const GUID iid_fac = {0x78ee5945, 0xc36e, 0x4b13, {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
		static const GUID iid_list = {0x526c7776, 0x40e9, 0x459b, {0xb7, 0x11, 0xf3, 0x2a, 0xd7, 0x6d, 0xfc, 0x28}};
		static const GUID iid_ad = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
		static const GUID gfx = {0x0c9ece4d, 0x2f6e, 0x4f01, {0x8c, 0x96, 0xe8, 0x9e, 0x33, 0x1b, 0x47, 0xb1}};
		struct fac_vt { void *qi, *ar, *rel; HRESULT(STDMETHODCALLTYPE *create_list)(void *, UINT32, const GUID *, REFIID, void **); };
		struct list_vt { void *qi, *ar, *rel; HRESULT(STDMETHODCALLTYPE *get)(void *, UINT32, REFIID, void **); UINT32(STDMETHODCALLTYPE *count)(void *); };
		struct ad_vt { void *qi, *ar, *rel, *valid, *attr, *propsup; HRESULT(STDMETHODCALLTYPE *getprop)(void *, UINT32, size_t, void *); };
		void **fac = NULL, **list = NULL;
		if (!cf || FAILED(cf(iid_fac, (void **)&fac)) ||
		    FAILED((*(fac_vt **)fac)->create_list(fac, 1, &gfx, iid_list, (void **)&list)))
			return 7;
		UINT32 n = (*(list_vt **)list)->count(list);
		IUnknown *dxa = NULL;
		for (UINT32 i = 0; i < n && !dxa; i++) {
			void **a = NULL;
			if (FAILED((*(list_vt **)list)->get(list, i, iid_ad, (void **)&a)))
				continue;
			char desc[256] = "";
			(*(ad_vt **)a)->getprop(a, 2 /* DriverDescription */, sizeof desc, desc);
			printf("DXCore %u: %s\n", i, desc);
			if (strstr(desc, want))
				dxa = (IUnknown *)a;
		}
		if (!dxa)
			return 8;
		pick->Release();
		pick = (IDXGIAdapter1 *)dxa; /* D3D12CreateDevice は IUnknown のアダプターを受ける */
	}
	ID3D12Device *dev = NULL;
	/* REPLAY_FL=generic: Mesa と同じく D3D_FEATURE_LEVEL_1_0_GENERIC (0x100) を先に試す。REPLAY_FACTORY=1: Mesa と同じく
	 * D3D12GetInterface(CLSID_D3D12DeviceFactory) の CreateDevice */
	D3D_FEATURE_LEVEL fl = getenv("REPLAY_FL") && !strcmp(getenv("REPLAY_FL"), "generic") ? (D3D_FEATURE_LEVEL)0x100
												 : D3D_FEATURE_LEVEL_11_0;
	HRESULT hr;
	if (getenv("REPLAY_FACTORY")) {
		typedef HRESULT(WINAPI * gi_fn)(REFCLSID, REFIID, void **);
		gi_fn gi = (gi_fn)(void *)GetProcAddress(LoadLibraryA("d3d12.dll"), "D3D12GetInterface");
		/* CLSID_D3D12DeviceFactory {114863bf-c386-4aee-b39d-8f0bbb062955}、IID_ID3D12DeviceFactory {61f307d3-d34e-4e7c-8374-3ba4de23cccb} */
		static const GUID clsid = {0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
		static const GUID iid = {0x61f307d3, 0xd34e, 0x4e7c, {0x83, 0x74, 0x3b, 0xa4, 0xde, 0x23, 0xcc, 0xcb}};
		struct factory_vt {
			void *qi, *addref, *release, *init_from_existing, *apply_to_global, *set_flags, *get_flags, *get_config, *enable_exp;
			HRESULT(STDMETHODCALLTYPE *create_device)(void *, IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
		};
		void **fac2 = NULL;
		hr = gi ? gi(clsid, iid, (void **)&fac2) : E_FAIL;
		printf("D3D12GetInterface(DeviceFactory) 0x%08lx\n", hr);
		if (SUCCEEDED(hr)) {
			factory_vt *vt = *(factory_vt **)fac2;
			hr = vt->create_device(fac2, pick, fl, IID_ID3D12Device, (void **)&dev);
		}
	} else {
		hr = D3D12CreateDevice(pick, fl, IID_PPV_ARGS(&dev));
	}
	printf("デバイス (機能レベル 0x%x、factory %d) 0x%08lx\n", fl, getenv("REPLAY_FACTORY") != NULL, hr);
	if (FAILED(hr)) {
		printf("D3D12CreateDevice 0x%08lx\n", hr);
		return 5;
	}
	printf("デバイスの後: directxdatabasehelper %s\n", GetModuleHandleA("directxdatabasehelper.dll") ? "あり" : "なし");
	ID3D12RootSignature *root = NULL;
	hr = dev->CreateRootSignature(0, rs.data(), rs.size(), IID_PPV_ARGS(&root));
	printf("CreateRootSignature 0x%08lx (%zu バイト)\n", hr, rs.size());
	if (FAILED(hr))
		return 6;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
	memcpy(&d, desc.data(), sizeof d);
	d.pRootSignature = root;
	auto fix = [](D3D12_SHADER_BYTECODE &b, std::vector<char> &v, const char *nm) {
		if (b.BytecodeLength != v.size())
			printf("  %s: 長さ %zu とファイル %zu が違う\n", nm, (size_t)b.BytecodeLength, v.size());
		b.pShaderBytecode = v.empty() ? NULL : v.data();
		b.BytecodeLength = v.size();
	};
	fix(d.VS, vs, "VS");
	fix(d.PS, ps, "PS");
	fix(d.GS, gs, "GS");
	fix(d.HS, hs, "HS");
	fix(d.DS, ds, "DS");
	std::vector<D3D12_INPUT_ELEMENT_DESC> el(il.size() / sizeof(D3D12_INPUT_ELEMENT_DESC));
	if (!el.empty())
		memcpy(el.data(), il.data(), el.size() * sizeof el[0]);
	for (size_t i = 0; i < el.size(); i++)
		el[i].SemanticName = i < sem.size() ? sem[i].c_str() : "TEXCOORD";
	d.InputLayout.pInputElementDescs = el.empty() ? NULL : el.data();
	d.InputLayout.NumElements = (UINT)el.size();
	d.StreamOutput = {};
	d.CachedPSO = {};
	printf("RT %u fmt %d DSV %d samples %u topology %d IL %u flags %d\n", d.NumRenderTargets, d.RTVFormats[0], d.DSVFormat,
	       d.SampleDesc.Count, d.PrimitiveTopologyType, d.InputLayout.NumElements, d.Flags);
	for (size_t i = 0; i < el.size(); i++)
		printf("  IL %zu %s%u fmt %d slot %u off %u\n", i, el[i].SemanticName, el[i].SemanticIndex, el[i].Format,
		       el[i].InputSlot, el[i].AlignedByteOffset);
	/* argv[5]: switch (スタックだけ移す) / teb (yadokari と同じく TEB も)。argv[6]: スタックの KB */
	if (argc > 5) {
		int teb = !strcmp(argv[5], "teb");
		size_t kb = argc > 6 ? (size_t)atoi(argv[6]) : 1024;
		hr = create_like_ydk(dev, &d, teb, kb);
		printf("%s (%zu KB): CreateGraphicsPipelineState 0x%08lx\n", argv[5], kb, hr);
		print_mods();
		return FAILED(hr) ? 1 : 0;
	}
	ID3D12PipelineState *pso = NULL;
	LARGE_INTEGER t0, t1, fq;
	QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&t0);
	hr = dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
	QueryPerformanceCounter(&t1);
	printf("CreateGraphicsPipelineState 0x%08lx (%.1f ms)\n", hr, (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
	return FAILED(hr) ? 1 : 0;
}
