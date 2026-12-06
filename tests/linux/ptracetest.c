/*
 * ptrace のテスト (Phase 4h)。本物の Linux でも同じ結果になることを確かめる。
 * TRACEME と停止、syscall の停止とレジスタ (番号、引数、戻り値の書き換え)、PEEKDATA / POKEDATA、
 * PTRACE_EVENT_EXEC、PTRACE_O_TRACEFORK (子の自動の付け外し)、ATTACH / DETACH、GETSIGINFO
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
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

static volatile long magic = 0x1122334455667788;

/* syscall の停止 (TRACESYSGOOD) まで進める。exit なら 0 */
static int next_sysstop(pid_t p, int *status)
{
	for (;;) {
		if (ptrace(PTRACE_SYSCALL, p, 0, 0) < 0)
			return 0;
		if (waitpid(p, status, __WALL) != p || WIFEXITED(*status) || WIFSIGNALED(*status))
			return 0;
		if (WIFSTOPPED(*status) && WSTOPSIG(*status) == (SIGTRAP | 0x80))
			return 1;
	}
}

static void test_syscalls(void)
{
	pid_t p = fork();
	if (p == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		syscall(SYS_write, -1, "abcdefg", 7);
		long r = syscall(SYS_getppid);
		/* 親が戻り値を 4242 に、magic を書き換える */
		_exit(r == 4242 && magic == 0x55 ? 7 : 1);
	}
	int st;
	waitpid(p, &st, 0);
	check(WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP, "TRACEME の子が SIGSTOP で止まる");
	siginfo_t si;
	check(ptrace(PTRACE_GETSIGINFO, p, 0, &si) == 0 && si.si_signo == SIGSTOP, "GETSIGINFO");
	check(ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACESYSGOOD) == 0, "SETOPTIONS TRACESYSGOOD");

	long w = ptrace(PTRACE_PEEKDATA, p, (void *)&magic, 0);
	check(w == 0x1122334455667788, "PEEKDATA で子の変数を読む");
	check(ptrace(PTRACE_POKEDATA, p, (void *)&magic, (void *)0x55) == 0, "POKEDATA で子の変数を書く");

	/* write(-1, ..., 7) の入口と出口まで (途中の syscall は飛ばす) */
	struct user_regs_struct r;
	int found = 0, n = 0;
	while (n++ < 200 && next_sysstop(p, &st)) {
		ptrace(PTRACE_GETREGS, p, 0, &r);
		if (r.orig_rax == SYS_write && (int)r.rdi == -1) {
			found = 1;
			break;
		}
	}
	check(found && r.rdx == 7, "syscall の入口: 番号と引数 (GETREGS)");
	char buf[8] = {0};
	long word = ptrace(PTRACE_PEEKDATA, p, (void *)r.rsi, 0);
	memcpy(buf, &word, 7);
	check(!strcmp(buf, "abcdefg"), "入口で引数のバッファを PEEKDATA で読む");
	next_sysstop(p, &st);
	ptrace(PTRACE_GETREGS, p, 0, &r);
	check((long)r.rax == -EBADF, "syscall の出口: 戻り値 (-EBADF)");
	long ou = ptrace(PTRACE_PEEKUSER, p, (void *)offsetof(struct user_regs_struct, orig_rax), 0);
	check(ou == SYS_write, "PEEKUSER で orig_rax");

	/* getppid の出口で戻り値を書き換える */
	found = 0;
	while (n++ < 200 && next_sysstop(p, &st)) {
		ptrace(PTRACE_GETREGS, p, 0, &r);
		if (r.orig_rax == SYS_getppid) {
			found = 1;
			break;
		}
	}
	next_sysstop(p, &st);
	ptrace(PTRACE_GETREGS, p, 0, &r);
	r.rax = 4242;
	check(found && ptrace(PTRACE_SETREGS, p, 0, &r) == 0, "SETREGS で戻り値を書き換える");
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 7, "子が書き換えた戻り値と変数を見て終わる");
}

static void test_exec(void)
{
	pid_t p = fork();
	if (p == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		execl("/bin/true", "true", (char *)NULL);
		_exit(99);
	}
	int st;
	waitpid(p, &st, 0);
	ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACEEXEC);
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);
	check(WIFSTOPPED(st) && st >> 8 == (SIGTRAP | PTRACE_EVENT_EXEC << 8), "PTRACE_EVENT_EXEC で止まる");
	unsigned long msg = 0;
	ptrace(PTRACE_GETEVENTMSG, p, 0, &msg);
	check(msg == (unsigned long)p, "GETEVENTMSG は元の tid");
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "exec したプログラムが終わる");
}

static void test_fork(void)
{
	pid_t p = fork();
	if (p == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		pid_t c = fork();
		if (c == 0)
			_exit(5);
		int s;
		waitpid(c, &s, 0);
		_exit(WIFEXITED(s) ? WEXITSTATUS(s) + 1 : 1);
	}
	int st;
	waitpid(p, &st, 0);
	ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACEFORK);
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);
	check(WIFSTOPPED(st) && st >> 8 == (SIGTRAP | PTRACE_EVENT_FORK << 8), "PTRACE_EVENT_FORK で止まる");
	unsigned long c = 0;
	ptrace(PTRACE_GETEVENTMSG, p, 0, &c);
	int cs;
	pid_t w = waitpid((pid_t)c, &cs, __WALL);
	check(w == (pid_t)c && WIFSTOPPED(cs) && WSTOPSIG(cs) == SIGSTOP, "孫が自動で付けられて SIGSTOP で止まる");
	ptrace(PTRACE_DETACH, (pid_t)c, 0, 0);
	ptrace(PTRACE_CONT, p, 0, 0);
	/* 子は孫の SIGCHLD でも止まる (シグナルの配送の停止)。シグナルを渡して続ける */
	while (waitpid(p, &st, 0) == p && WIFSTOPPED(st))
		ptrace(PTRACE_CONT, p, 0, WSTOPSIG(st));
	check(WIFEXITED(st) && WEXITSTATUS(st) == 6, "孫を外すと続いて終わる (SIGCHLD の停止を経て)");
}

static void test_attach(void)
{
	int fds[2];
	if (pipe(fds) < 0)
		return;
	pid_t p = fork();
	if (p == 0) {
		char c;
		close(fds[1]);
		/* 親が付けて外すまで待つ */
		if (read(fds[0], &c, 1) == 1 && c == 'x')
			_exit(3);
		_exit(1);
	}
	close(fds[0]);
	usleep(100000);
	check(ptrace(PTRACE_ATTACH, p, 0, 0) == 0, "ATTACH");
	int st;
	waitpid(p, &st, 0);
	check(WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP, "ATTACH で止まる");
	check(ptrace(PTRACE_DETACH, p, 0, 0) == 0, "DETACH");
	if (write(fds[1], "x", 1) != 1)
		check(0, "pipe");
	waitpid(p, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 3, "外した後は普通に続く (中断された read は再開される)");
}

int main(void)
{
	test_syscalls();
	test_exec();
	test_fork();
	test_attach();
	printf("---- %s (%d 件失敗)\n", fails ? "失敗あり" : "すべて ok", fails);
	return fails != 0;
}
