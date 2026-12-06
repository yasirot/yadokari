/*
 * シグナルの確認 (Phase 2c)。Linux 向けに gcc -static でビルドして rootfs に入れる。
 * 項目ごとに ok / NG を出し、NG の数を終了コードにする。Linux の上でも同じ結果になる。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...)                                  \
	do {                                              \
		if (cond) {                               \
			printf("ok   ");                  \
		} else {                                  \
			printf("NG   ");                  \
			fails++;                          \
		}                                         \
		printf(__VA_ARGS__);                      \
		printf("\n");                             \
		fflush(stdout);                           \
	} while (0)

static volatile sig_atomic_t hits;
static volatile int last_signo, last_code, usr1_masked;
static volatile void *last_addr;

static void on_info(int s, siginfo_t *si, void *uc)
{
	sigset_t cur;
	hits++;
	last_signo = si->si_signo;
	last_code = si->si_code;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	usr1_masked = sigismember(&cur, SIGUSR1);
	(void)uc;
}

static void on_simple(int s)
{
	hits++;
	last_signo = s;
}

static void set(int s, void (*h)(int), int flags)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h;
	sa.sa_flags = flags;
	sigaction(s, &sa, NULL);
}

static void t_raise(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_info;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);
	hits = 0;
	raise(SIGUSR1);
	CHECK(hits == 1 && last_signo == SIGUSR1, "raise: ハンドラ %d 回, si_signo %d", hits, last_signo);
	/* LKL のタスクはカーネルスレッドなので、カーネルが siginfo を持たず SI_USER (0) になる (既知の差) */
	printf("%s si_code %d (Linux では SI_TKILL = -6)\n", last_code == SI_TKILL ? "ok  " : "差  ", last_code);
	CHECK(usr1_masked, "ハンドラの中では自分のシグナルがブロックされる");
	sigset_t cur;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGUSR1), "ハンドラから戻るとマスクが戻る");
}

static void t_block(void)
{
	sigset_t m, p;
	set(SIGUSR2, on_simple, 0);
	sigemptyset(&m);
	sigaddset(&m, SIGUSR2);
	sigprocmask(SIG_BLOCK, &m, NULL);
	hits = 0;
	kill(getpid(), SIGUSR2);
	sigpending(&p);
	CHECK(hits == 0 && sigismember(&p, SIGUSR2), "ブロック中は保留される (sigpending)");
	sigprocmask(SIG_UNBLOCK, &m, NULL);
	CHECK(hits == 1, "ブロックを外すと配送される");
}

static sigjmp_buf jb;
static void on_segv(int s, siginfo_t *si, void *uc)
{
	last_signo = s;
	last_code = si->si_code;
	last_addr = si->si_addr;
	siglongjmp(jb, 1);
}

static void t_segv(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	last_signo = 0;
	if (!sigsetjmp(jb, 1))
		*(volatile int *)16 = 1;
	CHECK(last_signo == SIGSEGV && last_addr == (void *)16 && last_code == SEGV_MAPERR,
	      "SIGSEGV のハンドラ: si_addr %p, si_code %d、siglongjmp で戻る", last_addr, last_code);
	sigset_t cur;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGSEGV), "siglongjmp でマスクが戻る");
	signal(SIGSEGV, SIG_DFL);
}

static void t_alarm(void)
{
	set(SIGALRM, on_simple, 0);
	hits = 0;
	alarm(1);
	int r = pause();
	CHECK(r == -1 && errno == EINTR && hits == 1 && last_signo == SIGALRM,
	      "alarm + pause: pause = %d (%s), ハンドラ %d 回", r, strerror(errno), hits);
}

/* パイプの read を setitimer で中断させる。SA_RESTART なら読めるまで続き、無ければ EINTR */
static void t_restart(int restart)
{
	int fds[2];
	pipe(fds);
	pid_t c = fork();
	if (c == 0) {
		usleep(400000);
		write(fds[1], "x", 1);
		_exit(0);
	}
	set(SIGALRM, on_simple, restart ? SA_RESTART : 0);
	hits = 0;
	struct itimerval it = {{0, 100000}, {0, 100000}};
	setitimer(ITIMER_REAL, &it, NULL);
	char ch = 0;
	ssize_t n = read(fds[0], &ch, 1);
	int e = errno;
	memset(&it, 0, sizeof it);
	setitimer(ITIMER_REAL, &it, NULL);
	waitpid(c, NULL, 0);
	close(fds[0]);
	close(fds[1]);
	if (restart)
		CHECK(n == 1 && ch == 'x' && hits >= 2, "SA_RESTART: read = %zd, ハンドラ %d 回", n, hits);
	else
		CHECK(n == -1 && e == EINTR && hits == 1, "SA_RESTART なし: read = %zd (%s)", n, strerror(e));
}

/* syscall を出さずに計算している間にタイマーのシグナルが来る (非同期の配送)。
 * ハンドラも浮動小数点を使い、割り込まれた計算が壊れないことを確かめる */
static volatile double sink;
static void on_alrm_fp(int s)
{
	double x = 1;
	for (int i = 0; i < 1000; i++)
		x = x * 1.0001 + 0.5;
	sink = x;
	hits++;
}

static void t_async(void)
{
	set(SIGALRM, on_alrm_fp, 0);
	hits = 0;
	struct itimerval it = {{0, 20000}, {0, 20000}};
	setitimer(ITIMER_REAL, &it, NULL);
	uint64_t a = 1, b = 0;
	double d = 0;
	long i;
	for (i = 0; hits < 5 && i < 4000000000L; i++) {
		a = a * 6364136223846793005ULL + 1442695040888963407ULL;
		b += a >> 33;
		d += (double)(i & 1023);
	}
	memset(&it, 0, sizeof it);
	setitimer(ITIMER_REAL, &it, NULL);
	/* 同じ回数を割り込み無しで計算し直して比べる */
	uint64_t a2 = 1, b2 = 0;
	double d2 = 0;
	for (long j = 0; j < i; j++) {
		a2 = a2 * 6364136223846793005ULL + 1442695040888963407ULL;
		b2 += a2 >> 33;
		d2 += (double)(j & 1023);
	}
	CHECK(hits >= 5 && a == a2 && b == b2 && d == d2,
	      "計算中に非同期で %d 回配送、計算の結果は割り込み無しと同じ", hits);
}

static char altbuf[65536];
static volatile int on_alt;
static void on_alt_handler(int s)
{
	int local;
	on_alt = (char *)&local >= altbuf && (char *)&local < altbuf + sizeof altbuf;
}

static void t_altstack(void)
{
	stack_t ss = {.ss_sp = altbuf, .ss_size = sizeof altbuf, .ss_flags = 0};
	sigaltstack(&ss, NULL);
	set(SIGUSR1, on_alt_handler, SA_ONSTACK);
	on_alt = 0;
	raise(SIGUSR1);
	CHECK(on_alt, "SA_ONSTACK: ハンドラは sigaltstack の上で動く");
	ss.ss_flags = SS_DISABLE;
	sigaltstack(&ss, NULL);
}

static void t_status(void)
{
	pid_t c = fork();
	if (c == 0) {
		pause();
		_exit(0);
	}
	usleep(100000);
	kill(c, SIGTERM);
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "SIGTERM で殺した子の wait 状態 (0x%x)", st);

	c = fork();
	if (c == 0) {
		signal(SIGTERM, SIG_IGN);
		usleep(300000);
		_exit(7);
	}
	usleep(100000);
	kill(c, SIGTERM);
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7, "SIG_IGN の子は SIGTERM で死なない (0x%x)", st);
}

static void t_sigchld(void)
{
	set(SIGCHLD, on_simple, 0);
	hits = 0;
	pid_t c = fork();
	if (c == 0)
		_exit(0);
	/* syscall を出さずに待つ: SIGCHLD は非同期で届く */
	for (volatile long i = 0; hits == 0 && i < 2000000000L; i++)
		;
	CHECK(hits == 1 && last_signo == SIGCHLD, "子が終わると計算中の親に SIGCHLD");
	waitpid(c, NULL, 0);
	signal(SIGCHLD, SIG_DFL);
}

static void t_sigsuspend(void)
{
	sigset_t m, old, wait;
	set(SIGUSR1, on_simple, 0);
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, &old);
	pid_t c = fork();
	if (c == 0) {
		usleep(200000);
		kill(getppid(), SIGUSR1);
		_exit(0);
	}
	hits = 0;
	sigemptyset(&wait);
	int r = sigsuspend(&wait);
	sigset_t cur;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(r == -1 && errno == EINTR && hits == 1 && sigismember(&cur, SIGUSR1),
	      "sigsuspend: ハンドラ %d 回、戻るとマスクは元どおり", hits);
	sigprocmask(SIG_SETMASK, &old, NULL);
	waitpid(c, NULL, 0);
}

/*
 * 一時的なマスクの待ち (ppoll、pselect6、epoll_pwait)。ふだんはシグナルを全部ブロックし、待つ間だけ外す形
 * (foot がこれ)。ハンドラは待ちの中のマスクで呼ばれ、戻ると元のマスクに戻る。epoll_pwait は Linux では
 * -ERESTARTNOHAND でなく -EINTR を返すので、その場合も元のマスクより先にハンドラを呼ばないといけない
 */
static void t_tempmask_wait(int kind)
{
	static const char *const names[] = {"ppoll", "pselect6", "epoll_pwait"};
	sigset_t m, old, wait, cur;
	set(SIGUSR1, on_simple, 0);
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, &old);
	int p[2];
	if (pipe(p) < 0)
		return;
	int ep = epoll_create1(0);
	struct epoll_event ev = {.events = EPOLLIN};
	epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
	pid_t c = fork();
	if (c == 0) {
		usleep(200000);
		kill(getppid(), SIGUSR1);
		_exit(0);
	}
	hits = 0;
	sigemptyset(&wait);
	int r;
	if (kind == 0) {
		struct pollfd pf = {.fd = p[0], .events = POLLIN};
		r = ppoll(&pf, 1, NULL, &wait);
	} else if (kind == 1) {
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(p[0], &rf);
		r = pselect(p[0] + 1, &rf, NULL, NULL, NULL, &wait);
	} else {
		r = epoll_pwait(ep, &ev, 1, 5000, &wait);
	}
	int e = errno;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	CHECK(r == -1 && e == EINTR && hits == 1 && sigismember(&cur, SIGUSR1),
	      "%s の一時的なマスク: %d (%s)、ハンドラ %d 回、戻るとマスクは元どおり", names[kind], r, strerror(e), hits);
	sigprocmask(SIG_SETMASK, &old, NULL);
	waitpid(c, NULL, 0);
	close(ep);
	close(p[0]);
	close(p[1]);
}

/* POSIX タイマー (timer_create、vim が使う)。SIGEV_SIGNAL で届き、si_code は SI_TIMER、si_value が渡る */
static volatile int last_val;
static void on_timer(int s, siginfo_t *si, void *uc)
{
	hits++;
	last_signo = s;
	last_code = si->si_code;
	last_val = si->si_value.sival_int;
	(void)uc;
}

static void t_posix_timer(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_timer;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR2, &sa, NULL);
	/* 届くのを sigsuspend で待つので、それまでは止めておく */
	sigset_t m, old, none;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR2);
	sigprocmask(SIG_BLOCK, &m, &old);
	struct sigevent sev;
	memset(&sev, 0, sizeof sev);
	sev.sigev_notify = SIGEV_SIGNAL;
	sev.sigev_signo = SIGUSR2;
	sev.sigev_value.sival_int = 42;
	timer_t t;
	hits = 0;
	last_code = last_val = 0;
	int r = timer_create(CLOCK_MONOTONIC, &sev, &t);
	struct itimerspec its, cur;
	memset(&its, 0, sizeof its);
	memset(&cur, 0, sizeof cur);
	its.it_value.tv_nsec = 50 * 1000000;
	if (r == 0)
		r = timer_settime(t, 0, &its, NULL);
	int g = r == 0 ? timer_gettime(t, &cur) : -1;
	sigemptyset(&none);
	if (r == 0)
		sigsuspend(&none);
	sigprocmask(SIG_SETMASK, &old, NULL);
	int d = r == 0 ? timer_delete(t) : -1;
	CHECK(r == 0 && g == 0 && cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec > 0 && hits == 1 &&
	              last_signo == SIGUSR2 && last_code == SI_TIMER && last_val == 42 && d == 0,
	      "timer_create + timer_settime: %s、ハンドラ %d 回、si_code %d、si_value %d",
	      r == 0 ? "作れた" : strerror(errno), hits, last_code, last_val);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	t_raise();
	t_block();
	t_segv();
	t_alarm();
	t_restart(0);
	t_restart(1);
	t_async();
	t_altstack();
	t_status();
	t_sigchld();
	t_sigsuspend();
	for (int k = 0; k < 3; k++)
		t_tempmask_wait(k);
	t_posix_timer();
	printf("%d 項目が NG\n", fails);
	return fails;
}
