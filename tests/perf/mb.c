/*
 * WSL1 / WSL2 と yadokari で比べる小さな測り (internal/history/perf-log.md の「WSL1 / WSL2 と比べる」)。mb [項目...]
 *   cpu: 計算だけのループ / tls: __thread (exe と .so) / anon: 匿名の mmap と触る / file: ファイルの mmap と触る、
 *   pread、open+close、vDSO / mprot: mprotect の RW と RX の切り替え / futex: 同じプロセスの 2 スレッドの futex の往復 /
 *   thr: pthread の create と join / fork: 小さい親と 500MB 触った親からの fork と wait /
 *   exec: fork + exec /bin/true と wait / sh: sh -c true / spawn: posix_spawn と vfork + exec の /bin/true と wait
 * file は /usr/lib/firefox/libxul.so を使う (ff.img)。比べる環境の中でビルドする:
 *   gcc -O2 -fPIC -shared -o libmbtls.so mbtls.c
 *   gcc -O2 -o mb mb.c -L. -lmbtls -Wl,-rpath,'$ORIGIN' -lpthread
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <spawn.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern __thread long so_tls;
long so_tls_bump(long n);

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
#define REPORT(name, n, t) printf("%-28s %10.3f µs/回  (%ld 回 %.3f 秒)\n", name, (t) / (n) * 1e6, (long)(n), (t))

static volatile uint64_t sink;
static void t_cpu(void)
{
	long n = 300000000;
	double t0 = now();
	uint64_t x = 1;
	for (long i = 0; i < n; i++)
		x = x * 6364136223846793005ull + 1442695040888963407ull;
	sink = x;
	REPORT("cpu (LCG 1 段)", n, now() - t0);
}

static __thread long exe_tls;
static void t_tls(void)
{
	long n = 100000000;
	double t0 = now();
	for (long i = 0; i < n; i++) {
	{
		exe_tls += i;
		__asm__ volatile("" ::: "memory");
	}
		__asm__ volatile("" ::: "memory");
	}
	sink = exe_tls;
	REPORT("tls exe", n, now() - t0);
	t0 = now();
	sink = so_tls_bump(n);
	REPORT("tls .so", n, now() - t0);
}

static void t_anon(void)
{
	size_t sz = 256 << 20;
	double t0 = now();
	char *p = mmap(0, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < sz; i += 4096)
		p[i] = 1;
	munmap(p, sz);
	REPORT("anon 256MB 触る (1 ページ)", sz / 4096, now() - t0);
	int n = 2000;
	t0 = now();
	for (int i = 0; i < n; i++) {
		char *q = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		q[0] = 1;
		munmap(q, 65536);
	}
	REPORT("anon 64KB mmap+触る+munmap", n, now() - t0);
}

static void t_file(void)
{
	const char *f = "/usr/lib/firefox/libxul.so";
	int fd = open(f, O_RDONLY);
	if (fd < 0) {
		printf("file: %s が無い\n", f);
		return;
	}
	size_t sz = lseek(fd, 0, SEEK_END);
	double t0 = now();
	char *p = mmap(0, sz, PROT_READ, MAP_PRIVATE, fd, 0);
	long s = 0;
	for (size_t i = 0; i < sz; i += 4096)
		s += p[i];
	sink = s;
	munmap(p, sz);
	REPORT("file libxul 全部触る (1 ページ)", sz / 4096, now() - t0);
	int n = 2000;
	t0 = now();
	for (int i = 0; i < n; i++) {
		char *q = mmap(0, 1 << 20, PROT_READ, MAP_PRIVATE, fd, (off_t)(i % 64) << 20);
		sink += q[0];
		munmap(q, 1 << 20);
	}
	REPORT("file 1MB mmap+触る+munmap", n, now() - t0);
	char buf[4096];
	n = 20000;
	t0 = now();
	for (int i = 0; i < n; i++)
		pread(fd, buf, sizeof buf, (off_t)(i % 4096) * 4096);
	REPORT("pread 4KB (キャッシュ済み)", n, now() - t0);
	close(fd);
	n = 5000;
	t0 = now();
	for (int i = 0; i < n; i++)
		close(open(f, O_RDONLY));
	REPORT("open+close", n, now() - t0);
	struct timespec ts;
	n = 200000;
	t0 = now();
	for (int i = 0; i < n; i++)
		clock_gettime(CLOCK_REALTIME, &ts);
	REPORT("clock_gettime (vDSO)", n, now() - t0);
}

static void t_mprot(void)
{
	char *p = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	p[0] = 1;
	int n = 5000;
	double t0 = now();
	for (int i = 0; i < n; i++) {
		mprotect(p, 65536, PROT_READ | PROT_EXEC);
		mprotect(p, 65536, PROT_READ | PROT_WRITE);
		p[0] = (char)i;
	}
	REPORT("mprotect RX->RW+書く (2 回)", n, now() - t0);
}

static int fa, fb;
static long fn_;
static void fwait(int *a, int v) { syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, v, 0, 0, 0); }
static void fwake(int *a) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
static void *fpeer(void *x)
{
	(void)x;
	for (long i = 0; i < fn_; i++) {
		while (__atomic_load_n(&fa, __ATOMIC_ACQUIRE) == 0)
			fwait(&fa, 0);
		fa = 0;
		__atomic_store_n(&fb, 1, __ATOMIC_RELEASE);
		fwake(&fb);
	}
	return 0;
}
static void t_futex(void)
{
	fn_ = 20000;
	pthread_t t;
	pthread_create(&t, 0, fpeer, 0);
	double t0 = now();
	for (long i = 0; i < fn_; i++) {
		__atomic_store_n(&fa, 1, __ATOMIC_RELEASE);
		fwake(&fa);
		while (__atomic_load_n(&fb, __ATOMIC_ACQUIRE) == 0)
			fwait(&fb, 0);
		fb = 0;
	}
	REPORT("futex 往復 (2 スレッド)", fn_, now() - t0);
	pthread_join(t, 0);
}

static void *nop(void *x) { return x; }
static void t_thr(void)
{
	int n = 500;
	double t0 = now();
	for (int i = 0; i < n; i++) {
		pthread_t t;
		pthread_create(&t, 0, nop, 0);
		pthread_join(t, 0);
	}
	REPORT("pthread create+join", n, now() - t0);
}

static void forkn(const char *name, int n)
{
	double t0 = now();
	for (int i = 0; i < n; i++) {
		pid_t p = fork();
		if (!p)
			_exit(0);
		waitpid(p, 0, 0);
	}
	REPORT(name, n, now() - t0);
}
static void t_fork(void)
{
	forkn("fork+wait (小さい親)", 50);
	size_t sz = 500 << 20;
	char *p = mmap(0, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < sz; i += 4096)
		p[i] = 1;
	forkn("fork+wait (500MB の親)", 20);
	munmap(p, sz);
}

static void execn(const char *name, int n, char *const *argv)
{
	double t0 = now();
	for (int i = 0; i < n; i++) {
		pid_t p = fork();
		if (!p) {
			execv(argv[0], argv);
			_exit(127);
		}
		waitpid(p, 0, 0);
	}
	REPORT(name, n, now() - t0);
}
static void t_exec(void)
{
	char *a1[] = {"/bin/true", 0};
	execn("fork+exec /bin/true", 30, a1);
	char *a2[] = {"/bin/busybox", "true", 0};
	if (access(a2[0], X_OK) == 0)
		execn("fork+exec busybox true", 30, a2);
}
static void t_sh(void)
{
	char *a[] = {"/bin/sh", "-c", "true", 0};
	execn("sh -c true", 30, a);
}

/* posix_spawn と vfork (make、Python の subprocess、Go の os/exec、system() の形) */
extern char **environ;
static void t_spawn(void)
{
	char *a[] = {"/bin/true", 0};
	int n = 30;
	double t0 = now();
	for (int i = 0; i < n; i++) {
		pid_t p;
		if (posix_spawn(&p, a[0], 0, 0, a, environ) == 0)
			waitpid(p, 0, 0);
	}
	REPORT("posix_spawn /bin/true", n, now() - t0);
	t0 = now();
	for (int i = 0; i < n; i++) {
		pid_t p = vfork();
		if (!p) {
			execv(a[0], a);
			_exit(127);
		}
		waitpid(p, 0, 0);
	}
	REPORT("vfork+exec /bin/true", n, now() - t0);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, 0, _IOLBF, 0);
	struct { const char *n; void (*f)(void); } T[] = {
		{"cpu", t_cpu}, {"tls", t_tls}, {"anon", t_anon}, {"file", t_file}, {"mprot", t_mprot},
		{"futex", t_futex}, {"thr", t_thr}, {"fork", t_fork}, {"exec", t_exec}, {"sh", t_sh}, {"spawn", t_spawn},
	};
	int nt = sizeof T / sizeof T[0];
	for (int i = 0; i < nt; i++) {
		int on = argc < 2;
		for (int j = 1; j < argc; j++)
			on |= !strcmp(argv[j], T[i].n);
		if (on)
			T[i].f();
	}
	return 0;
}
