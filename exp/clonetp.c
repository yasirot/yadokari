/*
 * RtlCloneUserProcess (fork) の子で、Windows のスレッドプールに出した仕事が動くかを確かめる。WARP (d3d10warp.dll) で
 * 描くと、fork した子の vkWaitForFences が戻らず、子には WARP の作業スレッドが無かった (internal/vk32.md の「残り」)。
 *   x86_64-w64-mingw32-gcc -O1 -D_WIN32_WINNT=0x0A00 -o clonetp.exe clonetp.c
 *   clonetp none   親はスレッドプールを使わずに fork
 *   clonetp pre    親が既定のプールに仕事を出してから fork
 *   clonetp none fix / pre fix   子で、親のプールの I/O 完了ポートと worker factory を同じ番号に作り直してから試す
 * 子は (1) 既定のプールに仕事を出す、(2) 自分でプールを作って仕事を出す、(3) CreateThread、のそれぞれが 3 秒以内に動くかを出す
 *
 * 2026-12-09、Windows 11 26300 の結果:
 * - 子では既定のプールの仕事が動かない (親が使っていなくても。プロセスの始めにローダーのプール (最大 3) と既定のプール
 *   (最大 768) ができている)。子が作ったプールと CreateThread は動く。子にはプールの TpWorkerFactory と IoCompletion の
 *   ハンドルが無い (継承の印が無い)
 * - fix: 親で worker factory の開始の関数と引数 (プール) を問い合わせ、プールの中の IoCompletion を探して組にし、子で
 *   同じ番号に作り直す (目標の番号まで捨て駒で埋め、目標の捨て駒を閉じた直後に作る) と、既定のプールの仕事が動く
 * - 同じことを ydkproc の fork に入れると、WARP の fork の子は描けたが、Waydroid の zygote の子が Windows のスレッド (fs と gs が
 *   0) で PE でない所のコードを動かして null を読んで落ち、Android が起動しなかった。生き返ったプールが親から写った古い仕事を
 *   動かしたとみられる。既定のプールだけを作り直す形で入れた (src/ydkproc/tpfork.c)
 */
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>

typedef struct {
	HANDLE UniqueProcess;
	HANDLE UniqueThread;
} CLIENT_ID_;
typedef struct {
	ULONG Length;
	HANDLE Process;
	HANDLE Thread;
	CLIENT_ID_ ClientId;
	BYTE ImageInformation[0x40];
} RTL_USER_PROCESS_INFORMATION_;
typedef NTSTATUS(NTAPI *RtlCloneUserProcess_t)(ULONG, PVOID, PVOID, HANDLE, RTL_USER_PROCESS_INFORMATION_ *);
#define CLONE_INHERIT_HANDLES 0x2
#define STATUS_PROCESS_CLONED 0x129

static void CALLBACK cb(PTP_CALLBACK_INSTANCE inst, void *ev)
{
	(void)inst;
	SetEvent((HANDLE)ev);
}

static DWORD WINAPI th(void *ev)
{
	SetEvent((HANDLE)ev);
	return 0;
}

static void say(const char *s)
{
	DWORD w;
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, (DWORD)strlen(s), &w, NULL);
}

typedef struct {
	HANDLE HandleValue;
	ULONG_PTR HandleCount, PointerCount;
	ULONG GrantedAccess, ObjectTypeIndex, HandleAttributes, Reserved;
} HE;
typedef struct {
	ULONG_PTR NumberOfHandles, Reserved;
	HE Handles[1];
} HSNAP;
typedef NTSTATUS(NTAPI *NtQIP_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *NtQO_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);

/* プロセスのハンドルのうち、スレッドプールにかかわる型 (TpWorkerFactory、IoCompletion、WaitCompletionPacket) を出す */
static void handles(const char *who)
{
	NtQIP_t q = (NtQIP_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	NtQO_t qo = (NtQO_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	static char b[1 << 16];
	ULONG n = 0;
	if (q(GetCurrentProcess(), 51 /* ProcessHandleInformation */, b, sizeof b, &n))
		return;
	HSNAP *h = (HSNAP *)b;
	char out[2048];
	int o = snprintf(out, sizeof out, "%s: ハンドル %llu 個:", who, (unsigned long long)h->NumberOfHandles);
	for (ULONG_PTR i = 0; i < h->NumberOfHandles; i++) {
		static char tb[1024];
		if (qo(h->Handles[i].HandleValue, 2 /* ObjectTypeInformation */, tb, sizeof tb, NULL))
			continue;
		UNICODE_STRING *us = (UNICODE_STRING *)tb;
		char nm[64];
		WideCharToMultiByte(CP_UTF8, 0, us->Buffer, us->Length / 2, nm, sizeof nm - 1, NULL, NULL);
		nm[us->Length / 2 < 63 ? us->Length / 2 : 63] = 0;
		if (strstr(nm, "Worker") || strstr(nm, "Completion") || strstr(nm, "Timer") || getenv("CLONETP_ALL"))
			o += snprintf(out + o, sizeof out - o, " %p=%s", h->Handles[i].HandleValue, nm);
	}
	snprintf(out + o, sizeof out - o, "\n");
	say(out);
}


/* --- 子でプールのハンドルを作り直す試し (clonetp fix) ------------------------------------------- */
typedef struct {
	LARGE_INTEGER Timeout, RetryTimeout, IdleTimeout;
	BOOLEAN Paused, TimerSet, QueuedToExWorker, MayCreate, CreateInProgress, InsertedIntoQueue, Shutdown;
	ULONG BindingCount, ThreadMinimum, ThreadMaximum, PendingWorkerCount, WaitingWorkerCount, TotalWorkerCount, ReleaseCount;
	LONGLONG InfiniteWaitGoal;
	PVOID StartRoutine, StartParameter;
	HANDLE ProcessId;
	SIZE_T StackReserve, StackCommit;
	NTSTATUS LastThreadCreationStatus;
} WFBI;
typedef NTSTATUS(NTAPI *NtQWF_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *NtCWF_t)(PHANDLE, ACCESS_MASK, PVOID, HANDLE, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T);
typedef NTSTATUS(NTAPI *NtCIC_t)(PHANDLE, ACCESS_MASK, PVOID, ULONG);
typedef NTSTATUS(NTAPI *NtSWF_t)(HANDLE, ULONG, PVOID, ULONG);
static struct {
	HANDLE wf, iocp;
	WFBI bi;
} pools[8];
static int npools;

static int type_is(HANDLE h, const wchar_t *want)
{
	NtQO_t qo = (NtQO_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	static char tb[1024];
	if (qo(h, 2, tb, sizeof tb, NULL))
		return 0;
	UNICODE_STRING *us = (UNICODE_STRING *)tb;
	return us->Length == wcslen(want) * 2 && !memcmp(us->Buffer, want, us->Length);
}

/* 親で: TpWorkerFactory ごとに、開始の引数 (プール) の中にある IoCompletion のハンドルを探して組にする */
static void pools_note(void)
{
	NtQIP_t q = (NtQIP_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	NtQWF_t qw = (NtQWF_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationWorkerFactory");
	static char b[1 << 16];
	if (q(GetCurrentProcess(), 51, b, sizeof b, NULL))
		return;
	HSNAP *h = (HSNAP *)b;
	for (ULONG_PTR i = 0; i < h->NumberOfHandles && npools < 8; i++) {
		HANDLE wf = h->Handles[i].HandleValue;
		if (!type_is(wf, L"TpWorkerFactory"))
			continue;
		WFBI bi;
		if (qw(wf, 7 /* WorkerFactoryBasicInformation */, &bi, sizeof bi, NULL))
			continue;
		HANDLE iocp = NULL;
		for (int k = 0; k < 128 && !iocp; k++) {
			HANDLE v = ((HANDLE *)bi.StartParameter)[k];
			if ((ULONG_PTR)v > 0 && (ULONG_PTR)v < 0x100000 && !((ULONG_PTR)v & 3) && type_is(v, L"IoCompletion"))
				iocp = v;
		}
		printf("親: プール %p: worker factory %p、IoCompletion %p、開始 %p、最小 %lu 最大 %lu、スタック %llx/%llx\n",
		       bi.StartParameter, wf, iocp, bi.StartRoutine, bi.ThreadMinimum, bi.ThreadMaximum,
		       (unsigned long long)bi.StackReserve, (unsigned long long)bi.StackCommit);
		pools[npools].wf = wf;
		pools[npools].iocp = iocp;
		pools[npools++].bi = bi;
	}
}

/* 子で: 決まった番号のハンドルを作る (空いている番号を下から埋めて、ちょうどその番号が出るまで捨て駒を作る) */
static HANDLE spare[512];
static int nspare;
static int at_value(HANDLE want, HANDLE (*mk)(void *), void *arg)
{
	for (int i = 0; i < 400; i++) {
		HANDLE h = mk(arg);
		if (!h)
			return 0;
		if (h == want)
			return 1;
		if ((ULONG_PTR)h > (ULONG_PTR)want) {
			CloseHandle(h);
			return 0;
		}
		spare[nspare++] = h;
	}
	return 0;
}
static HANDLE mk_iocp(void *a)
{
	(void)a;
	NtCIC_t c = (NtCIC_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateIoCompletion");
	HANDLE h = NULL;
	return c(&h, 0x1f0003 /* IO_COMPLETION_ALL_ACCESS */, NULL, 0) ? NULL : h;
}
static HANDLE mk_wf(void *a)
{
	int i = (int)(INT_PTR)a;
	NtCWF_t c = (NtCWF_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateWorkerFactory");
	HANDLE h = NULL;
	NTSTATUS st = c(&h, 0xf00ff /* WORKER_FACTORY_ALL_ACCESS */, NULL, pools[i].iocp, GetCurrentProcess(), pools[i].bi.StartRoutine,
			pools[i].bi.StartParameter, pools[i].bi.ThreadMaximum, pools[i].bi.StackReserve, pools[i].bi.StackCommit);
	return st ? NULL : h;
}

static void pools_fix(void)
{
	char buf[256];
	/* 一番大きい目標の番号まで捨て駒 (イベント) で埋め、目標の番号の捨て駒を閉じた直後に作る (空きは閉じた順の逆に使われる) */
	ULONG_PTR top = 0;
	for (int i = 0; i < npools; i++) {
		if ((ULONG_PTR)pools[i].iocp > top)
			top = (ULONG_PTR)pools[i].iocp;
		if ((ULONG_PTR)pools[i].wf > top)
			top = (ULONG_PTR)pools[i].wf;
	}
	static HANDLE byval[4096];
	for (int n = 0; n < 2000; n++) {
		HANDLE h = CreateEventA(NULL, FALSE, FALSE, NULL);
		if (!h)
			break;
		if ((ULONG_PTR)h / 4 < 4096)
			byval[(ULONG_PTR)h / 4] = h;
		if ((ULONG_PTR)h >= top)
			break;
	}
	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < npools; i++) {
			HANDLE want = pass == 0 ? pools[i].iocp : pools[i].wf;
			HANDLE *slot = &byval[(ULONG_PTR)want / 4];
			if (*slot) {
				CloseHandle(*slot);
				*slot = NULL;
			}
			HANDLE got = pass == 0 ? mk_iocp(NULL) : mk_wf((void *)(INT_PTR)i);
			int ok = got == want;
			if (!ok && got)
				CloseHandle(got);
			snprintf(buf, sizeof buf, "子: %s %p %s (%p)\n", pass == 0 ? "IoCompletion" : "worker factory", want,
				 ok ? "作った" : "作れない", got);
			say(buf);
			if (ok && pass == 1) {
				NtSWF_t sw = (NtSWF_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtSetInformationWorkerFactory");
				ULONG v = pools[i].bi.ThreadMinimum;
				sw(want, 4 /* WorkerFactoryThreadMinimum */, &v, sizeof v);
			}
		}
	for (int i = 0; i < 4096; i++)
		if (byval[i])
			CloseHandle(byval[i]);
}
static int fix;

static void child(void)
{
	char buf[256];
	handles("子");
	if (fix)
		pools_fix();
	HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	BOOL ok = TrySubmitThreadpoolCallback(cb, ev, NULL);
	DWORD r = WaitForSingleObject(ev, 3000);
	snprintf(buf, sizeof buf, "子: 既定のプール submit=%d %s\n", ok, r == WAIT_OBJECT_0 ? "動いた" : "動かない");
	say(buf);
	PTP_POOL pool = CreateThreadpool(NULL);
	TP_CALLBACK_ENVIRON env;
	InitializeThreadpoolEnvironment(&env);
	if (pool)
		SetThreadpoolCallbackPool(&env, pool);
	ok = pool && TrySubmitThreadpoolCallback(cb, ev, &env);
	r = WaitForSingleObject(ev, 3000);
	snprintf(buf, sizeof buf, "子: 作ったプール pool=%p submit=%d %s\n", (void *)pool, ok, r == WAIT_OBJECT_0 ? "動いた" : "動かない");
	say(buf);
	HANDLE t = CreateThread(NULL, 0, th, ev, 0, NULL);
	r = WaitForSingleObject(ev, 3000);
	snprintf(buf, sizeof buf, "子: CreateThread %p %s\n", t, r == WAIT_OBJECT_0 ? "動いた" : "動かない");
	say(buf);
	TerminateProcess(GetCurrentProcess(), 0);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	RtlCloneUserProcess_t clone = (RtlCloneUserProcess_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	if (argc > 1 && !strcmp(argv[1], "pre")) {
		HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
		TrySubmitThreadpoolCallback(cb, ev, NULL);
		printf("親: 既定のプール %s\n", WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0 ? "動いた" : "動かない");
	}
	handles("親");
	fix = argc > 2 && !strcmp(argv[2], "fix");
	if (fix)
		pools_note();
	RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
	NTSTATUS st = clone(CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
	if (st == STATUS_PROCESS_CLONED)
		child();
	if (st) {
		printf("clone 失敗 0x%lx\n", (unsigned long)st);
		return 1;
	}
	WaitForSingleObject(pi.Process, 20000);
	DWORD code = 0;
	GetExitCodeProcess(pi.Process, &code);
	printf("親: 子の終わり %lu\n", code);
	return 0;
}
