/*
 * 実験4: syscall転送にかかる時間の見積もり。
 *
 * [1] NT syscall 1回 (NtTestAlert) …… 比較の基準
 * [2] int3 + VEH で受けて戻る ……… 書き換え方式の確実な経路
 * [3] プロセス間往復 (SignalObjectAndWait) …… ydkproc → ydkd の転送
 * [4] プロセス間往復 (共有メモリのスピン) …… IPCの下限
 *
 * 使い方: latency.exe            (親として全部を計測)
 *         latency.exe child <名前> (内部用: IPCの相手役)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <immintrin.h>

typedef LONG(NTAPI *NtTestAlert_t)(void);

static double now_ns(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart * 1e9 / (double)f.QuadPart;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT) {
		ep->ContextRecord->Rip += 1; /* x64 WindowsではRipがint3自身を指す */
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

struct ipc {
	volatile LONG req;
	char pad1[60];
	volatile LONG resp;
	char pad2[60];
	volatile LONG quit;
};

#define N_EVENT 100000
#define N_SPIN 1000000

static void names(const char *base, char *m, char *e1, char *e2)
{
	sprintf(m, "Local\\%s-map", base);
	sprintf(e1, "Local\\%s-req", base);
	sprintf(e2, "Local\\%s-resp", base);
}

static int child(const char *base)
{
	char m[64], e1[64], e2[64];
	names(base, m, e1, e2);
	HANDLE hm = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, m);
	struct ipc *s = MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *s);
	HANDLE req = OpenEventA(EVENT_ALL_ACCESS, FALSE, e1);
	HANDLE resp = OpenEventA(EVENT_ALL_ACCESS, FALSE, e2);
	if (!s || !req || !resp)
		return 1;

	/* イベント方式: reqを待ち、respを立ててまた待つ */
	WaitForSingleObject(req, INFINITE);
	for (int i = 0; i < N_EVENT - 1; i++)
		SignalObjectAndWait(resp, req, INFINITE, FALSE);
	SetEvent(resp);

	/* スピン方式 */
	LONG last = 0;
	while (!s->quit) {
		LONG r = s->req;
		if (r != last) {
			last = r;
			s->resp = r;
		} else {
			_mm_pause();
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "child"))
		return child(argv[2]);

	setvbuf(stdout, NULL, _IONBF, 0);
	double t0, t1;

	/* [1] */
	NtTestAlert_t NtTestAlert =
		(NtTestAlert_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtTestAlert");
	const int N1 = 1000000;
	t0 = now_ns();
	for (int i = 0; i < N1; i++)
		NtTestAlert();
	t1 = now_ns();
	printf("[1] NT syscall (NtTestAlert)        : %8.0f ns\n", (t1 - t0) / N1);

	/* [2] */
	AddVectoredExceptionHandler(1, veh);
	const int N2 = 200000;
	t0 = now_ns();
	for (int i = 0; i < N2; i++)
		__asm__ volatile("int3");
	t1 = now_ns();
	printf("[2] int3 + VEH                      : %8.0f ns\n", (t1 - t0) / N2);

	/* [3][4] */
	char base[32], m[64], e1[64], e2[64], cmd[MAX_PATH + 64], exe[MAX_PATH];
	sprintf(base, "lklbench-%lu", GetCurrentProcessId());
	names(base, m, e1, e2);
	HANDLE hm = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, m);
	struct ipc *s = MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *s);
	HANDLE req = CreateEventA(NULL, FALSE, FALSE, e1);
	HANDLE resp = CreateEventA(NULL, FALSE, FALSE, e2);
	GetModuleFileNameA(NULL, exe, sizeof exe);
	sprintf(cmd, "\"%s\" child %s", exe, base);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		printf("CreateProcess failed %lu\n", GetLastError());
		return 1;
	}

	t0 = now_ns();
	for (int i = 0; i < N_EVENT; i++)
		SignalObjectAndWait(req, resp, INFINITE, FALSE);
	t1 = now_ns();
	printf("[3] IPC往復 SignalObjectAndWait     : %8.0f ns\n", (t1 - t0) / N_EVENT);

	t0 = now_ns();
	for (LONG i = 1; i <= N_SPIN; i++) {
		s->req = i;
		while (s->resp != i)
			_mm_pause();
	}
	t1 = now_ns();
	printf("[4] IPC往復 共有メモリスピン         : %8.0f ns\n", (t1 - t0) / N_SPIN);

	s->quit = 1;
	WaitForSingleObject(pi.hProcess, 5000);
	return 0;
}
