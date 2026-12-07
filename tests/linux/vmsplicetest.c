/*
 * vmsplice でパイプに入れたユーザーのメモリを、読み出す前に書き換えたら、読み出した側に新しい中身が見えるか。Linux の
 * vmsplice (SPLICE_F_GIFT なし) はページを参照のまま入れるので見える。libfuse は READ の返事の頭を vmsplice で入れ、
 * ファイルの中身を splice で足し、ファイルが短ければ頭の長さを書き直してから、パイプを /dev/fuse に splice する
 * (fuse-overlayfs。古い長さのままだと /dev/fuse が EINVAL を返し、READ に返事が返らない)。
 *   gcc -O2 -o vmsplicetest tests/linux/vmsplicetest.c
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static ssize_t vms(int fd, void *p, size_t n)
{
	struct iovec v = {p, n};
	return vmsplice(fd, &v, 1, 0);
}

int main(void)
{
	int p[2];
	char out[64];
	/* ページに揃えた置き場 (libfuse の頭はスタックにあるが、どこでも同じはず) */
	char *buf = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	/* 1. 入れてから書き換えて read */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	memcpy(buf, "AAAAAAAA", 8);
	check(vms(p[1], buf, 8) == 8, "vmsplice 8 バイト");
	memcpy(buf, "BBBB", 4);
	memset(out, 0, sizeof out);
	check(read(p[0], out, sizeof out) == 8 && !memcmp(out, "BBBBAAAA", 8), "書き換えが read に見える");
	close(p[0]);
	close(p[1]);

	/* 2. 一部を読んでから、残りを書き換える */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	memcpy(buf, "0123456789", 10);
	vms(p[1], buf, 10);
	memset(out, 0, sizeof out);
	check(read(p[0], out, 4) == 4 && !memcmp(out, "0123", 4), "先の 4 バイト");
	memcpy(buf, "xxxxxxxxxx", 10);
	memset(out, 0, sizeof out);
	check(read(p[0], out, sizeof out) == 6 && !memcmp(out, "xxxxxx", 6), "読んだ後の書き換えは残りにだけ見える");
	close(p[0]);
	close(p[1]);

	/* 3. libfuse と同じ順: 頭を vmsplice、ファイルを splice、頭を書き換え、パイプから別のパイプへ splice */
	char tmpl[] = "/tmp/vmsplicetestXXXXXX";
	int f = mkstemp(tmpl);
	unlink(tmpl);
	char data[1000];
	memset(data, 'd', sizeof data);
	write(f, data, sizeof data);
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	int q[2];
	pipe2(q, O_NONBLOCK);
	struct { unsigned len, err; unsigned long long unique; } *hdr = (void *)(buf + 4096);
	hdr->len = 16 + 4096; /* 要求の大きさで先に入れる */
	hdr->err = 0;
	hdr->unique = 42;
	check(vms(p[1], hdr, 16) == 16, "頭を vmsplice");
	loff_t off = 0;
	ssize_t got = splice(f, &off, p[1], NULL, 4096, SPLICE_F_NONBLOCK);
	check(got == 1000, "ファイルの 1000 バイトを splice (短い)");
	hdr->len = 16 + (unsigned)got; /* 短かったので書き直す */
	check(splice(p[0], NULL, q[1], NULL, 16 + got, 0) == 16 + got, "パイプからパイプへ splice");
	char all[1100];
	check(read(q[0], all, sizeof all) == 16 + got, "全部読める");
	unsigned len;
	memcpy(&len, all, 4);
	check(len == 1016, "書き直した頭の長さが届く");
	check(all[16] == 'd' && all[1015] == 'd', "ファイルの中身が続く");
	close(f);
	close(p[0]);
	close(p[1]);
	close(q[0]);
	close(q[1]);

	/* 4. 2 つの vmsplice の間に write を挟み、両方を書き換える */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	memcpy(buf, "aaaa", 4);
	memcpy(buf + 100, "cccc", 4);
	vms(p[1], buf, 4);
	write(p[1], "----", 4);
	vms(p[1], buf + 100, 4);
	memcpy(buf, "AAAA", 4);
	memcpy(buf + 100, "CCCC", 4);
	memset(out, 0, sizeof out);
	check(read(p[0], out, sizeof out) == 12 && !memcmp(out, "AAAA----CCCC", 12), "2 つとも書き換えが見え、間の write はそのまま");
	close(p[0]);
	close(p[1]);

	/* 5. 読んだ後に書き換えても、読んだものは変わらない (次の vmsplice は新しい中身) */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	memcpy(buf, "1111", 4);
	vms(p[1], buf, 4);
	memset(out, 0, sizeof out);
	read(p[0], out, 4);
	memcpy(buf, "2222", 4);
	vms(p[1], buf, 4);
	char out2[8] = {0};
	read(p[0], out2, 4);
	check(!memcmp(out, "1111", 4) && !memcmp(out2, "2222", 4), "読んだ後の書き換えは前の読みに影響しない");
	close(p[0]);
	close(p[1]);

	/* 6. 入れた後に munmap しても落ちず、入れたときの中身が読める (Linux はページを参照で持つ) */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memcpy(m, "mmmm", 4);
	vms(p[1], m, 4);
	munmap(m, 4096);
	memset(out, 0, sizeof out);
	check(read(p[0], out, sizeof out) == 4 && !memcmp(out, "mmmm", 4), "munmap した後も入れた中身が読める");
	close(p[0]);
	close(p[1]);

	/* 7. 別のプロセス (fork の子) が読む: 子が読む前に親が書き換える (Linux では見える。yadokari は見えなくてよい
	 * ので、結果は表示だけ) */
	pipe2(p, O_NONBLOCK); /* 失敗しても止まらない */
	memcpy(buf, "pppp", 4);
	vms(p[1], buf, 4);
	memcpy(buf, "PPPP", 4);
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		char o[8] = {0};
		read(p[0], o, 4);
		printf("info 子が読んだ: %.4s\n", o);
		fflush(stdout);
		_exit(0);
	}
	waitpid(c, NULL, 0);
	close(p[0]);
	close(p[1]);

	printf(fails ? "FAIL %d\n" : "全部 ok\n", fails);
	return fails != 0;
}
