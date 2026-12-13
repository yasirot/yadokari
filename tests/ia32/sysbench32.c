/* syscall の 1 回の重さ (i386): getppid と clock_gettime を 20 万回ずつ */
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void)
{
	int n = 200000;
	double t0 = now();
	for (int i = 0; i < n; i++) getppid();
	double t1 = now();
	struct timespec ts;
	for (int i = 0; i < n; i++) clock_gettime(CLOCK_MONOTONIC, &ts);
	double t2 = now();
	for (int i = 0; i < 20000; i++) syscall(SYS_getppid);
	double t3 = now();
	printf("getppid %.0f ns, clock_gettime %.0f ns, syscall(getppid) %.0f ns\n", (t1 - t0) / n * 1e9, (t2 - t1) / n * 1e9, (t3 - t2) / 20000 * 1e9);
	return 0;
}