/*
 * 名前空間、clone の形、memfd、/proc/self/maps のテスト (Phase 4i)。root で動かす。
 * 本物の Linux でも同じ結果になることを確かめる (WSL なら wsl -u root)。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fflush(stdout);
	if (!ok)
		fails++;
}

/* fork の形の clone (スタックは親と同じ番地。メモリはコピー) */
static long rclone(unsigned long flags)
{
	return syscall(SYS_clone, flags, 0, 0, 0, 0);
}

int main(void)
{
	/* UTS 名前空間 */
	pid_t p = fork();
	if (p == 0) {
		char h[64];
		if (unshare(CLONE_NEWUTS) || sethostname("inner", 5) || gethostname(h, sizeof h) || strcmp(h, "inner"))
			_exit(1);
		_exit(0);
	}
	int st;
	waitpid(p, &st, 0);
	char h[64];
	gethostname(h, sizeof h);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && strcmp(h, "inner"), "unshare(CLONE_NEWUTS): 子だけ名前が変わる");

	/* clone(CLONE_NEWPID): 子は名前空間の中で pid 1、親からは別の pid */
	long c = rclone(CLONE_NEWPID | SIGCHLD);
	if (c == 0)
		_exit(getpid() == 1 && getppid() == 0 ? 0 : 1);
	pid_t w = waitpid(c, &st, 0);
	check(c > 1 && w == c && WIFEXITED(st) && WEXITSTATUS(st) == 0, "clone(CLONE_NEWPID): 子の getpid() は 1、親は子の pid で待てる");

	/* unshare(CLONE_NEWPID) の後の fork、その中の fork */
	p = fork();
	if (p == 0) {
		if (unshare(CLONE_NEWPID))
			_exit(2);
		pid_t q = fork();
		if (q == 0) {
			pid_t r = fork();
			if (r == 0)
				_exit(getpid() == 2 ? 10 : 11);
			int s2;
			waitpid(r, &s2, 0);
			_exit(getpid() == 1 && r == 2 && WEXITSTATUS(s2) == 10 ? 0 : 3);
		}
		int s;
		waitpid(q, &s, 0);
		_exit(WIFEXITED(s) ? WEXITSTATUS(s) : 4);
	}
	waitpid(p, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "unshare(CLONE_NEWPID) の後の fork は pid 1、その子は pid 2");

	/* CLONE_VM | CLONE_VFORK、スタック 0 (Go の os/exec の形)。Linux では子が親のメモリとスタックを使うので、
	 * 戻り値の変数は子が書き換えうる。待つのは -1 で */
	if (rclone(CLONE_VM | CLONE_VFORK | SIGCHLD) == 0)
		syscall(SYS_exit, 7);
	w = waitpid(-1, &st, 0);
	check(w > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 7, "clone(CLONE_VM|CLONE_VFORK, スタック 0)");

	/* CLONE_PARENT: 孫の親は自分の親になる */
	pid_t me = getpid();
	p = fork();
	if (p == 0) {
		long g = rclone(CLONE_PARENT | SIGCHLD);
		if (g == 0)
			_exit(getppid() == me ? 0 : 1);
		_exit(g > 0 ? 0 : 2);
	}
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	w = waitpid(-1, &st, 0); /* 孫は自分の子として待てる */
	check(ok && w > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "clone(CLONE_PARENT): 孫の親が自分になる");

	/* 終了シグナルが SIGUSR1 の子 (__WALL で待つ) */
	signal(SIGUSR1, SIG_IGN);
	c = rclone(SIGUSR1);
	if (c == 0)
		_exit(9);
	w = waitpid(c, &st, __WALL);
	check(w == c && WIFEXITED(st) && WEXITSTATUS(st) == 9, "clone の終了シグナル SIGUSR1、__WALL で待つ");

	/* マウント名前空間 */
	p = fork();
	if (p == 0) {
		if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
		    mount("none", "/mnt", "tmpfs", 0, NULL))
			_exit(1);
		_exit(0);
	}
	waitpid(p, &st, 0);
	FILE *f = fopen("/proc/self/mounts", "r");
	char line[512];
	int tmpfs_mnt = 0;
	while (f && fgets(line, sizeof line, f))
		if (strstr(line, " /mnt tmpfs "))
			tmpfs_mnt = 1;
	if (f)
		fclose(f);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && !tmpfs_mnt, "unshare(CLONE_NEWNS): 子のマウントは親に見えない");

	/* memfd: 大きなもの (8MB) を fork をまたいで共有 */
	int fd = memfd_create("t", MFD_CLOEXEC);
	long sz = 8 << 20;
	char *m = fd >= 0 && ftruncate(fd, sz) == 0 ? mmap(0, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (m != MAP_FAILED) {
		p = fork();
		if (p == 0) {
			strcpy(m + sz - 16, "from child");
			_exit(0);
		}
		waitpid(p, &st, 0);
	}
	check(m != MAP_FAILED && !strcmp(m + sz - 16, "from child"), "memfd_create + ftruncate(8MB) + MAP_SHARED を fork で共有");

	/* /proc/self/maps と pthread_getattr_np (最初のスレッド) */
	f = fopen("/proc/self/maps", "r");
	int stack = 0, mine = 0;
	unsigned long lo, hi, here = (unsigned long)&line;
	while (f && fgets(line, sizeof line, f)) {
		if (strstr(line, "[stack]"))
			stack = 1;
		if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && here >= lo && here < hi)
			mine = 1;
	}
	if (f)
		fclose(f);
	check(stack && mine, "/proc/self/maps に [stack] があり、ローカル変数の番地を含む行がある");
	pthread_attr_t a;
	void *sa;
	size_t ss = 0;
	pthread_getattr_np(pthread_self(), &a);
	pthread_attr_getstack(&a, &sa, &ss);
	check(ss >= 1 << 20 && here >= (unsigned long)sa && here < (unsigned long)sa + ss,
	      "pthread_getattr_np: 最初のスレッドのスタックがローカル変数を含む");

	printf("---- %s (%d 件失敗)\n", fails ? "失敗あり" : "すべて ok", fails);
	return fails != 0;
}
