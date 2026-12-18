/*
 * 共有の写像の置き方と大きさを変えるもの。本物の Linux でも同じ結果になる。
 * - 予約の途中への MAP_SHARED | MAP_FIXED: PROT_NONE で予約した範囲の中に、memfd を 64KB 境界でない番地と位置へ
 *   書ける写像と実行できる写像の 2 か所に写す (JIT の形)、匿名の共有の写像、ファイル。fork した子の書き込みが見える、
 *   同じ所への MAP_FIXED の置き直し、写像だけの munmap、予約全体の munmap
 * - ファイルの MAP_SHARED を mremap で大きくする (Python の mmap.resize の形: ftruncate で延ばしてから mremap。
 *   同じファイルのもう 1 つの写像を残したまま)。写像に書いただけの memfd を延ばしても、穴のページを作らない
 * - 共有の写像の上に私有の写像を MAP_FIXED で置く (共有の memfd の中身は変わらない)
 * - rt_sigaction が Linux の知らない sa_flags のビット (SA_UNSUPPORTED) を落として覚え、返す
 *   gcc -O2 -o shmfixtest tests/linux/shmfixtest.c
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static sigjmp_buf jb;
static void on_segv(int s)
{
	(void)s;
	siglongjmp(jb, 1);
}

/* p に触ると SIGSEGV になるか */
static int faults(volatile char *p)
{
	struct sigaction sa = {.sa_handler = on_segv}, old;
	sigaction(SIGSEGV, &sa, &old);
	int r = 0;
	if (sigsetjmp(jb, 1) == 0)
		(void)*p;
	else
		r = 1;
	sigaction(SIGSEGV, &old, NULL);
	return r;
}

#define RES (16 << 20)
#define PG 4096

static void fixed_in_reserve(void)
{
	char *res = mmap(NULL, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(res != MAP_FAILED, "16MB を PROT_NONE で予約する");
	if (res == MAP_FAILED)
		return;
	int fd = memfd_create("jit", 0);
	ftruncate(fd, 1 << 20);
	/* 書ける写像と実行できる写像を、64KB 境界でない番地とファイルの位置に */
	char *rw = mmap(res + 0x5000, 0x13000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0x3000);
	char *rx = mmap(res + 0x200000 + 0x7000, 0x13000, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, 0x3000);
	check(rw == res + 0x5000 && rx == res + 0x207000, "memfd を予約の途中に書ける写像と実行できる写像で置く");
	if (rw != res + 0x5000 || rx != res + 0x207000)
		goto out;
	memcpy(rw + 0x100, "\xb8\x2a\x00\x00\x00\xc3", 6); /* mov eax, 42; ret */
	check(!memcmp(rx + 0x100, rw + 0x100, 6), "書ける写像に書いたものが実行できる写像に見える");
	check(((int (*)(void))(rx + 0x100))() == 42, "実行できる写像の中のコードを呼べる");
	char buf[8] = {0};
	check(pread(fd, buf, 6, 0x3100) == 6 && !memcmp(buf, rw + 0x100, 6), "memfd を read すると写像に書いたものが見える");
	check(faults(res + 0x4000) && faults(res + 0x18000), "置いた写像の前後は予約のまま (触ると SIGSEGV)");
	/* 予約の残りは私有のメモリとして使える */
	char *anon = mmap(res + 0x400000, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(anon == res + 0x400000 && (anon[5] = 7, anon[5] == 7), "同じ予約の別の所に私有の匿名の写像を置ける");
	/* 匿名の共有の写像: fork した子の書き込みが見える */
	char *sh = mmap(res + 0x600000 + 0x1000, 0x3000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(sh == res + 0x601000, "匿名の MAP_SHARED を予約の途中に置く");
	pid_t p = fork();
	if (p == 0) {
		strcpy(sh + 10, "child");
		rw[0x200] = 'C';
		_exit(0);
	}
	int st;
	waitpid(p, &st, 0);
	check(sh != MAP_FAILED && !strcmp(sh + 10, "child"), "fork した子が匿名の共有の写像に書いたものが見える");
	check(rx[0x200] == 'C', "fork した子が memfd の写像に書いたものが見える");
	/* 同じ所に置き直す (MAP_FIXED は前の写像を置き換える) */
	char *re = mmap(rw, 0x13000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(re == rw && rw[0x100] == 0 && rx[0x100] == (char)0xb8, "同じ所に匿名の共有の写像を置き直す (前の中身は見えない)");
	/* 写像だけを外すと、その所は触ると SIGSEGV */
	check(munmap(rx, 0x13000) == 0 && faults(rx) && faults(rx + 0x12000), "実行できる写像だけを munmap する");
	char *again = mmap(rx, 0x13000, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0x3000);
	check(again == rx && again[0x200] == 'C', "munmap した所にまた置ける");
out:
	check(munmap(res, RES) == 0 && faults(res + 0x5000) && faults(res + 0x601000), "予約全体を munmap する");
	char *after = mmap(res, RES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	check(after == res, "外した後の範囲は空いている (MAP_FIXED_NOREPLACE で置ける)");
	if (after == res)
		munmap(after, RES);
	close(fd);
}

/*
 * 共有の写像 (予約の途中のものと、ふつうのもの) の上に私有の写像を MAP_FIXED で置く (JIT が書ける写像を PROT_NONE で
 * 外す形など)。共有の memfd の中身は変わらない
 */
static void private_over(int inres, int how)
{
	static const char *const hn[] = {"PROT_NONE の匿名", "読み書きの匿名", "ファイルの私有"};
	int fd = memfd_create("over", 0);
	ftruncate(fd, 0x100000);
	pwrite(fd, "keep", 4, 0x3000);
	char *res = NULL, *v;
	if (inres) {
		res = mmap(NULL, 8 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		v = mmap(res + 0x100000, 0x20000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0x3000);
	} else {
		v = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x3000);
	}
	char *r;
	if (how == 0)
		r = mmap(v, 0x20000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	else if (how == 1)
		r = mmap(v, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	else
		r = mmap(v, 0x20000, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0x10000);
	char b[5] = {0};
	int ok = r == v;
	if (how == 0)
		ok = ok && faults(v);
	else if (how == 1)
		ok = ok && v[0] == 0 && (v[1] = 9, v[1] == 9);
	ok = ok && pread(fd, b, 4, 0x3000) == 4 && !strcmp(b, "keep");
	char msg[160];
	snprintf(msg, sizeof msg, "%sの共有の写像の上に%sの写像を MAP_FIXED で置く (memfd の中身はそのまま)",
		 inres ? "予約の途中" : "ふつう", hn[how]);
	check(ok, msg);
	if (inres) {
		char *a = munmap(res, 8 << 20) == 0 ? mmap(res, 8 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0)
						     : MAP_FAILED;
		check(a == res, "  その後に予約全体を munmap すると、範囲は空いている");
		if (a == res)
			munmap(a, 8 << 20);
	} else {
		munmap(v, 0x20000);
	}
	close(fd);
}

/* 予約の途中の 64KB 境界に置いたビューを外してまた置き、予約全体を外す */
static void aligned_again(void)
{
	int fd = memfd_create("al", 0);
	ftruncate(fd, 0x100000);
	char *res = mmap(NULL, 8 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *al = (char *)(((uintptr_t)res + 0x20000) & ~(uintptr_t)0xffff);
	char *v1 = mmap(al, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	int u1 = munmap(v1, 0x10000);
	char *v2 = mmap(al, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	int ok = v1 == al && u1 == 0 && v2 == al && (v2[0] = 1, v2[0] == 1);
	char *a = munmap(res, 8 << 20) == 0 ? mmap(res, 8 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0)
					     : MAP_FAILED;
	check(ok && a == res, "予約の途中の 64KB 境界に置いたビューを外してまた置き、予約全体を外す");
	if (a == res)
		munmap(a, 8 << 20);
	close(fd);
}

/* ファイルの写像の予約の途中への MAP_FIXED (書き戻し) */
static void fixed_file(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s/shmfix-XXXXXX", dir);
	int fd = mkstemp(path);
	if (fd < 0) {
		printf("SKIP %s にファイルを作れない\n", dir);
		return;
	}
	unlink(path);
	ftruncate(fd, 0x40000);
	char *res = mmap(NULL, 1 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *m = mmap(res + 0x3000, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0x1000);
	char msg[128];
	snprintf(msg, sizeof msg, "%s のファイルを予約の途中に MAP_SHARED | MAP_FIXED で置く", dir);
	check(m == res + 0x3000, msg);
	if (m == res + 0x3000) {
		strcpy(m + 0x20, "written");
		msync(m, 0x10000, MS_SYNC);
		char b[8] = {0};
		snprintf(msg, sizeof msg, "%s: 写像に書いたものが msync の後に read で見える", dir);
		check(pread(fd, b, 7, 0x1020) == 7 && !strcmp(b, "written"), msg);
		pwrite(fd, "pw", 2, 0x1040);
		snprintf(msg, sizeof msg, "%s: pwrite したものが写像に見える", dir);
		check(!memcmp(m + 0x40, "pw", 2), msg);
	}
	munmap(res, 1 << 20);
	close(fd);
}

/* ファイルの MAP_SHARED を mremap で大きくする */
static void grow(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s/shmgrow-XXXXXX", dir);
	int fd = mkstemp(path);
	if (fd < 0) {
		printf("SKIP %s にファイルを作れない\n", dir);
		return;
	}
	unlink(path);
	char msg[128];
	ftruncate(fd, 0x10000);
	char *m = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	char *ro = mmap(NULL, 0x10000, PROT_READ, MAP_SHARED, fd, 0); /* もう 1 つの写像は残したまま */
	strcpy(m + 100, "abcde");
	ftruncate(fd, 0x100000);
	pwrite(fd, "tail", 4, 0x80000);
	char *n = mremap(m, 0x10000, 0x100000, MREMAP_MAYMOVE);
	snprintf(msg, sizeof msg, "%s: ftruncate で延ばしてから mremap で 64KB → 1MB", dir);
	check(n != MAP_FAILED, msg);
	if (n != MAP_FAILED) {
		int zero = 1;
		for (int i = 0x10000; i < 0x80000; i += PG)
			zero &= n[i] == 0;
		snprintf(msg, sizeof msg, "%s: 前の中身、延ばした所に pwrite したもの、0 の所", dir);
		check(!strcmp(n + 100, "abcde") && !memcmp(n + 0x80000, "tail", 4) && zero, msg);
		strcpy(n + 0xff000, "end");
		msync(n, 0x100000, MS_SYNC);
		char b[4] = {0};
		snprintf(msg, sizeof msg, "%s: 広げた所に書いたものが msync の後に read で見える", dir);
		check(pread(fd, b, 3, 0xff000) == 3 && !strcmp(b, "end"), msg);
		strcpy(n + 200, "same");
		snprintf(msg, sizeof msg, "%s: 残したもう 1 つの写像に、広げた写像の書き込みが見える", dir);
		msync(n, 0x1000, MS_SYNC);
		check(!strcmp(ro + 200, "same"), msg);
		munmap(n, 0x100000);
	}
	munmap(ro, 0x10000);
	close(fd);
}

/* 写像に書いただけの memfd を 256MB に延ばして mremap: 延ばした所 (穴) のページは作られない */
static void memfd_grow(void)
{
	int fd = memfd_create("pool", 0);
	ftruncate(fd, 0x10000);
	char *m = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	memset(m, 1, 0x10000);
	struct stat st0, st1;
	fstat(fd, &st0);
	ftruncate(fd, 256 << 20);
	char *n = mremap(m, 0x10000, 256 << 20, MREMAP_MAYMOVE);
	fstat(fd, &st1);
	int ok = n != MAP_FAILED && n[0x8000] == 1 && n[0x20000] == 0 && st1.st_blocks - st0.st_blocks < 1024;
	char msg[160];
	snprintf(msg, sizeof msg, "memfd を 256MB に延ばして mremap (st_blocks %ld → %ld)", (long)st0.st_blocks, (long)st1.st_blocks);
	check(ok, msg);
	if (n != MAP_FAILED)
		munmap(n, 256 << 20);
	close(fd);
}

static void saflags(void)
{
	struct sigaction sa = {.sa_handler = SIG_IGN}, old;
	sa.sa_flags = SA_RESTART | 0x400 /* SA_UNSUPPORTED */;
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR1, NULL, &old);
	check((old.sa_flags & 0x400) == 0 && (old.sa_flags & SA_RESTART), "rt_sigaction は SA_UNSUPPORTED を落として返す");
	sa.sa_flags = SA_SIGINFO | 0x800 /* SA_EXPOSE_TAGBITS */;
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR1, NULL, &old);
	check((old.sa_flags & 0x800) && (old.sa_flags & SA_SIGINFO), "rt_sigaction は SA_EXPOSE_TAGBITS を覚えて返す");
	signal(SIGUSR1, SIG_DFL);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	fixed_in_reserve();
	for (int inres = 1; inres >= 0; inres--)
		for (int how = 0; how < 3; how++)
			private_over(inres, how);
	aligned_again();
	fixed_file("/tmp");
	grow("/tmp");
	/* ext4 などほかのファイルシステムのフォルダ (引数) */
	for (int i = 1; i < argc; i++) {
		fixed_file(argv[i]);
		grow(argv[i]);
	}
	memfd_grow();
	saflags();
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
