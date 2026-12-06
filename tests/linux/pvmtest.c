/*
 * process_vm_readv / process_vm_writev を自分のプロセスに (Android の ART の SafeCopy と同じ使い方)。
 * ydk では自分のプロセスだけを扱う (src/runtime/sys.c の do_process_vm)
 *   gcc -O2 -o pvmtest tests/linux/pvmtest.c && ./pvmtest
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fails += !ok;
}

int main(void)
{
	pid_t me = getpid();
	char src[64], dst[64];
	for (int i = 0; i < 64; i++)
		src[i] = (char)i;
	memset(dst, 0, sizeof dst);
	struct iovec l = {dst, 16}, r = {src + 8, 16};
	ssize_t n = process_vm_readv(me, &l, 1, &r, 1, 0);
	check(n == 16 && dst[0] == 8 && dst[15] == 23, "readv: 自分のメモリを読む");

	/* 分け方の違う iovec (ローカル 3 つ、リモート 2 つ) */
	memset(dst, 0, sizeof dst);
	struct iovec l3[3] = {{dst, 5}, {dst + 10, 0}, {dst + 20, 11}}, r2[2] = {{src, 7}, {src + 30, 9}};
	n = process_vm_readv(me, l3, 3, r2, 2, 0);
	check(n == 16 && dst[0] == 0 && dst[4] == 4 && dst[20] == 5 && dst[21] == 6 && dst[22] == 30 && dst[30] == 38,
	      "readv: 長さの違う iovec を順に詰める");

	char buf[8] = "abcdefg";
	struct iovec wl = {buf, 4}, wr = {dst + 40, 4};
	n = process_vm_writev(me, &wl, 1, &wr, 1, 0);
	check(n == 4 && !memcmp(dst + 40, "abcd", 4), "writev: 自分のメモリに書く");

	/* 読めない所 (ART の SafeCopy は -1 なら 0 にして、偽の ArtMethod を捨てる) */
	char *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct iovec bad = {none, 8};
	errno = 0;
	n = process_vm_readv(me, &l, 1, &bad, 1, 0);
	check(n == -1 && errno == EFAULT, "readv: 読めない所は EFAULT");
	struct iovec nul = {(void *)0x10, 8};
	errno = 0;
	n = process_vm_readv(me, &l, 1, &nul, 1, 0);
	check(n == -1 && errno == EFAULT, "readv: 0 に近い番地は EFAULT");

	/* 途中で読めなくなれば、それまでの長さ */
	struct iovec r3[2] = {{src, 8}, {none, 8}};
	l.iov_len = 16;
	n = process_vm_readv(me, &l, 1, r3, 2, 0);
	check(n == 8, "readv: 2 つ目の iovec が読めなければ 1 つ目の長さ");

	errno = 0;
	n = process_vm_readv(me, &l, 1, &r, 1, 1);
	check(n == -1 && errno == EINVAL, "flags が 0 でなければ EINVAL");
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
