/*
 * プロセスをまたぐ robust ミューテックス (PTHREAD_PROCESS_SHARED + PTHREAD_MUTEX_ROBUST) の持ち主が死んだとき、待つ側に
 * EOWNERDEAD が返るか。robusttest [回数]
 * 子の死に方: _exit (exit_group)、SIGKILL (ydkd が外から終わらせる。server.c の stop_ydkproc)、SIGSEGV と abort (ydkproc が
 * 自分で終わる。rpc.c の lk_sigexit)、2 本目のスレッドが持ったまま SIGKILL、持ったスレッドだけ pthread_exit。
 * 親は子が持った後に「待ってから」(起こされるか) と「死んでから」(FUTEX_OWNER_DIED が立っているか) の両方で取る。
 * 起こされるまでの時間 (ms) も出す。4 本のスレッドが別々のミューテックスを持ったまま SIGKILL (ydkd のサーバーが 4 つ同時に
 * ydkproc にたどらせる) も。持ったまま execve (exec するスレッドが持つ、2 本目のスレッドが持つ。Linux の exec_mm_release と
 * de_thread。exec した後のプログラムは sleep なので、起こされなければ時間切れになる)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "OK " : "NG "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

#define NMANY 4
struct shared {
	pthread_mutex_t m;
	volatile int held;
	pthread_mutex_t many[NMANY]; /* 4 本のスレッドがそれぞれ持ったまま SIGKILL (multi) */
	volatile int many_held;
};
static struct shared *sh;

enum { D_EXIT, D_KILL, D_SEGV, D_ABORT, D_KILL_THREAD2, D_THREAD_EXIT, D_EXEC, D_EXEC_THREAD2, D_N };
static const char *const names[] = {"_exit",        "SIGKILL",      "SIGSEGV",
				   "abort",        "2 本目のスレッドで SIGKILL", "pthread_exit",
				   "execve",       "2 本目のスレッドが持ったまま execve"};

static void *hold_thread(void *a)
{
	pthread_mutex_lock(&sh->m);
	sh->held = 1;
	if (a)
		pthread_exit(NULL); /* 持ったままスレッドだけ終わる */
	for (;;)
		pause();
}

static void exec_sleep(void)
{
	usleep(200000);
	execl("/bin/sleep", "sleep", "5", (char *)NULL);
	_exit(127);
}

static void child(int how)
{
	if (how == D_KILL_THREAD2 || how == D_THREAD_EXIT || how == D_EXEC_THREAD2) {
		pthread_t t;
		pthread_create(&t, NULL, hold_thread, how == D_THREAD_EXIT ? (void *)1 : NULL);
		if (how == D_THREAD_EXIT) {
			pthread_join(t, NULL);
			sh->held = 2; /* スレッドは終わった。プロセスは続く */
		}
		if (how == D_EXEC_THREAD2) {
			while (!sh->held)
				usleep(1000);
			exec_sleep();
		}
		for (;;)
			pause();
	}
	pthread_mutex_lock(&sh->m);
	sh->held = 1;
	switch (how) {
	case D_EXIT:
		usleep(200000);
		_exit(0);
	case D_SEGV:
		usleep(200000);
		*(volatile int *)8 = 1;
		break;
	case D_ABORT:
		usleep(200000);
		abort();
	case D_EXEC:
		exec_sleep();
	}
	for (;;)
		pause();
}

/* 3 秒で諦める (起こされない、FUTEX_OWNER_DIED が立たないときに止まらない) */
static int lock_or_timeout(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 3;
	return pthread_mutex_timedlock(&sh->m, &ts);
}

/* wait_first: 子が持っている間に親が待ち始める (起こされるか)。0 なら子が死んでから取る */
static void one(int how, int wait_first)
{
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
	pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
	pthread_mutex_init(&sh->m, &a);
	sh->held = 0;
	pid_t p = fork();
	if (p == 0)
		child(how);
	while (!sh->held)
		usleep(1000);
	if (how == D_THREAD_EXIT)
		while (sh->held != 2)
			usleep(1000);
	int st = 0;
	double t0 = 0;
	int r;
	if (wait_first) {
		/* 親の中のスレッドで待ち、ここで子を死なせる */
		if (how == D_KILL || how == D_KILL_THREAD2) {
			pid_t k = fork(); /* 少し後に子を SIGKILL する */
			if (k == 0) {
				usleep(200000);
				kill(p, SIGKILL);
				_exit(0);
			}
			t0 = now() + 0.2;
			r = lock_or_timeout();
			waitpid(k, NULL, 0);
		} else {
			t0 = now() + 0.2;
			r = lock_or_timeout();
		}
	} else {
		int exec = how == D_EXEC || how == D_EXEC_THREAD2;
		if (how == D_KILL || how == D_KILL_THREAD2)
			kill(p, SIGKILL);
		if (exec)
			usleep(600000); /* exec した後 (子は sleep で残っている) */
		else if (how != D_THREAD_EXIT)
			waitpid(p, &st, 0);
		t0 = now();
		r = lock_or_timeout();
	}
	double ms = (now() - t0) * 1000;
	CHECK(r == EOWNERDEAD, "%s、%s: pthread_mutex_lock = %s (%.1f ms)", names[how], wait_first ? "待ってから" : "死んでから",
	      r == EOWNERDEAD ? "EOWNERDEAD" : strerror(r), ms < 0 ? 0 : ms);
	if (r == EOWNERDEAD) {
		CHECK(pthread_mutex_consistent(&sh->m) == 0 && pthread_mutex_unlock(&sh->m) == 0 &&
		      pthread_mutex_lock(&sh->m) == 0 && pthread_mutex_unlock(&sh->m) == 0,
		      "%s: consistent の後にふつうに取れる", names[how]);
	}
	if (how == D_THREAD_EXIT || how == D_EXEC || how == D_EXEC_THREAD2 || wait_first) {
		kill(p, SIGKILL);
		waitpid(p, &st, 0);
	}
	pthread_mutex_destroy(&sh->m);
}

/* 4 本のスレッドが別々のミューテックスを持ったまま SIGKILL。親は 4 本のスレッドで待つ (wait_first) か、死んでから順に取る */
static void *many_hold(void *a)
{
	pthread_mutex_lock(&sh->many[(long)a]);
	__atomic_add_fetch(&sh->many_held, 1, __ATOMIC_SEQ_CST);
	for (;;)
		pause();
}

static void *many_wait(void *a)
{
	return (void *)(long)pthread_mutex_lock(&sh->many[(long)a]);
}

static void multi(int wait_first)
{
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
	pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
	for (int i = 0; i < NMANY; i++)
		pthread_mutex_init(&sh->many[i], &a);
	sh->many_held = 0;
	pid_t p = fork();
	if (p == 0) {
		pthread_t t;
		for (long i = 0; i < NMANY; i++)
			pthread_create(&t, NULL, many_hold, (void *)i);
		for (;;)
			pause();
	}
	while (sh->many_held < NMANY)
		usleep(1000);
	pthread_t w[NMANY];
	if (wait_first)
		for (long i = 0; i < NMANY; i++)
			pthread_create(&w[i], NULL, many_wait, (void *)i);
	usleep(wait_first ? 100000 : 0);
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	int ok = 0;
	for (long i = 0; i < NMANY; i++) {
		void *r = NULL;
		if (wait_first)
			pthread_join(w[i], &r);
		else
			r = (void *)(long)pthread_mutex_lock(&sh->many[i]);
		ok += (long)r == EOWNERDEAD;
	}
	CHECK(ok == NMANY, "4 本のスレッドが別々に持ったまま SIGKILL、%s: EOWNERDEAD %d / %d", wait_first ? "待ってから" : "死んでから",
	      ok, NMANY);
	for (int i = 0; i < NMANY; i++) {
		pthread_mutex_consistent(&sh->many[i]);
		pthread_mutex_unlock(&sh->many[i]);
		pthread_mutex_destroy(&sh->many[i]);
	}
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 1;
	sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 0; i < n; i++)
		for (int how = 0; how < D_N; how++)
			for (int w = 0; w < 2; w++) {
				if (how == D_THREAD_EXIT && w)
					continue; /* スレッドは親が待ち始める前に終わる */
				one(how, w);
			}
	for (int i = 0; i < n; i++) {
		multi(0);
		multi(1);
	}
	printf(fails ? "%d 件の NG\n" : "全部 OK\n", fails);
	return fails != 0;
}
