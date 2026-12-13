/*
 * スレッドの作成と終わりを確かめる: thrstress (自分を絶対パスで動かす。posix_spawn で argv[0] を使う)
 * スロットの使い回し (ydkd/server.c の kept_put)、回って待つプールと Windows のスレッド、監視スレッドの止め方、futex の起こしで
 * ydkd のサーバーを起こすこと、fork の子の後片付け、exit の要求に載せたスレッドの CPU 時間 (internal/history/perf-log.md の
 * 「pthread と syscall の往復 (2026-12-14)」)
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int fails;
static char *self; /* posix_spawn で自分を動かす (argv[0]) */
#define CHECK(c, ...)                                                                                                  \
	do {                                                                                                           \
		if (!(c)) {                                                                                            \
			printf("NG: " __VA_ARGS__);                                                                    \
			printf("\n");                                                                                  \
			fails++;                                                                                       \
		}                                                                                                      \
	} while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* 1: たくさんのスレッドを同時に作って終わらせる (取っておくスロットの数 4 を超える) */
static void *work(void *x)
{
	long n = (long)x, s = 0;
	for (int i = 0; i < 50; i++)
		s += syscall(SYS_getppid) + syscall(SYS_gettid);
	return (void *)(n + (s > 0 ? 0 : 1000));
}

static void t_many(void)
{
	for (int r = 0; r < 200; r++) {
		pthread_t t[16];
		int n = 1 + r % 16;
		for (int i = 0; i < n; i++)
			CHECK(pthread_create(&t[i], 0, work, (void *)(long)i) == 0, "create %d/%d", r, i);
		for (int i = 0; i < n; i++) {
			void *v;
			pthread_join(t[i], &v);
			CHECK((long)v == i, "join %d/%d = %ld", r, i, (long)v);
		}
	}
	printf("many: ok\n");
}

/* 2: syscall を出さずに回るスレッドへのシグナル (使い回したスロットで監視スレッドが知らせを取りこぼさないか) */
static volatile sig_atomic_t got;
static volatile int stop;
static void on_usr1(int s) { got = 1; }
static void *spin(void *x)
{
	while (!stop)
		;
	return 0;
}

static void t_signal(void)
{
	signal(SIGUSR1, on_usr1);
	double worst = 0;
	for (int r = 0; r < 60; r++) {
		pthread_t t;
		stop = 0;
		got = 0;
		pthread_create(&t, 0, spin, 0);
		usleep(2000);
		double t0 = now();
		pthread_kill(t, SIGUSR1);
		while (!got && now() - t0 < 3)
			usleep(100);
		double d = now() - t0;
		if (d > worst)
			worst = d;
		CHECK(got, "signal %d: 3 秒で届かない", r);
		stop = 1;
		pthread_join(t, 0);
	}
	printf("signal: ok (いちばん遅い %.1f ms)\n", worst * 1e3);
}

/* 3: 条件変数で待つスレッドを起こし続ける (futex の起こしで ydkd のサーバーを起こす) */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int turn, rounds = 20000;
static void *pingpong(void *x)
{
	long me = (long)x;
	for (int i = 0; i < rounds; i++) {
		pthread_mutex_lock(&mu);
		while (turn != me)
			pthread_cond_wait(&cv, &mu);
		turn = !me;
		syscall(SYS_getppid);
		pthread_cond_signal(&cv);
		pthread_mutex_unlock(&mu);
	}
	return 0;
}

static void t_cond(void)
{
	pthread_t a, b;
	double t0 = now();
	pthread_create(&a, 0, pingpong, (void *)0);
	pthread_create(&b, 0, pingpong, (void *)1);
	pthread_join(a, 0);
	pthread_join(b, 0);
	printf("cond: ok (%.1f µs/回)\n", (now() - t0) / rounds / 2 * 1e6);
}

/* 4: スレッドを作って終わらせた後で fork し、子でもスレッドを作る (子は親が取っておいたスロットを外す) */
static void t_fork(void)
{
	for (int r = 0; r < 20; r++) {
		pthread_t t[6];
		for (int i = 0; i < 6; i++)
			pthread_create(&t[i], 0, work, (void *)(long)i);
		for (int i = 0; i < 6; i++)
			pthread_join(t[i], 0);
		pid_t p = fork();
		if (p == 0) {
			int bad = 0;
			for (int k = 0; k < 10; k++) {
				pthread_t c[6];
				for (int i = 0; i < 6; i++)
					bad |= pthread_create(&c[i], 0, work, (void *)(long)i) != 0;
				for (int i = 0; i < 6; i++) {
					void *v;
					pthread_join(c[i], &v);
					bad |= (long)v != i;
				}
			}
			_exit(bad ? 3 : 0);
		}
		int st;
		CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork %d: 子 0x%x", r, st);
	}
	printf("fork: ok\n");
}

/* 5: いくつものスレッドから同時に posix_spawn (vfork を同じプロセスのスレッドで動かす形と、Windows のスレッドの使い回し) */
static void *spawner(void *x)
{
	long bad = 0;
	for (int i = 0; i < 10; i++) {
		pid_t p;
		char *argv[] = {self, "exit7", 0};
		if (posix_spawn(&p, self, 0, 0, argv, environ) != 0) {
			bad++;
			continue;
		}
		int st;
		if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 7)
			bad++;
	}
	return (void *)bad;
}

static void t_spawn(void)
{
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], 0, spawner, 0);
	for (int i = 0; i < 4; i++) {
		void *v;
		pthread_join(t[i], &v);
		CHECK(v == 0, "spawn: %ld 回失敗", (long)v);
	}
	printf("spawn: ok\n");
}

/* 6: スレッドが終わる直前の CPU 時間が、join の後に getrusage に入っている (exit の要求に載せた CPU 時間) */
static void *burn(void *x)
{
	double t0 = now();
	volatile unsigned long s = 0;
	while (now() - t0 < 0.2)
		s++;
	return 0;
}

static void t_cputime(void)
{
	struct rusage a, b;
	getrusage(RUSAGE_SELF, &a);
	pthread_t t;
	pthread_create(&t, 0, burn, 0);
	pthread_join(t, 0);
	getrusage(RUSAGE_SELF, &b);
	double d = (b.ru_utime.tv_sec - a.ru_utime.tv_sec) + (b.ru_utime.tv_usec - a.ru_utime.tv_usec) / 1e6 +
		   (b.ru_stime.tv_sec - a.ru_stime.tv_sec) + (b.ru_stime.tv_usec - a.ru_stime.tv_usec) / 1e6;
	CHECK(d > 0.1, "cputime: 増えたのは %.3f 秒", d);
	printf("cputime: ok (%.3f 秒)\n", d);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "exit7"))
		return 7;
	self = argv[0];
	setvbuf(stdout, NULL, _IONBF, 0);
	t_many();
	t_signal();
	t_cond();
	t_fork();
	t_spawn();
	t_cputime();
	printf(fails ? "thrstress: NG %d\n" : "thrstress: すべて OK\n", fails);
	return fails != 0;
}
