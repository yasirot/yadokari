/*
 * loop デバイス (CONFIG_BLK_DEV_LOOP): /dev/loop-control で空きを取り、ファイルをつないで読み書きする。ydkproc が中継する
 * ioctl (marshal.c) と、古い struct loop_info の変換 (sys.c。x86_64 と asm-generic で形が違う) を確かめる。
 * 引数はつなぐファイルを置くディレクトリ (既定は /tmp。hostfs の /mnt/c/... も試せる)。root でないか
 * /dev/loop-control が無ければ SKIP。本物の Linux でも同じ結果になる。
 *   gcc -O2 -o looptest tests/linux/looptest.c
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define FILE_SIZE (1024 * 1024)

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

/* 位置で決まる模様。512、1024、4096 バイトずらすと違うものになる */
static unsigned char pat(long off, int salt)
{
	return (unsigned char)(off * 7 + (off >> 8) * 13 + salt);
}

/* ファイルの off から n バイトが模様と同じか */

static int same(int fd, long off, long n, int salt)
{
	unsigned char b[4096];
	for (long done = 0; done < n;) {
		long k = n - done < (long)sizeof b ? n - done : (long)sizeof b;
		if (pread(fd, b, k, off + done) != k)
			return 0;
		for (long i = 0; i < k; i++)
			if (b[i] != pat(off + done + i, salt))
				return 0;
		done += k;
	}
	return 1;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	int ctl = open("/dev/loop-control", O_RDWR);
	if (ctl < 0) {
		printf("SKIP /dev/loop-control を開けない (%s。root と CONFIG_BLK_DEV_LOOP が要る)\n", strerror(errno));
		return 0;
	}
	char path[512];
	snprintf(path, sizeof path, "%s/looptest-%d.img", dir, getpid());
	int ffd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	check(ffd >= 0, "つなぐファイルを作る");
	if (ffd < 0)
		return 1;
	unsigned char *buf = malloc(FILE_SIZE);
	for (long i = 0; i < FILE_SIZE; i++)
		buf[i] = pat(i, 0);
	check(write(ffd, buf, FILE_SIZE) == FILE_SIZE, "ファイルに模様を書く");

	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	check(n >= 0, "LOOP_CTL_GET_FREE で空きの番号を取る");
	char dev[32];
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	int lfd = open(dev, O_RDWR);
	check(lfd >= 0, "/dev/loopN を開く");
	if (n < 0 || lfd < 0)
		return 1;

	/* LOOP_CONFIGURE: 512 バイト先から */
	struct loop_config cfg = {0};
	cfg.fd = ffd;
	cfg.info.lo_offset = 512;
	strcpy((char *)cfg.info.lo_file_name, "looptest");
	check(ioctl(lfd, LOOP_CONFIGURE, &cfg) == 0, "LOOP_CONFIGURE (lo_offset 512)");
	uint64_t sz = 0;
	check(ioctl(lfd, BLKGETSIZE64, &sz) == 0 && sz == FILE_SIZE - 512, "BLKGETSIZE64 がファイルの大きさ - 512");
	/* 0 から読んだものはファイルの 512 から */
	unsigned char b[4096];
	int ok = pread(lfd, b, sizeof b, 0) == sizeof b;
	for (int i = 0; ok && i < (int)sizeof b; i++)
		ok = b[i] == pat(512 + i, 0);
	check(ok, "loop から読むとファイルの 512 バイト目から");

	struct loop_info64 i64;
	memset(&i64, 0xff, sizeof i64);
	ok = ioctl(lfd, LOOP_GET_STATUS64, &i64) == 0;
	check(ok && i64.lo_offset == 512 && i64.lo_number == (uint32_t)n &&
		      !strcmp((char *)i64.lo_file_name, "looptest"),
	      "LOOP_GET_STATUS64 (lo_offset、lo_number、lo_file_name)");

	/* 古い struct loop_info (x86_64 の形。lo_device は 8 バイト) */
	struct loop_info old;
	memset(&old, 0xff, sizeof old);
	ok = ioctl(lfd, LOOP_GET_STATUS, &old) == 0;
	check(ok && old.lo_offset == 512 && old.lo_number == n && old.lo_inode == i64.lo_inode &&
		      old.lo_device == i64.lo_device && !strcmp(old.lo_name, "looptest") && old.reserved[0] == 0,
	      "LOOP_GET_STATUS (古い struct loop_info。lo_offset、lo_number、lo_inode、lo_device、lo_name)");
	errno = 0;
	check(ioctl(lfd, LOOP_GET_STATUS, NULL) < 0 && errno == EINVAL, "LOOP_GET_STATUS の NULL は EINVAL");
	old.lo_offset = 4096;
	strcpy(old.lo_name, "old-name");
	check(ioctl(lfd, LOOP_SET_STATUS, &old) == 0, "LOOP_SET_STATUS (古い形で lo_offset を 4096 に)");
	memset(&i64, 0, sizeof i64);
	ok = ioctl(lfd, LOOP_GET_STATUS64, &i64) == 0;
	check(ok && i64.lo_offset == 4096 && !strcmp((char *)i64.lo_file_name, "old-name") && i64.lo_sizelimit == 0,
	      "LOOP_SET_STATUS の値が LOOP_GET_STATUS64 で見える");
	check(ioctl(lfd, BLKGETSIZE64, &sz) == 0 && sz == FILE_SIZE - 4096, "BLKGETSIZE64 が新しい offset に合う");
	ok = pread(lfd, b, sizeof b, 0) == sizeof b;
	for (int i = 0; ok && i < (int)sizeof b; i++)
		ok = b[i] == pat(4096 + i, 0);
	check(ok, "loop から読むとファイルの 4096 バイト目から");

	/* loop に書いて、ファイルから読む */
	for (int i = 0; i < (int)sizeof b; i++)
		b[i] = pat(4096 + 8192 + i, 5);
	ok = pwrite(lfd, b, sizeof b, 8192) == sizeof b && fsync(lfd) == 0;
	check(ok && same(ffd, 4096 + 8192, sizeof b, 5) && same(ffd, 4096, 8192, 0),
	      "loop に書くと、ファイルのその位置だけ変わる");

	check(ioctl(lfd, LOOP_CLR_FD) == 0, "LOOP_CLR_FD");
	errno = 0;
	check(ioctl(lfd, LOOP_GET_STATUS64, &i64) < 0 && errno == ENXIO, "外した後の LOOP_GET_STATUS64 は ENXIO");

	/* 6.12 の LOOP_CLR_FD は外す印を付けるだけで、最後に閉じたときに外れる (それまでは Lo_rundown で EBUSY)。
	 * 閉じて開き直し、古い LOOP_SET_FD で付け直して、LOOP_SET_STATUS64 で offset を決める */
	close(lfd);
	lfd = open(dev, O_RDWR);
	errno = 0;
	ok = lfd >= 0 && ioctl(lfd, LOOP_SET_FD, ffd) == 0;
	if (!ok)
		printf("     (%s)\n", strerror(errno));
	check(ok, "閉じて開き直し、LOOP_SET_FD");
	memset(&i64, 0, sizeof i64);
	i64.lo_offset = 1024;
	check(ok && ioctl(lfd, LOOP_SET_STATUS64, &i64) == 0 && ioctl(lfd, BLKGETSIZE64, &sz) == 0 &&
		      sz == FILE_SIZE - 1024,
	      "LOOP_SET_STATUS64 (lo_offset 1024) と BLKGETSIZE64");
	check(ioctl(lfd, LOOP_SET_BLOCK_SIZE, 4096) == 0, "LOOP_SET_BLOCK_SIZE 4096");
	int bs = 0;
	check(ioctl(lfd, BLKSSZGET, &bs) == 0 && bs == 4096, "BLKSSZGET が 4096");
	check(ioctl(lfd, LOOP_CLR_FD) == 0, "LOOP_CLR_FD (2 回目)");
	close(lfd);

	/* LOOP_CTL_ADD / LOOP_CTL_REMOVE (番号は起動時の 8 個より後) */
	int add = ioctl(ctl, LOOP_CTL_ADD, 200);
	check(add == 200 || (add < 0 && errno == EEXIST), "LOOP_CTL_ADD 200");
	check(ioctl(ctl, LOOP_CTL_REMOVE, 200) == 0, "LOOP_CTL_REMOVE 200");

	close(ctl);
	close(ffd);
	unlink(path);
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
