// GPU の絵を読み戻さずに渡す段の試し (受け手。internal/gui.md)。host-dev の ydkproc.exe が持つ D3D の共有の NT
// ハンドル (DxgkSharedResource、DxgkSharedSyncObject。tests/linux/d3d12share.cpp が作る) を複製して、Windows の D3D11
// (と D3D12) で開く。テクスチャの色をステージングに写して読み、共有のフェンスの 2 を GPU で待ってから 2 回目の色を読む。
//   d3d11open [LUID]                   ふつうのユーザーのプロセスで開く
//   d3d11open launch Westonのpid [LUID] Weston の ydkproc を親にして (同じトークンとジョブで) 子を起動して開く
//   d3d11open count pid                そのプロセスの Dxgk* のハンドルを並べる (ydkd が預かっているもの)
//   x86_64-w64-mingw32-g++ -O2 d3d11open.cpp -o d3d11open.exe -ld3d11 -ldxgi -ld3d12 -lntdll -static
#include <windows.h>
#include <winternl.h>
#include <tlhelp32.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <wchar.h>

typedef struct {
	PVOID Object;
	ULONG_PTR UniqueProcessId;
	ULONG_PTR HandleValue;
	ULONG GrantedAccess;
	USHORT CreatorBackTraceIndex;
	USHORT ObjectTypeIndex;
	ULONG HandleAttributes;
	ULONG Reserved;
} HENTRY;
typedef struct {
	ULONG_PTR NumberOfHandles;
	ULONG_PTR Reserved;
	HENTRY Handles[1];
} HINFO;

static DWORD pids[256];
static int npids;

static void find_ydkprocs(const wchar_t *filter)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32W pe = {sizeof pe};
	for (BOOL ok = Process32FirstW(snap, &pe); ok && npids < 256; ok = Process32NextW(snap, &pe)) {
		if (_wcsicmp(pe.szExeFile, L"ydkproc.exe"))
			continue;
		HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
		wchar_t path[MAX_PATH];
		DWORD n = MAX_PATH;
		if (p && QueryFullProcessImageNameW(p, 0, path, &n) && wcsstr(path, filter))
			pids[npids++] = pe.th32ProcessID;
		if (p)
			CloseHandle(p);
	}
	CloseHandle(snap);
}

static int is_target(ULONG_PTR pid)
{
	for (int i = 0; i < npids; i++)
		if (pids[i] == pid)
			return 1;
	return 0;
}

static HANDLE hres, hfence;
static DWORD owner;

static void grab_handles(void)
{
	ULONG len = 1 << 20;
	HINFO *hi = NULL;
	NTSTATUS st;
	for (;;) {
		hi = (HINFO *)realloc(hi, len);
		ULONG need = 0;
		st = NtQuerySystemInformation((SYSTEM_INFORMATION_CLASS)64 /* SystemExtendedHandleInformation */, hi, len,
					      &need);
		if (st != (NTSTATUS)0xC0000004 /* INFO_LENGTH_MISMATCH */)
			break;
		len = need ? need + (1 << 16) : len * 2;
	}
	if (st < 0) {
		printf("FAIL NtQuerySystemInformation 0x%lx\n", (unsigned long)st);
		return;
	}
	for (ULONG_PTR i = 0; i < hi->NumberOfHandles; i++) {
		HENTRY *e = &hi->Handles[i];
		if (!is_target(e->UniqueProcessId))
			continue;
		HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)e->UniqueProcessId);
		if (!p)
			continue;
		HANDLE h = NULL;
		if (!DuplicateHandle(p, (HANDLE)e->HandleValue, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
			CloseHandle(p);
			continue;
		}
		CloseHandle(p);
		union {
			PUBLIC_OBJECT_TYPE_INFORMATION t;
			BYTE b[1024];
		} u;
		ULONG rl = 0;
		if (NtQueryObject(h, ObjectTypeInformation, &u, sizeof u, &rl) >= 0) {
			const wchar_t *name = u.t.TypeName.Buffer;
			int n = u.t.TypeName.Length / 2;
			if (n >= 4 && !wcsncmp(name, L"Dxgk", 4)) {
				printf("pid %lu handle 0x%llx type %.*ls access 0x%lx\n", (unsigned long)e->UniqueProcessId,
				       (unsigned long long)e->HandleValue, n, name, (unsigned long)e->GrantedAccess);
				if (n == 18 && !wcsncmp(name, L"DxgkSharedResource", 18) && !hres) {
					hres = h;
					owner = (DWORD)e->UniqueProcessId;
					continue;
				}
				if (n == 20 && !wcsncmp(name, L"DxgkSharedSyncObject", 20) && !hfence) {
					hfence = h;
					continue;
				}
			}
		}
		CloseHandle(h);
	}
	free(hi);
}

static int read_pixel(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, BYTE out[4])
{
	D3D11_TEXTURE2D_DESC d;
	tex->GetDesc(&d);
	d.Usage = D3D11_USAGE_STAGING;
	d.BindFlags = 0;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	d.MiscFlags = 0;
	ID3D11Texture2D *st = NULL;
	HRESULT hr = dev->CreateTexture2D(&d, NULL, &st);
	if (FAILED(hr)) {
		printf("FAIL CreateTexture2D (staging) 0x%08lx\n", (unsigned long)hr);
		return -1;
	}
	ctx->CopyResource(st, tex);
	D3D11_MAPPED_SUBRESOURCE m;
	hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
	if (FAILED(hr)) {
		printf("FAIL Map 0x%08lx\n", (unsigned long)hr);
		st->Release();
		return -1;
	}
	memcpy(out, (BYTE *)m.pData + (d.Height / 2) * m.RowPitch + (d.Width / 2) * 4, 4);
	ctx->Unmap(st, 0);
	st->Release();
	return 0;
}

/* トークンの形 (整合性レベル、AppContainer、制限の SID) */
static void token_line(const char *who, HANDLE proc)
{
	HANDLE t;
	if (proc == GetCurrentProcess()) {
		t = (HANDLE)(LONG_PTR)-4; /* 自分のトークン (開かずに読む擬似ハンドル) */
	} else if (!OpenProcessToken(proc, TOKEN_QUERY, &t)) {
		printf("ctx %s: トークンを開けない (err %lu)\n", who, GetLastError());
		return;
	}
	BYTE buf[512];
	DWORD n = 0, il = 0, ac = 0;
	if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) {
		PSID s = ((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid;
		il = *GetSidSubAuthority(s, *GetSidSubAuthorityCount(s) - 1);
	}
	GetTokenInformation(t, TokenIsAppContainer, &ac, sizeof ac, &n);
	DWORD nr = 0;
	if (GetTokenInformation(t, TokenRestrictedSids, buf, sizeof buf, &n))
		nr = ((TOKEN_GROUPS *)buf)->GroupCount;
	if (proc != GetCurrentProcess())
		CloseHandle(t);
	printf("ctx %s: 整合性 0x%lx、AppContainer %lu、制限の SID %lu 個\n", who, (unsigned long)il, (unsigned long)ac,
	       (unsigned long)nr);
}

static int open_and_check(const char *luid_arg);

/*
 * launch: 作り手のハンドルを取り、Weston の ydkproc の表に継承できる形で複製し、Weston を親にして自分を child で起動する
 * (子は Weston のトークンとジョブで動く。ydkd が仲立ちしてハンドルを Weston に置く形の代わり)。子の出力を出す
 */
static int launch(DWORD weston, const char *luid_arg)
{
	HANDLE hw = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
				weston);
	if (!hw) {
		printf("FAIL Weston (pid %lu) を開けない (err %lu)\n", (unsigned long)weston, GetLastError());
		return 2;
	}
	token_line("weston", hw);
	HANDLE ho = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner);
	if (ho) {
		token_line("作り手", ho);
		CloseHandle(ho);
	}
	HANDLE pr, pw, wv[3] = {NULL, NULL, NULL};
	SECURITY_ATTRIBUTES nsa = {sizeof nsa, NULL, FALSE};
	if (!CreatePipe(&pr, &pw, &nsa, 0) ||
	    !DuplicateHandle(GetCurrentProcess(), pw, hw, &wv[0], 0, TRUE, DUPLICATE_SAME_ACCESS) ||
	    !DuplicateHandle(GetCurrentProcess(), hres, hw, &wv[1], 0, TRUE, DUPLICATE_SAME_ACCESS) ||
	    !DuplicateHandle(GetCurrentProcess(), hfence, hw, &wv[2], 0, TRUE, DUPLICATE_SAME_ACCESS)) {
		printf("FAIL ハンドルを Weston に置けない (err %lu)\n", GetLastError());
		return 2;
	}
	CloseHandle(pw);
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 2, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asz);
	InitializeProcThreadAttributeList(al, 2, 0, &asz);
	UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS, &hw, sizeof hw, NULL, NULL);
	UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, wv, sizeof wv, NULL, NULL);
	STARTUPINFOEXA si = {};
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wv[0];
	char desk[] = "WinSta0\\Default";
	si.StartupInfo.lpDesktop = desk;
	si.lpAttributeList = al;
	char exe[MAX_PATH], cmd[1024];
	GetModuleFileNameA(NULL, exe, MAX_PATH);
	snprintf(cmd, sizeof cmd, "\"%s\" child %llx %llx %s", exe, (unsigned long long)(uintptr_t)wv[1],
		 (unsigned long long)(uintptr_t)wv[2], luid_arg);
	PROCESS_INFORMATION pi;
	BOOL made = CreateProcessA(exe, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS, NULL,
				   "C:\\Windows\\System32", &si.StartupInfo, &pi);
	DWORD me = made ? 0 : GetLastError();
	for (int i = 0; i < 3; i++)
		DuplicateHandle(hw, wv[i], NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
	if (!made) {
		printf("FAIL Weston を親にして起動できない (err %lu)\n", (unsigned long)me);
		return 2;
	}
	char b[4096];
	DWORD got;
	while (ReadFile(pr, b, sizeof b - 1, &got, NULL) && got) {
		b[got] = 0;
		fputs(b, stdout);
	}
	WaitForSingleObject(pi.hProcess, 60000);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	printf("子の終わりのコード %lu\n", (unsigned long)code);
	return (int)code;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc >= 4 && !strcmp(argv[1], "child")) {
		hres = (HANDLE)(uintptr_t)strtoull(argv[2], NULL, 16);
		hfence = (HANDLE)(uintptr_t)strtoull(argv[3], NULL, 16);
		token_line("子", GetCurrentProcess());
		HDESK dk = GetThreadDesktop(GetCurrentThreadId());
		char dn[128] = "";
		HWINSTA ws = GetProcessWindowStation();
		char wn[128] = "";
		DWORD n;
		GetUserObjectInformationA(dk, UOI_NAME, dn, sizeof dn, &n);
		GetUserObjectInformationA(ws, UOI_NAME, wn, sizeof wn, &n);
		printf("ctx 子: %s\\%s\n", wn, dn);
		return open_and_check(argc > 4 ? argv[4] : NULL);
	}
	if (argc >= 3 && !strcmp(argv[1], "count")) {
		/* そのプロセスの Dxgk* のハンドルを並べる (ydkd が預かっているものを見る) */
		pids[npids++] = strtoul(argv[2], NULL, 10);
		grab_handles();
		printf("count done\n");
		return 0;
	}
	const wchar_t *filter = L"\\build\\host-dev\\";
	find_ydkprocs(filter);
	printf("host-dev の ydkproc %d 個\n", npids);
	grab_handles();
	if (!hres) {
		printf("FAIL DxgkSharedResource のハンドルが無い\n");
		return 1;
	}
	if (argc >= 3 && !strcmp(argv[1], "launch"))
		return launch(strtoul(argv[2], NULL, 10), argc > 3 ? argv[3] : "");
	return open_and_check(argc > 1 ? argv[1] : NULL);
}

static int open_and_check(const char *luid_arg)
{
	/* 同じアダプター (LUID を引数で受ける。無ければ最初のハードウェアのアダプター) */
	IDXGIFactory4 *f = NULL;
	HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&f));
	printf("%s CreateDXGIFactory1 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned long)hr);
	if (FAILED(hr))
		return 1;
	IDXGIAdapter1 *ad = NULL;
	if (luid_arg && *luid_arg) {
		LUID l;
		unsigned hi_, lo_;
		sscanf(luid_arg, "%x:%x", &hi_, &lo_);
		l.HighPart = (LONG)hi_;
		l.LowPart = lo_;
		hr = f->EnumAdapterByLuid(l, IID_PPV_ARGS(&ad));
		printf("%s EnumAdapterByLuid %s 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", luid_arg, (unsigned long)hr);
	}
	for (UINT i = 0; !ad && SUCCEEDED(f->EnumAdapters1(i, &ad)); i++) {
		DXGI_ADAPTER_DESC1 d;
		ad->GetDesc1(&d);
		if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
			ad->Release();
			ad = NULL;
		}
	}
	DXGI_ADAPTER_DESC1 ad_desc;
	ad->GetDesc1(&ad_desc);
	printf("アダプター %ls (luid %08lx:%08lx)\n", ad_desc.Description, (unsigned long)ad_desc.AdapterLuid.HighPart,
	       (unsigned long)ad_desc.AdapterLuid.LowPart);

	ID3D11Device *dev = NULL;
	ID3D11DeviceContext *ctx = NULL;
	D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2,
			       D3D11_SDK_VERSION, &dev, NULL, &ctx);
	printf("%s D3D11CreateDevice 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned long)hr);
	if (FAILED(hr))
		return 1;
	ID3D11Device1 *dev1 = NULL;
	dev->QueryInterface(IID_PPV_ARGS(&dev1));
	ID3D11Texture2D *tex = NULL;
	hr = dev1->OpenSharedResource1(hres, IID_PPV_ARGS(&tex));
	printf("%s D3D11 OpenSharedResource1 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned long)hr);
	int fails = 0;
	if (SUCCEEDED(hr)) {
		D3D11_TEXTURE2D_DESC d;
		tex->GetDesc(&d);
		printf("     %ux%u format %u bind 0x%x misc 0x%x\n", d.Width, d.Height, d.Format, d.BindFlags, d.MiscFlags);
		BYTE px[4];
		if (read_pixel(dev, ctx, tex, px) == 0) {
			int good = px[0] == 191 && px[1] == 128 && px[2] == 64 && px[3] == 255;
			printf("%s 1 回目の色 B %u G %u R %u A %u (B 191 G 128 R 64 A 255 のはず)\n", good ? "ok  " : "FAIL",
			       px[0], px[1], px[2], px[3]);
			fails += !good;
		} else
			fails++;
	} else
		fails++;

	/* 共有のフェンス */
	if (hfence && tex) {
		ID3D11Device5 *dev5 = NULL;
		ID3D11DeviceContext4 *ctx4 = NULL;
		ID3D11Fence *fe = NULL;
		dev->QueryInterface(IID_PPV_ARGS(&dev5));
		ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
		hr = dev5 ? dev5->OpenSharedFence(hfence, IID_PPV_ARGS(&fe)) : E_NOINTERFACE;
		printf("%s D3D11 OpenSharedFence 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned long)hr);
		if (SUCCEEDED(hr)) {
			printf("     fence の今の値 %llu\n", (unsigned long long)fe->GetCompletedValue());
			/* 作り手が 2 回目を塗るまで GPU で待ってから写す (CPU では待たない) */
			DWORD t0 = GetTickCount();
			ctx4->Wait(fe, 2);
			BYTE px[4];
			if (read_pixel(dev, ctx, tex, px) == 0) {
				int good = px[0] == 0 && px[1] == 255 && px[2] == 255 && px[3] == 255;
				printf("%s 2 回目の色 B %u G %u R %u A %u (B 0 G 255 R 255 のはず、待ち %lu ms、fence %llu)\n",
				       good ? "ok  " : "FAIL", px[0], px[1], px[2], px[3], GetTickCount() - t0,
				       (unsigned long long)fe->GetCompletedValue());
				fails += !good;
			} else
				fails++;
		} else
			fails++;
	} else if (!hfence) {
		printf("FAIL DxgkSharedSyncObject のハンドルが無い\n");
		fails++;
	}

	/* D3D12 でも開けるか (D3D11 で開けないときの切り分け) */
	ID3D12Device *d12 = NULL;
	hr = D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12));
	if (SUCCEEDED(hr)) {
		ID3D12Resource *r = NULL;
		hr = d12->OpenSharedHandle(hres, IID_PPV_ARGS(&r));
		printf("%s D3D12 OpenSharedHandle 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL", (unsigned long)hr);
		if (SUCCEEDED(hr)) {
			D3D12_RESOURCE_DESC rd = r->GetDesc();
			printf("     %llux%u format %u flags 0x%x\n", (unsigned long long)rd.Width, rd.Height, rd.Format,
			       rd.Flags);
		}
	} else
		printf("FAIL D3D12CreateDevice 0x%08lx\n", (unsigned long)hr);
	printf("%s: %d 件失敗 (owner pid %lu)\n", fails ? "FAIL" : "ok", fails, (unsigned long)owner);
	return fails != 0;
}
