/*
 * 時計と vDSO のテスト (Phase 4f)。本物の Linux でも同じ結果になることを確かめる。
 * - vDSO が渡されているか (AT_SYSINFO_EHDR)
 * - clock_gettime (vDSO) と syscall の値が近いか (REALTIME、MONOTONIC、BOOTTIME、COARSE)
 * - gettimeofday、time、clock_getres
 * - CLOCK_MONOTONIC の絶対時刻で timerfd と clock_nanosleep が期限どおりに起きるか (LKL の時計と合っているか)
 * - pthread_cond_timedwait (CLOCK_MONOTONIC) の時間切れ
 * - CPU 時間 (PROCESS / THREAD) が計算で増えるか
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static long long ns(const struct timespec *t)
{
	return t->tv_sec * 1000000000ll + t->tv_nsec;
}

static long long lib_ns(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return ns(&t);
}

static long long sys_ns(clockid_t c)
{
	struct timespec t;
	syscall(SYS_clock_gettime, c, &t);
	return ns(&t);
}

static void near(clockid_t c, const char *name, long long tol)
{
	long long a = lib_ns(c), b = sys_ns(c), d = lib_ns(c);
	char buf[128];
	snprintf(buf, sizeof buf, "%s: ライブラリと syscall の差 (%lld us)", name, (b - (a + d) / 2) / 1000);
	check(b >= a - tol && b <= d + tol, buf);
}

int main(void)
{
	check(getauxval(AT_SYSINFO_EHDR) != 0, "vDSO (AT_SYSINFO_EHDR) がある");
	near(CLOCK_REALTIME, "REALTIME", 1000000);
	near(CLOCK_MONOTONIC, "MONOTONIC", 1000000);
	near(CLOCK_BOOTTIME, "BOOTTIME", 1000000);
	near(CLOCK_REALTIME_COARSE, "REALTIME_COARSE", 30000000);
	near(CLOCK_MONOTONIC_COARSE, "MONOTONIC_COARSE", 30000000);

	/* 細かさ: 続けて読んで 1us 未満の差が出るか */
	long long t0 = lib_ns(CLOCK_MONOTONIC), t1;
	int n = 0;
	do {
		t1 = lib_ns(CLOCK_MONOTONIC);
		n++;
	} while (t1 == t0 && n < 1000000);
	check(t1 > t0 && t1 - t0 < 1000000, "MONOTONIC が 1ms 未満の刻みで進む");

	struct timeval tv;
	struct timespec rt;
	gettimeofday(&tv, NULL);
	clock_gettime(CLOCK_REALTIME, &rt);
	check(rt.tv_sec - tv.tv_sec <= 1 && rt.tv_sec >= tv.tv_sec, "gettimeofday と REALTIME");
	time_t tt = time(NULL);
	check(tt == rt.tv_sec || tt == rt.tv_sec + 1, "time と REALTIME");
	struct timespec res;
	check(clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_sec == 0 && res.tv_nsec >= 1 && res.tv_nsec <= 1000,
	      "clock_getres(MONOTONIC) が 1us 以下");

	/* 単調: 100 万回読んで戻らない */
	long long prev = lib_ns(CLOCK_MONOTONIC);
	int back = 0;
	for (int i = 0; i < 1000000; i++) {
		long long v = lib_ns(CLOCK_MONOTONIC);
		if (v < prev)
			back++;
		prev = v;
	}
	check(back == 0, "MONOTONIC が戻らない (100 万回)");

	/* 速さ (参考) */
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int i = 0; i < 100000; i++)
		lib_ns(CLOCK_MONOTONIC);
	clock_gettime(CLOCK_MONOTONIC, &b);
	printf("     clock_gettime 1 回 %.0f ns\n", (ns(&b) - ns(&a)) / 100000.0);

	/* MONOTONIC の絶対時刻: timerfd */
	int fd = timerfd_create(CLOCK_MONOTONIC, 0);
	struct itimerspec its = {{0, 0}, {0, 0}};
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	long long dl = ns(&now) + 50000000;
	its.it_value.tv_sec = dl / 1000000000;
	its.it_value.tv_nsec = dl % 1000000000;
	timerfd_settime(fd, TFD_TIMER_ABSTIME, &its, NULL);
	unsigned long long ex;
	if (read(fd, &ex, sizeof ex) != sizeof ex)
		check(0, "timerfd の read");
	long long late = lib_ns(CLOCK_MONOTONIC) - dl;
	char buf[128];
	snprintf(buf, sizeof buf, "timerfd (MONOTONIC の絶対時刻 +50ms) の遅れ %lld us", late / 1000);
	check(late >= 0 && late < 5000000, buf);

	/* clock_nanosleep (絶対時刻) */
	clock_gettime(CLOCK_MONOTONIC, &now);
	dl = ns(&now) + 30000000;
	struct timespec d = {dl / 1000000000, dl % 1000000000};
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &d, NULL);
	late = lib_ns(CLOCK_MONOTONIC) - dl;
	snprintf(buf, sizeof buf, "clock_nanosleep (絶対時刻 +30ms) の遅れ %lld us", late / 1000);
	check(late >= 0 && late < 5000000, buf);

	/* pthread_cond_timedwait (CLOCK_MONOTONIC) */
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_t cv;
	pthread_cond_init(&cv, &ca);
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&mu);
	clock_gettime(CLOCK_MONOTONIC, &now);
	dl = ns(&now) + 40000000;
	struct timespec to = {dl / 1000000000, dl % 1000000000};
	int r = pthread_cond_timedwait(&cv, &mu, &to);
	late = lib_ns(CLOCK_MONOTONIC) - dl;
	pthread_mutex_unlock(&mu);
	snprintf(buf, sizeof buf, "pthread_cond_timedwait (MONOTONIC +40ms) が ETIMEDOUT、遅れ %lld us", late / 1000);
	check(r == ETIMEDOUT && late >= 0 && late < 5000000, buf);

	/* CPU 時間 */
	long long p0 = lib_ns(CLOCK_PROCESS_CPUTIME_ID), h0 = lib_ns(CLOCK_THREAD_CPUTIME_ID);
	volatile unsigned long x = 0;
	long long w0 = lib_ns(CLOCK_MONOTONIC);
	while (lib_ns(CLOCK_MONOTONIC) - w0 < 100000000)
		for (int i = 0; i < 10000; i++)
			x += i;
	long long p1 = lib_ns(CLOCK_PROCESS_CPUTIME_ID), h1 = lib_ns(CLOCK_THREAD_CPUTIME_ID);
	snprintf(buf, sizeof buf, "CPU 時間が 100ms の計算で増える (プロセス %lld ms、スレッド %lld ms)",
		 (p1 - p0) / 1000000, (h1 - h0) / 1000000);
	check(p1 - p0 >= 30000000 && h1 - h0 >= 30000000, buf);

	printf("---- %s (%d 件失敗)\n", fails ? "失敗あり" : "すべて ok", fails);
	return fails != 0;
}
