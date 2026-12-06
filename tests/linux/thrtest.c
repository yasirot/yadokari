/*
 * スレッドの確認 (Phase 2d)。Linux 向けに gcc -static -pthread でビルドして rootfs に入れる。
 * 項目ごとに ok / NG を出し、NG の数を終了コードにする。Linux の上でも同じ結果になる。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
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

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* --- 作って join、戻り値、tid --------------------------------------------------- */
static __thread int tls_var;
static pid_t t_tid, t_pid;

static void *f_basic(void *arg)
{
	tls_var = (int)(intptr_t)arg;
	t_tid = syscall(SYS_gettid);
	t_pid = getpid();
	return (void *)(intptr_t)(tls_var * 2);
}

static void t_basic(void)
{
	pthread_t th;
	void *ret = NULL;
	tls_var = 1;
	int r = pthread_create(&th, NULL, f_basic, (void *)21);
	CHECK(r == 0, "pthread_create: %d", r);
	r = pthread_join(th, &ret);
	CHECK(r == 0 && ret == (void *)42, "pthread_join: %d, 戻り値 %ld", r, (long)(intptr_t)ret);
	CHECK(t_tid != syscall(SYS_gettid) && t_pid == getpid(), "スレッドの tid %d は違い、pid %d は同じ (自分 %ld/%d)",
	      t_tid, t_pid, syscall(SYS_gettid), getpid());
	CHECK(tls_var == 1, "TLS はスレッドごと (main の値 %d)", tls_var);
}

/* --- mutex と condvar、たくさんのスレッド --------------------------------------- */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter;
static int go, done_n;

static void *f_count(void *arg)
{
	int n = (int)(intptr_t)arg;
	pthread_mutex_lock(&mu);
	while (!go)
		pthread_cond_wait(&cv, &mu);
	pthread_mutex_unlock(&mu);
	for (int i = 0; i < n; i++) {
		pthread_mutex_lock(&mu);
		counter++;
		pthread_mutex_unlock(&mu);
	}
	pthread_mutex_lock(&mu);
	done_n++;
	pthread_cond_broadcast(&cv);
	pthread_mutex_unlock(&mu);
	return NULL;
}

static void t_mutex(void)
{
	enum { N = 16, K = 2000 };
	pthread_t th[N];
	counter = 0;
	go = 0;
	done_n = 0;
	for (int i = 0; i < N; i++)
		pthread_create(&th[i], NULL, f_count, (void *)K);
	usleep(50000);
	pthread_mutex_lock(&mu);
	go = 1;
	pthread_cond_broadcast(&cv);
	while (done_n < N)
		pthread_cond_wait(&cv, &mu);
	pthread_mutex_unlock(&mu);
	for (int i = 0; i < N; i++)
		pthread_join(th[i], NULL);
	CHECK(counter == (long)N * K, "%d スレッドが mutex で %ld 回カウント (condvar で待ち合わせ)", N, counter);
}

/* --- condvar の timedwait と sem_timedwait (futex の時間切れ) --------------------- */
static void t_timeout(void)
{
	pthread_mutex_lock(&mu);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50 * 1000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	double t0 = now();
	int r = pthread_cond_timedwait(&cv, &mu, &ts);
	double dt = now() - t0;
	pthread_mutex_unlock(&mu);
	CHECK(r == ETIMEDOUT && dt >= 0.045 && dt < 0.5, "pthread_cond_timedwait 50ms: %s, %.1f ms", strerror(r), dt * 1000);

	sem_t sem;
	sem_init(&sem, 0, 0);
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 20 * 1000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	t0 = now();
	r = sem_timedwait(&sem, &ts);
	dt = now() - t0;
	CHECK(r == -1 && errno == ETIMEDOUT && dt >= 0.018 && dt < 0.5, "sem_timedwait 20ms: %s, %.1f ms",
	      strerror(errno), dt * 1000);
	sem_destroy(&sem);
}

/* --- セマフォで ping-pong (futex の往復) ------------------------------------------- */
static sem_t s_ping, s_pong;
static void *f_pong(void *arg)
{
	int n = (int)(intptr_t)arg;
	for (int i = 0; i < n; i++) {
		sem_wait(&s_ping);
		sem_post(&s_pong);
	}
	return NULL;
}

static void t_pingpong(void)
{
	enum { N = 20000 };
	pthread_t th;
	sem_init(&s_ping, 0, 0);
	sem_init(&s_pong, 0, 0);
	pthread_create(&th, NULL, f_pong, (void *)N);
	double t0 = now();
	for (int i = 0; i < N; i++) {
		sem_post(&s_ping);
		sem_wait(&s_pong);
	}
	double dt = now() - t0;
	pthread_join(th, NULL);
	CHECK(1, "セマフォの ping-pong x%d: %.1f µs/往復", N, dt * 1e6 / N);
}

/* --- スレッドへのシグナル (pthread_kill)、スレッドごとのマスク ---------------------- */
static volatile int sig_hits;
static volatile pid_t sig_tid;
static void on_usr1(int s)
{
	sig_hits++;
	sig_tid = syscall(SYS_gettid);
}

static volatile int t_ready;
static void *f_wait_sig(void *arg)
{
	t_tid = syscall(SYS_gettid);
	t_ready = 1;
	for (int i = 0; i < 300 && sig_hits == 0; i++)
		usleep(10000);
	return NULL;
}

static void *f_blocked(void *arg)
{
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &m, NULL);
	t_tid = syscall(SYS_gettid);
	t_ready = 1;
	/* シグナルは main に届くはず。自分では 200ms 待つ */
	usleep(200000);
	sigset_t p;
	sigpending(&p);
	return (void *)(intptr_t)sigismember(&p, SIGUSR1);
}

static void t_signal(void)
{
	signal(SIGUSR1, on_usr1);
	pthread_t th;
	sig_hits = 0;
	t_ready = 0;
	pthread_create(&th, NULL, f_wait_sig, NULL);
	while (!t_ready)
		usleep(1000);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	CHECK(sig_hits == 1 && sig_tid == t_tid, "pthread_kill: ハンドラはそのスレッド (tid %d) で %d 回", sig_tid, sig_hits);

	/* プロセス宛て: ブロックしているスレッドではなく main に届く */
	sig_hits = 0;
	t_ready = 0;
	void *ret = NULL;
	pthread_create(&th, NULL, f_blocked, NULL);
	while (!t_ready)
		usleep(1000);
	kill(getpid(), SIGUSR1);
	for (int i = 0; i < 100 && sig_hits == 0; i++)
		usleep(1000);
	pthread_join(th, &ret);
	CHECK(sig_hits == 1 && sig_tid == syscall(SYS_gettid) && ret == NULL,
	      "kill(getpid()): ブロックしていない main (tid %d) に届く (ハンドラ %d 回, 保留 %ld)", sig_tid,
	      sig_hits, (long)(intptr_t)ret);
}

/* --- 計算中のスレッドへの非同期の配送 ------------------------------------------- */
static volatile int spin_stop;
static void *f_spin(void *arg)
{
	volatile unsigned long x = 0;
	while (!spin_stop)
		x++;
	return NULL;
}

static void t_async(void)
{
	pthread_t th;
	sig_hits = 0;
	spin_stop = 0;
	pthread_create(&th, NULL, f_spin, NULL);
	usleep(20000);
	pthread_kill(th, SIGUSR1);
	for (int i = 0; i < 300 && sig_hits == 0; i++)
		usleep(1000);
	int hits = sig_hits;
	spin_stop = 1;
	pthread_join(th, NULL);
	CHECK(hits == 1 && sig_tid != syscall(SYS_gettid), "計算中のスレッドにも届く (tid %d)", sig_tid);
}

/* --- futex で待っているスレッドへのシグナル (EINTR で中断されてハンドラ、待ち直す) ------- */
static void *f_cond_wait(void *arg)
{
	pthread_mutex_lock(&mu);
	while (!go)
		pthread_cond_wait(&cv, &mu);
	pthread_mutex_unlock(&mu);
	return NULL;
}

static void t_futex_signal(void)
{
	pthread_t th;
	sig_hits = 0;
	go = 0;
	pthread_create(&th, NULL, f_cond_wait, NULL);
	usleep(30000);
	pthread_kill(th, SIGUSR1);
	for (int i = 0; i < 300 && sig_hits == 0; i++)
		usleep(1000);
	int hits = sig_hits;
	pthread_mutex_lock(&mu);
	go = 1;
	pthread_cond_broadcast(&cv);
	pthread_mutex_unlock(&mu);
	pthread_join(th, NULL);
	CHECK(hits == 1, "cond_wait 中のスレッドにシグナル: ハンドラ %d 回、その後も待てる", hits);
}

/* --- fork をスレッドから (子は呼んだスレッドだけ)、execve ------------------------------ */
static void *f_fork(void *arg)
{
	pid_t c = fork();
	if (c == 0) {
		/* 子: スレッドは自分だけ。pthread の関数が使えること、exec できること */
		pthread_t th;
		if (pthread_create(&th, NULL, f_basic, (void *)5) == 0)
			pthread_join(th, NULL);
		execl("/bin/busybox", "busybox", "true", (char *)NULL);
		_exit(99);
	}
	int st = 0;
	waitpid(c, &st, 0);
	return (void *)(intptr_t)st;
}

static void t_fork(void)
{
	pthread_t th;
	void *ret = NULL;
	go = 0;
	pthread_t spinner;
	spin_stop = 0;
	pthread_create(&spinner, NULL, f_spin, NULL); /* 親には別のスレッドが動いている */
	pthread_create(&th, NULL, f_fork, NULL);
	pthread_join(th, &ret);
	spin_stop = 1;
	pthread_join(spinner, NULL);
	int st = (int)(intptr_t)ret;
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "スレッドから fork + execve: 子の終了状態 0x%x", st);
}

/* --- スレッドが残っているときの exit_group、main の pthread_exit -------------------- */
static void *f_sleep_exit(void *arg)
{
	usleep(50000);
	exit(7); /* exit_group: ほかのスレッドが動いていてもプロセスが終わる */
	return NULL;
}

static void *f_last(void *arg)
{
	usleep(50000);
	return (void *)3; /* main が pthread_exit した後の最後のスレッド。戻り値が終了コードにはならない */
}

static void t_exit(void)
{
	pid_t c = fork();
	if (c == 0) {
		pthread_t th;
		pthread_create(&th, NULL, f_sleep_exit, NULL);
		pthread_create(&th, NULL, f_spin, NULL);
		pause();
		_exit(1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7, "スレッドの exit() でプロセスが終わる (0x%x)", st);

	c = fork();
	if (c == 0) {
		pthread_t th;
		pthread_create(&th, NULL, f_last, NULL);
		pthread_exit((void *)5); /* main が先に終わってもプロセスは残る。最後のスレッドの終了で 0 */
	}
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "main の pthread_exit の後、最後のスレッドで終わる (0x%x)", st);

	c = fork();
	if (c == 0) {
		pthread_t th;
		pthread_create(&th, NULL, f_spin, NULL);
		usleep(20000);
		kill(getpid(), SIGTERM); /* 既定の動作: プロセス全体 */
		pause();
		_exit(1);
	}
	waitpid(c, &st, 0);
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "SIGTERM でスレッドごと終わる (0x%x)", st);

	c = fork();
	if (c == 0) {
		/* ほかのスレッド (計算中と futex で待っているもの) がいる状態で execve */
		pthread_t th;
		go = 0;
		pthread_create(&th, NULL, f_spin, NULL);
		pthread_create(&th, NULL, f_cond_wait, NULL);
		usleep(20000);
		execl("/bin/busybox", "busybox", "sh", "-c", "exit 4", (char *)NULL);
		_exit(99);
	}
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 4, "ほかのスレッドがいるときの execve (0x%x)", st);
}

/* --- posix_spawn (clone(CLONE_VM|CLONE_VFORK) と新しいスタック) ------------------- */
extern char **environ;
static void t_spawn(void)
{
	pid_t c = 0;
	char *av[] = {"busybox", "sh", "-c", "exit 6", NULL};
	int r = posix_spawn(&c, "/bin/busybox", NULL, NULL, av, environ);
	int st = 0;
	if (r == 0)
		waitpid(c, &st, 0);
	CHECK(r == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 6, "posix_spawn: %d, 子の終了状態 0x%x", r, st);
}

/* --- detach、たくさん作って終わる --------------------------------------------- */
static void *f_detached(void *arg)
{
	__atomic_fetch_add(&counter, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void t_many(void)
{
	enum { N = 100 };
	counter = 0;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	double t0 = now();
	for (int i = 0; i < N; i++) {
		pthread_t th;
		while (pthread_create(&th, &at, f_detached, NULL) != 0)
			usleep(1000);
	}
	for (int i = 0; i < 500 && counter < N; i++)
		usleep(10000);
	double dt = now() - t0;
	CHECK(counter == N, "detach したスレッド %d 個 (%ld 終了, %.2f ms/個)", N, counter, dt * 1000 / N);

	pthread_t th[32];
	t0 = now();
	for (int i = 0; i < 32; i++)
		pthread_create(&th[i], NULL, f_detached, NULL);
	for (int i = 0; i < 32; i++)
		pthread_join(th[i], NULL);
	dt = now() - t0;
	CHECK(1, "create + join x32: %.2f ms/個", dt * 1000 / 32);
}

/* --- pthread_cancel (SIGCANCEL のハンドラから巻き戻す) ------------------------------- */
static void *f_cancel(void *arg)
{
	for (;;)
		sleep(1); /* 取り消しポイント */
	return NULL;
}

static void t_cancel(void)
{
	pthread_t th;
	void *ret = NULL;
	pthread_create(&th, NULL, f_cancel, NULL);
	usleep(30000);
	int r = pthread_cancel(th);
	int j = pthread_join(th, &ret);
	CHECK(r == 0 && j == 0 && ret == PTHREAD_CANCELED, "pthread_cancel: %d, join %d, %s", r, j,
	      ret == PTHREAD_CANCELED ? "PTHREAD_CANCELED" : "?");
}

/*
 * --- 使い回したスタックを深く使う ----------------------------------------------------------
 * glibc は終わったスレッドのスタックを使い回す前に、使っていた所より下を MADV_DONTNEED にする (sp の近くは残す)。
 * yadokari はそこを遅延コミットに戻すので、次のスレッドの起動でコミットし直さないと、push の先が予約だけになり
 * 例外の記録を積めずにプロセスごと落ちる (画面つきの Firefox のタブが落ちた)
 */
static int __attribute__((noinline)) deep(int n)
{
	volatile char buf[256];
	buf[0] = (char)n;
	return n ? deep(n - 1) + buf[0] : 0;
}

static void *f_deep(void *arg)
{
	return (void *)(intptr_t)deep((int)(intptr_t)arg);
}

static void t_reuse_stack(void)
{
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 1 << 20);
	void *r1 = NULL, *r2 = NULL;
	pthread_t th;
	pthread_create(&th, &at, f_deep, (void *)(intptr_t)100);
	pthread_join(th, &r1);
	pthread_create(&th, &at, f_deep, (void *)(intptr_t)2500); /* 1MB のうち 700KB ほど */
	pthread_join(th, &r2);
	pthread_attr_destroy(&at);
	CHECK(r2 != NULL, "使い回したスタックを深く使う");
}

/*
 * --- clone を通らないスタック (swapcontext のコルーチン) を深く使う ------------------------
 * 1MB 以上の匿名の mmap は遅延コミットになる。スタックとして使い始めても yadokari はそれを知らない
 */
#include <sys/mman.h>
#include <ucontext.h>
static ucontext_t uc_main, uc_co;
static volatile int co_ret;
static void co_body(void)
{
	co_ret = deep(4000); /* 2MB のうち 1.1MB ほど */
}

static void t_coroutine_stack(void)
{
	size_t sz = 2 << 20;
	void *stk = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	getcontext(&uc_co);
	uc_co.uc_stack.ss_sp = stk;
	uc_co.uc_stack.ss_size = sz;
	uc_co.uc_link = &uc_main;
	makecontext(&uc_co, co_body, 0);
	swapcontext(&uc_main, &uc_co);
	munmap(stk, sz);
	CHECK(co_ret != 0, "swapcontext のスタック (遅延コミットの mmap) を深く使う");
}

/*
 * --- 自分のスタックの sp より下を MADV_DONTNEED にしてから深く使う --------------------------------
 * ART はスレッドの初めに、自分のスタックのいまの sp より下 (1 ページ残す) を MADV_DONTNEED にする
 * (Thread::InstallImplicitProtection)。bionic のスタックは MAP_STACK の無い mmap。yadokari がそこを遅延コミットに
 * 戻すと、後でスタックが伸びたときに例外の記録を積めずにプロセスごと落ちた (Waydroid のアプリが描画を始めたところで)
 */
static void *f_own_dontneed(void *arg)
{
	volatile char *stk = arg;
	volatile char here = 0;
	uintptr_t below = ((uintptr_t)&here & ~(uintptr_t)4095) - 4096;
	stk[4096] = 1; /* DONTNEED の後で 0 に戻るか */
	if (madvise((void *)stk, below - (uintptr_t)stk, MADV_DONTNEED) || stk[4096] != 0)
		return NULL;
	return (void *)(intptr_t)deep(2500); /* 1MB のうち 700KB ほど */
}

static void t_own_stack_dontneed(void)
{
	size_t sz = 1 << 20;
	char *stk = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstack(&at, stk, sz);
	pthread_t th;
	void *r = NULL;
	int e = pthread_create(&th, &at, f_own_dontneed, stk);
	if (!e)
		pthread_join(th, &r);
	pthread_attr_destroy(&at);
	munmap(stk, sz);
	CHECK(r != NULL, "自分のスタックの sp より下を MADV_DONTNEED にしてから深く使う (%d)", e);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	t_coroutine_stack();
	t_reuse_stack();
	t_own_stack_dontneed();
	t_basic();
	t_mutex();
	t_timeout();
	t_pingpong();
	t_signal();
	t_async();
	t_futex_signal();
	t_fork();
	t_exit();
	t_spawn();
	t_many();
	if (argc < 2 || strcmp(argv[1], "nocancel"))
		t_cancel();
	printf("%d 項目が NG\n", fails);
	return fails;
}
