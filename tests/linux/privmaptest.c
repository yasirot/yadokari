/*
 * 読むだけのファイルの MAP_PRIVATE の試験。yadokari はこれを ydkd のファイルの区画を読むだけで写して、プロセスの
 * 間で共有する (src/runtime/shm.c の shm_mmap_private)。Linux と同じ意味になるか (書き込みはそのプロセスだけ、
 * ファイルに届かない、fork の子に渡る、ファイルへの write が見える) を見る。本物の Linux でも同じ結果になる。
 *   privmaptest [ディレクトリ]   (既定 /tmp)
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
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

#define SZ (4u << 20)

static char at(const char *p, size_t i)
{
	return p[i];
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/privmaptest.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int wfd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	char *buf = malloc(SZ);
	for (size_t i = 0; i < SZ; i++)
		buf[i] = (char)('a' + i % 26);
	CHECK(write(wfd, buf, SZ) == SZ, "4MB のファイルを作る");

	int fd = open(path, O_RDONLY);
	char *p = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(p != MAP_FAILED && !memcmp(p, buf, SZ), "O_RDONLY の fd を PROT_READ の MAP_PRIVATE で写して読める");

	/* /proc/self/maps に r--p とファイルの名前 */
	char line[512], want[32];
	int seen = 0;
	snprintf(want, sizeof want, "%lx-", (unsigned long)p);
	FILE *mf = fopen("/proc/self/maps", "r");
	while (mf && fgets(line, sizeof line, mf))
		if (!strncmp(line, want, strlen(want)))
			seen = strstr(line, " r--p ") && strstr(line, "privmaptest") ? 1 : -1;
	if (mf)
		fclose(mf);
	CHECK(seen == 1, "/proc/self/maps に r--p とファイルの名前で載る");

	/* ファイルへの write の後に新しく写すと見える。すでに写している写像のまだ書いていないページに見えるかは、Linux は
	 * 見える。yadokari は見えない (区画を作り直すのは新しく写すとき。私有のコピーだった前と同じ) ので数えない */
	if (pwrite(wfd, "Z", 1, 3 * 4096 + 7) != 1)
		fails++;
	char *p2 = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(p2 != MAP_FAILED && at(p2, 3 * 4096 + 7) == 'Z', "ファイルへの pwrite の後に新しく写すと見える");
	munmap(p2, SZ);
	printf("info すでに写している写像に pwrite が%s\n", at(p, 3 * 4096 + 7) == 'Z' ? "見える (Linux と同じ)" : "見えない");

	CHECK(mprotect(p, SZ, PROT_READ | PROT_WRITE) == 0, "mprotect で書けるようにする");
	p[0] = '1';
	p[SZ - 1] = '2';
	char c;
	if (pread(fd, &c, 1, 0) != 1)
		fails++;
	CHECK(p[0] == '1' && p[SZ - 1] == '2' && c == 'a', "写像への書き込みはファイルに届かない");

	char *q = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(q != MAP_FAILED && q[0] == 'a' && q[1] == 'b', "同じファイルの別の写像には、前の写像への書き込みが見えない");

	pid_t pid = fork();
	if (pid == 0) {
		int ok = p[0] == '1' && p[SZ - 1] == '2' && p[1] == 'b' && q[0] == 'a';
		p[2] = '3'; /* 子の書き込みは親に見えない */
		_exit(ok ? 0 : 1);
	}
	int st;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && p[2] == 'c', "fork の子に書いた内容が渡り、子の書き込みは親に見えない");

	CHECK(mprotect(p, SZ, PROT_READ) == 0 && p[0] == '1', "読むだけに戻しても書いた内容は残る");
	CHECK(munmap(p, SZ) == 0 && munmap(q, SZ) == 0, "munmap");

	/* O_RDWR の fd でも、MAP_PRIVATE の書き込みはファイルにも、ほかのプロセスの写像にも届かない */
	char *r = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, wfd, 0);
	char *s = mmap(NULL, SZ, PROT_READ, MAP_SHARED, wfd, 0);
	CHECK(r != MAP_FAILED && s != MAP_FAILED, "O_RDWR の fd を MAP_PRIVATE と MAP_SHARED で写す");
	CHECK(mprotect(r, 4096, PROT_READ | PROT_WRITE) == 0, "MAP_PRIVATE の先頭のページだけ書けるようにする");
	r[5] = '9';
	if (pread(wfd, &c, 1, 5) != 1)
		fails++;
	CHECK(c == 'f' && s[5] == 'f' && r[5] == '9' && r[4096] == buf[4096], "O_RDWR の fd の MAP_PRIVATE への書き込みはファイルにも MAP_SHARED にも届かない");
	pid = fork();
	if (pid == 0) {
		char *t = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, open(path, O_RDONLY), 0);
		_exit(t != MAP_FAILED && t[5] == 'f' ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "ほかのプロセスが新しく写しても書き込みは見えない");
	CHECK(mremap(r, SZ, SZ / 2, 0) == r && munmap(r, SZ / 2) == 0, "mremap で縮める");
	munmap(s, SZ);

	/* 書き込み専用の写像のふつうの使い方: PROT_READ|PROT_WRITE の MAP_PRIVATE (共有の区画は使わない) */
	char *u = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	u[100] = 'X';
	if (pread(fd, &c, 1, 100) != 1)
		fails++;
	CHECK(u != MAP_FAILED && u[100] == 'X' && c == buf[100], "PROT_READ|PROT_WRITE の MAP_PRIVATE も今まで通り");
	munmap(u, SZ);

	/* 一部の munmap: 残りは読めて、外した所は空く */
	char *v = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(v != MAP_FAILED && munmap(v, 1 << 20) == 0 && v[1 << 20] == buf[1 << 20] && v[SZ - 1] == buf[SZ - 1],
	      "先頭の 1MB だけ munmap しても残りは読める");
	char *w = mmap(v, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(w == v, "外した所に MAP_FIXED_NOREPLACE で置ける (空いている)");
	munmap(v, SZ);

	/* 途中に MAP_FIXED で匿名のメモリを重ねる */
	v = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	w = mmap(v + (1 << 20), 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(w == v + (1 << 20) && w[0] == 0 && w[(1 << 20) - 1] == 0 && v[0] == buf[0] && v[2 << 20] == buf[2 << 20],
	      "途中に MAP_FIXED で匿名のメモリを重ねる (前後はファイルの中身のまま)");
	CHECK(munmap(v, SZ) == 0, "重ねた写像ごと munmap");

	/* 全体を別のファイルの写像で MAP_FIXED に置き換える */
	char path2[300];
	snprintf(path2, sizeof path2, "%s.2", path);
	int fd2 = open(path2, O_RDWR | O_CREAT | O_TRUNC, 0644);
	memset(buf, 'Q', SZ);
	CHECK(write(fd2, buf, SZ) == SZ, "別のファイルを作る");
	v = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	w = mmap(v, SZ, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd2, 0);
	CHECK(w == v && v[0] == 'Q' && v[SZ - 1] == 'Q', "全体を別のファイルの写像で MAP_FIXED に置き換える");
	munmap(v, SZ);

	/* 写している間に O_TRUNC で書き直すと、新しく写したものは新しい中身 */
	v = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd2, 0);
	int tfd = open(path2, O_WRONLY | O_TRUNC);
	memset(buf, 'R', SZ);
	CHECK(write(tfd, buf, SZ) == SZ, "O_TRUNC で書き直す");
	close(tfd);
	w = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd2, 0);
	CHECK(w != MAP_FAILED && w[0] == 'R' && w[SZ - 1] == 'R', "書き直した後に写すと新しい中身");
	munmap(w, SZ);

	/* ftruncate で縮めてから copy_file_range で戻す */
	CHECK(ftruncate(fd2, 0) == 0 && ftruncate(fd2, SZ) == 0, "ftruncate で 0 にしてから大きさを戻す");
	w = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd2, 0);
	CHECK(w != MAP_FAILED && w[0] == 0 && w[SZ - 1] == 0, "ftruncate の後に写すと 0");
	munmap(w, SZ);
	loff_t in = 0, out = 0;
	CHECK(copy_file_range(fd, &in, fd2, &out, SZ, 0) == SZ, "copy_file_range で中身をコピーする");
	w = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd2, 0);
	CHECK(w != MAP_FAILED && w[1] == 'b' && w[SZ - 1] == (char)('a' + (SZ - 1) % 26), "copy_file_range の後に写すと新しい中身");
	munmap(w, SZ);
	munmap(v, SZ);

	/* PROT_NONE にして戻す */
	v = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(mprotect(v + 4096, 4096, PROT_NONE) == 0 && mprotect(v + 4096, 4096, PROT_READ) == 0 && v[4096] == (char)('a' + 4096 % 26),
	      "一部を PROT_NONE にして戻す");
	munmap(v, SZ);
	close(fd2);
	unlink(path2);

	unlink(path);
	printf("%s (%d 件の失敗)\n", fails ? "NG" : "ok", fails);
	return fails != 0;
}
