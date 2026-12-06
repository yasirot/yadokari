/*
 * /dev/dxg を開いたプロセスで、大きな PROT_NONE の予約の中にファイルを MAP_FIXED で写す試験。ld.so は p_align の
 * 大きいライブラリをこの形で写す (予約 → ファイル全体を MAP_FIXED → データのセグメントと bss をその内側に重ねる)。
 * yadokari はこの予約を placeholder にするので (src/runtime/ph.c)、CUDA を初期化した後に cuDNN の 260MB の
 * ライブラリを dlopen すると ENOMEM になっていた (internal/usage.md)。NVIDIA の GPU は要らない。本物の Linux でも同じ結果になる。
 *   phmaptest [ディレクトリ]   (既定 /tmp)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...)                                 \
	do {                                          \
		int ok_ = (c);                        \
		printf("%s ", ok_ ? "ok  " : "NG  "); \
		printf(__VA_ARGS__);                  \
		printf("\n");                         \
		if (!ok_)                             \
			fails++;                      \
	} while (0)

#define MB (1ul << 20)
#define FSZ (8 * MB)
#define RES (300 * MB) /* ph.c の PH_MIN (256MB) より大きく */

static int all_zero(const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

static sigjmp_buf jb;

static void on_segv(int sig)
{
	siglongjmp(jb, 1);
}

/* p に書けたら 1、SIGSEGV なら 0 */
static int writable(volatile char *p)
{
	struct sigaction sa = {.sa_handler = on_segv}, old;
	sigaction(SIGSEGV, &sa, &old);
	int ok = 0;
	if (!sigsetjmp(jb, 1)) {
		*p = 1;
		ok = 1;
	}
	sigaction(SIGSEGV, &old, NULL);
	return ok;
}

int main(int argc, char **argv)
{
	int dxg = open("/dev/dxg", O_RDWR | O_CLOEXEC);
	printf("/dev/dxg: %s\n", dxg >= 0 ? "開いた" : strerror(errno));

	char path[256];
	snprintf(path, sizeof path, "%s/phmaptest.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	char *buf = malloc(FSZ);
	for (size_t i = 0; i < FSZ; i++)
		buf[i] = (char)(i * 7 + i / 4096);
	CHECK(write(fd, buf, FSZ) == (ssize_t)FSZ, "8MB のファイルを作る");

	char *res = mmap(NULL, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(res != MAP_FAILED, "300MB を PROT_NONE で予約する");
	char *base = (char *)(((uintptr_t)res + 2 * MB - 1) & ~(2 * MB - 1));

	char *p = mmap(base, FSZ, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0);
	CHECK(p == base, "予約の中にファイルを MAP_FIXED で写す (%s)", p == MAP_FAILED ? strerror(errno) : "番地は希望どおり");
	if (p != base)
		return 1;
	CHECK(!memcmp(p, buf, FSZ), "写した中身がファイルと同じ");
	CHECK(base == res || munmap(res, base - res) == 0, "前の余りを munmap する");

	CHECK(mprotect(base + 2 * MB, MB, PROT_NONE) == 0, "写像の内側の一部を mprotect で PROT_NONE にする");
	char *d = mmap(base + 4 * MB, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 6 * MB);
	CHECK(d == base + 4 * MB, "写像の内側に別の位置のファイルを重ねる (データのセグメント。%s)",
	      d == MAP_FAILED ? strerror(errno) : "番地は希望どおり");
	if (d == base + 4 * MB) {
		CHECK(!memcmp(d, buf + 6 * MB, MB), "重ねた中身がファイルの 6MB からのもの");
		d[0] = 'x';
		char c;
		CHECK(pread(fd, &c, 1, 6 * MB) == 1 && c == buf[6 * MB], "重ねた写像への書き込みはファイルに届かない");
	}
	char *b = mmap(base + 5 * MB, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
	CHECK(b == base + 5 * MB && all_zero(b, MB), "写像の内側に匿名のメモリを重ねる (bss)");
	if (b == base + 5 * MB)
		memset(b, 1, MB);
	CHECK(!memcmp(base, buf, 2 * MB) && !memcmp(base + 6 * MB, buf + 6 * MB, 2 * MB), "重ねていない所はファイルのまま");

	CHECK(munmap(base, FSZ) == 0, "写像を munmap する");
	p = mmap(base, FSZ, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
	CHECK(p == base && !memcmp(p, buf, FSZ), "外した所にもう一度ファイルを写す");
	CHECK(munmap(base, FSZ) == 0, "もう一度 munmap する");

	/* 大きな写像の内側に 64MB の匿名のメモリを重ねてから外し、PROT_NONE で写し直す。触ると SIGSEGV のはず */
	p = mmap(base, 100 * MB, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
	CHECK(p == base, "予約の中にファイルを 100MB で写す");
	char *big = mmap(base + 16 * MB, 64 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
	CHECK(big == base + 16 * MB, "その内側に 64MB の匿名のメモリを重ねる");
	if (big == base + 16 * MB) {
		big[0] = 1;
		big[64 * MB - 1] = 1;
		CHECK(big[32 * MB] == 0 && !memcmp(base, buf, FSZ), "重ねたメモリは 0 で、前のファイルはそのまま");
	}
	CHECK(munmap(base, 100 * MB) == 0, "100MB を munmap する");
	char *none = mmap(base, 100 * MB, PROT_NONE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
	CHECK(none == base, "同じ所を PROT_NONE で写し直す");
	if (none == base)
		CHECK(!writable(base + 32 * MB), "PROT_NONE に書くと SIGSEGV");
	CHECK(munmap(res, RES) == 0, "予約の全体を munmap する");

	unlink(path);
	printf("%s (NG %d)\n", fails ? "NG" : "ok", fails);
	return fails != 0;
}
