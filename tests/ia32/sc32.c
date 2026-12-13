/* i386 の seccomp: arch が AUDIT_ARCH_I386 でなければ殺すフィルタ。getpid は EPERM、uname は SIGSYS (TRAP) */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

static volatile int trapped, tr_nr;
static volatile unsigned tr_arch;
static void on_sys(int s, siginfo_t *si, void *uc)
{
	(void)s, (void)uc;
	trapped = 1;
	tr_nr = si->si_syscall;
	tr_arch = si->si_arch;
}

int main(void)
{
	struct sigaction sa = {0};
	sa.sa_sigaction = on_sys;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSYS, &sa, NULL);
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_I386, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_getpid, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_uname, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | 7),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog p = {sizeof f / sizeof f[0], f};
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	int r = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p);
	printf("install %d\n", r);
	errno = 0;
	long g = syscall(__NR_getpid);
	printf("getpid %ld errno %d (EPERM=1)\n", g, errno);
	struct utsname u;
	long un = syscall(__NR_uname, &u);
	printf("uname %ld trapped %d nr %d (uname=%d) arch %#x\n", un, trapped, tr_nr, __NR_uname, tr_arch);
	printf("write ok\n");
	return 0;
}