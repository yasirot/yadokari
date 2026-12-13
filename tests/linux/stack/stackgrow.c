/*
 * スタックの伸び方の試験 (yadokari の syscall のたびに伸ばすスタック。src/runtime/sys.c の mem_stack_lazy)。
 * WSL2 と同じ結果になること。
 *   stackgrow deep-thread   スレッド (8MB のスタック) で syscall を挟まずに 6MB まで再帰する (1KB ずつ、push で伸びる)
 *   deep-main               最初のスレッドで同じ
 *   deep-fork               fork した子の最初のスレッドで同じ
 *   bigframe <KB>           syscall の直後に、KB の大きさのフレームの一番下に先に書く (スタックの先へ一気に飛ぶ)
 *   many <n>                n 本のスレッドを作って止めておき、/proc/self/status を出す (コミットを外から測る)
 *   churn <n>               スレッドを作って join するのを n 回 (速さ)
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile long sink;

static long __attribute__((noinline)) rec(long n)
{
	volatile char buf[1000];
	buf[0] = (char)n;
	buf[999] = (char)n;
	if (n == 0)
		return buf[0];
	return rec(n - 1) + buf[999];
}

static void *deep(void *arg)
{
	long n = (long)arg;
	sink = rec(n);
	return NULL;
}

static void __attribute__((noinline)) big(long kb)
{
	char *p = __builtin_alloca(kb << 10);
	p[0] = 1; /* 一番下 (rsp の近く) に先に書く */
	p[(kb << 10) - 1] = 2;
	sink = p[0] + p[(kb << 10) - 1];
}

static void *idle(void *arg)
{
	(void)arg;
	pause();
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *t = argc > 1 ? argv[1] : "deep-thread";
	long depth = 6 * 1024; /* 6MB ほど */
	if (!strcmp(t, "deep-thread")) {
		pthread_t th;
		pthread_attr_t a;
		pthread_attr_init(&a);
		pthread_attr_setstacksize(&a, 8 << 20);
		pthread_create(&th, &a, deep, (void *)depth);
		pthread_join(th, NULL);
	} else if (!strcmp(t, "deep-main")) {
		deep((void *)depth);
	} else if (!strcmp(t, "deep-fork")) {
		pid_t c = fork();
		if (c == 0) {
			deep((void *)depth);
			_exit(0);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) {
			printf("deep-fork: 子が %s %d\n", WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
			return 1;
		}
	} else if (!strcmp(t, "bigframe")) {
		long kb = argc > 2 ? atol(argv[2]) : 512;
		getpid(); /* syscall の直後 */
		big(kb);
	} else if (!strcmp(t, "churn")) {
		int n = argc > 2 ? atoi(argv[2]) : 2000;
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		for (int i = 0; i < n; i++) {
			pthread_t th;
			pthread_create(&th, NULL, deep, (void *)0);
			pthread_join(th, NULL);
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
		printf("churn: %d 回 %.1f µs/回\n", n, ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1e3 / n);
	} else if (!strcmp(t, "many")) {
		int n = argc > 2 ? atoi(argv[2]) : 200;
		for (int i = 0; i < n; i++) {
			pthread_t th;
			pthread_create(&th, NULL, idle, NULL);
		}
		sleep(1);
		printf("pid %d\n", getpid());
		sleep(argc > 3 ? atoi(argv[3]) : 30);
		return 0;
	}
	printf("%s: ok\n", t);
	return 0;
}
