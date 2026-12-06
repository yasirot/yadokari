/* 大きな読み込みの内訳 (2): キャッシュに入る 32MB のファイルの pread と、カーネルの中だけの sendfile (→ /dev/null) */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sendfile.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	const char *file = argc > 1 ? argv[1] : "/root/rw32";
	size_t sizes[] = {4096, 16 << 10, 64 << 10, 256 << 10, 1 << 20};
	char *a = aligned_alloc(4096, 1 << 20);
	memset(a, 1, 1 << 20);
	int f = open(file, O_RDONLY), nul = open("/dev/null", O_WRONLY), z = open("/dev/zero", O_RDONLY);
	if (f < 0 || nul < 0) {
		perror("open");
		return 1;
	}
	off_t fsz = lseek(f, 0, SEEK_END);
	for (off_t o = 0; o < fsz; o += 1 << 20)
		pread(f, a, 1 << 20, o);
	for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
		size_t n = sizes[k];
		int it = (int)((256u << 20) / n);
		if (it > 50000)
			it = 50000;
		double t0 = now();
		for (int i = 0; i < it; i++) {
			off_t off = ((off_t)i * n) % (fsz - n) & ~4095L;
			if (pread(f, a, n, off) != (ssize_t)n)
				return 4;
		}
		double t1 = now();
		for (int i = 0; i < it; i++) {
			off_t off = ((off_t)i * n) % (fsz - n) & ~4095L;
			if (sendfile(nul, f, &off, n) != (ssize_t)n)
				return 5;
		}
		double t2 = now();
		struct iovec v[16];
		for (int j = 0; j < 16; j++) {
			v[j].iov_base = a + j * (n / 16);
			v[j].iov_len = n / 16;
		}
		for (int i = 0; i < it; i++)
			if (n >= 16 * 4096 && readv(z, v, 16) != (ssize_t)n)
				return 6;
		double t3 = now();
		printf("%5zuKB: pread %7.2fus  sendfile->null %7.2fus  readv zero(16) %7.2fus\n", n >> 10,
		       (t1 - t0) / it * 1e6, (t2 - t1) / it * 1e6, n >= 16 * 4096 ? (t3 - t2) / it * 1e6 : 0.0);
	}
	return 0;
}
