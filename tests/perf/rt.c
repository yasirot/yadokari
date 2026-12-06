/*
 * syscall とパイプの往復 (internal/perf.md)。rt [項目...]
 *   one: getppid を 1 プロセスで 5 万回ずつ 12 回 (そのプロセスの自発 / 非自発の切り替えの数も) /
 *   procs: 4、16、32 プロセスが 1 秒 getppid を回した合計 / pipe1: パイプ 1 組の往復 / pipes: 32 組が 1 秒往復した合計
 * 比べる環境の中でビルドする: gcc -O2 -o rt rt.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void sw(long *v, long *nv)
{
	char line[256];
	FILE *f = fopen("/proc/self/status", "r");
	*v = *nv = 0;
	while (f && fgets(line, sizeof line, f)) {
		sscanf(line, "voluntary_ctxt_switches: %ld", v);
		sscanf(line, "nonvoluntary_ctxt_switches: %ld", nv);
	}
	if (f)
		fclose(f);
}

static void one(void)
{
	for (int k = 0; k < 12; k++) {
		long n = 50000, v0, n0, v1, n1;
		sw(&v0, &n0);
		double t0 = now();
		for (long i = 0; i < n; i++)
			syscall(SYS_getppid);
		double t = now() - t0;
		sw(&v1, &n1);
		printf("getppid 1 プロセス        %8.3f µs/回  切り替え 自発 %ld 非自発 %ld\n", t / n * 1e6, v1 - v0, n1 - n0);
	}
}

static void procs(int np)
{
	long *cnt = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset(cnt, 0, 4096);
	for (int i = 0; i < np; i++) {
		if (!fork()) {
			double t0 = now();
			long c = 0;
			while (now() - t0 < 1.0) {
				for (int j = 0; j < 100; j++)
					syscall(SYS_getppid);
				c += 100;
			}
			cnt[i] = c;
			_exit(0);
		}
	}
	while (wait(0) > 0)
		;
	long s = 0;
	for (int i = 0; i < np; i++)
		s += cnt[i];
	printf("getppid %2d プロセス合計    %8.1f 万回/秒\n", np, s / 1e4);
	munmap(cnt, 4096);
}

static long pingpong(double secs, int lat)
{
	int a[2], b[2];
	if (pipe(a) || pipe(b))
		return -1;
	pid_t p = fork();
	char c = 0;
	if (!p) {
		close(a[1]);
		close(b[0]);
		while (read(a[0], &c, 1) == 1)
			write(b[1], &c, 1);
		_exit(0);
	}
	close(a[0]);
	close(b[1]);
	long n = 0;
	double t0 = now();
	while (now() - t0 < secs) {
		write(a[1], &c, 1);
		read(b[0], &c, 1);
		n++;
	}
	double t = now() - t0;
	close(a[1]);
	close(b[0]);
	waitpid(p, 0, 0);
	if (lat)
		printf("パイプ 1 組の往復          %8.1f µs\n", t / n * 1e6);
	return n;
}

static void pipes(int np)
{
	long *cnt = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset(cnt, 0, 4096);
	for (int i = 0; i < np; i++)
		if (!fork()) {
			cnt[i] = pingpong(1.0, 0);
			_exit(0);
		}
	while (wait(0) > 0)
		;
	long s = 0;
	for (int i = 0; i < np; i++)
		s += cnt[i];
	printf("パイプ %2d 組の合計         %8.1f 万往復/秒\n", np, s / 1e4);
	munmap(cnt, 4096);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, 0, _IOLBF, 0);
	int all = argc < 2;
	for (int i = 1; i <= argc; i++) {
		const char *a = i < argc ? argv[i] : "";
		if (all || !strcmp(a, "one"))
			one();
		if (all || !strcmp(a, "procs")) {
			procs(4);
			procs(16);
			procs(32);
		}
		if (all || !strcmp(a, "pipe1"))
			pingpong(1.0, 1);
		if (all || !strcmp(a, "pipes"))
			pipes(32);
		if (all)
			break;
	}
	return 0;
}
