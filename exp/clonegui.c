/*
 * RtlCloneUserProcess (fork) の子で win32k の syscall (D3DKMT) が 0xc000001c (STATUS_INVALID_SYSTEM_SERVICE) になる理由を
 * 切り分ける (internal/backlog.md の「fork した子が exec せずに /dev/dxg を使うと失敗する件」)。yadokari を使わず Windows だけで動く。
 *
 *   clonegui <親> [子の小細工...]
 * 親 (複製の前に親がすること):
 *   none     win32u.dll を読むだけ (ntdll だけに依存する。win32k にはつながらない)
 *   load     user32 と gdi32 を読む (user32 の初期化で win32k につながる)
 *   call     load の後、D3DKMT を 1 回呼ぶ
 *   u32call  win32u だけで、D3DKMT を 1 回呼ぶ
 *   other    win32u だけで、別のスレッドが D3DKMT を 1 回呼ぶ (プロセスは GUI、複製するスレッドは違う)
 * 子の小細工 (複製した直後に子でする):
 *   teb      TEB の Win32ThreadInfo (+0x78) を 0 にする
 *   ci       TEB の Win32ClientInfo (+0x800 から 62 個) を 0 にする
 *   gdi      PEB の GdiSharedHandleTable (+0xf8) を 0 にする
 *   kct      PEB の KernelCallbackTable (+0x58) を 0 にする
 *   thread   D3DKMT を新しいスレッドで呼ぶ
 *
 * 結果 (2026-12-17、Windows 11 26300): load と call の子は、KernelCallbackTable の [84] (user32 の ClientThreadSetup) が失敗を
 * 返して 0xc000001c。この関数は Win32ClientInfo の最初の 0x8 が立っていると失敗する。ci なら子も孫も動く (50 回
 * 中 50 回)。thread は子の D3DKMT が通るが、そのスレッドが終わるときに IMM32 で落ちて孫まで進まない (ydkproc は DLL への
 * スレッドの通知を止めているので落ちない)。teb だけでは変わらない。サンドボックスのトークンで要るもう 1 つの手当て
 * (デスクトップのハンドル。src/runtime/dxg.c の desk_inherit) は、ここでは再現しない。user32 を読まない親 (none、
 * u32call、other) は、呼び返す先の表が無くて落ちるだけで、比べられない
 *
 * 子と孫で D3DKMTEnumAdapters2 を呼び、状態と、その間に呼ばれた KernelCallbackTable の入口と、例外を親に知らせる
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef LONG NTSTATUS;
typedef struct {
	ULONG Length;
	HANDLE Process, Thread;
	HANDLE pid, tid;
	BYTE ImageInformation[0x40];
} RTL_UPI;
typedef NTSTATUS(NTAPI *clone_t)(ULONG, PVOID, PVOID, HANDLE, RTL_UPI *);
#define STATUS_PROCESS_CLONED 0x129

#define NKCT 256
struct res {
	volatile LONG step, st1, st2, nadp, policy, nexc;
	volatile LONG kct_n;
	volatile LONG count[NKCT];
	volatile LONG64 w32ti0, w32ti1, kct, gdi0, gdi1;
	volatile LONG exc_code[8];
	volatile LONG64 exc_rip[8], exc_addr[8];
};
static struct res *sh; /* [0] 親 [1] 子 [2] 孫 */
static struct res *my;
static clone_t clone_fn;
static NTSTATUS(NTAPI *enum2)(void *);
static int f_teb, f_ci, f_gdi, f_kct, f_thread;

static u_char *peb(void) { return (u_char *)__readgsqword(0x60); }
static u_char *teb(void) { return (u_char *)__readgsqword(0x30); }

static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
	LONG i = InterlockedIncrement(&my->nexc) - 1;
	if (i < 8) {
		my->exc_code[i] = (LONG)e->ExceptionRecord->ExceptionCode;
		my->exc_rip[i] = (LONG64)e->ContextRecord->Rip;
		my->exc_addr[i] = e->ExceptionRecord->NumberParameters > 1 ? (LONG64)e->ExceptionRecord->ExceptionInformation[1] : 0;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static NTSTATUS call_enum(LONG *n)
{
	struct {
		ULONG n;
		void *p;
	} a = {0, NULL};
	NTSTATUS st = enum2(&a);
	if (n)
		*n = (LONG)a.n;
	return st;
}

/* KernelCallbackTable を、呼ばれた回数を数えてから元の関数に飛ぶ写しに替える。親で 1 回だけ作る (子には写る) */
static void **kct_copy;
static int kct_len;
static void kct_prepare(void)
{
	void **t = *(void ***)(peb() + 0x58);
	if (!t || kct_copy)
		return;
	HMODULE u = GetModuleHandleA("user32.dll");
	if (!u)
		return;
	IMAGE_NT_HEADERS *nt = (void *)((u_char *)u + ((IMAGE_DOS_HEADER *)u)->e_lfanew);
	uint64_t lo = (uint64_t)u, hi = lo + nt->OptionalHeader.SizeOfImage;
	int n = 0;
	while (n < NKCT && (uint64_t)t[n] >= lo && (uint64_t)t[n] < hi)
		n++;
	u_char *code = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	kct_copy = VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	for (int i = 0; i < n; i++) {
		u_char *c = code + i * 64;
		kct_copy[i] = c;
		/* mov r11, &my; mov r11, [r11]; lock inc dword [r11 + off]; mov r11, 元; jmp r11 */
		*c++ = 0x49, *c++ = 0xbb;
		*(uint64_t *)c = (uint64_t)&my, c += 8;
		*c++ = 0x4d, *c++ = 0x8b, *c++ = 0x1b;
		*c++ = 0xf0, *c++ = 0x41, *c++ = 0xff, *c++ = 0x83;
		*(uint32_t *)c = (uint32_t)(offsetof(struct res, count) + i * 4), c += 4;
		*c++ = 0x49, *c++ = 0xbb;
		*(uint64_t *)c = (uint64_t)t[i], c += 8;
		*c++ = 0x41, *c++ = 0xff, *c++ = 0xe3;
	}
	kct_len = n;
}

static DWORD WINAPI enum_thread(void *arg)
{
	(void)arg;
	LONG n = 0;
	my->w32ti0 = *(LONG64 *)(teb() + 0x78);
	my->st1 = call_enum(&n);
	my->st2 = call_enum(&n);
	my->nadp = n;
	my->w32ti1 = *(LONG64 *)(teb() + 0x78);
	return 0;
}

static void in_child(int lvl);

static void do_clone(int lvl)
{
	RTL_UPI pi = {.Length = sizeof pi};
	NTSTATUS st = clone_fn(2 /* INHERIT_HANDLES */, NULL, NULL, NULL, &pi);
	if (st == STATUS_PROCESS_CLONED) {
		my = &sh[lvl];
		in_child(lvl);
		TerminateProcess(GetCurrentProcess(), 42);
	}
	if (st != 0) {
		my->step = -(int)(st & 0xffff);
		return;
	}
	if (WaitForSingleObject(pi.Process, 8000) != WAIT_OBJECT_0)
		TerminateProcess(pi.Process, 99);
	CloseHandle(pi.Process);
	CloseHandle(pi.Thread);
}

static void in_child(int lvl)
{
	my->step = 1;
	DWORD pol = 0;
	typedef NTSTATUS(NTAPI * qip_t)(HANDLE, ULONG, void *, ULONG, ULONG *);
	qip_t qip = (qip_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	struct {
		ULONG p, f;
	} mp = {4 /* ProcessSystemCallDisablePolicy */, 0};
	if (qip(GetCurrentProcess(), 52, &mp, sizeof mp, NULL) >= 0)
		pol = mp.f;
	my->policy = (LONG)pol;
	if (f_teb)
		*(uint64_t *)(teb() + 0x78) = 0;
	if (f_ci)
		memset(teb() + 0x800, 0, 62 * 8);
	my->gdi0 = *(LONG64 *)(peb() + 0xf8);
	if (f_gdi)
		*(uint64_t *)(peb() + 0xf8) = 0;
	if (f_kct)
		*(uint64_t *)(peb() + 0x58) = 0;
	else if (kct_copy)
		*(void ***)(peb() + 0x58) = kct_copy;
	my->kct = *(LONG64 *)(peb() + 0x58);
	my->kct_n = kct_len;
	my->step = 2;
	if (f_thread) {
		HANDLE t = CreateThread(NULL, 0, enum_thread, NULL, 0, NULL);
		if (t)
			WaitForSingleObject(t, 5000);
	} else {
		enum_thread(NULL);
	}
	my->gdi1 = *(LONG64 *)(peb() + 0xf8);
	my->step = 3;
	if (lvl < 2)
		do_clone(lvl + 1);
	my->step = 4;
}

static void show(const char *who, struct res *r)
{
	printf("%s step=%ld st1=%08lx st2=%08lx adapters=%ld win32kの禁止=%lx Win32ThreadInfo %llx→%llx gdi表 %llx→%llx kct=%llx(%ld)\n",
	       who, r->step, (unsigned long)r->st1, (unsigned long)r->st2, r->nadp, (unsigned long)r->policy,
	       (long long)r->w32ti0, (long long)r->w32ti1, (long long)r->gdi0, (long long)r->gdi1, (long long)r->kct, r->kct_n);
	for (int i = 0; i < NKCT; i++)
		if (r->count[i])
			printf("    コールバック [%d] %ld 回\n", i, r->count[i]);
	for (int i = 0; i < r->nexc && i < 8; i++) {
		MEMORY_BASIC_INFORMATION m;
		char mod[MAX_PATH] = "?";
		if (VirtualQuery((void *)r->exc_rip[i], &m, sizeof m) && m.AllocationBase)
			GetModuleFileNameA((HMODULE)m.AllocationBase, mod, sizeof mod);
		printf("    例外 %08lx rip=%llx (%s+%llx) addr=%llx\n", (unsigned long)r->exc_code[i], (long long)r->exc_rip[i], mod,
		       (long long)(r->exc_rip[i] - (LONG64)m.AllocationBase), (long long)r->exc_addr[i]);
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	SetConsoleOutputCP(65001);
	const char *p = argc > 1 ? argv[1] : "call";
	for (int i = 2; i < argc; i++) {
		f_teb |= !strcmp(argv[i], "teb");
		f_ci |= !strcmp(argv[i], "ci");
		f_gdi |= !strcmp(argv[i], "gdi");
		f_kct |= !strcmp(argv[i], "kct");
		f_thread |= !strcmp(argv[i], "thread");
	}
	clone_fn = (clone_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 3 * sizeof *sh, NULL);
	sh = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	my = &sh[0];
	HMODULE w = LoadLibraryA("win32u.dll");
	enum2 = (void *)GetProcAddress(w, "NtGdiDdDDIEnumAdapters2");
	if (!clone_fn || !enum2) {
		printf("関数がありません\n");
		return 1;
	}
	AddVectoredExceptionHandler(1, veh);
	if (!strcmp(p, "load") || !strcmp(p, "call")) {
		LoadLibraryA("user32.dll");
		LoadLibraryA("gdi32.dll");
	}
	printf("親=%s user32=%p gdi32=%p\n", p, (void *)GetModuleHandleA("user32.dll"), (void *)GetModuleHandleA("gdi32.dll"));
	if (!strcmp(p, "other")) {
		HANDLE t = CreateThread(NULL, 0, enum_thread, NULL, 0, NULL);
		WaitForSingleObject(t, INFINITE);
	} else if (!strcmp(p, "call") || !strcmp(p, "u32call")) {
		enum_thread(NULL);
	}
	kct_prepare();
	my->kct = *(LONG64 *)(peb() + 0x58);
	my->gdi0 = my->gdi1 = *(LONG64 *)(peb() + 0xf8);
	do_clone(1);
	show("親", &sh[0]);
	show("子", &sh[1]);
	show("孫", &sh[2]);
	return 0;
}
