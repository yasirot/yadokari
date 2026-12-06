/* syscall の往復の内訳を見る小さな測り: scbench [回数] */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/syscall.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

#define BENCH(name, expr)                                                                                            \
	do {                                                                                                         \
		for (long i = 0; i < n / 10; i++)                                                                    \
			expr;                                                                                        \
		double t0 = now();                                                                                   \
		for (long i = 0; i < n; i++)                                                                         \
			expr;                                                                                        \
		double t1 = now();                                                                                   \
		printf("%-28s %8.3f µs/回\n", name, (t1 - t0) / n * 1e6);                                              \
	} while (0)

int main(int argc, char **argv)
{
	long n = argc > 1 ? atol(argv[1]) : 1000000;
	int z = open("/dev/zero", O_RDONLY), nul = open("/dev/null", O_WRONLY);
	char b[64];
	BENCH("getpid (raw syscall)", syscall(SYS_getpid));
	BENCH("getppid", syscall(SYS_getppid));
	BENCH("getuid", syscall(SYS_getuid));
	BENCH("umask(022)", syscall(SYS_umask, 022));
	BENCH("read /dev/zero 1B", syscall(SYS_read, z, b, 1));
	BENCH("write /dev/null 1B", syscall(SYS_write, nul, b, 1));
	BENCH("lseek /dev/zero", syscall(SYS_lseek, z, 0, SEEK_SET));
	BENCH("fcntl F_GETFD", syscall(SYS_fcntl, z, F_GETFD));
	BENCH("bad syscall (ENOSYS)", syscall(1000));
	return 0;
}
