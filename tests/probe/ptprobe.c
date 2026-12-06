/*
 * win32-rail の Weston (GUI の ydkproc) を root から読み書きできないかの試し (internal/gui.md)。
 *   ptprobe mem PID [番地]     /proc/PID/mem を pread で 8 バイト読む。結果は「ok 値」か「err errno の名前」
 *   ptprobe attach PID [番地 [syscall]]  PTRACE_ATTACH して止まるのを待ち、PEEKDATA を試してから離す。syscall なら
 *                              離さずに PTRACE_SYSCALL で続け、どうなったかを出す
 * システムディストリの root (Weston と同じ pid の名前空間) から動かす。ydkd は GUI の ydkproc のメモリの読み書きを
 * 断り (EPERM)、トレースされたら ydkproc を止める (Weston は SIGKILL で終わる)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	pid_t pid = atoi(argv[2]);
	unsigned long addr = argc > 3 ? strtoul(argv[3], NULL, 0) : 0x10000;
	if (!strcmp(argv[1], "mem")) {
		char path[64];
		snprintf(path, sizeof path, "/proc/%d/mem", pid);
		int fd = open(path, O_RDONLY);
		if (fd < 0) {
			printf("err open %s\n", strerrorname_np(errno));
			return 1;
		}
		unsigned long v = 0;
		ssize_t n = pread(fd, &v, sizeof v, (off_t)addr);
		if (n == (ssize_t)sizeof v)
			printf("ok %#lx\n", v);
		else
			printf("err pread %s\n", n < 0 ? strerrorname_np(errno) : "short");
		return n == (ssize_t)sizeof v ? 0 : 1;
	}
	if (!strcmp(argv[1], "attach")) {
		if (ptrace(PTRACE_ATTACH, pid, 0, 0) < 0) {
			printf("err attach %s\n", strerrorname_np(errno));
			return 1;
		}
		int st = 0;
		pid_t w = waitpid(pid, &st, __WALL);
		printf("attach ok、waitpid %d、%s %d\n", w, WIFSTOPPED(st) ? "停止" : WIFSIGNALED(st) ? "シグナルで終わった" : "その他",
		       WIFSTOPPED(st) ? WSTOPSIG(st) : WIFSIGNALED(st) ? WTERMSIG(st) : st);
		errno = 0;
		long v = ptrace(PTRACE_PEEKDATA, pid, (void *)addr, 0);
		printf("peek %s %#lx\n", errno ? strerrorname_np(errno) : "ok", (unsigned long)v);
		if (argc > 4 && !strcmp(argv[4], "syscall")) {
			/* 付けたまま syscall の停止まで続ける (Weston なら ydkd が止める) */
			ptrace(PTRACE_SYSCALL, pid, 0, 0);
			w = waitpid(pid, &st, __WALL);
			printf("PTRACE_SYSCALL の後: waitpid %d、%s %d\n", w,
			       WIFSTOPPED(st) ? "停止" : WIFSIGNALED(st) ? "シグナルで終わった" : WIFEXITED(st) ? "終わった" : "その他",
			       WIFSTOPPED(st) ? WSTOPSIG(st) : WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
			if (w == pid && WIFSTOPPED(st))
				ptrace(PTRACE_DETACH, pid, 0, 0);
			return 0;
		}
		ptrace(PTRACE_DETACH, pid, 0, 0);
		return 0;
	}
	return 2;
}
