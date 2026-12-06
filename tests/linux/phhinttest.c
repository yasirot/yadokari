/*
 * /dev/dxg を開いたプロセスで、大きな PROT_NONE の予約の番地を munmap の後に希望として使い直せるか、
 * /proc/self/maps に ---p で載るかの試験。libcuda は maps から空いている番地を探し、MAP_FIXED なしの mmap の
 * 希望にする。cuMemAddressFree で外した番地も次の予約の希望にする。希望が外れると GPU の仮想アドレス
 * (1TB より下) に置けず、cuMemAddressReserve やメモリプールが CUDA_ERROR_OUT_OF_MEMORY になっていた
 * (internal/usage.md、src/runtime/ph.c)。NVIDIA の GPU は要らない。本物の Linux でも同じ結果になる。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
#define GB (1ul << 30)

/* [lo, hi) が maps の行でどう覆われているか: 1 全部 ---p、0 どの行とも重ならない、-1 それ以外 */
static int maps_cover(uintptr_t lo, uintptr_t hi)
{
	FILE *f = fopen("/proc/self/maps", "r");
	if (!f)
		return -2;
	char line[512];
	uintptr_t at = lo;
	int any = 0, other = 0;
	while (fgets(line, sizeof line, f)) {
		unsigned long s, e;
		char pr[8];
		if (sscanf(line, "%lx-%lx %7s", &s, &e, pr) != 3 || e <= lo || s >= hi)
			continue;
		any = 1;
		if (strcmp(pr, "---p"))
			other = 1;
		if (s <= at && e > at)
			at = e;
	}
	fclose(f);
	if (!any)
		return 0;
	return !other && at >= hi ? 1 : -1;
}

static char *reserve(void *hint, size_t len)
{
	return mmap(hint, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
}

int main(void)
{
	int dxg = open("/dev/dxg", O_RDWR | O_CLOEXEC);
	printf("/dev/dxg: %s\n", dxg >= 0 ? "開いた" : strerror(errno));

	char *r = reserve(NULL, 2 * GB);
	CHECK(r != MAP_FAILED, "2GB を PROT_NONE で予約する");
	if (r == MAP_FAILED)
		return 1;
	CHECK(maps_cover((uintptr_t)r, (uintptr_t)r + 2 * GB) == 1, "予約が maps に ---p で載る");

	CHECK(munmap(r + GB, GB) == 0, "後ろの 1GB を munmap する");
	CHECK(maps_cover((uintptr_t)r, (uintptr_t)r + GB) == 1, "残りの前の 1GB は maps に載ったまま");
	char *p = reserve(r + GB, GB);
	CHECK(p == r + GB, "外した後ろの 1GB を希望して予約し直す (%p、希望 %p)", (void *)p, (void *)(r + GB));
	if (p != MAP_FAILED && p != r + GB)
		munmap(p, GB);

	CHECK(munmap(r, 2 * GB) == 0, "2GB の全体を munmap する");
	CHECK(maps_cover((uintptr_t)r, (uintptr_t)r + 2 * GB) == 0, "外した 2GB は maps に無い");
	p = reserve(r, 2 * GB);
	CHECK(p == r, "外した 2GB を希望して予約し直す (%p、希望 %p)", (void *)p, (void *)r);

	/* cuMemAddressReserve と cuMemAddressFree の繰り返し */
	int same = p == r;
	for (int i = 0; i < 3 && p == r; i++) {
		if (munmap(r, 2 * GB)) {
			same = 0;
			break;
		}
		p = reserve(r, 2 * GB);
		same &= p == r;
	}
	CHECK(same, "予約と munmap を 3 回繰り返しても同じ番地に置ける");
	if (p != r && p != MAP_FAILED) {
		munmap(p, 2 * GB);
		p = MAP_FAILED;
	}

	/* 予約の内側の穴に MAP_FIXED で置き直す (ROCm の形) */
	if (p == r) {
		CHECK(munmap(r + 256 * MB, 64 * MB) == 0, "内側の 64MB を munmap する");
		char *a = mmap(r + 256 * MB, 64 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
		CHECK(a == r + 256 * MB, "その穴に MAP_FIXED で読み書きできるメモリを置く");
		if (a == r + 256 * MB) {
			memset(a, 7, 64 * MB);
			CHECK(a[64 * MB - 1] == 7, "置いたメモリに書ける");
		}
		CHECK(munmap(r, 2 * GB) == 0, "全体を munmap する");
		p = reserve(r, 2 * GB);
		CHECK(p == r, "内側に置いて外した後も、全体を希望して予約し直せる");
	}

	/* 予約の中に共有の写像 (CUDA と ROCm の形) を置いてから、全体を munmap する */
	if (p == r) {
		char *s = mmap(r + 2 * MB, 2 * MB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
		CHECK(s == r + 2 * MB, "予約の中に MAP_SHARED を MAP_FIXED で置く");
		if (s == r + 2 * MB) {
			s[0] = 1;
			s[2 * MB - 1] = 2;
		}
		CHECK(munmap(r, 2 * GB) == 0, "共有の写像ごと全体を munmap する");
		CHECK(maps_cover((uintptr_t)r, (uintptr_t)r + 2 * GB) == 0, "外した 2GB は maps に無い");
		p = reserve(r, 2 * GB);
		CHECK(p == r, "共有の写像を置いて外した後も、全体を希望して予約し直せる");
	}
	if (p != MAP_FAILED)
		munmap(p, 2 * GB);

	printf("%s (NG %d)\n", fails ? "NG" : "ok", fails);
	return fails != 0;
}
