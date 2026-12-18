/*
 * LKL の時計とタイマー (lkl_host_ops.time / sched_clock / timer_*) を、LKL のホスト側 (tools/lkl/lib/nt-host.c) の
 * ものから差し替える。sched_clock はパッチ 0043 (下の sched_clock_init)。
 *
 * - nt-host.c の時計は GetSystemTime (ミリ秒単位) なので、clock_gettime / gettimeofday が 1ms 刻みになる。
 *   GetSystemTimePreciseAsFileTime (100ns 単位) にする
 * - nt-host.c のタイマーはタイマーキュー (ミリ秒単位で、1ms 未満は 0 に丸める) で、仕掛けるたびに作った
 *   タイマーを消さない (常駐で動かし続けると増え続ける)。高分解能の待機可能タイマー
 *   (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION。timeBeginPeriod なしで 1ms 未満の精度) 1つとそれを待つスレッドにする
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>
#include <cpuid.h>
#include <lkl_host.h>
#include "boot.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif

#define DIFF_1601_TO_1970_100NS 116444736000000000ull

static unsigned long long ht_time(void)
{
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	ULARGE_INTEGER u;
	u.LowPart = ft.dwLowDateTime;
	u.HighPart = ft.dwHighDateTime;
	return (u.QuadPart - DIFF_1601_TO_1970_100NS) * 100;
}

/*
 * LKL の sched_clock (スケジューラと steal time の時計)。syscall 1 回で何回か読むので安くする。時刻と合っている必要は
 * なく、差しか使わない。CPU の TSC が周波数によらず一定の速さで進む (invariant TSC) なら TSC から作る (rdtsc は
 * 約 20 サイクル。GetSystemTimePreciseAsFileTime は約 50)。そうでなければ QueryPerformanceCounter。どちらも
 * 起動したときを 0 にする
 */
static unsigned long long sc_tsc0, sc_qpc0, sc_qpc_freq;
static unsigned long long sc_mult; /* ns = TSC の差 * sc_mult >> 32 */

static unsigned long long ht_sched_clock_tsc(void)
{
	return (unsigned long long)((unsigned __int128)(__rdtsc() - sc_tsc0) * sc_mult >> 32);
}

static unsigned long long ht_sched_clock_qpc(void)
{
	LARGE_INTEGER q;
	QueryPerformanceCounter(&q);
	return (unsigned long long)((unsigned __int128)(q.QuadPart - sc_qpc0) * 1000000000ull / sc_qpc_freq);
}

/* QPC と TSC を同時に読む (間に割り込まれたら読み直す) */
static void sc_pair(unsigned long long *qpc, unsigned long long *tsc)
{
	for (int i = 0; i < 100; i++) {
		LARGE_INTEGER a, b;
		QueryPerformanceCounter(&a);
		unsigned long long t = __rdtsc();
		QueryPerformanceCounter(&b);
		*qpc = a.QuadPart;
		*tsc = t;
		if ((unsigned long long)(b.QuadPart - a.QuadPart) <= 1)
			return;
	}
}

static void sched_clock_init(void)
{
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	sc_qpc_freq = f.QuadPart;
	unsigned int a, b, c, d;
	if (!__get_cpuid(0x80000007, &a, &b, &c, &d) || !(d & (1u << 8))) {
		LARGE_INTEGER q;
		QueryPerformanceCounter(&q);
		sc_qpc0 = q.QuadPart;
		lkl_host_ops.sched_clock = ht_sched_clock_qpc;
		return;
	}
	/* TSC の周波数を QPC と比べて測る (2ms。QPC の刻み 100ns で 1/20000 ほどの誤差。スケジューラには十分) */
	unsigned long long q0, t0, q1, t1;
	sc_pair(&q0, &t0);
	do
		sc_pair(&q1, &t1);
	while ((q1 - q0) * 1000 < sc_qpc_freq * 2);
	unsigned long long ns = (unsigned long long)((unsigned __int128)(q1 - q0) * 1000000000ull / sc_qpc_freq);
	sc_mult = (unsigned long long)(((unsigned __int128)ns << 32) / (t1 - t0));
	sc_tsc0 = t0;
	lkl_host_ops.sched_clock = ht_sched_clock_tsc;
	/* ydkproc の CPU 時間の時計 (vdso.c の cpu_ns。使った CPU のサイクル数を ns にする) にも渡す。この後に作る ydkproc は
	 * 環境を引き継ぐ */
	char mult[24];
	snprintf(mult, sizeof mult, "%llx", sc_mult);
	SetEnvironmentVariableA("YDK_TSC_MULT", mult);
}

struct htimer {
	HANDLE timer, quit, thread;
	void (*fn)(void);
};

static DWORD WINAPI timer_thread(void *arg)
{
	struct htimer *t = arg;
	HANDLE hs[2] = {t->quit, t->timer};
	/* LKL の時刻の割り込み (jiffies、hrtimer)。遅れると sleep などが伸びるので優先度を上げる */
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	for (;;) {
		DWORD r = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
		if (r != WAIT_OBJECT_0 + 1)
			break;
		t->fn();
	}
	return 0;
}

static void *ht_timer_alloc(void (*fn)(void))
{
	struct htimer *t = calloc(1, sizeof *t);
	if (!t)
		return NULL;
	t->fn = fn;
	t->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!t->timer) /* Windows 10 1803 より前 */
		t->timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
	t->quit = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (t->timer && t->quit)
		t->thread = CreateThread(NULL, 0, timer_thread, t, 0, NULL);
	if (!t->thread) {
		if (t->timer)
			CloseHandle(t->timer);
		if (t->quit)
			CloseHandle(t->quit);
		free(t);
		return NULL;
	}
	return t;
}

static int ht_timer_set_oneshot(void *timer, unsigned long long ns)
{
	struct htimer *t = timer;
	LARGE_INTEGER due;
	/* 負の値は今からの相対時間 (100ns 単位)。0 は「いま」にならないので最短の -1 */
	due.QuadPart = -(long long)(ns / 100 ? ns / 100 : 1);
	return !SetWaitableTimerEx(t->timer, &due, 0, NULL, NULL, NULL, 0);
}

static void ht_timer_free(void *timer)
{
	struct htimer *t = timer;
	SetEvent(t->quit);
	WaitForSingleObject(t->thread, INFINITE);
	CancelWaitableTimer(t->timer);
	CloseHandle(t->thread);
	CloseHandle(t->timer);
	CloseHandle(t->quit);
	free(t);
}

void hosttime_install(void)
{
	lkl_host_ops.time = ht_time;
	sched_clock_init();
	lkl_host_ops.timer_alloc = ht_timer_alloc;
	lkl_host_ops.timer_set_oneshot = ht_timer_set_oneshot;
	lkl_host_ops.timer_free = ht_timer_free;
}
