/*
 * 予約の途中への読むだけのファイルの MAP_FIXED の試験。Android の linker (bionic) はライブラリの全体を PROT_NONE で
 * 予約してから、各セグメントを MAP_FIXED | MAP_PRIVATE で写す。yadokari はこれを ydkd のファイルの区画のビューにして
 * プロセスの間で共有する (src/runtime/sys.c の seg_view)。Linux と同じ意味になるか (中身、書き込みはそのプロセス
 * だけ、fork の子に渡る、一部の munmap、上からの MAP_FIXED、外した所の使い直し、ptrace の書き込み) を見る。本物の
 * Linux でも同じ結果になる。
 *   segmaptest [ディレクトリ]   (既定 /tmp)
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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

#define PG 4096ul
#define FSZ (2ul << 20)  /* ファイルの大きさ */
#define SEG (256ul << 10) /* セグメントの大きさ (yadokari がビューにする 64KB 以上) */
#define RES (4ul << 20)   /* 予約の大きさ */

static char *buf; /* ファイルの中身 (英小文字だけ。実行できる写像で syscall の命令に読まれない) */

static int same(const char *p, unsigned long off, unsigned long n)
{
	return !memcmp(p, buf + off, n);
}

/* /proc/self/maps の p で始まる行に perm と名前があるか (1)、行はあるが違う (-1)、無い (0) */
static int maps_has(const void *p, const char *perm, const char *name)
{
	char line[512], want[32];
	int seen = 0;
	snprintf(want, sizeof want, "%lx-", (unsigned long)p);
	FILE *mf = fopen("/proc/self/maps", "r");
	while (mf && fgets(line, sizeof line, mf))
		if (!strncmp(line, want, strlen(want)))
			seen = strstr(line, perm) && strstr(line, name) ? 1 : -1;
	if (mf)
		fclose(mf);
	return seen;
}

static int child_ok(pid_t pid)
{
	int st;
	return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/segmaptest.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int wfd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	buf = malloc(FSZ);
	for (unsigned long i = 0; i < FSZ; i++)
		buf[i] = (char)('a' + (i / 7 + i / PG) % 26);
	CHECK(write(wfd, buf, FSZ) == (ssize_t)FSZ, "2MB のファイルを作る");
	/* 書いたばかりのファイルは、yadokari はビューにせずに今まで通り私有のコピーにする (sys.c の file_racy)。ビューの道を
	 * 通すように、更新時刻を 1 時間前にする */
	struct timespec old[2];
	clock_gettime(CLOCK_REALTIME, &old[0]);
	old[0].tv_sec -= 3600;
	old[1] = old[0];
	CHECK(futimens(wfd, old) == 0, "更新時刻を 1 時間前にする");
	int fd = open(path, O_RDONLY);

	/* bionic の形: 全体を PROT_NONE で予約し、64KB 境界でない所からセグメントを写す */
	char *R = mmap(NULL, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(R != MAP_FAILED, "PROT_NONE で予約する");
	char *a = R + 3 * PG;
	char *s1 = mmap(a, SEG, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
	char *s2 = mmap(a + SEG, SEG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, SEG + PG);
	char *s3 = mmap(a + 2 * SEG, SEG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 2 * SEG);
	char *bss = mmap(a + 3 * SEG, 3 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(s1 == a && s2 == a + SEG && s3 == a + 2 * SEG && bss == a + 3 * SEG, "予約の途中に MAP_FIXED で写す (R、RX、RW、bss)");
	CHECK(same(s1, 0, SEG) && same(s2, SEG + PG, SEG) && same(s3, 2 * SEG, SEG) && bss[0] == 0 && bss[3 * PG - 1] == 0,
	      "中身がファイルと同じ (4KB 境界のファイルの位置も)");
	CHECK(maps_has(s1, " r--p ", "segmaptest") == 1 && maps_has(s2, " r-xp ", "segmaptest") == 1,
	      "/proc/self/maps に r--p と r-xp とファイルの名前で載る");
	s3[10] = '1';
	bss[10] = '2';

	/* fork の子は同じ中身を持ち、子の書き込みは親に見えない */
	pid_t pid = fork();
	if (pid == 0) {
		int ok = same(s1, 0, SEG) && same(s2, SEG + PG, SEG) && s3[10] == '1' && bss[10] == '2';
		ok &= mprotect(s1, PG, PROT_READ | PROT_WRITE) == 0;
		s1[5] = '3';
		ok &= mprotect(s2, SEG, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
		s2[SEG - 1] = '4';
		_exit(ok ? 0 : 1);
	}
	CHECK(child_ok(pid) && s1[5] == buf[5] && s2[SEG - 1] == buf[2 * SEG + PG - 1], "fork の子に中身が渡り、子の書き込みは親に見えない");

	/* 書けるようにして書く: そのプロセスだけ、ファイルに届かない */
	CHECK(mprotect(s1 + PG, PG, PROT_READ | PROT_WRITE) == 0, "R のセグメントの 1 ページを書けるようにする");
	s1[PG + 1] = 'Z';
	char c = 0;
	if (pread(fd, &c, 1, PG + 1) != 1)
		fails++;
	CHECK(s1[PG + 1] == 'Z' && c == buf[PG + 1] && same(s1 + 2 * PG, 2 * PG, SEG - 2 * PG), "書き込みはファイルに届かず、ほかのページはそのまま");
	CHECK(mprotect(s1 + PG, PG, PROT_READ) == 0 && s1[PG + 1] == 'Z', "読むだけに戻しても書いた内容は残る");
	char *o = mmap(NULL, SEG, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(o != MAP_FAILED && same(o, 0, SEG), "同じファイルの別の写像には書き込みが見えない");
	munmap(o, SEG);

	/* 一部の munmap: 残りは読めて、外した所は空く */
	CHECK(munmap(s2, PG) == 0 && same(s2 + PG, SEG + 2 * PG, SEG - PG), "RX のセグメントの先頭だけ munmap しても残りは読める");
	char *w = mmap(s2, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(w == s2 && w[0] == 0, "外した所に MAP_FIXED_NOREPLACE で置ける (空いている)");

	/* 途中に MAP_FIXED で匿名のメモリを重ねる */
	w = mmap(s1 + 4 * PG, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(w == s1 + 4 * PG && w[0] == 0 && w[2 * PG - 1] == 0 && s1[0] == buf[0] && same(s1 + 6 * PG, 6 * PG, SEG - 6 * PG) &&
		      s1[PG + 1] == 'Z',
	      "途中に MAP_FIXED で匿名のメモリを重ねる (前後は中身のまま)");

	/* 別の位置のファイルで MAP_FIXED に置き換える */
	w = mmap(s2 + PG, SEG - PG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 5 * SEG);
	CHECK(w == s2 + PG && same(w, 5 * SEG, SEG - PG), "別の位置のファイルで MAP_FIXED に置き換える");

	/* セグメントを丸ごと外して、同じ所にまた写す */
	char *s4 = mmap(a + 4 * SEG, SEG, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 6 * SEG);
	CHECK(s4 == a + 4 * SEG && munmap(s4, SEG) == 0 && maps_has(s4, "", "") == 0, "セグメントを丸ごと munmap すると maps から消える");
	s4 = mmap(a + 4 * SEG, SEG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 7 * SEG);
	CHECK(s4 == a + 4 * SEG && same(s4, 7 * SEG, SEG), "外したセグメントの所にまた MAP_FIXED で写せる");

	/* ptrace の書き込み (読むだけのページにも書ける。Linux の FOLL_FORCE) はそのプロセスだけ */
	pid = fork();
	if (pid == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(s4[8] == 'P' && s1[16] == 'Q' ? 0 : 1);
	}
	int st;
	waitpid(pid, &st, 0);
	long v4 = ptrace(PTRACE_PEEKDATA, pid, s4 + 8, 0), v1 = ptrace(PTRACE_PEEKDATA, pid, s1 + 16, 0);
	int peek = !memcmp(&v4, s4 + 8, 8) && !memcmp(&v1, s1 + 16, 8);
	((char *)&v4)[0] = 'P';
	((char *)&v1)[0] = 'Q';
	int poke = ptrace(PTRACE_POKEDATA, pid, s4 + 8, v4) == 0 && ptrace(PTRACE_POKEDATA, pid, s1 + 16, v1) == 0;
	ptrace(PTRACE_CONT, pid, 0, 0);
	CHECK(peek && poke && child_ok(pid) && s4[8] == buf[7 * SEG + 8] && s1[16] == buf[16],
	      "ptrace の PEEKDATA と POKEDATA (RX と R のセグメント。親の写像は変わらない)");

	/* たくさんのセグメントを写して fork する */
	char *R2 = mmap(NULL, 64 * SEG / 4, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int many = R2 != MAP_FAILED;
	for (int i = 0; i < 64 && many; i++)
		many = mmap(R2 + i * (SEG / 4), SEG / 4, (i & 1) ? PROT_READ | PROT_EXEC : PROT_READ, MAP_PRIVATE | MAP_FIXED, fd,
			    (i % 32) * (SEG / 4)) == R2 + i * (SEG / 4);
	CHECK(many, "64KB のセグメントを 64 個写す");
	pid_t kids[3];
	for (int k = 0; k < 3; k++) {
		kids[k] = fork();
		if (kids[k] == 0) {
			int ok = 1;
			for (int i = 0; i < 64; i++)
				ok &= same(R2 + i * (SEG / 4), (i % 32) * (SEG / 4), SEG / 4);
			_exit(ok ? 0 : 1);
		}
	}
	int kok = 1;
	for (int k = 0; k < 3; k++)
		kok &= child_ok(kids[k]);
	CHECK(kok, "3 つの fork の子が 64 個の中身を読める");
	CHECK(munmap(R2, 64 * SEG / 4) == 0 && maps_has(R2, "", "") == 0, "全体を munmap");

	/* 予約の全体を外すと、同じ番地をまた使える */
	CHECK(munmap(R, RES) == 0 && maps_has(s1, "", "") == 0 && maps_has(s3, "", "") == 0, "予約の全体を munmap すると maps から消える");
	char *R3 = mmap(R, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(R3 == R, "外した予約の番地にまた予約できる (全部空いた)");
	char *s5 = mmap(R3 + 5 * PG, SEG, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, SEG);
	CHECK(s5 == R3 + 5 * PG && same(s5, SEG, SEG), "そこにまた写せる");
	/* bionic が ANDROID_DLEXT_RESERVED_ADDRESS の予約を返すときの形: 全体を PROT_NONE の MAP_FIXED で置き直す */
	w = mmap(R3, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(w == R3 && maps_has(s5, "", "") == 0, "全体を PROT_NONE の MAP_FIXED で置き直す");
	s5 = mmap(R3 + 5 * PG, SEG, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 2 * SEG);
	CHECK(s5 == R3 + 5 * PG && same(s5, 2 * SEG, SEG), "置き直した予約にまた写せる");
	CHECK(munmap(R3, RES) == 0, "munmap");

	/* 書いたばかりのファイルを、16 個のセグメントで続けて写す (yadokari は私有のコピーにする。前はビューにすると ydkd が
	 * 写すたびに倍の大きさの区画を作った) */
	char path2[300];
	snprintf(path2, sizeof path2, "%s.new", path);
	int nfd = open(path2, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(nfd >= 0 && write(nfd, buf, FSZ) == (ssize_t)FSZ, "書いたばかりのファイルを作る");
	char *R4 = mmap(NULL, 16 * SEG / 4, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int fresh = R4 != MAP_FAILED;
	for (int i = 0; i < 16 && fresh; i++)
		fresh = mmap(R4 + i * (SEG / 4), SEG / 4, PROT_READ, MAP_PRIVATE | MAP_FIXED, nfd, i * (SEG / 4)) == R4 + i * (SEG / 4) &&
			same(R4 + i * (SEG / 4), i * (SEG / 4), SEG / 4);
	CHECK(fresh && munmap(R4, 16 * SEG / 4) == 0, "書いたばかりのファイルを 16 個のセグメントで写して読める");
	close(nfd);
	unlink(path2);

	unlink(path);
	printf("%s (%d 件の失敗)\n", fails ? "NG" : "ok", fails);
	return fails != 0;
}
