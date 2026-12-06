#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void)
{
	size_t sizes[] = {4096, 64 << 10, 256 << 10, 1 << 20};
	char *a = aligned_alloc(4096, 1 << 20);
	memset(a, 7, 1 << 20);
	int f = open("/root/rw16w", O_RDWR | O_CREAT, 0644);
	for (off_t o = 0; o < (16 << 20); o += 1 << 20) pwrite(f, a, 1 << 20, o);
	for (size_t k = 0; k < 4; k++) {
		size_t n = sizes[k]; int it = (int)((256u << 20) / n); if (it > 50000) it = 50000;
		double t0 = now();
		for (int i = 0; i < it; i++) { off_t off = ((off_t)i * n) % ((16 << 20) - n) & ~4095L; if (pwrite(f, a, n, off) != (ssize_t)n) return 4; }
		double t1 = now();
		printf("%5zuKB: pwrite (cached, 16MB file) %7.2fus\n", n >> 10, (t1 - t0) / it * 1e6);
	}
	close(f); unlink("/root/rw16w");
	return 0;
}