/*
 * pthread_create + pthread_join の 1 回ずつの時間の分布 (internal/perf.md)。thrtime [回数]
 * 比べる環境の中でビルドする: gcc -O2 -pthread -o thrtime thrtime.c
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void *nop(void *x) { return x; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 2000;
	double *v = malloc(n * sizeof *v), sum = 0;
	for (int i = 0; i < n; i++) {
		double t0 = now();
		pthread_t t;
		pthread_create(&t, 0, nop, 0);
		pthread_join(t, 0);
		v[i] = (now() - t0) * 1e6;
		sum += v[i];
	}
	qsort(v, n, sizeof *v, cmp);
	printf("pthread create+join %d 回: 平均 %.0f  最小 %.0f  10%% %.0f  中央 %.0f  90%% %.0f  99%% %.0f  最大 %.0f µs\n", n,
	       sum / n, v[0], v[n / 10], v[n / 2], v[n * 9 / 10], v[n * 99 / 100], v[n - 1]);
	return 0;
}
