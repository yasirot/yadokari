/*
 * 実験: 無改変の LKL で、Linux のプロセスモデルを組み立てられるか (Phase 2 の前提)。
 *
 * LKL は Windows のスレッドごとに「ホストタスク」を作る。最初の syscall が
 * new_thread_group_leader なら別プロセス (別 pid) になるが、fd 表と cwd は host0 と共有する。
 *
 * 1. new_thread_group_leader + unshare(CLONE_FILES|CLONE_FS) で、pid と fd 表が分かれるか
 * 2. pidfd_getfd で、別プロセスの fd を「同じオープンファイル記述」のまま複製できるか
 *    (fork で子に fd を引き継ぐため。ファイル位置の共有で確かめる)
 * 3. 対象プロセスでシグナルを「捕捉」にしておけば、kill で止まっている read が中断されるか。
 *    中断後に rt_sigtimedwait で取り出せるか
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>

#define CLONE_FS 0x00000200
#define CLONE_FILES 0x00000400
#define SIGUSR1 10

static long long S(long long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return lkl_syscall(nr, p);
}

static volatile long long pid_a, pid_b, fd_a_file, fd_a_pipe_r;
static volatile long long read_ret = 12345, sigwait_ret, sigact_ret;

static void show_status(long long pid)
{
	char path[64], buf[2048];
	snprintf(path, sizeof path, "/proc/%lld/status", pid);
	long long fd = S(__lkl__NR_openat, LKL_AT_FDCWD, (long long)path, LKL_O_RDONLY, 0);
	if (fd < 0) {
		printf("    %s を開けない (%lld)\n", path, fd);
		return;
	}
	long long n = S(__lkl__NR_read, fd, (long long)buf, sizeof buf - 1, 0);
	S(__lkl__NR_close, fd, 0, 0, 0);
	buf[n > 0 ? n : 0] = 0;
	for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n"))
		if (!strncmp(l, "State", 5) || !strncmp(l, "Sig", 3) || !strncmp(l, "ShdPnd", 6) ||
		    !strncmp(l, "Tgid", 4) || !strncmp(l, "PPid", 4))
			printf("    %s\n", l);
}
static HANDLE ev_a_ready, ev_b_done;

static DWORD WINAPI proc_a(void *arg)
{
	(void)arg;
	S(__lkl__NR_new_thread_group_leader, 0, 0, 0, 0);
	pid_a = S(__lkl__NR_getpid, 0, 0, 0, 0);
	S(__lkl__NR_unshare, CLONE_FILES | CLONE_FS, 0, 0, 0);

	/* ファイルを開いて位置を 3 にしておく */
	long long fd = S(__lkl__NR_openat, LKL_AT_FDCWD, (long long)"/tmp/f", LKL_O_RDWR | LKL_O_CREAT, 0644);
	S(__lkl__NR_write, fd, (long long)"abcdef", 6, 0);
	S(__lkl__NR_lseek, fd, 3, 0, 0);
	fd_a_file = fd;

	int p[2];
	S(__lkl__NR_pipe2, (long long)p, 0, 0, 0);
	fd_a_pipe_r = p[0];

	/* SIGUSR1 を「捕捉」にする。ハンドラは呼ばれないので、SIG_DFL(0)/SIG_IGN(1) 以外なら何でもよい */
	struct lkl_sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.lkl_sa_handler = (void *)0x1000;
	sigact_ret = S(__lkl__NR_rt_sigaction, SIGUSR1, (long long)&sa, 0, 8);

	SetEvent(ev_a_ready);
	char c;
	read_ret = S(__lkl__NR_read, p[0], (long long)&c, 1, 0); /* 誰も書かないので止まる */

	unsigned long long set = 1ull << (SIGUSR1 - 1);
	struct lkl_timespec ts = {0, 0};
	sigwait_ret = S(__lkl__NR_rt_sigtimedwait, (long long)&set, 0, (long long)&ts, 8);
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	lkl_init(&lkl_host_ops);
	if (lkl_start_kernel("mem=64M loglevel=0") < 0)
		return 1;
	S(__lkl__NR_mkdirat, LKL_AT_FDCWD, (long long)"/tmp", 0777, 0);
	S(__lkl__NR_mkdirat, LKL_AT_FDCWD, (long long)"/proc", 0555, 0);
	S(__lkl__NR_mount, (long long)"proc", (long long)"/proc", (long long)"proc", 0);
	long long host0_pid = S(__lkl__NR_getpid, 0, 0, 0, 0);

	ev_a_ready = CreateEvent(NULL, TRUE, FALSE, NULL);
	HANDLE ta = CreateThread(NULL, 0, proc_a, NULL, 0, NULL);
	WaitForSingleObject(ev_a_ready, INFINITE);

	/* このスレッドを別プロセス B にする */
	S(__lkl__NR_new_thread_group_leader, 0, 0, 0, 0);
	pid_b = S(__lkl__NR_getpid, 0, 0, 0, 0);
	S(__lkl__NR_unshare, CLONE_FILES | CLONE_FS, 0, 0, 0);
	printf("[1] pid: host0=%lld A=%lld B=%lld -> %s\n", host0_pid, pid_a, pid_b,
	       (pid_a != host0_pid && pid_b != pid_a && pid_b != host0_pid) ? "別々" : "同じものがある");

	long long r = S(__lkl__NR_fcntl, fd_a_file, 1 /* F_GETFD */, 0, 0);
	printf("    B から A の fd %lld を見ると: %lld (%s)\n", fd_a_file, r,
	       r < 0 ? "見えない = fd 表は分かれている" : "見える = 共有している");

	long long pidfd = S(__lkl__NR_pidfd_open, pid_a, 0, 0, 0);
	long long fd = S(__lkl__NR_pidfd_getfd, pidfd, fd_a_file, 0, 0);
	printf("[2] pidfd_open=%lld pidfd_getfd=%lld\n", pidfd, fd);
	if (fd >= 0) {
		char buf[8] = {0};
		long long n = S(__lkl__NR_read, fd, (long long)buf, 2, 0);
		long long pos = S(__lkl__NR_lseek, fd, 0, 1 /* SEEK_CUR */, 0);
		printf("    複製した fd で読むと \"%s\" (%lld バイト)、位置 %lld -> %s\n", buf, n, pos,
		       !strcmp(buf, "de") ? "位置を共有している (同じオープンファイル記述)" : "共有していない");
	}

	Sleep(200);
	printf("[3] A の rt_sigaction=%lld。kill 前の A:\n", sigact_ret);
	show_status(pid_a);
	long long k = S(__lkl__NR_kill, pid_a, SIGUSR1, 0, 0);
	for (int i = 0; i < 30 && WaitForSingleObject(ta, 100) == WAIT_TIMEOUT; i++)
		S(__lkl__NR_getpid, 0, 0, 0, 0); /* スケジューラを回す機会を与える */
	printf("    kill 後の A:\n");
	show_status(pid_a);
	printf("    kill=%lld、A の read の戻り値=%lld (%s)、rt_sigtimedwait=%lld\n", k, read_ret,
	       read_ret == -4 ? "EINTR" : read_ret == -512 ? "ERESTARTSYS" : read_ret == 12345 ? "まだ止まっている" : "?",
	       sigwait_ret);
	TerminateProcess(GetCurrentProcess(), 0);
}
