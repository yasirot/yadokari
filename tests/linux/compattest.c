/*
 * Phase 5 (互換性の試験) で直した不具合の再発を防ぐテスト。本物の Linux でも同じ結果になる。
 * 引数に一時ファイルのディレクトリ (既定 /tmp)。直したものを見つけるたびに足す。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/statfs.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fflush(stdout);
	if (!ok)
		fails++;
}

/*
 * スロットのデータ部 (約 2MB) より大きい read / write (localedef が 2.5MB の write の短い書き込みで失敗した)。
 * 普通のファイルへの write は全部書き、read はファイルの終わりまで読む
 */
static void big_rw(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s/compat-big.%d", dir, (int)getpid());
	size_t n = 5u << 20;
	char *a = malloc(n), *b = malloc(3 * n);
	for (size_t i = 0; i < n; i++)
		a[i] = (char)(i * 7 + i / 4096);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0, "big: open");
	check(write(fd, a, n) == (ssize_t)n, "big: 5MB の write が全部書く");
	struct iovec iov[2] = {{a, n}, {a, n}};
	check(writev(fd, iov, 2) == (ssize_t)(2 * n), "big: 10MB の writev が全部書く");
	check(pwrite(fd, a, n, 3 * n) == (ssize_t)n, "big: 5MB の pwrite");
	check(lseek(fd, 0, SEEK_SET) == 0, "big: lseek");
	ssize_t r = read(fd, b, 3 * n);
	check(r == (ssize_t)(3 * n) && !memcmp(b, a, n) && !memcmp(b + 2 * n, a, n), "big: 15MB の read が全部読む");
	memset(b, 0, 2 * n);
	struct iovec rv[2] = {{b, 3000000}, {b + 3000000, 4000000}};
	r = preadv(fd, rv, 2, 100);
	check(r == 7000000 && !memcmp(b, a + 100, 3000000), "big: 7MB の preadv");
	r = pread(fd, b, 3 * n, 4 * n - 1000);
	check(r == 1000, "big: ファイルの終わりで止まる pread");
	close(fd);
	unlink(path);
	/* パイプは、あるだけ返す (大きい read で止まらない) */
	int p[2];
	check(pipe(p) == 0, "big: pipe");
	check(write(p[1], "abc", 3) == 3 && read(p[0], b, 3 * n) == 3, "big: パイプの大きい read はあるだけ返す");
	close(p[0]);
	close(p[1]);
	free(a);
	free(b);
}

/*
 * 一時ファイルを MAP_SHARED で写し、link で本当の名前を付けて一時の名前を unlink してから、写像に書く
 * (localedef の locale-archive の作り方)。munmap で本当の名前のファイルに書き戻される
 */
static void map_renamed(const char *dir)
{
	char tmp[256], real[256];
	snprintf(tmp, sizeof tmp, "%s/compat-map.%d.tmp", dir, (int)getpid());
	snprintf(real, sizeof real, "%s/compat-map.%d", dir, (int)getpid());
	unlink(real);
	int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL, 0600);
	check(fd >= 0 && ftruncate(fd, 65536) == 0, "map: 一時ファイル");
	char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(m != MAP_FAILED, "map: mmap");
	check(link(tmp, real) == 0 && unlink(tmp) == 0, "map: link と unlink");
	memcpy(m + 8192, "renamed-mapping", 15);
	check(munmap(m, 65536) == 0, "map: munmap");
	close(fd);
	char buf[16] = {0};
	fd = open(real, O_RDONLY);
	check(fd >= 0 && pread(fd, buf, 15, 8192) == 15 && !memcmp(buf, "renamed-mapping", 15),
	      "map: 名前を変えたファイルに写像への書き込みが残る");
	close(fd);
	unlink(real);
}

/* CPU の数: sched_getaffinity、/sys/devices/system/cpu/online、/proc/cpuinfo がそろう (LKL は CPU 1つでも
 * Windows の論理プロセッサの数を見せる) */
static void cpus(void)
{
	cpu_set_t s;
	check(sched_getaffinity(0, sizeof s, &s) == 0, "cpu: sched_getaffinity");
	int n = CPU_COUNT(&s);
	check(get_nprocs() == n, "cpu: get_nprocs (/sys/devices/system/cpu/online) と同じ数");
	FILE *f = fopen("/proc/cpuinfo", "r");
	int c = 0;
	char line[512];
	while (f && fgets(line, sizeof line, f))
		c += !strncmp(line, "processor", 9);
	if (f)
		fclose(f);
	check(c == n, "cpu: /proc/cpuinfo の processor の数");
	CPU_ZERO(&s);
	CPU_SET(0, &s);
	check(sched_setaffinity(0, sizeof s, &s) == 0 && sched_getaffinity(0, sizeof s, &s) == 0 && CPU_COUNT(&s) == 1,
	      "cpu: sched_setaffinity で決めた集合が返る");
}

/* 引数の確かめ (Linux と同じエラー) */
static void args(void)
{
	char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	errno = 0;
	check(msync(m + 1, 100, MS_SYNC) == -1 && errno == EINVAL, "args: msync の境界外は EINVAL");
	errno = 0;
	check(msync(m, 4096, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL, "args: msync の SYNC と ASYNC は EINVAL");
	errno = 0;
	check(mmap((void *)0x30000001, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED &&
		      errno == EINVAL, "args: MAP_FIXED の境界外は EINVAL");
	errno = 0;
	check(madvise(m + 1, 4096, MADV_DONTNEED) == -1 && errno == EINVAL, "args: madvise の境界外は EINVAL");
	munmap(m, 4096);
	errno = 0;
	check(ioctl(-1, 0x12345678) == -1 && errno == EBADF, "args: 無効な fd の ioctl は EBADF");
	int sv[2];
	check(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "args: socketpair");
	struct mmsghdr mh = {0};
	char b[8];
	struct iovec iov = {b, sizeof b};
	mh.msg_hdr.msg_iov = &iov;
	mh.msg_hdr.msg_iovlen = 1;
	struct timespec bad = {-1, -1};
	errno = 0;
	check(recvmmsg(sv[0], &mh, 1, 0, &bad) == -1 && errno == EINVAL, "args: recvmmsg の不正な timeout は EINVAL");
	close(sv[0]);
	close(sv[1]);
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a;
	socklen_t al = (socklen_t)-1;
	errno = 0;
	check(accept(l, (struct sockaddr *)&a, &al) == -1 && errno == EINVAL, "args: accept の負の長さは EINVAL");
	close(l);
}

static void alarm_nop(int s)
{
	(void)s;
}

/*
 * poll と ppoll の nfds (unsigned int) と poll の timeout (int) は、レジスタの上の 32 ビットを見ない (Linux の型)。
 * yadokari は timeout を 64 ビットのまま比べ、上が埋まった 20ms を無限の待ちにしていた。nfds は受け渡しの
 * 大きさの確かめで断っていた。止まったままにならないよう、SA_RESTART なしの SIGALRM で 2 秒後に起こす
 */
static void poll_widths(void)
{
	int p[2];
	check(pipe(p) == 0, "poll: pipe");
	struct pollfd pf = {p[0], POLLIN, 0};
	struct sigaction sa = {0}, old;
	sa.sa_handler = alarm_nop;
	sigaction(SIGALRM, &sa, &old);
	struct timespec t0, t1, zero = {0, 0};
	clock_gettime(CLOCK_MONOTONIC, &t0);
	alarm(2);
	long r = syscall(SYS_poll, &pf, 1L, (long)(0xffffffff00000000ull | 20));
	alarm(0);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	check(r == 0 && ms < 1000, "poll: timeout の上の 32 ビットは見ない (20ms で時間切れ)");
	r = syscall(SYS_poll, &pf, (long)(0x100000000ull | 1), 0L);
	check(r == 0, "poll: nfds の上の 32 ビットは見ない");
	r = syscall(SYS_ppoll, &pf, (long)(0x100000000ull | 1), &zero, NULL, 8L);
	check(r == 0, "poll: ppoll の nfds の上の 32 ビットは見ない");
	sigaction(SIGALRM, &old, NULL);
	close(p[0]);
	close(p[1]);
}

/* 古い getdents (x86-64 の 78、i386 の 141)。名前と d_type の位置が getdents64 と違う。d_ino と d_off は long なので、
 * reclen と名前の位置は x86-64 で 16 と 18、i386 で 8 と 10 */
static void old_getdents(void)
{
#ifdef __i386__
	enum { RL = 8, NM = 10 };
#else
	enum { RL = 16, NM = 18 };
#endif
	int fd = open("/", O_RDONLY | O_DIRECTORY);
	char buf[4096];
	long n = syscall(SYS_getdents, fd, buf, sizeof buf);
	int found = 0;
	for (long pos = 0; n > 0 && pos < n;) {
		unsigned short reclen;
		memcpy(&reclen, buf + pos + RL, 2);
		if (!reclen)
			break;
		if (!strcmp(buf + pos + NM, "etc") && buf[pos + reclen - 1] == DT_DIR)
			found = 1;
		pos += reclen;
	}
	check(n > 0 && found, "getdents: / に etc (DT_DIR) がある");
	close(fd);
}

static volatile int alt_flags = -1;
static void on_usr1(int s)
{
	(void)s;
	stack_t cur;
	sigaltstack(NULL, &cur);
	stack_t ns = {.ss_sp = malloc(65536), .ss_size = 65536};
	alt_flags = (cur.ss_flags & SS_ONSTACK) ? (sigaltstack(&ns, NULL) == -1 && errno == EPERM ? 2 : 1) : 0;
}

/* 代わりのスタックの上の sigaltstack: SS_ONSTACK を返し、変えようとすると EPERM */
static void altstack(void)
{
	stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536};
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_ONSTACK};
	check(sigaltstack(&ss, NULL) == 0 && sigaction(SIGUSR1, &sa, NULL) == 0, "altstack: 設定");
	raise(SIGUSR1);
	check(alt_flags == 2, "altstack: ハンドラの中で SS_ONSTACK、変更は EPERM");
	ss.ss_flags = SS_DISABLE;
	sigaltstack(&ss, NULL);
}

/* clone3 (fork と同じ使い方) と CLONE_PIDFD */
static void clone3_fork(void)
{
	int pidfd = -1;
	struct clone_args ca = {.flags = CLONE_PIDFD, .pidfd = (unsigned long)&pidfd, .exit_signal = SIGCHLD};
	long pid = syscall(SYS_clone3, &ca, sizeof ca);
	if (pid == 0)
		_exit(7);
	int st = 0;
	check(pid > 0 && pidfd >= 0, "clone3: 子と pidfd");
	check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 7, "clone3: 子の終了");
	close(pidfd);
	struct clone_args bad = {.flags = CLONE_SIGHAND | CLONE_CLEAR_SIGHAND, .exit_signal = SIGCHLD};
	errno = 0;
	check(syscall(SYS_clone3, &bad, sizeof bad) == -1 && errno == EINVAL, "clone3: CLONE_CLEAR_SIGHAND と SIGHAND は EINVAL");
}

/* clone3 で ca->stack を渡して fork し、子はそのスタックの上端 (stack + stack_size) で始まっているかを終了コードで返す
 * (0 ならそこで始まった)。子はスタックの上の C のコードには戻らずに終わる */
static long clone3_on_stack(struct clone_args *ca)
{
	long ret;
	register long top __asm__("r12") = (long)(ca->stack + ca->stack_size);
	__asm__ volatile("syscall\n\t"
			 "test %%rax, %%rax\n\t"
			 "jnz 1f\n\t"
			 "xor %%edi, %%edi\n\t"
			 "cmp %%r12, %%rsp\n\t"
			 "setne %%dil\n\t"
			 "mov $231, %%eax\n\t" /* exit_group */
			 "syscall\n\t"
			 "1:"
			 : "=a"(ret)
			 : "0"((long)SYS_clone3), "D"(ca), "S"(sizeof *ca), "r"(top)
			 : "rcx", "r11", "memory");
	return ret;
}

/* clone3 の新しいスタック。ydkproc の速い経路は clone3 の args[0] (struct clone_args の番地) の bit 16 を CLONE_THREAD と
 * 読み、そこが 1 だと fork の子が親のスタックで続いていた (glibc の posix_spawn の子が 16 バイトに揃わないスタックの
 * movaps で落ち、Arch の systemd 262 がユニットを 1 つも起動できなかった)。struct を bit 16 が 0 と 1 の番地に置いて試す */
static void clone3_stack(void)
{
	char *m = mmap(NULL, 0x40000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *stk = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	if (m == MAP_FAILED || stk == MAP_FAILED) {
		check(0, "clone3 (新しいスタック): mmap");
		return;
	}
	char *base = (char *)(((unsigned long)m + 0x1ffff) & ~0x1ffffUL); /* bit 16 が 0。base + 0x10000 は 1 */
	for (int bit = 0; bit < 2; bit++) {
		struct clone_args *ca = (struct clone_args *)(base + bit * 0x10000);
		memset(ca, 0, sizeof *ca);
		ca->exit_signal = SIGCHLD;
		ca->stack = (unsigned long)stk;
		ca->stack_size = 0x10000;
		long pid = clone3_on_stack(ca);
		int st = -1;
		check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
		      bit ? "clone3 (新しいスタック、struct の番地の bit 16 が 1): 子はそのスタックの上端で始まる"
			  : "clone3 (新しいスタック): 子はそのスタックの上端で始まる");
	}
	munmap(m, 0x40000);
	munmap(stk, 0x10000);
}

/* PI futex (glibc の PTHREAD_PRIO_INHERIT) と robust ミューテックスの持ち主の死 */
static pthread_mutex_t pim, rbm;
static void *pi_worker(void *a)
{
	(void)a;
	pthread_mutex_lock(&pim);
	pthread_mutex_unlock(&pim);
	pthread_mutex_lock(&rbm); /* 持ったまま終わる */
	return NULL;
}

/*
 * 遠い先の絶対時刻の futex の待ちは時間切れにならない。Mesa の Vulkan の WSI は無期限の待ちを約 584 年先の
 * CLOCK_MONOTONIC の時刻にし、yadokari では ns への掛け算があふれてすぐ ETIMEDOUT になっていた (vkcube が X で止まった)
 */
static pthread_mutex_t far_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t far_c;
static int far_flag;

static void *far_waker(void *a)
{
	(void)a;
	usleep(200000);
	pthread_mutex_lock(&far_m);
	far_flag = 1;
	pthread_cond_signal(&far_c);
	pthread_mutex_unlock(&far_m);
	return NULL;
}

static void far_timeout(void)
{
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&far_c, &ca);
	struct timespec abs = {18446744073ll, 709551615}; /* UINT64_MAX ns */
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	pthread_t th;
	pthread_create(&th, NULL, far_waker, NULL);
	pthread_mutex_lock(&far_m);
	int r = 0;
	while (!far_flag && r == 0)
		r = pthread_cond_timedwait(&far_c, &far_m, &abs);
	pthread_mutex_unlock(&far_m);
	pthread_join(th, NULL);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	check(r == 0 && far_flag && ms >= 150, "futex: 遠い先の絶対時刻の待ちは時間切れにならず、起こされるまで待つ");
}

static void futexes(void)
{
	pthread_mutexattr_t at;
	pthread_mutexattr_init(&at);
	pthread_mutexattr_setprotocol(&at, PTHREAD_PRIO_INHERIT);
	check(pthread_mutex_init(&pim, &at) == 0, "futex: PI ミューテックス");
	pthread_mutexattr_init(&at);
	pthread_mutexattr_setrobust(&at, PTHREAD_MUTEX_ROBUST);
	pthread_mutex_init(&rbm, &at);
	pthread_mutex_lock(&pim);
	pthread_t th;
	pthread_create(&th, NULL, pi_worker, NULL);
	usleep(20000);
	pthread_mutex_unlock(&pim); /* 待っているスレッドがいる: FUTEX_UNLOCK_PI */
	pthread_join(th, NULL);
	check(pthread_mutex_lock(&rbm) == EOWNERDEAD, "futex: robust ミューテックスの持ち主が死んだら EOWNERDEAD");
	pthread_mutex_consistent(&rbm);
	pthread_mutex_unlock(&rbm);
}

/* munmap で一部を外した写像: msync で外した所は ENOMEM (Windows では予約が残る) */
static void holes(void)
{
	char *m = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(munmap(m + 4096, 4096) == 0, "holes: 真ん中を munmap");
	errno = 0;
	check(msync(m + 4096, 4096, MS_ASYNC) == -1 && errno == ENOMEM, "holes: 外した所の msync は ENOMEM");
	check(msync(m, 4096, MS_ASYNC) == 0 && msync(m + 8192, 4096, MS_ASYNC) == 0, "holes: 残りは写像あり");
	char *r = mremap(m, 4096, 2 * 4096, 0);
	check(r == m, "holes: 穴へその場で広げる mremap");
	munmap(m, 3 * 4096);
}

/*
 * 大きな読み書きできる匿名の写像 (ydkproc は予約だけにして、触ったときにコミットする)。中身は 0、触っていない所は
 * 常駐していない、read(2) で直接書ける、MADV_DONTNEED で 0 に戻る、mprotect の保護が守られる、mremap で中身が
 * 移る、fork の子に写る、/proc/self/maps に rw-p で載る、pthread のスタックと sigaltstack にできる
 */
static sigjmp_buf lz_jb;
static volatile long lz_sum;

static void on_lz_segv(int s)
{
	(void)s;
	siglongjmp(lz_jb, 1);
}

static long lz_deep(int depth)
{
	volatile char buf[4096];
	memset((char *)buf, depth, sizeof buf);
	return depth ? lz_deep(depth - 1) + buf[100] : buf[0];
}

static void *lz_thread(void *a)
{
	(void)a;
	return (void *)lz_deep(64); /* 256KB 以上のスタック */
}

static void on_lz_usr2(int s)
{
	(void)s;
	lz_sum = lz_deep(16); /* 代わりのスタックで 64KB */
}

static int lz_faults(volatile unsigned char *p, int write)
{
	struct sigaction sa = {.sa_handler = on_lz_segv}, old;
	sigaction(SIGSEGV, &sa, &old);
	int f = 0;
	if (sigsetjmp(lz_jb, 1))
		f = 1;
	else if (write)
		*p = 1;
	else
		lz_sum += *p;
	sigaction(SIGSEGV, &old, NULL);
	return f;
}

static void lazy_maps(void)
{
	const size_t n = 64u << 20, M = 1u << 20;
	unsigned char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(m != MAP_FAILED, "lazy: 64MB の mmap");
	int zero = 1;
	for (size_t i = 0; i < n; i += M)
		zero &= m[i] == 0 && m[i + 4095] == 0;
	check(zero, "lazy: 中身は 0");
	m[5 * M] = 7;
	m[n - 1] = 9;
	check(m[5 * M] == 7 && m[n - 1] == 9, "lazy: 書いて読める");
	unsigned char v[4] = {9, 9, 9, 9};
	check(mincore(m + 40 * M + 512 * 1024, 4 * 4096, v) == 0 && !v[0] && !v[3], "lazy: 触っていない所は mincore で 0");
	int p[2];
	check(pipe(p) == 0 && write(p[1], "hello", 5) == 5 && read(p[0], m + 30 * M + 300000, 5) == 5 &&
		      !memcmp(m + 30 * M + 300000, "hello", 5),
	      "lazy: 触っていない所に read(2)");
	close(p[0]);
	close(p[1]);
	check(madvise(m + 4 * M, 2 * M, MADV_DONTNEED) == 0 && m[5 * M] == 0, "lazy: MADV_DONTNEED で 0 に戻る");
	check(mprotect(m + 16 * M, M, PROT_READ) == 0 && !lz_faults(m + 16 * M + 8192, 0) && lz_faults(m + 16 * M + 8192, 1) &&
		      lz_faults(m + 16 * M + 512 * 1024, 1),
	      "lazy: PROT_READ にした所は読めて、書くと SIGSEGV");
	check(mprotect(m + 20 * M, M, PROT_NONE) == 0 && lz_faults(m + 20 * M + 4096, 0), "lazy: PROT_NONE にした所は SIGSEGV");
	check(mprotect(m + 20 * M, M, PROT_READ | PROT_WRITE) == 0 && !lz_faults(m + 20 * M + 4096, 1),
	      "lazy: 読み書きに戻すと書ける");
	FILE *f = fopen("/proc/self/maps", "r");
	char line[512], perm[8] = "";
	unsigned long lo, hi;
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && lo <= (unsigned long)m + 40 * M &&
		    (unsigned long)m + 40 * M < hi)
			break;
	if (f)
		fclose(f);
	check(!strcmp(perm, "rw-p"), "lazy: /proc/self/maps に rw-p で載る");
	/* Linux は保護の違う所で写像 (VMA) が分かれていると mremap が EFAULT なので、読み書きに戻して 1 つにする */
	mprotect(m + 16 * M, M, PROT_READ | PROT_WRITE);
	unsigned char *m2 = mremap(m, n, 2 * n, MREMAP_MAYMOVE);
	check(m2 != MAP_FAILED && m2[n - 1] == 9 && m2[2 * n - 1] == 0 && (m2[2 * n - 2] = 3) == 3,
	      "lazy: mremap で広げて中身が移る");
	pid_t pid = fork();
	if (pid == 0)
		_exit(m2[n - 1] == 9 && (m2[0x123456] = 1) == 1 && m2[50 * M] == 0 ? 0 : 1);
	int st = 0;
	check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 && m2[0x123456] == 0,
	      "lazy: fork の子はコピーを読み書きできる");
	munmap(m2, 2 * n);
	/* pthread のスタック (MAP_STACK なしの大きな写像) */
	size_t ss = 4 * M;
	void *stk = mmap(NULL, ss, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstack(&at, stk, ss);
	pthread_t th;
	void *r = NULL;
	check(pthread_create(&th, &at, lz_thread, NULL) == 0 && pthread_join(th, &r) == 0, "lazy: 写像の上のスタックのスレッド");
	munmap(stk, ss);
	/* 代わりのスタック */
	void *alt = mmap(NULL, 2 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	stack_t as = {.ss_sp = alt, .ss_size = 2 * M}, oas;
	struct sigaction sa = {.sa_handler = on_lz_usr2, .sa_flags = SA_ONSTACK};
	lz_sum = -1;
	check(sigaltstack(&as, &oas) == 0 && sigaction(SIGUSR2, &sa, NULL) == 0 && raise(SIGUSR2) == 0 && lz_sum != -1,
	      "lazy: 写像の上の代わりのスタックでハンドラ");
	as.ss_flags = SS_DISABLE;
	sigaltstack(&as, NULL);
	munmap(alt, 2 * M);
}

/* そのほか: /proc/stat の CPU の行、/dev/shm は tmpfs、execveat (fexecve)、子の CPU 時間 */
static void misc(void)
{
	FILE *f = fopen("/proc/stat", "r");
	int c = 0;
	char line[512];
	while (f && fgets(line, sizeof line, f))
		c += !strncmp(line, "cpu", 3) && line[3] >= '0' && line[3] <= '9';
	if (f)
		fclose(f);
	check(c == get_nprocs(), "misc: /proc/stat の cpuN の行の数");
	struct statfs sf;
	check(statfs("/dev/shm", &sf) == 0 && sf.f_type == 0x01021994, "misc: /dev/shm は tmpfs");
	pid_t p = fork();
	if (p == 0) {
		int fd = open("/bin/true", O_RDONLY);
		char *av[] = {"true", NULL}, *ev[] = {NULL};
		fexecve(fd, av, ev);
		_exit(99);
	}
	int st;
	check(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0, "misc: fexecve (execveat の空のパス)");
	p = fork();
	if (p == 0) {
		volatile unsigned long x = 0;
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		do {
			for (int i = 0; i < 1000000; i++)
				x += i;
			clock_gettime(CLOCK_MONOTONIC, &t1);
		} while ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 300);
		_exit(0);
	}
	struct rusage ru;
	check(wait4(p, &st, 0, &ru) == p && ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000 >= 200,
	      "misc: wait4 の rusage に子の CPU 時間 (0.3 秒回した)");
	struct rusage self;
	getrusage(RUSAGE_SELF, &self);
	check(self.ru_maxrss > 0, "misc: ru_maxrss");
}

/*
 * 最初のスレッドが SYS_exit で終わっても、そのスタックとほかのスレッドは残る。ydkproc は最初のスレッドの
 * スタック (Windows のスレッドのスタック) を ExitThread で解放していて、その上の配列をスタックにしたスレッドが
 * 落ちた (gVisor の wait_test)。あわせて、CLONE_SETTLS の無い clone の子は親の TLS (FS base) を使う
 */
static __thread int tls_mark;

static int leader_child(void *arg)
{
	struct timespec ts = {0, 50 * 1000000};
	nanosleep(&ts, NULL); /* 最初のスレッドが終わるのを待つ */
	volatile char *buf = arg;
	int sum = 0;
	for (int i = 0; i < 4096; i++)
		sum += buf[i];
	syscall(SYS_exit_group, tls_mark == 42 && sum == 4096 ? 0 : 3);
	return 0;
}

static void leader_exit(void)
{
	pid_t p = fork();
	if (p == 0) {
		char own[65536] __attribute__((aligned(16))); /* 最初のスレッドのスタックの上のスタック */
		char buf[4096];
		memset(buf, 1, sizeof buf);
		tls_mark = 42;
		if (clone(leader_child, own + sizeof own, CLONE_THREAD | CLONE_SIGHAND | CLONE_VM, buf) < 0)
			_exit(4);
		syscall(SYS_exit, 9);
	}
	int st;
	check(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "thread: 最初のスレッドが終わっても、そのスタックの上のスレッドが続く (CLONE_SETTLS なしは親の TLS)");
}

/* ITIMER_PROF の SIGPROF は CPU を使ったスレッドに届く (ydkproc は最初のスレッドに送っていた) */
static __thread int prof_hits;

static void on_prof(int s)
{
	(void)s;
	prof_hits++;
}

static void *prof_worker(void *a)
{
	(void)a;
	volatile unsigned long x = 0;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		for (int i = 0; i < 1000000; i++)
			x += i;
		clock_gettime(CLOCK_MONOTONIC, &t1);
	} while ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 400);
	return (void *)(long)prof_hits;
}

static void itimer_prof(void)
{
	struct sigaction sa = {0}, old;
	sa.sa_handler = on_prof;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGPROF, &sa, &old);
	struct itimerval it = {{0, 10000}, {0, 10000}}, z = {{0, 0}, {0, 0}};
	check(setitimer(ITIMER_PROF, &it, NULL) == 0, "itimer: ITIMER_PROF");
	pthread_t th;
	void *r = NULL;
	pthread_create(&th, NULL, prof_worker, NULL);
	pthread_join(th, &r);
	setitimer(ITIMER_PROF, &z, NULL);
	sigaction(SIGPROF, &old, NULL);
	long w = (long)r;
	check(w >= 10 && prof_hits <= w / 4, "itimer: SIGPROF は CPU を使ったスレッドに届く (0.4 秒で 10 回以上、待っている main は少ない)");
}

/*
 * brk を縮めて広げ直すと、外したページは 0 になる (glibc の calloc は広げた brk を 0 とみなして消さない)。
 * ydkproc が確保したまま縮めていて前の中身が残り、cc1 が free の中で落ちていた
 */
static void brk_shrink(void)
{
	/* 途中で printf (malloc が brk を動かす) を呼ばないよう、確かめるのは元に戻してから */
	const long n = 64 * 4096;
	char *cur = sbrk(0), *base = (char *)(((unsigned long)cur + 4095) & ~4095UL);
	int grow = brk(base + n) == 0, regrow = 0, zero = 1;
	if (grow) {
		memset(base, 0xaa, n);
		regrow = brk(base) == 0 && brk(base + n) == 0;
		for (long i = 0; regrow && i < n; i++)
			zero &= base[i] == 0;
	}
	int restored = brk(cur) == 0;
	check(grow, "brk: 広げる");
	check(regrow, "brk: 縮めて広げ直す");
	check(regrow && zero, "brk: 縮めて広げ直したページは 0");
	check(restored, "brk: 元に戻す");
}

/*
 * CPU 時間の時計の POSIX タイマー。Go の CPU プロファイラはスレッドごとに CLOCK_THREAD_CPUTIME_ID のタイマーを
 * SIGEV_THREAD_ID で自分に向けて作り、si_code が SI_TIMER の SIGPROF だけを数える。LKL に渡すと鳴らなかった
 */
static volatile int cpt_hits, cpt_bad;
static void on_cpt(int s, siginfo_t *si, void *uc)
{
	(void)s, (void)uc;
	if (si->si_code == SI_TIMER && si->si_value.sival_int == 4242)
		cpt_hits++;
	else
		cpt_bad++;
}

static void cpu_timers(void)
{
	struct sigaction sa, old;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_cpt;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGUSR2, &sa, &old);
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_THREAD_ID;
	ev.sigev_signo = SIGUSR2;
	ev.sigev_value.sival_int = 4242;
	ev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
	timer_t id;
	int ok = syscall(SYS_timer_create, CLOCK_THREAD_CPUTIME_ID, &ev, &id) == 0;
	check(ok, "cputimer: CLOCK_THREAD_CPUTIME_ID の timer_create");
	if (!ok)
		return;
	struct itimerspec its = {{0, 20000000}, {0, 20000000}}, cur;
	check(syscall(SYS_timer_settime, id, 0, &its, NULL) == 0, "cputimer: timer_settime (20ms ごと)");
	/* 計算で CPU を使う (時計を読んでばかりだと、ほとんど ydkproc の vDSO の中にいて非同期の配送が遅れる) */
	volatile unsigned long x = 0;
	struct timespec t0, t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
	do {
		for (int i = 0; i < 1000000; i++)
			x += i;
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	} while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 400);
	check(syscall(SYS_timer_gettime, id, &cur) == 0 && cur.it_interval.tv_nsec == 20000000,
	      "cputimer: timer_gettime の間隔");
	check(syscall(SYS_timer_delete, id) == 0, "cputimer: timer_delete");
	sigaction(SIGUSR2, &old, NULL);
	check(cpt_hits >= 5 && !cpt_bad, "cputimer: CPU を 0.4 秒使う間に SI_TIMER のシグナルが 5 回以上届く");
	if (cpt_hits < 5 || cpt_bad)
		printf("     (SI_TIMER %d 回、ほか %d 回。タイマーの番号 %#lx)\n", cpt_hits, cpt_bad, (long)(intptr_t)id);
}

/*
 * mq_notify の SIGEV_THREAD。カーネルは sigev_value.sival_ptr が指す 32 バイトの cookie も読む。ydkproc が
 * sigevent だけをコピーしていて、ydkd の中の同じ番地を読んで ydkd ごと落ちていた (stress-ng の mq)
 */
static volatile int mqn_called;
static void on_mq(union sigval v)
{
	mqn_called = v.sival_int == 77 ? 1 : 2;
}

static void mq_notify_thread(void)
{
	struct mq_attr at = {0, 4, 64, 0};
	mq_unlink("/compattest");
	mqd_t q = mq_open("/compattest", O_CREAT | O_RDWR, 0600, &at);
	check(q != (mqd_t)-1, "mq: mq_open");
	if (q == (mqd_t)-1)
		return;
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_THREAD;
	ev.sigev_notify_function = on_mq;
	ev.sigev_value.sival_int = 77;
	check(mq_notify(q, &ev) == 0, "mq: mq_notify (SIGEV_THREAD)");
	check(mq_send(q, "x", 1, 0) == 0, "mq: mq_send");
	for (int i = 0; i < 200 && !mqn_called; i++)
		usleep(10000);
	check(mqn_called == 1, "mq: SIGEV_THREAD の関数が sigev_value 付きで呼ばれる");
	mq_close(q);
	mq_unlink("/compattest");
}

/* x87 の制御語は Linux の既定 (0x37f、64 ビットの精度)。Windows のスレッドは 0x27f で始まり、long double の計算が
 * ずれていた (stress-ng の trig の cosl) */
static unsigned short fpu_cw(void)
{
	unsigned short v;
	__asm__ volatile("fnstcw %0" : "=m"(v));
	return v;
}

static void *fpu_cw_thread(void *a)
{
	(void)a;
	return (void *)(long)fpu_cw();
}

static void fpu_defaults(void)
{
	check(fpu_cw() == 0x37f, "fpu: 最初のスレッドの x87 の制御語が 0x37f");
	pthread_t t;
	void *r = NULL;
	pthread_create(&t, NULL, fpu_cw_thread, NULL);
	pthread_join(t, &r);
	check((long)r == 0x37f, "fpu: pthread の x87 の制御語が 0x37f");
}

/*
 * SysV の共有メモリは、IPC_RMID の後も写しているプロセスがある間は残り、id で shmat できる (GTK は MIT-SHM の区画を
 * X のサーバーが shmat する前に IPC_RMID する。yadokari では LKL が shmat を知らず、その場で消えていた)
 */
static int shm_gone(int id)
{
	struct shmid_ds ds;
	return shmctl(id, IPC_STAT, &ds) < 0 && (errno == EINVAL || errno == EIDRM);
}

/* 終わった子が写していた区画が消えるまで待つ (yadokari は子の Windows のプロセスがハンドルを閉じてから数え直す) */
static int shm_gone_soon(int id)
{
	for (int i = 0; i < 300; i++) {
		if (shm_gone(id))
			return 1;
		usleep(10000);
	}
	return 0;
}

static int put(int fd, const void *p, size_t n)
{
	return write(fd, p, n) == (ssize_t)n;
}

static int get(int fd, void *p, size_t n)
{
	return read(fd, p, n) == (ssize_t)n;
}

/* 子を作り、子が区画を写して 1 バイト書くまで待つ。子は親が書くまで待ってから how で終わる */
static pid_t shm_child(int id, int fds[2], int how)
{
	int up[2];
	if (pipe(up) || pipe(fds))
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		char c = 1;
		close(fds[1]);
		if (shmat(id, NULL, 0) == (void *)-1)
			c = 0;
		if (!put(up[1], &c, 1) || !get(fds[0], &c, 1))
			_exit(3);
		if (how == 1)
			execl("/bin/true", "true", (char *)NULL);
		if (how == 2)
			for (;;)
				pause();
		_exit(0);
	}
	char c = 0;
	int ok = get(up[0], &c, 1) && c;
	close(up[0]), close(up[1]), close(fds[0]);
	return ok ? pid : -1;
}

static void sysv_shm(void)
{
	struct shmid_ds ds;
	int id = shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0600);
	char *p = shmat(id, NULL, 0);
	check(id >= 0 && p != (void *)-1, "shm: shmget と shmat");
	if (p == (void *)-1)
		return;
	strcpy(p, "compat");
	check(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1, "shm: shmat した区画の shm_nattch は 1");
	check(shmctl(id, IPC_RMID, NULL) == 0, "shm: 写したまま IPC_RMID");
	char *q = shmat(id, NULL, 0);
	check(q != (void *)-1 && !strcmp(q, "compat"), "shm: IPC_RMID の後も id で shmat でき、中身は同じ");
	check(shmctl(id, IPC_STAT, &ds) == 0 && (ds.shm_perm.mode & SHM_DEST), "shm: IPC_STAT に SHM_DEST");
	if (q != (void *)-1)
		shmdt(q);
	check(!shm_gone(id), "shm: 写しているものが残っていれば消えない");
	shmdt(p);
	check(shm_gone(id), "shm: 最後の shmdt で消える");

	/* 同じ鍵の区画を写したまま IPC_RMID すると、鍵は新しい区画を指す */
	key_t key = 0x59440000 | (getpid() & 0xffff);
	id = shmget(key, 4096, IPC_CREAT | 0600);
	p = shmat(id, NULL, 0);
	shmctl(id, IPC_RMID, NULL);
	int id2 = shmget(key, 4096, IPC_CREAT | 0600);
	check(id2 >= 0 && id2 != id, "shm: 写したまま IPC_RMID した鍵の shmget は新しい区画");
	shmctl(id2, IPC_RMID, NULL);
	shmdt(p);

	/* 子が写していれば残り、子の終わり方 (exit、execve、SIGKILL) で消える */
	static const char *const how[] = {"exit", "execve", "SIGKILL"};
	for (int h = 0; h < 3; h++) {
		char what[96];
		int fds[2];
		id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		pid_t pid = shm_child(id, fds, h);
		shmctl(id, IPC_RMID, NULL);
		snprintf(what, sizeof what, "shm: IPC_RMID の後も子 (%s で終わる) が写していれば残る", how[h]);
		check(pid > 0 && !shm_gone(id), what);
		check(put(fds[1], "x", 1), "shm: 子に知らせる");
		close(fds[1]);
		if (h == 2)
			kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		snprintf(what, sizeof what, "shm: 子が %s で終わると消える", how[h]);
		check(shm_gone_soon(id), what);
	}

	/* fork した子は親の写像を受け継ぐ */
	id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
	p = shmat(id, NULL, 0);
	shmctl(id, IPC_RMID, NULL);
	pid_t pid = fork();
	if (pid == 0) {
		usleep(200000);
		_exit(strcmp(p, "fork") ? 1 : 0);
	}
	strcpy(p, "fork");
	shmdt(p);
	check(!shm_gone(id), "shm: 親が外しても、受け継いだ子が写していれば残る");
	int st = -1;
	waitpid(pid, &st, 0);
	check(st == 0, "shm: 受け継いだ子に親の書いたものが見える");
	check(shm_gone_soon(id), "shm: 受け継いだ子が終わると消える");

	if (geteuid() != 0)
		return;
	/* 持ち主でないユーザーの IPC_RMID は EPERM */
	id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0644);
	pid = fork();
	if (pid == 0) {
		if (setuid(65534))
			_exit(2);
		_exit(shmctl(id, IPC_RMID, NULL) < 0 && errno == EPERM ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	check(st == 0 && !shm_gone(id), "shm: 持ち主でないユーザーの IPC_RMID は EPERM");
	shmctl(id, IPC_RMID, NULL);

	/* IPC の名前空間ごとの id は別の区画 (新しい名前空間の最初の区画は、どちらも同じ id になる) */
	int a[2], b[2];
	if (pipe(a) || pipe(b))
		return;
	pid_t pa = fork();
	if (pa == 0) {
		char c;
		if (unshare(CLONE_NEWIPC))
			_exit(2);
		int i = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		char *m = shmat(i, NULL, 0);
		strcpy(m, "A");
		if (!put(a[1], &i, sizeof i) || !get(b[0], &c, 1))
			_exit(3);
		_exit(strcmp(m, "A") ? 1 : 0);
	}
	int ia = -1, ib = -1;
	if (!get(a[0], &ia, sizeof ia))
		ia = -1;
	pid_t pb = fork();
	if (pb == 0) {
		if (unshare(CLONE_NEWIPC))
			_exit(2);
		int i = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		char *m = shmat(i, NULL, 0);
		int ok = m[0] == 0;
		strcpy(m, "B");
		if (!put(a[1], &i, sizeof i))
			_exit(3);
		_exit(ok ? 0 : 1);
	}
	if (!get(a[0], &ib, sizeof ib))
		ib = -2;
	int sb = -1, sa = -1;
	waitpid(pb, &sb, 0);
	check(put(b[1], "x", 1), "shm: 子に知らせる");
	waitpid(pa, &sa, 0);
	if (WIFEXITED(sa) && WEXITSTATUS(sa) == 2)
		return; /* unshare できない */
	check(ia == ib && sa == 0 && sb == 0, "shm: 別の IPC の名前空間の同じ id の区画は中身が別");
	close(a[0]), close(a[1]), close(b[0]), close(b[1]);
}

/* memfd の封印 (fcntl F_ADD_SEALS / F_GET_SEALS)。MMU の無い LKL では memfd が ramfs で、封印が EINVAL だった
 * (Firefox は共有メモリを封印できないと止まる。LKL のパッチ 0010) */
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 0x0008U
#endif
#ifndef F_SEAL_EXEC
#define F_SEAL_EXEC 0x0020
#endif
static void memfd_seals(void)
{
	char b[16] = "abcdefgh";
	int fd = memfd_create("seals", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	check(fd >= 0 && fcntl(fd, F_GET_SEALS) == 0, "seals: MFD_ALLOW_SEALING の memfd は封印なし");
	check(ftruncate(fd, 8192) == 0 && pwrite(fd, b, 8, 0) == 8, "seals: 大きさを決めて書く");
	check(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) == 0 &&
		      fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW),
	      "seals: F_SEAL_SHRINK と F_SEAL_GROW を足す");
	check(ftruncate(fd, 4096) == -1 && errno == EPERM, "seals: F_SEAL_SHRINK で縮められない");
	check(ftruncate(fd, 16384) == -1 && errno == EPERM, "seals: F_SEAL_GROW で伸ばせない");
	check(ftruncate(fd, 8192) == 0, "seals: 同じ大きさの ftruncate は通る");
	check(pwrite(fd, b, 8, 100) == 8, "seals: 中には書ける");
	check(pwrite(fd, b, 8, 8190) == 2, "seals: F_SEAL_GROW で末尾をまたぐ書き込みは末尾まで");
	check(pwrite(fd, b, 8, 8192) == -1 && errno == EPERM, "seals: F_SEAL_GROW で末尾から先には書けない");
	/* 封印は i ノードに付く: 別の fd と fork の子からも見える */
	char path[64];
	snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
	int fd2 = open(path, O_RDWR);
	check(fd2 >= 0 && fcntl(fd2, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW), "seals: 開き直した fd にも見える");
	pid_t pid = fork();
	if (pid == 0)
		_exit(fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW) ? 0 : 1);
	int st = -1;
	waitpid(pid, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "seals: fork の子にも見える");
	void *rw = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(rw != MAP_FAILED, "seals: F_SEAL_FUTURE_WRITE の前は書ける mmap ができる");
	if (rw != MAP_FAILED)
		munmap(rw, 8192);
	check(fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0, "seals: F_SEAL_FUTURE_WRITE を足す");
	check(pwrite(fd, b, 8, 0) == -1 && errno == EPERM, "seals: F_SEAL_FUTURE_WRITE で書けない");
	rw = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(rw == MAP_FAILED && errno == EPERM, "seals: F_SEAL_FUTURE_WRITE で書ける共有の mmap はできない");
	if (rw != MAP_FAILED)
		munmap(rw, 8192);
	char *ro = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
	check(ro != MAP_FAILED && !memcmp(ro + 100, "abcdefgh", 8), "seals: 読むだけの mmap はできる");
	if (ro != MAP_FAILED)
		munmap(ro, 8192);
	check(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EPERM,
	      "seals: F_SEAL_SEAL の後は足せない");
	close(fd2);
	close(fd);
	fd = memfd_create("noseal", MFD_CLOEXEC);
	check(fd >= 0 && fcntl(fd, F_GET_SEALS) == F_SEAL_SEAL &&
		      fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == -1 && errno == EPERM,
	      "seals: MFD_ALLOW_SEALING が無ければ封印できない");
	close(fd);
	fd = memfd_create("noexec", MFD_CLOEXEC | MFD_NOEXEC_SEAL);
	check(fd >= 0 && (fcntl(fd, F_GET_SEALS) & F_SEAL_EXEC), "seals: MFD_NOEXEC_SEAL は F_SEAL_EXEC");
	close(fd);
	/* 書ける共有の写像に書いてから F_SEAL_FUTURE_WRITE で封印する (Firefox の共有メモリの freeze)。写像に書いた
	 * 内容は、封印の後も read、新しい読むだけの写像、fork の子から見える (yadokari は写像を ydkd の区画に持ち、
	 * ファイルへの書き戻しの pwrite は封印の後は EPERM になるので、封印の前に書き戻す) */
	fd = memfd_create("freeze", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	char *w = fd >= 0 && ftruncate(fd, 8192) == 0 ? mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	check(w != MAP_FAILED, "freeze: 書ける共有の写像");
	if (w != MAP_FAILED) {
		memcpy(w + 4096 + 10, "frozen!", 8);
		check(fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_SHRINK | F_SEAL_GROW) == 0, "freeze: 封印する");
		munmap(w, 8192);
		char rb[8] = "";
		check(pread(fd, rb, 8, 4096 + 10) == 8 && !memcmp(rb, "frozen!", 8), "freeze: 写像に書いた内容を read で読める");
		char *r2 = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
		check(r2 != MAP_FAILED && !memcmp(r2 + 4096 + 10, "frozen!", 8), "freeze: 新しい読むだけの写像でも見える");
		pid = fork();
		if (pid == 0) {
			char *r3 = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
			_exit(r3 != MAP_FAILED && !memcmp(r3 + 4096 + 10, "frozen!", 8) ? 0 : 1);
		}
		st = -1;
		waitpid(pid, &st, 0);
		check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "freeze: fork の子が写しても見える");
		if (r2 != MAP_FAILED)
			munmap(r2, 8192);
	}
	close(fd);
	/* ふつうの tmpfs (ramfs) のファイルは封印できない (Linux の tmpfs は EPERM、ほかのファイルシステムは EINVAL) */
	fd = open("/dev/shm", O_RDWR | O_TMPFILE, 0600);
	if (fd >= 0) {
		check(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == -1, "seals: /dev/shm のファイルは封印できない");
		close(fd);
	}
}

/*
 * 隣り合う 2 つの予約にまたがる MAP_FIXED (Go はヒープを 64MB ずつ隣に予約し、つながった予約をまたいで写す。
 * Windows の確保は予約をまたげず、go vet が runtime の out of memory で落ちていた)
 */
static void fixed_span(void)
{
	const size_t A = 64u << 20;
	char *probe = mmap(NULL, 2 * A + (1u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (probe == MAP_FAILED) {
		check(0, "span: 空いた範囲を探す");
		return;
	}
	munmap(probe, 2 * A + (1u << 20));
	char *h = (char *)(((unsigned long)probe + 0xffff) & ~0xfffful);
	/* 番地の希望 (MAP_FIXED なし) で 2 つ別々に予約する。隣に置かれなければ試せない */
	char *a = mmap(h, A, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *b = mmap(h + A, A, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a != h || b != h + A) {
		printf("skip span: 希望の番地に置かれない (%p %p)\n", (void *)a, (void *)b);
		if (a != MAP_FAILED)
			munmap(a, A);
		if (b != MAP_FAILED)
			munmap(b, A);
		return;
	}
	/* 大きいもの (遅延コミットの道) と小さいもの (すぐ確保する道) */
	char *m = mmap(h + A - (4u << 20), 16u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	int ok = m == h + A - (4u << 20);
	if (ok) {
		m[0] = 1;
		m[(16u << 20) - 1] = 2;
		ok = m[0] == 1 && m[(16u << 20) - 1] == 2;
	}
	check(ok, "span: 2 つの予約にまたがる 16MB の MAP_FIXED で読み書きできる");
	char *s = mmap(h + A - 65536, 131072, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	ok = s == h + A - 65536 && s[0] == 0 && s[131071] == 0;
	if (ok) {
		s[0] = 3;
		s[131071] = 4;
	}
	check(ok, "span: またがる 128KB の MAP_FIXED は 0 で埋まる");
	char *n = mmap(h + A - (4u << 20), 16u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(n == h + A - (4u << 20), "span: またがる範囲を PROT_NONE の MAP_FIXED に戻せる");
	check(munmap(h, 2 * A) == 0, "span: 全体を munmap する");
}

/*
 * O_DIRECT (gVisor の fcntl_test と open_test)。ydkd は O_DIRECT を外していたので、F_GETFL に出ず、ディレクトリを
 * O_DIRECT で開いても EINVAL にならなかった。LKL は読み書きをページキャッシュを通すものにする (パッチ 0022)
 */
static void odirect(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s/compat-odirect.%d", dir, (int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0600);
	check(fd >= 0 && (fcntl(fd, F_GETFL) & O_DIRECT), "odirect: O_DIRECT で開いたファイルの F_GETFL に O_DIRECT がある");
	void *b = NULL;
	if (fd >= 0 && !posix_memalign(&b, 4096, 8192)) {
		memset(b, 'd', 8192);
		check(pwrite(fd, b, 8192, 0) == 8192, "odirect: 書ける");
		memset(b, 0, 8192);
		check(pread(fd, b, 8192, 0) == 8192 && ((char *)b)[8191] == 'd', "odirect: 読める");
		check(fcntl(fd, F_SETFL, 0) == 0 && !(fcntl(fd, F_GETFL) & O_DIRECT) &&
			      fcntl(fd, F_SETFL, O_DIRECT) == 0 && (fcntl(fd, F_GETFL) & O_DIRECT),
		      "odirect: F_SETFL で外して付け直せる");
	}
	free(b);
	if (fd >= 0)
		close(fd);
	unlink(path);
	errno = 0;
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_DIRECT);
	check(fd < 0 && errno == EINVAL, "odirect: ディレクトリは O_DIRECT で開けない (EINVAL)");
	if (fd >= 0)
		close(fd);
	int p[2];
	if (pipe(p) == 0) {
		check(fcntl(p[1], F_SETFL, O_DIRECT) == 0 && (fcntl(p[1], F_GETFL) & O_DIRECT),
		      "odirect: パイプの F_SETFL の O_DIRECT (パケットの形) が残る");
		close(p[0]);
		close(p[1]);
	}
}

/*
 * 読むだけの fd の MAP_SHARED を残したまま、書ける fd で MAP_SHARED を作って書く (Python の test_mmap の
 * test_access_parameter)。ydkd は先の読むだけの fd でファイルの参照を持ち、それで書き戻そうとして失敗していた
 */
static void shared_ro_then_rw(const char *dir)
{
	char path[256], got[16] = {0};
	snprintf(path, sizeof path, "%s/compat-rorw.%d", dir, (int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || write(fd, "aaaaaaaaaa", 10) != 10) {
		check(0, "shared_ro_then_rw: ファイルを作れる");
		if (fd >= 0)
			close(fd);
		return;
	}
	close(fd);
	int rfd = open(path, O_RDONLY), wfd = open(path, O_RDWR);
	char *r = rfd >= 0 ? mmap(NULL, 10, PROT_READ, MAP_SHARED, rfd, 0) : MAP_FAILED;
	char *w = wfd >= 0 ? mmap(NULL, 10, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0) : MAP_FAILED;
	if (r != MAP_FAILED && w != MAP_FAILED) {
		memset(w, 'c', 10);
		check(msync(w, 10, MS_SYNC) == 0 && pread(rfd, got, 10, 0) == 10 && !memcmp(got, "cccccccccc", 10),
		      "shared_ro_then_rw: msync の後、read で書いた中身が見える");
		check(r[9] == 'c', "shared_ro_then_rw: 読むだけの写像にも見える");
		munmap(w, 10);
		munmap(r, 10);
		memset(got, 0, sizeof got);
		int fd2 = open(path, O_RDONLY);
		check(fd2 >= 0 && read(fd2, got, 10) == 10 && !memcmp(got, "cccccccccc", 10),
		      "shared_ro_then_rw: munmap の後に開き直しても書いた中身がある");
		if (fd2 >= 0)
			close(fd2);
	} else {
		check(0, "shared_ro_then_rw: 写せる");
	}
	if (rfd >= 0)
		close(rfd);
	if (wfd >= 0)
		close(wfd);
	unlink(path);
}

/*
 * 同じファイルの 64KB を MAP_SHARED | MAP_FIXED で 8192 回写す (Go の runtime の TestMemmoveOverflow は 49152 回)。
 * ydkproc の共有の写像の表が 4096 個までで、4094 個目で ENOMEM になっていた
 */
static void many_shared_maps(const char *dir)
{
	enum { N = 8192, SZ = 65536 };
	char path[256];
	snprintf(path, sizeof path, "%s/compat-manymaps.%d", dir, (int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	char *buf = calloc(1, SZ);
	if (fd < 0 || !buf) {
		check(0, "many_shared_maps: ファイルを作れる");
		free(buf);
		return;
	}
	strcpy(buf, "manymaps");
	if (write(fd, buf, SZ) != SZ)
		check(0, "many_shared_maps: 書ける");
	/* Go の試験と同じく、範囲を探して外してから MAP_FIXED で埋める (ydkproc は placeholder でない予約の途中には
	 * 共有の写像を置けない。internal/backlog.md の「小さいもの・決めること」) */
	char *base = mmap(NULL, (size_t)N * SZ, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (base != MAP_FAILED)
		munmap(base, (size_t)N * SZ);
	int ok = base != MAP_FAILED, done = 0;
	for (int i = 0; ok && i < N; i++, done++)
		ok = mmap(base + (size_t)i * SZ, SZ, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
	check(ok, "many_shared_maps: 同じファイルを 8192 回 MAP_SHARED で写せる");
	if (ok)
		check(!strcmp(base + (size_t)(N - 1) * SZ, "manymaps"), "many_shared_maps: 最後の写像からも中身が読める");
	if (base != MAP_FAILED)
		munmap(base, (size_t)N * SZ);
	if (!ok)
		printf("     (%d 個目で失敗: %s)\n", done, strerror(errno));
	free(buf);
	close(fd);
	unlink(path);
}

/*
 * ファイルの私有の写像の MADV_DONTNEED は、次に触るとファイルの中身に戻る (0 にならない)。ydkproc はビューにしない
 * ファイルの写像 (hostfs のファイル、大きな実行ファイルのセグメント) を私有のメモリに読み込むので、0 にしていた
 * (Bun の単体の実行ファイルの claude が '\0' の構文エラーで落ちた)。この試験は hostfs から動かすので /proc/self/exe で
 */
static void dontneed_file(void)
{
	char want[4096], *m;
	int fd = open("/proc/self/exe", O_RDONLY);
	if (fd < 0 || read(fd, want, sizeof want) != sizeof want) {
		check(0, "dontneed_file: 自分の実行ファイルを読める");
		if (fd >= 0)
			close(fd);
		return;
	}
	m = mmap(NULL, sizeof want, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	check(m != MAP_FAILED && !memcmp(m, want, sizeof want), "dontneed_file: MAP_PRIVATE で写せる");
	if (m != MAP_FAILED) {
		check(madvise(m, sizeof want, MADV_DONTNEED) == 0 && !memcmp(m, want, sizeof want),
		      "dontneed_file: MADV_DONTNEED の後もファイルの中身");
		munmap(m, sizeof want);
	}
	close(fd);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	memfd_seals();
	fpu_defaults();
	brk_shrink();
	cpu_timers();
	mq_notify_thread();
	big_rw(dir);
	map_renamed(dir);
	cpus();
	args();
	poll_widths();
	old_getdents();
	altstack();
	clone3_fork();
	clone3_stack();
	futexes();
	far_timeout();
	holes();
	lazy_maps();
	misc();
	leader_exit();
	itimer_prof();
	sysv_shm();
	fixed_span();
	odirect(dir);
	shared_ro_then_rw(dir);
	many_shared_maps(dir);
	dontneed_file();
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
