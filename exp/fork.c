/*
 * 実験3: RtlCloneUserProcess で fork できるか。
 *
 * - 子が戻ってくるか、終了コードを返せるか
 * - 私有メモリが COW になっているか (親がfork後に書いた値が子に見えない、子の書き込みが親に見えない)
 * - 共有セクションのビューが共有のまま引き継がれるか
 * - 子で使える操作: WriteFile(stdout)、VirtualAlloc、CreateThread
 * - forkの所要時間 (私有メモリ 0MB / 256MB)
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

typedef LONG NTSTATUS;
typedef struct {
	HANDLE UniqueProcess;
	HANDLE UniqueThread;
} CLIENT_ID_;
typedef struct {
	ULONG Length;
	HANDLE Process;
	HANDLE Thread;
	CLIENT_ID_ ClientId;
	BYTE ImageInformation[0x40]; /* SECTION_IMAGE_INFORMATION */
} RTL_USER_PROCESS_INFORMATION_;
typedef NTSTATUS(NTAPI *RtlCloneUserProcess_t)(ULONG, PVOID, PVOID, HANDLE,
						RTL_USER_PROCESS_INFORMATION_ *);

#define CLONE_SUSPENDED 0x1
#define CLONE_INHERIT_HANDLES 0x2
#define STATUS_PROCESS_CLONED 0x129

static RtlCloneUserProcess_t pClone;

/* 子が進んだ段階を共有メモリに記録する。子が落ちても、どこまで進んだか分かる */
struct shared {
	volatile LONG step;
	volatile LONG cow_seen;   /* 子が見た private_var の値 */
	volatile LONG write_ok, alloc_ok, thread_ok;
};
static struct shared *sh;
static volatile LONG private_var;

static DWORD WINAPI child_thread(void *arg)
{
	(void)arg;
	sh->thread_ok = 1;
	return 0;
}

static void child_main(void)
{
	sh->step = 1;
	sh->cow_seen = private_var;
	private_var = 999; /* 親には見えないはず */

	sh->step = 2;
	DWORD n;
	static const char msg[] = "    (子プロセスから WriteFile)\n";
	sh->write_ok = WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), msg, sizeof msg - 1, &n, NULL);

	sh->step = 3;
	void *p = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (p) {
		memset(p, 1, 1 << 20);
		sh->alloc_ok = 1;
	}

	sh->step = 4;
	HANDLE t = CreateThread(NULL, 0, child_thread, NULL, 0, NULL);
	if (t)
		WaitForSingleObject(t, 2000);

	sh->step = 5;
	TerminateProcess(GetCurrentProcess(), 42);
}

static double now_us(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return c.QuadPart * 1e6 / f.QuadPart;
}

/* 子はすぐ終了する fork を1回行い、所要時間(µs)を返す */
static double time_fork(void)
{
	RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
	double t0 = now_us();
	NTSTATUS st = pClone(CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
	if (st == STATUS_PROCESS_CLONED)
		TerminateProcess(GetCurrentProcess(), 0);
	double t1 = now_us();
	if (st != 0)
		return -1;
	WaitForSingleObject(pi.Process, INFINITE);
	CloseHandle(pi.Process);
	CloseHandle(pi.Thread);
	return t1 - t0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	pClone = (RtlCloneUserProcess_t)GetProcAddress(GetModuleHandleA("ntdll.dll"),
						       "RtlCloneUserProcess");
	printf("RtlCloneUserProcess = %p\n", (void *)pClone);
	if (!pClone)
		return 1;

	HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, NULL);
	sh = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 4096);

	printf("[1] 機能テスト\n");
	private_var = 1;
	RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
	NTSTATUS st = pClone(CLONE_SUSPENDED | CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
	if (st == STATUS_PROCESS_CLONED) {
		child_main();
		/* ここには来ない */
	}
	if (st != 0) {
		printf("  RtlCloneUserProcess failed: 0x%08lx\n", (unsigned long)st);
		return 1;
	}
	private_var = 2; /* 子は停止中。COWなら子には1が見える */
	ResumeThread(pi.Thread);
	DWORD w = WaitForSingleObject(pi.Process, 5000);
	DWORD code = 0;
	GetExitCodeProcess(pi.Process, &code);
	printf("  child pid=%lu wait=%s exit=%lu last_step=%ld\n",
	       (unsigned long)(uintptr_t)pi.ClientId.UniqueProcess,
	       w == WAIT_OBJECT_0 ? "ok" : "TIMEOUT", (unsigned long)code, sh->step);
	printf("  COW: 子が見た値=%ld (期待1)、親の値=%ld (期待2)\n", sh->cow_seen, private_var);
	printf("  共有セクション: %s\n", sh->step >= 1 ? "子の書き込みが親に見えた" : "見えない");
	printf("  子のWriteFile=%ld VirtualAlloc=%ld CreateThread=%ld\n",
	       sh->write_ok, sh->alloc_ok, sh->thread_ok);
	if (w != WAIT_OBJECT_0)
		TerminateProcess(pi.Process, 1);
	CloseHandle(pi.Process);
	CloseHandle(pi.Thread);

	printf("[2] fork時間 (20回の平均)\n");
	for (int mb = 0; mb <= 256; mb += 256) {
		if (mb) {
			char *p = VirtualAlloc(NULL, (size_t)mb << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			for (size_t i = 0; i < ((size_t)mb << 20); i += 4096)
				p[i] = 1;
		}
		double sum = 0;
		int ok = 0;
		for (int i = 0; i < 20; i++) {
			double t = time_fork();
			if (t >= 0) {
				sum += t;
				ok++;
			}
		}
		printf("  private %3d MB: %.1f us (%d/20 成功)\n", mb, ok ? sum / ok : -1, ok);
	}
	return 0;
}
