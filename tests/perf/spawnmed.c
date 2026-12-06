#define _GNU_SOURCE
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv)
{
	int n = atoi(argv[1]); int gap = atoi(getenv("GAP") ? getenv("GAP") : "0");
	double *t = malloc(n * sizeof *t);
	for (int i = 0; i < n + 3; i++) {
		pid_t p;
		double t0 = now();
		if (posix_spawn(&p, argv[2], NULL, NULL, argv + 2, environ)) return 1;
		int st;
		waitpid(p, &st, 0);
		if (i >= 3) t[i - 3] = now() - t0; if (gap) usleep(gap);
	}
	qsort(t, n, sizeof *t, cmp);
	printf("gap=%5dus %-28s median %6.0fus  p10 %6.0fus  p90 %6.0fus\n", gap, argv[2], t[n / 2] * 1e6, t[n / 10] * 1e6, t[n * 9 / 10] * 1e6);
	return 0;
}