/*
 * ウイルス対策 (Defender、ESET の HIPS) の下での、yadokari が使う Windows の操作ごとの重さ (結果は
 * internal/history/perf-log.md の「Defender の下での操作ごとの重さ」)。保護の無いときの値と桁が違うものが保護の分。
 *
 *   clang -O2 -o avbench.exe tests/perf/avbench.c        (MSYS2 の clang64)
 *   avbench [-n 回数] [-d フォルダ] [項目...]            (項目を省くと全部。-d はファイルの項目の置き場で、既定は
 *                                                         exe のフォルダ)
 *
 * 1 回ずつ測れる重い操作は 1 回ごと、軽い操作はまとめて回した平均を 1 つの値とし、その中央値と最小を出す。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef LONG NTSTATUS;
typedef struct { HANDLE UniqueProcess, UniqueThread; } CID;
typedef struct { ULONG Length; HANDLE Process, Thread; CID ClientId; BYTE ImageInformation[0x40]; } RUPI;
typedef NTSTATUS(NTAPI *clone_t)(ULONG, PVOID, PVOID, HANDLE, RUPI *);
typedef NTSTATUS(NTAPI *term_t)(HANDLE, NTSTATUS);
#define STATUS_PROCESS_CLONED 0x129

static double freq;
static double now(void)
{
	LARGE_INTEGER q;
	QueryPerformanceCounter(&q);
	return q.QuadPart / freq;
}

static int cmpd(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static int nrep = 30; /* 値の数 */
static char self_path[MAX_PATH];

static void report(const char *name, double *v, int n, const char *note)
{
	qsort(v, n, sizeof *v, cmpd);
	printf("%-22s 中央値 %10.2f us   最小 %10.2f us   (%d 回)%s%s\n", name, v[n / 2] * 1e6, v[0] * 1e6, n,
	       note ? "  " : "", note ? note : "");
	fflush(stdout);
}

/* --- プロセス -------------------------------------------------------------------------- */

static clone_t rtl_clone;
static term_t nt_term;

/* fork と同じ形: ハンドルを継承して自分を複製し、子はすぐ終わる。clone は親に戻るまで、wait は子が終わるまで */
static void b_clone(void)
{
	double *tc = calloc(nrep, sizeof *tc), *tw = calloc(nrep, sizeof *tw);
	for (int i = 0; i < nrep; i++) {
		RUPI pi = {sizeof pi};
		double t0 = now();
		NTSTATUS st = rtl_clone(0x2 /* RTL_CLONE_INHERIT_HANDLES */, NULL, NULL, NULL, &pi);
		if (st == STATUS_PROCESS_CLONED)
			nt_term(GetCurrentProcess(), 0);
		double t1 = now();
		if (st) {
			printf("RtlCloneUserProcess に失敗しました (0x%08lx)\n", (unsigned long)st);
			return;
		}
		WaitForSingleObject(pi.Process, INFINITE);
		double t2 = now();
		CloseHandle(pi.Process);
		CloseHandle(pi.Thread);
		tc[i] = t1 - t0;
		tw[i] = t2 - t1;
	}
	report("clone", tc, nrep, "RtlCloneUserProcess が親に戻るまで");
	report("clone-wait", tw, nrep, "その後、子が終わるまで");
	free(tc);
	free(tw);
}

/* exe を cmd で起動する。suspend なら止めたまま作って TerminateProcess、でなければ終わるまで待つ */
static double spawn(const char *exe, const char *cmd, int suspend)
{
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	char buf[MAX_PATH + 64];
	snprintf(buf, sizeof buf, "%s", cmd);
	double t0 = now();
	if (!CreateProcessA(exe, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW | (suspend ? CREATE_SUSPENDED : 0), NULL,
			    NULL, &si, &pi)) {
		printf("%s を起動できません (err %lu)\n", exe, GetLastError());
		return -1;
	}
	if (suspend)
		TerminateProcess(pi.hProcess, 0);
	WaitForSingleObject(pi.hProcess, INFINITE);
	double t = now() - t0;
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return t;
}

static void b_spawn_one(const char *name, const char *exe, const char *cmd, int suspend, const char *note)
{
	double *v = calloc(nrep, sizeof *v);
	spawn(exe, cmd, suspend); /* 1 回目 (ファイルの検査のキャッシュ) は数えない */
	for (int i = 0; i < nrep; i++)
		if ((v[i] = spawn(exe, cmd, suspend)) < 0)
			return;
	report(name, v, nrep, note);
	free(v);
}

static void b_spawn(void)
{
	char cmd[MAX_PATH + 16];
	snprintf(cmd, sizeof cmd, "\"%s\" --exit", self_path);
	b_spawn_one("spawn-self", self_path, cmd, 0, "自分 (署名なし) を起動して終わるまで");
	b_spawn_one("spawn-self-susp", self_path, cmd, 1, "止めたまま作って TerminateProcess");
	char sys[MAX_PATH];
	GetSystemDirectoryA(sys, sizeof sys);
	strcat(sys, "\\whoami.exe");
	b_spawn_one("spawn-signed-susp", sys, "whoami", 1, "whoami.exe (Microsoft の署名) を同じく");
}

/* --- スレッド -------------------------------------------------------------------------- */

static DWORD WINAPI nop_thread(void *p)
{
	(void)p;
	return 0;
}

static void b_thread(void)
{
	double *v = calloc(nrep, sizeof *v);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		HANDLE h = CreateThread(NULL, 0, nop_thread, NULL, 0, NULL);
		WaitForSingleObject(h, INFINITE);
		v[i] = now() - t0;
		CloseHandle(h);
	}
	report("thread", v, nrep, "CreateThread + 終わるまで");
	free(v);
}

static volatile LONG spin_stop;
static DWORD WINAPI spin_thread(void *p)
{
	(void)p;
	while (!spin_stop)
		;
	return 0;
}

/* 非同期のシグナル (src/runtime/signal.c の try_interrupt) の形: 止めて文脈を読み、書き戻して動かす */
static void b_context(void)
{
	HANDLE h = CreateThread(NULL, 0, spin_thread, NULL, 0, NULL);
	Sleep(10);
	double *v = calloc(nrep, sizeof *v);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 100; k++) {
			CONTEXT c;
			c.ContextFlags = CONTEXT_FULL;
			SuspendThread(h);
			GetThreadContext(h, &c);
			SetThreadContext(h, &c);
			ResumeThread(h);
		}
		v[i] = (now() - t0) / 100;
	}
	spin_stop = 1;
	WaitForSingleObject(h, INFINITE);
	CloseHandle(h);
	report("suspend-setctx", v, nrep, "Suspend + Get/SetThreadContext + Resume");
	free(v);
}

/* --- メモリ ---------------------------------------------------------------------------- */

typedef int (*fn_t)(void);
static const unsigned char ret42[] = {0xb8, 42, 0, 0, 0, 0xc3}; /* mov $42,%eax; ret */

static void b_protect(void)
{
	unsigned char *p = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	double *v = calloc(nrep, sizeof *v);
	DWORD old;
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 100; k++) {
			VirtualProtect(p, 4096, PAGE_READWRITE, &old);
			memcpy(p, ret42, sizeof ret42);
			VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &old);
			if (((fn_t)p)() != 42)
				abort();
		}
		v[i] = (now() - t0) / 100;
	}
	report("rw-rx-flip", v, nrep, "RW にして書き、RX にして呼ぶ (1 往復)");
	VirtualFree(p, 0, MEM_RELEASE);
	free(v);
}

static void b_alloc(void)
{
	double *v = calloc(nrep, sizeof *v), *w = calloc(nrep, sizeof *w);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 100; k++) {
			unsigned char *p = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
			memcpy(p, ret42, sizeof ret42);
			if (((fn_t)p)() != 42)
				abort();
			VirtualFree(p, 0, MEM_RELEASE);
		}
		v[i] = (now() - t0) / 100;
		t0 = now();
		for (int k = 0; k < 100; k++) {
			unsigned char *p = VirtualAlloc(NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
			p[0] = 1;
			VirtualFree(p, 0, MEM_RELEASE);
		}
		w[i] = (now() - t0) / 100;
	}
	report("rwx-alloc", v, nrep, "RWX の 64KB を確保して書いて呼んで返す");
	report("rw-alloc", w, nrep, "比べ: RW の 64KB を確保して書いて返す");
	free(v);
	free(w);
}

/* 書き換えと実行を繰り返す (fast.c や gs.c の書き換えの形)。保護の切り替えはしない */
static void b_rwx_patch(void)
{
	unsigned char *p = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
	double *v = calloc(nrep, sizeof *v);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 1000; k++) {
			memcpy(p, ret42, sizeof ret42);
			p[1] = (unsigned char)k;
			FlushInstructionCache(GetCurrentProcess(), p, 16);
			if (((fn_t)p)() != (unsigned char)k)
				abort();
		}
		v[i] = (now() - t0) / 1000;
	}
	report("rwx-patch", v, nrep, "RWX のページを書き換えて呼ぶ");
	VirtualFree(p, 0, MEM_RELEASE);
	free(v);
}

/* ydkproc は ELF や共有メモリを区画のビューで写す (実行できる区画もある) */
static void b_section(void)
{
	double *v = calloc(nrep, sizeof *v), *w = calloc(nrep, sizeof *w);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 20; k++) {
			HANDLE s = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, 1 << 20, NULL);
			unsigned char *p = MapViewOfFile(s, FILE_MAP_WRITE | FILE_MAP_EXECUTE, 0, 0, 0);
			memcpy(p, ret42, sizeof ret42);
			if (((fn_t)p)() != 42)
				abort();
			UnmapViewOfFile(p);
			CloseHandle(s);
		}
		v[i] = (now() - t0) / 20;
		t0 = now();
		for (int k = 0; k < 20; k++) {
			HANDLE s = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 1 << 20, NULL);
			unsigned char *p = MapViewOfFile(s, FILE_MAP_WRITE, 0, 0, 0);
			p[0] = 1;
			UnmapViewOfFile(p);
			CloseHandle(s);
		}
		w[i] = (now() - t0) / 20;
	}
	report("section-rwx", v, nrep, "RWX の 1MB の区画を作って写し、書いて呼ぶ");
	report("section-rw", w, nrep, "比べ: RW の区画を同じく");
	free(v);
	free(w);
}

/* --- 例外 ------------------------------------------------------------------------------ */

static volatile int veh_want; /* 1: int3、2: アクセス違反 */
static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
	DWORD code = e->ExceptionRecord->ExceptionCode;
	if (veh_want == 1 && code == EXCEPTION_BREAKPOINT) {
		e->ContextRecord->Rip += 1; /* int3 (cc) の次へ */
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (veh_want == 2 && code == EXCEPTION_ACCESS_VIOLATION) {
		e->ContextRecord->Rip += 2; /* mov (%rax),%eax (8b 00) の次へ */
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static void b_veh(void)
{
	void *h = AddVectoredExceptionHandler(1, veh);
	double *v = calloc(nrep, sizeof *v), *w = calloc(nrep, sizeof *w);
	for (int i = 0; i < nrep; i++) {
		veh_want = 1;
		double t0 = now();
		for (int k = 0; k < 1000; k++)
			__asm__ volatile("int3" ::: "memory");
		v[i] = (now() - t0) / 1000;
		veh_want = 2;
		t0 = now();
		for (int k = 0; k < 1000; k++)
			__asm__ volatile("xor %%eax,%%eax\n\t.byte 0x8b, 0x00" ::: "rax", "memory");
		w[i] = (now() - t0) / 1000;
	}
	veh_want = 0;
	RemoveVectoredExceptionHandler(h);
	report("veh-int3", v, nrep, "int3 から VEH を通って戻る");
	report("veh-av", w, nrep, "NULL の読みのアクセス違反から VEH を通って戻る");
	free(v);
	free(w);
}

/* --- ファイル (hostfs は Linux の open や stat のたびに Windows のファイルを開く) --------------------------- */

static char file_dir[MAX_PATH]; /* -d。既定は exe のフォルダ */

static void file_path(char *out, const char *name)
{
	snprintf(out, MAX_PATH, "%s\\%s", file_dir, name);
}

/* 4KB を書いて閉じ、消す。head は先頭の中身 */
static double file_new(const char *path, const void *head, size_t hn)
{
	static unsigned char buf[4096];
	memset(buf, 'a', sizeof buf);
	memcpy(buf, head, hn);
	double t0 = now();
	HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		printf("%s を作れません (err %lu)\n", path, GetLastError());
		return -1;
	}
	DWORD n;
	WriteFile(h, buf, sizeof buf, &n, NULL);
	CloseHandle(h);
	double t = now() - t0;
	DeleteFileA(path);
	return t;
}

static void b_file_new(const char *name, const void *head, size_t hn, const char *note)
{
	char path[MAX_PATH];
	file_path(path, "avbench-new.tmp");
	double *v = calloc(nrep, sizeof *v);
	for (int i = 0; i < nrep; i++)
		if ((v[i] = file_new(path, head, hn)) < 0)
			return;
	report(name, v, nrep, note);
	free(v);
}

static void b_file(void)
{
	char path[MAX_PATH];
	file_path(path, "avbench-old.tmp");
	if (file_new(path, "x", 1) < 0) /* file_new は消すので、もう一度作って残す */
		return;
	HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	static unsigned char buf[65536];
	memset(buf, 'a', sizeof buf);
	DWORD n;
	WriteFile(h, buf, sizeof buf, &n, NULL);
	CloseHandle(h);

	double *v = calloc(nrep, sizeof *v), *w = calloc(nrep, sizeof *w), *x = calloc(nrep, sizeof *x);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 100; k++) {
			WIN32_FILE_ATTRIBUTE_DATA a;
			GetFileAttributesExA(path, GetFileExInfoStandard, &a);
		}
		v[i] = (now() - t0) / 100;
		t0 = now();
		for (int k = 0; k < 100; k++) {
			h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
			ReadFile(h, buf, 4096, &n, NULL);
			CloseHandle(h);
		}
		w[i] = (now() - t0) / 100;
		t0 = now();
		for (int k = 0; k < 100; k++) {
			h = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
			HANDLE s = CreateFileMappingA(h, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
			volatile unsigned char *p = MapViewOfFile(s, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0);
			(void)p[0];
			UnmapViewOfFile((void *)p);
			CloseHandle(s);
			CloseHandle(h);
		}
		x[i] = (now() - t0) / 100;
	}
	DeleteFileA(path);
	report("file-stat", v, nrep, "GetFileAttributesEx");
	report("file-open-read", w, nrep, "開いて 4KB 読んで閉じる");
	report("file-map-x", x, nrep, "開いて実行できる形で写し、1 バイト読んで閉じる");
	free(v);
	free(w);
	free(x);

	static const unsigned char elf[] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0x3e, 0};
	static const unsigned char pe[] = {'M', 'Z', 0x90, 0, 3, 0, 0, 0, 4, 0, 0, 0, 0xff, 0xff, 0, 0};
	b_file_new("file-new-text", "hello", 5, "4KB のファイルを作って書いて閉じる (文字)");
	b_file_new("file-new-elf", elf, sizeof elf, "同じく、先頭が ELF");
	b_file_new("file-new-pe", pe, sizeof pe, "同じく、先頭が MZ");
}

/* --- 比べ: 保護に関係しないはずの syscall ---------------------------------------------- */

static void b_syscall(void)
{
	double *v = calloc(nrep, sizeof *v);
	HANDLE ev = CreateEventA(NULL, TRUE, TRUE, NULL);
	for (int i = 0; i < nrep; i++) {
		double t0 = now();
		for (int k = 0; k < 10000; k++)
			WaitForSingleObject(ev, 0);
		v[i] = (now() - t0) / 10000;
	}
	CloseHandle(ev);
	report("syscall", v, nrep, "比べ: シグナル状態のイベントを待つ");
	free(v);
}

static const struct {
	const char *name;
	void (*fn)(void);
} benches[] = {
	{"syscall", b_syscall}, {"clone", b_clone},   {"spawn", b_spawn},         {"thread", b_thread},
	{"context", b_context}, {"protect", b_protect}, {"alloc", b_alloc},     {"patch", b_rwx_patch},
	{"section", b_section}, {"veh", b_veh},       {"file", b_file},
};

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--exit"))
		return 0;
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	freq = (double)f.QuadPart;
	GetModuleFileNameA(NULL, self_path, sizeof self_path);
	HMODULE nt = GetModuleHandleA("ntdll.dll");
	rtl_clone = (clone_t)GetProcAddress(nt, "RtlCloneUserProcess");
	nt_term = (term_t)GetProcAddress(nt, "NtTerminateProcess");

	snprintf(file_dir, sizeof file_dir, "%s", self_path);
	char *slash = strrchr(file_dir, '\\');
	if (slash)
		*slash = 0;

	int i = 1;
	for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
		if (!strcmp(argv[i], "-n"))
			nrep = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-d"))
			snprintf(file_dir, sizeof file_dir, "%s", argv[i + 1]);
		else
			nrep = 0;
	}
	if (nrep < 1 || (i < argc && argv[i][0] == '-')) {
		fprintf(stderr, "使い方: avbench [-n 回数] [-d ファイルの項目のフォルダ] [項目...]\n"
				"項目: syscall clone spawn thread context protect alloc patch section veh file\n");
		return 2;
	}
	int nb = sizeof benches / sizeof *benches;
	for (int k = 0; k < nb; k++) {
		int on = i >= argc;
		for (int j = i; j < argc; j++)
			on |= !strcmp(argv[j], benches[k].name);
		if (on)
			benches[k].fn();
	}
	return 0;
}
