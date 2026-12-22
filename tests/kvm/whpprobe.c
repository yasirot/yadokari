/*
 * /dev/kvm (WHP) の下調べ (internal/backlog.md の「/dev/kvm（WHP）」)。閉じ込めた ydkproc と同じ形で WHP を呼べるか、どの持ち方の
 * メモリを WHvMapGpaRange に渡せるかを見る。
 *
 *   clang -O2 -fuse-ld=lld -o whpprobe.exe tests/kvm/whpprobe.c -lwinhvplatform -Wl,-delayload=winhvplatform.dll
 *   whpprobe                 そのまま (閉じ込めない)
 *
 * 閉じ込めた形で試すには、ydkd.exe と lkl.dll を写したフォルダに ydkproc.exe の名前で置いて ydkd を動かす。ydkd が
 * 閉じ込めて起動し、出力は ydkd のログ (標準エラーのパイプ) に出る。起動の間のなりすましは、本物の ydkproc と同じく
 * DLL を読んでから RevertToSelf で捨てる (WinHvPlatform.dll は遅延読み込みで、main で依存するものから順に先に読む)。
 *
 * ゲスト: 実モードで 0x1000 から mov ax,SEG; mov ds,ax; mov byte [0],7; mov al,[0]; out 0x10,al; hlt。
 * SEG の 64KB を、試すメモリの持ち方で写す。I/O ポートの出口で al が 7 なら読み書きが通った。
 */
#include <windows.h>
#include <winhvplatform.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

static void say(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	fprintf(stderr, "whpprobe: %s\n", buf);
	fflush(stderr);
}

static void token_report(void)
{
	HANDLE t;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
		say("トークンを開けません (err %lu)", GetLastError());
		return;
	}
	DWORD ac = 0, n, restricted = IsTokenRestricted(t);
	GetTokenInformation(t, TokenIsAppContainer, &ac, sizeof ac, &n);
	unsigned char buf[256];
	DWORD il = 0;
	if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) {
		PSID sid = ((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid;
		il = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
	}
	say("トークン: AppContainer %lu、制限トークン %lu、整合性 0x%lx", ac, restricted, il);
	CloseHandle(t);
}

enum { M_COMMIT, M_TOUCHED, M_RESERVE, M_SECTION, M_SECTION_RESERVE, M_RESERVE_NOACCESS, M_N };
static const char *mname[] = {"コミットだけ (触らない)", "コミットして触った", "予約だけ (遅延コミット)",
			      "区画のビュー (ページファイル)", "区画のビュー (SEC_RESERVE、コミットしない)",
			      "予約だけ (PAGE_NOACCESS。ydkproc の遅延コミット)"};

static void *mem_make(int kind, SIZE_T sz)
{
	switch (kind) {
	case M_COMMIT:
		return VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	case M_TOUCHED: {
		unsigned char *p = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (p)
			memset(p, 0, sz);
		return p;
	}
	case M_RESERVE:
		return VirtualAlloc(NULL, sz, MEM_RESERVE, PAGE_READWRITE);
	case M_RESERVE_NOACCESS:
		return VirtualAlloc(NULL, sz, MEM_RESERVE, PAGE_NOACCESS);
	case M_SECTION:
	case M_SECTION_RESERVE: {
		HANDLE s = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL,
					      PAGE_READWRITE | (kind == M_SECTION_RESERVE ? SEC_RESERVE : 0), 0, (DWORD)sz,
					      NULL);
		return s ? MapViewOfFile(s, FILE_MAP_WRITE, 0, 0, 0) : NULL;
	}
	}
	return NULL;
}

static int set_regs(WHV_PARTITION_HANDLE p)
{
	WHV_REGISTER_NAME names[] = {WHvX64RegisterCs, WHvX64RegisterRip, WHvX64RegisterRflags};
	WHV_REGISTER_VALUE vals[3];
	memset(vals, 0, sizeof vals);
	vals[0].Segment.Base = 0;
	vals[0].Segment.Limit = 0xffff;
	vals[0].Segment.Selector = 0;
	vals[0].Segment.Attributes = 0x9b; /* 実モードのコード (present、code、readable、accessed) */
	vals[1].Reg64 = 0x1000;
	vals[2].Reg64 = 2;
	HRESULT hr = WHvSetVirtualProcessorRegisters(p, 0, names, 3, vals);
	if (FAILED(hr))
		say("レジスタを設定できません (0x%lx)", (unsigned long)hr);
	return SUCCEEDED(hr);
}

/* kind の持ち方で 64KB を GPA 0x20000 に写し、ゲストに読み書きさせる */
static void try_memory(int kind)
{
	WHV_PARTITION_HANDLE p;
	HRESULT hr = WHvCreatePartition(&p);
	if (FAILED(hr)) {
		say("WHvCreatePartition に失敗 (0x%lx)", (unsigned long)hr);
		return;
	}
	WHV_PARTITION_PROPERTY prop;
	memset(&prop, 0, sizeof prop);
	prop.ProcessorCount = 1;
	hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof prop);
	if (SUCCEEDED(hr))
		hr = WHvSetupPartition(p);
	if (SUCCEEDED(hr))
		hr = WHvCreateVirtualProcessor(p, 0, 0);
	if (FAILED(hr)) {
		say("区画の用意に失敗 (0x%lx)", (unsigned long)hr);
		WHvDeletePartition(p);
		return;
	}
	/* コード: GPA 0 から 64KB (いつもコミットして触ったもの) */
	unsigned char *code = mem_make(M_TOUCHED, 0x10000);
	static const unsigned char prog[] = {
		0xb8, 0x00, 0x20,       /* mov ax,0x2000 */
		0x8e, 0xd8,             /* mov ds,ax */
		0xc6, 0x06, 0, 0, 7,    /* mov byte [0],7 */
		0xa0, 0, 0,             /* mov al,[0] */
		0xe6, 0x10,             /* out 0x10,al */
		0xf4,                   /* hlt */
	};
	memcpy(code + 0x1000, prog, sizeof prog);
	hr = WHvMapGpaRange(p, code, 0, 0x10000, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
						     WHvMapGpaRangeFlagExecute);
	if (FAILED(hr)) {
		say("コードの領域を写せません (0x%lx)", (unsigned long)hr);
		goto out;
	}
	void *data = mem_make(kind, 0x10000);
	if (!data) {
		say("%s: メモリを作れません (err %lu)", mname[kind], GetLastError());
		goto out;
	}
	hr = WHvMapGpaRange(p, data, 0x20000, 0x10000, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite);
	if (FAILED(hr)) {
		say("%s: WHvMapGpaRange に失敗 (0x%lx)", mname[kind], (unsigned long)hr);
		goto out;
	}
	if (!set_regs(p))
		goto out;
	for (int round = 0; round < 4; round++) {
		WHV_RUN_VP_EXIT_CONTEXT ex;
		hr = WHvRunVirtualProcessor(p, 0, &ex, sizeof ex);
		if (FAILED(hr)) {
			say("%s: WHvRunVirtualProcessor に失敗 (0x%lx)", mname[kind], (unsigned long)hr);
			break;
		}
		if (ex.ExitReason == WHvRunVpExitReasonX64IoPortAccess) {
			say("%s: OK (port 0x%x、al = %llu、ホストから見た値 %u)", mname[kind], ex.IoPortAccess.PortNumber,
			    (unsigned long long)(ex.IoPortAccess.Rax & 0xff), ((volatile unsigned char *)data)[0]);
			break;
		}
		if (ex.ExitReason == WHvRunVpExitReasonMemoryAccess) {
			say("%s: GPA 0x%llx でメモリの出口 (アクセス %u)", mname[kind],
			    (unsigned long long)ex.MemoryAccess.Gpa, ex.MemoryAccess.AccessInfo.AccessType);
			/* 遅延コミットなら ydkproc がここでコミットして続ける形になる */
			if (kind == M_RESERVE || kind == M_SECTION_RESERVE || kind == M_RESERVE_NOACCESS) {
				if (!VirtualAlloc(data, 0x10000, MEM_COMMIT, PAGE_READWRITE)) {
					say("コミットに失敗 (err %lu)", GetLastError());
					break;
				}
				continue;
			}
			break;
		}
		say("%s: 思わない出口 0x%x", mname[kind], ex.ExitReason);
		break;
	}
out:
	WHvDeletePartition(p);
}

/* 1 つの vCPU の区画を作り、GPA 0 に 64KB のコードの領域を写す */
static WHV_PARTITION_HANDLE vm_make(unsigned char **codep)
{
	WHV_PARTITION_HANDLE p;
	WHV_PARTITION_PROPERTY prop;
	memset(&prop, 0, sizeof prop);
	prop.ProcessorCount = 1;
	if (FAILED(WHvCreatePartition(&p)))
		return NULL;
	if (FAILED(WHvSetPartitionProperty(p, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof prop)) ||
	    FAILED(WHvSetupPartition(p)) || FAILED(WHvCreateVirtualProcessor(p, 0, 0))) {
		WHvDeletePartition(p);
		return NULL;
	}
	unsigned char *code = mem_make(M_TOUCHED, 0x10000);
	if (FAILED(WHvMapGpaRange(p, code, 0, 0x10000, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
							   WHvMapGpaRangeFlagExecute))) {
		WHvDeletePartition(p);
		return NULL;
	}
	*codep = code;
	return p;
}

static DWORD WINAPI cancel_later(void *arg)
{
	Sleep(50);
	HRESULT hr = WHvCancelRunVirtualProcessor((WHV_PARTITION_HANDLE)arg, 0, 0);
	if (FAILED(hr))
		say("WHvCancelRunVirtualProcessor に失敗 (0x%lx)", (unsigned long)hr);
	return 0;
}

/* QEMU はシグナルで KVM_RUN を止める (EINTR)。回り続けるゲストを別のスレッドから止められるか */
static void try_cancel(void)
{
	unsigned char *code;
	WHV_PARTITION_HANDLE p = vm_make(&code);
	if (!p) {
		say("止める試し: 区画を作れません");
		return;
	}
	code[0x1000] = 0xeb, code[0x1001] = 0xfe; /* jmp $ */
	set_regs(p);
	HANDLE t = CreateThread(NULL, 0, cancel_later, p, 0, NULL);
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	WHV_RUN_VP_EXIT_CONTEXT ex;
	HRESULT hr = WHvRunVirtualProcessor(p, 0, &ex, sizeof ex);
	QueryPerformanceCounter(&b);
	say("止める試し: 0x%lx、出口 0x%x (Canceled は 0x%x)、%.1f ms で戻った", (unsigned long)hr, ex.ExitReason,
	    WHvRunVpExitReasonCanceled, (double)(b.QuadPart - a.QuadPart) * 1e3 / f.QuadPart);
	WaitForSingleObject(t, INFINITE);
	CloseHandle(t);
	WHvDeletePartition(p);
}

static double commit_mb(void)
{
	PERFORMANCE_INFORMATION pi = {sizeof pi};
	K32GetPerformanceInfo(&pi, sizeof pi);
	return (double)pi.CommitTotal * pi.PageSize / (1 << 20);
}

/* 大きなゲストの RAM を予約だけで写したとき、システムのコミットが増えないか */
static void try_size(void)
{
	unsigned char *code;
	WHV_PARTITION_HANDLE p = vm_make(&code);
	if (!p) {
		say("大きさの試し: 区画を作れません");
		return;
	}
	SIZE_T sz = (SIZE_T)2 << 30;
	double c0 = commit_mb();
	unsigned char *ram = VirtualAlloc(NULL, sz, MEM_RESERVE, PAGE_READWRITE);
	double c1 = commit_mb();
	HRESULT hr = WHvMapGpaRange(p, ram, 0x100000, sz, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite);
	double c2 = commit_mb();
	for (int i = 0; i < 16; i++)
		VirtualAlloc(ram + (SIZE_T)i * (64 << 20), 4096, MEM_COMMIT, PAGE_READWRITE);
	double c3 = commit_mb();
	say("大きさの試し: 2GB の予約を写す 0x%lx。コミット(MB) 前 %.0f、予約の後 %+.1f、写した後 %+.1f、16 ページ"
	    "コミットした後 %+.1f", (unsigned long)hr, c0, c1 - c0, c2 - c0, c3 - c0);
	WHvDeletePartition(p);
	VirtualFree(ram, 0, MEM_RELEASE);
}

int main(void)
{
	/* YDK_WHP_LATE=1: 本物の ydkproc が /dev/kvm を開くときと同じく、RevertToSelf の後で DLL を読む */
	char late[4] = "";
	if (GetEnvironmentVariableA("YDK_WHP_LATE", late, sizeof late) == 1 && late[0] == '1')
		RevertToSelf();
	/* WinHvPlatform.dll は遅延読み込み (-delayload)。閉じ込めた ydkproc は exe のフォルダを開けず、ふつうの探し方では
	 * そこでアクセス拒否になって止まるので、System32 だけを探して先に読む (遅延読み込みは読み込み済みのものを使う) */
	static const char *dlls[] = {"cfgmgr32.dll", "devobj.dll", "vid.dll", "winhvplatform.dll"};
	for (int i = 0; i < 4; i++)
		if (!LoadLibraryExA(dlls[i], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
			say("%s を読めません (err %lu)", dlls[i], GetLastError());
			return 1;
		}
	/* ydkd が起動したときは、最初のスレッドが起動の間のトークンになりすましている */
	RevertToSelf();
	token_report();
	WHV_CAPABILITY cap;
	UINT32 n;
	HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, &n);
	say("WHvGetCapability: 0x%lx、ハイパーバイザー %d", (unsigned long)hr, SUCCEEDED(hr) ? cap.HypervisorPresent : -1);
	if (FAILED(hr) || !cap.HypervisorPresent)
		return 1;
	hr = WHvGetCapability(WHvCapabilityCodeFeatures, &cap, sizeof cap, &n);
	if (SUCCEEDED(hr))
		say("機能: 0x%llx", (unsigned long long)cap.Features.AsUINT64);
	hr = WHvGetCapability(WHvCapabilityCodeExtendedVmExits, &cap, sizeof cap, &n);
	if (SUCCEEDED(hr))
		say("拡張した出口: 0x%llx", (unsigned long long)cap.ExtendedVmExits.AsUINT64);
	for (int k = 0; k < M_N; k++)
		try_memory(k);
	try_cancel();
	try_size();
	return 0;
}
