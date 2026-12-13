/* i386 のシグナル、fork、exec の試し (tests/ia32/build.sh)。WSL2 と出力を比べる */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ucontext.h>
#include <sys/wait.h>
#include <setjmp.h>

static volatile int got;
static sigjmp_buf jb;

static void on_usr1(int s) { got = s; }

static void on_segv(int s, siginfo_t *si, void *uc)
{
	ucontext_t *u = uc;
	printf("SIGSEGV: sig=%d code=%d addr=%p eip-ok=%d\n", s, si->si_code, si->si_addr,
	       u->uc_mcontext.gregs[REG_EIP] != 0);
	siglongjmp(jb, 1);
}

static void on_alrm(int s) { got = s; }

static void on_alt(int s)
{
	int x;
	stack_t ss;
	sigaltstack(NULL, &ss);
	printf("altstack: sig=%d on=%d\n", s, (char *)&x >= (char *)ss.ss_sp && (char *)&x < (char *)ss.ss_sp + ss.ss_size);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) {
		printf("exec'd i386 child ok\n");
		return 7;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGUSR1, on_usr1);
	raise(SIGUSR1);
	printf("raise: got=%d\n", got);

	struct sigaction sa = {0};
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	if (!sigsetjmp(jb, 1))
		*(volatile int *)16 = 1;
	printf("after segv\n");

	got = 0;
	signal(SIGALRM, on_alrm);
	alarm(1);
	pause();
	printf("alarm: got=%d\n", got);

	static char alt[65536];
	stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
	sigaltstack(&ss, NULL);
	struct sigaction sb = {0};
	sb.sa_handler = on_alt;
	sb.sa_flags = SA_ONSTACK;
	sigaction(SIGUSR2, &sb, NULL);
	raise(SIGUSR2);

	pid_t p = fork();
	if (p == 0) {
		printf("fork child\n");
		_exit(5);
	}
	int st;
	waitpid(p, &st, 0);
	printf("fork: status=%d\n", WEXITSTATUS(st));

	p = fork();
	if (p == 0) {
		execl("/bin/echo", "echo", "exec 64-bit echo ok", (char *)NULL);
		_exit(99);
	}
	waitpid(p, &st, 0);
	printf("exec64: status=%d\n", WEXITSTATUS(st));

	p = fork();
	if (p == 0) {
		execl("/proc/self/exe", argv[0], "child", (char *)NULL);
		_exit(99);
	}
	waitpid(p, &st, 0);
	printf("exec32: status=%d\n", WEXITSTATUS(st));
	return 0;
}