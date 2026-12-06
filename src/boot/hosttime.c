/*
 * LKL の時計とタイマー (lkl_host_ops.time / timer_*) を、LKL のホスト側 (tools/lkl/lib/nt-host.c) のものから
 * 差し替える。
 *
 * - nt-host.c の時計は GetSystemTime (ミリ秒単位) なので、clock_gettime / gettimeofday が 1ms 刻みになる。
 *   GetSystemTimePreciseAsFileTime (100ns 単位) にする
 * - nt-host.c のタイマーはタイマーキュー (ミリ秒単位で、1ms 未満は 0 に丸める) で、仕掛けるたびに作った
 *   タイマーを消さない (常駐で動かし続けると増え続ける)。高分解能の待機可能タイマー
 *   (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION。timeBeginPeriod なしで 1ms 未満の精度) 1つとそれを待つスレッドにする
 */
#include <windows.h>
#include <stdlib.h>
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
	lkl_host_ops.timer_alloc = ht_timer_alloc;
	lkl_host_ops.timer_set_oneshot = ht_timer_set_oneshot;
	lkl_host_ops.timer_free = ht_timer_free;
}
