/* 2 つのプロセスのパイプの往復と、N プロセスの getppid の合計: pipebench [往復の回数] */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void multi(int np, long n)
{
	int p[2];
	pipe(p);
	double t0 = now();
	for (int i = 0; i < np; i++) {
		if (fork() == 0) {
			for (long j = 0; j < n; j++)
				syscall(SYS_getppid);
			_exit(0);
		}
	}
	for (int i = 0; i < np; i++)
		wait(0);
	double dt = now() - t0;
	printf("getppid %2d プロセス          %8.1f 万回/秒\n", np, np * n / dt / 1e4);
}

int main(int argc, char **argv)
{
	long n = argc > 1 ? atol(argv[1]) : 100000;
	int a[2], b[2];
	char c = 0;
	pipe(a);
	pipe(b);
	pid_t pid = fork();
	if (pid == 0) {
		close(a[1]);
		close(b[0]);
		for (;;) {
			if (read(a[0], &c, 1) != 1)
				_exit(0);
			write(b[1], &c, 1);
		}
	}
	for (long i = 0; i < n / 10; i++) {
		write(a[1], &c, 1);
		read(b[0], &c, 1);
	}
	double t0 = now();
	for (long i = 0; i < n; i++) {
		write(a[1], &c, 1);
		read(b[0], &c, 1);
	}
	double t1 = now();
	printf("パイプ 1 組の往復             %8.3f µs/回\n", (t1 - t0) / n * 1e6);
	close(a[1]);
	waitpid(pid, 0, 0);
	multi(4, 200000);
	multi(16, 50000);
	return 0;
}
