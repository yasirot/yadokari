/*
 * ファイルの MAP_SHARED の書き戻し (msync、munmap) と /proc/<pid>/cmdline のテスト (Phase 4-2)。
 * 本物の Linux でも同じ結果になることを確かめる。引数に一時ファイルのディレクトリ (既定 /tmp)。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fflush(stdout);
	if (!ok)
		fails++;
}

#define PG 4096
#define NPG 8

/* fd の [off, off + n) が want と同じか (read で読む) */
static int file_is(int fd, off_t off, const char *want, size_t n)
{
	char buf[NPG * PG];
	return pread(fd, buf, n, off) == (ssize_t)n && !memcmp(buf, want, n);
}

/* /proc/<pid>/cmdline を読む。長さ */
static int read_cmdline(pid_t pid, char *buf, int size)
{
	char path[64];
	snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid);
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	int n = 0, k;
	while (n < size && (k = read(fd, buf + n, size - n)) > 0)
		n += k;
	close(fd);
	return n;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char path[256];
	snprintf(path, sizeof path, "%s/maptest.%d", dir, (int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, NPG * PG)) {
		perror(path);
		return 1;
	}
	static char want[NPG * PG];

	/* msync: 写像に書いた内容が read で読める */
	char *m = mmap(NULL, NPG * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(m != MAP_FAILED, "mmap(MAP_SHARED, PROT_WRITE)");
	if (m == MAP_FAILED)
		return 1;
	memset(m, 'a', PG);
	memset(m + 3 * PG + 100, 'b', 50);
	memcpy(want, m, NPG * PG);
	check(msync(m, NPG * PG, MS_SYNC) == 0 && file_is(fd, 0, want, NPG * PG), "msync(MS_SYNC) の後で read が写像の内容を返す");

	/* 範囲を区切った msync */
	memset(m + 5 * PG, 'c', PG);
	memcpy(want, m, NPG * PG);
	check(msync(m + 5 * PG, PG, MS_ASYNC) == 0 && file_is(fd, 5 * PG, want + 5 * PG, PG), "一部の msync(MS_ASYNC)");

	/* munmap で書き戻る */
	memset(m + 7 * PG, 'd', PG);
	memcpy(want, m, NPG * PG);
	check(munmap(m, NPG * PG) == 0 && file_is(fd, 0, want, NPG * PG), "munmap の後で read が写像の内容を返す");

	/* write の後で写し直すと、写像からも見える (今までの動作) */
	pwrite(fd, "xyz", 3, 2 * PG);
	m = mmap(NULL, NPG * PG, PROT_READ, MAP_SHARED, fd, 0);
	check(m != MAP_FAILED && !memcmp(m + 2 * PG, "xyz", 3) && m[7 * PG] == 'd', "pwrite と写像への書き込みが写像から見える");
	if (m != MAP_FAILED)
		munmap(m, NPG * PG);

	/* 子のプロセスが書いて終わる (munmap しない) */
	pid_t c = fork();
	if (c == 0) {
		char *cm = mmap(NULL, NPG * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (cm == MAP_FAILED)
			_exit(1);
		memset(cm + 6 * PG, 'e', 10);
		msync(cm, NPG * PG, MS_SYNC);
		_exit(0);
	}
	int st;
	waitpid(c, &st, 0);
	char e[10];
	memset(e, 'e', 10);
	check(WIFEXITED(st) && !WEXITSTATUS(st) && file_is(fd, 6 * PG, e, 10), "子が msync した内容を親が read で読める");
	close(fd);
	unlink(path);

	/* /proc/self/cmdline */
	char buf[4096], exp[4096];
	int en = 0;
	for (int i = 0; i < argc; i++) {
		size_t l = strlen(argv[i]) + 1;
		memcpy(exp + en, argv[i], l);
		en += (int)l;
	}
	int n = read_cmdline(getpid(), buf, sizeof buf);
	check(n == en && !memcmp(buf, exp, en), "/proc/self/cmdline が argv (NUL で区切る)");

	/* ほかのプロセス (execve した子) の /proc/<pid>/cmdline */
	c = fork();
	if (c == 0) {
		execl("/bin/sleep", "sleep", "3", (char *)NULL);
		_exit(127);
	}
	static const char sexp[] = "sleep\0" "3";
	int ok = 0;
	for (int i = 0; i < 100 && !ok; i++) {
		n = read_cmdline(c, buf, sizeof buf);
		ok = n == (int)sizeof sexp && !memcmp(buf, sexp, sizeof sexp);
		if (!ok) {
			struct timespec ts = {0, 20 * 1000 * 1000};
			nanosleep(&ts, NULL);
		}
	}
	check(ok, "execve した子の /proc/<pid>/cmdline が \"sleep\\03\\0\"");
	kill(c, SIGKILL);
	waitpid(c, &st, 0);

	printf("%s: %d 件失敗\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
