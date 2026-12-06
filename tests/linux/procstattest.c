/*
 * CPU 時間、プロセスの状態、メモリの統計が、実際に使っているものと合うか (top、ps が読む /proc/stat、/proc/loadavg、
 * /proc/<pid>/stat、statm、status、/proc/meminfo)。yadokari では Linux のスレッドが LKL の外 (Windows のスレッド) で
 * 動くので、カーネルが自分で数えると、待っている時間を CPU 時間にしたり (host0、idle_host_task)、LKL の外にいる
 * スレッドを D にして負荷に数えたりしていた。本物の Linux でも同じ結果になる。
 * 最後に "info 名前=値" の行を出す (tests/procstat-check.ps1 が Windows の値と比べる)。
 *   gcc -O2 -pthread -o procstattest tests/linux/procstattest.c
 */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <fcntl.h>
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

static int read_file(const char *path, char *buf, size_t size)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	size_t n = fread(buf, 1, size - 1, f);
	fclose(f);
	buf[n] = 0;
	return (int)n;
}

/* /proc/<path>/stat の欄 (proc(5) の番号。3 は状態) */
static long long stat_field(const char *path, int field, char *state)
{
	char buf[2048];
	if (read_file(path, buf, sizeof buf) <= 0)
		return -1;
	char *p = strrchr(buf, ')');
	if (!p)
		return -1;
	if (state)
		*state = p[2];
	for (int i = 2; i < field && p; i++)
		p = strchr(p + 1, ' ');
	return p ? strtoll(p + 1, NULL, 10) : -1;
}

static long long cputicks(const char *path)
{
	return stat_field(path, 14, NULL) + stat_field(path, 15, NULL);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* syscall を出さずに回る (vDSO の時計は LKL を呼ばない) */
static void spin(double sec)
{
	double end = now() + sec;
	volatile unsigned long x = 0;
	while (now() < end)
		for (int i = 0; i < 100000; i++)
			x++;
}

/* 開いたままの fd を先頭に戻して読む (procps の top の読み方) */
static int reread(int fd, char *buf, size_t size)
{
	if (lseek(fd, 0, SEEK_SET) != 0)
		return -1;
	ssize_t n = read(fd, buf, size - 1);
	buf[n > 0 ? n : 0] = 0;
	return (int)n;
}

/* /proc/stat の cpu の行の合計 (idle と、それ以外)。fd が負なら開いて読む */
static int proc_stat_cpu_fd(int fd, long long *busy, long long *idle, int *ncpu)
{
	static char buf[65536];
	if ((fd >= 0 ? reread(fd, buf, sizeof buf) : read_file("/proc/stat", buf, sizeof buf)) <= 0)
		return -1;
	long long v[10] = {0};
	if (sscanf(buf, "cpu %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
		   &v[6], &v[7], &v[8], &v[9]) < 8)
		return -1;
	*idle = v[3] + v[4];
	*busy = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
	*ncpu = 0;
	for (char *p = buf; (p = strstr(p, "\ncpu")); p++)
		(*ncpu)++;
	return 0;
}

static int proc_stat_cpu(long long *busy, long long *idle, int *ncpu)
{
	return proc_stat_cpu_fd(-1, busy, idle, ncpu);
}

static long long meminfo(const char *key)
{
	char buf[16384];
	if (read_file("/proc/meminfo", buf, sizeof buf) <= 0)
		return -1;
	char *p = strstr(buf, key);
	return p ? strtoll(p + strlen(key), NULL, 10) : -1;
}

static int futex_word;

static void *sleeper(void *arg)
{
	*(volatile pid_t *)arg = gettid();
	while (!__atomic_load_n(&futex_word, __ATOMIC_ACQUIRE))
		syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
	return NULL;
}

static void *burner(void *arg)
{
	*(volatile pid_t *)arg = gettid();
	spin(0.5);
	return NULL;
}

int main(void)
{
	char path[64], st;
	int ncpu_sys = (int)sysconf(_SC_NPROCESSORS_ONLN);

	/* 1. syscall を出さずに回るほかのプロセス: CPU 時間が進み、R に見える */
	pid_t spinner = fork();
	if (spinner == 0) {
		spin(3.0);
		_exit(0);
	}
	usleep(300000);
	snprintf(path, sizeof path, "/proc/%d/stat", spinner);
	long long busy0, idle0, busy1, idle1;
	int ncpu = 0, nk = 0;
	int have_stat = proc_stat_cpu(&busy0, &idle0, &ncpu) == 0;
	/* top と同じく、開いたままの fd を読み直す */
	int sfd = open("/proc/stat", O_RDONLY), mfd = open("/proc/meminfo", O_RDONLY);
	long long kb0, ki0, kb1 = 0, ki1 = 0;
	int have_keep = sfd >= 0 && proc_stat_cpu_fd(sfd, &kb0, &ki0, &nk) == 0;
	double t0 = now();
	long long c0 = cputicks(path);
	sleep(1);
	long long c1 = cputicks(path);
	double el = now() - t0;
	stat_field(path, 3, &st);
	have_stat = have_stat && proc_stat_cpu(&busy1, &idle1, &ncpu) == 0;
	have_keep = have_keep && proc_stat_cpu_fd(sfd, &kb1, &ki1, &nk) == 0;
	check(have_keep && (kb1 + ki1) - (kb0 + ki0) >= el * 100 * ncpu * 0.75,
	      "開いたままの /proc/stat を先頭に戻して読むと、時間が進んでいる");
	char m0[4096], m1[4096];
	check(mfd >= 0 && reread(mfd, m0, sizeof m0) > 0 && reread(mfd, m1, sizeof m1) > 0 && strstr(m1, "MemFree:"),
	      "開いたままの /proc/meminfo を先頭に戻して読める");
	close(sfd);
	close(mfd);
	printf("     回るプロセスの CPU 時間: %lld 刻み (%.2f 秒の間)、状態 %c\n", c1 - c0, el, st);
	check(c1 - c0 >= el * 100 * 0.6 && c1 - c0 <= el * 100 * 1.3, "syscall を出さずに回るプロセスの CPU 時間が経った時間と合う");
	check(st == 'R', "回るプロセスは R");

	/* 2. /proc/stat の cpu の行: CPU の数だけあり、合計が経った時間 x CPU の数、回る分だけ idle でない */
	check(have_stat && ncpu == ncpu_sys, "/proc/stat に CPU の数だけ cpuN の行がある");
	if (have_stat) {
		long long all = (busy1 - busy0) + (idle1 - idle0);
		printf("     /proc/stat: 全部 %lld 刻み、idle でない %lld 刻み (%d CPU、%.2f 秒)\n", all, busy1 - busy0, ncpu, el);
		check(all >= el * 100 * ncpu * 0.75 && all <= el * 100 * ncpu * 1.25, "/proc/stat の cpu の合計が経った時間 x CPU の数");
		check(busy1 - busy0 >= el * 100 * 0.6, "/proc/stat で、回っている CPU 1 つ分は idle でない");
	}
	kill(spinner, SIGKILL);
	waitpid(spinner, NULL, 0);

	/* 3. メモリ: 64MB を触ったほかのプロセスの RES、VIRT、VmRSS */
	int pfd[2];
	if (pipe(pfd) < 0)
		return 1;
	pid_t holder = fork();
	if (holder == 0) {
		size_t n = 64 << 20;
		char *m = malloc(n);
		memset(m, 1, n);
		if (write(pfd[1], "x", 1) != 1)
			_exit(1);
		pause();
		_exit(m[n - 1]); /* 使わないと malloc と memset ごと消される */
	}
	char c;
	check(read(pfd[0], &c, 1) == 1, "64MB を触るプロセスが動いた");
	char buf[4096];
	unsigned long long size = 0, res = 0, shr = 0;
	snprintf(path, sizeof path, "/proc/%d/statm", holder);
	if (read_file(path, buf, sizeof buf) > 0)
		sscanf(buf, "%llu %llu %llu", &size, &res, &shr);
	snprintf(path, sizeof path, "/proc/%d/stat", holder);
	long long rss = stat_field(path, 24, NULL), vsize = stat_field(path, 23, NULL);
	snprintf(path, sizeof path, "/proc/%d/status", holder);
	long long vmrss = -1;
	if (read_file(path, buf, sizeof buf) > 0 && strstr(buf, "VmRSS:"))
		vmrss = strtoll(strstr(buf, "VmRSS:") + 6, NULL, 10);
	printf("     64MB を触ったプロセス: statm %llu %llu %llu、stat vsize %lld rss %lld、VmRSS %lld kB\n", size, res, shr,
	       vsize, rss, vmrss);
	check(res >= (64 << 20) / 4096 && res < (512 << 20) / 4096, "statm の RES が触ったメモリ以上");
	check(size >= res && shr <= res, "statm の VIRT >= RES >= SHR");
	check(rss == (long long)res && vsize >= (long long)size * 4096 - (64 << 20), "stat の rss と vsize が statm と合う");
	check(vmrss >= 64 << 10, "status の VmRSS が触ったメモリ以上");
	kill(holder, SIGKILL);
	waitpid(holder, NULL, 0);

	/* 4. futex で眠るスレッド 30 本: S に見え、負荷に数えない。空いている間 host0 の CPU 時間は進まない */
	pthread_t th[30];
	pid_t tids[30] = {0};
	for (int i = 0; i < 30; i++)
		pthread_create(&th[i], NULL, sleeper, &tids[i]);
	usleep(200000);
	snprintf(path, sizeof path, "/proc/self/task/%d/stat", tids[0]);
	stat_field(path, 3, &st);
	check(st == 'S', "futex で眠るスレッドは S");
	int dstate = 0;
	for (int i = 0; i < 30; i++) {
		snprintf(path, sizeof path, "/proc/self/task/%d/stat", tids[i]);
		stat_field(path, 3, &st);
		dstate += st == 'D';
	}
	check(dstate == 0, "眠っているスレッドに D が無い");
	/* loadavg は 5 秒ごとに数えた数の指数平均なので、スレッドを作った直後 (動き出す前) に数えた分は長く残る。
	 * 眠っている間に増えないことを見る (30 本を数え続けると、11 秒で 4 ほど増える) */
	double la = -1, lb = -1;
	int running = -1, most = 0;
	if (read_file("/proc/loadavg", buf, sizeof buf) > 0)
		sscanf(buf, "%lf", &la);
	long long h0 = cputicks("/proc/1/stat");
	for (int i = 0; i < 110; i++) {
		usleep(100000);
		if (read_file("/proc/loadavg", buf, sizeof buf) > 0 && sscanf(buf, "%*f %*f %*f %d/", &running) == 1 &&
		    running > most)
			most = running;
	}
	long long h1 = cputicks("/proc/1/stat");
	if (read_file("/proc/loadavg", buf, sizeof buf) > 0)
		sscanf(buf, "%lf", &lb);
	printf("     11 秒の間の host0 の CPU 時間 %lld 刻み、loadavg %.2f -> %.2f、走っているタスクは多くて %d\n", h1 - h0,
	       la, lb, most);
	check(h1 - h0 < 50, "空いている間 host0 (と idle_host_task) の CPU 時間が進まない");
	check(la >= 0 && lb >= 0 && lb - la < 1.0, "眠っているスレッドは loadavg に数えない");
	check(most >= 1 && most < 5, "/proc/loadavg の走っているタスクは眠っているスレッドを数えない");
	__atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
	syscall(SYS_futex, &futex_word, FUTEX_WAKE_PRIVATE, 30, NULL, NULL, 0);
	for (int i = 0; i < 30; i++)
		pthread_join(th[i], NULL);

	/* 5. スレッドの CPU 時間と、スレッドが終わった後のプロセスの合計 (getrusage は Windows の値) */
	pid_t btid = 0;
	pthread_t bt;
	pthread_create(&bt, NULL, burner, &btid);
	usleep(400000);
	snprintf(path, sizeof path, "/proc/self/task/%d/stat", btid);
	long long tc = cputicks(path);
	pthread_join(bt, NULL);
	printf("     回るスレッドの 0.4 秒の後の CPU 時間 %lld 刻み\n", tc);
	check(tc >= 25, "syscall を出さずに回るスレッドの CPU 時間が進む");
	for (int i = 0; i < 4; i++) {
		pthread_create(&th[i], NULL, burner, &tids[i]);
	}
	for (int i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	long long proc = cputicks("/proc/self/stat");
	long long rus = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 100 + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 10000;
	printf("     プロセスの CPU 時間: /proc/self/stat %lld 刻み、getrusage %lld 刻み\n", proc, rus);
	check(proc >= 200 && proc - rus <= 5 && rus - proc <= 5, "終わったスレッドを含むプロセスの CPU 時間が getrusage と合う");

	/* 6. 終わった子の CPU 時間は、wait4 で親の RUSAGE_CHILDREN に 1 回だけ入る (子だけのものと、スレッドが先に終わるもの) */
	for (int threads = 0; threads < 2; threads++) {
		struct rusage r0, r1;
		getrusage(RUSAGE_CHILDREN, &r0);
		pid_t k = fork();
		if (k == 0) {
			if (threads) {
				pid_t d0, d1;
				pthread_t a, b;
				pthread_create(&a, NULL, burner, &d0);
				pthread_create(&b, NULL, burner, &d1);
				pthread_join(a, NULL);
				pthread_join(b, NULL);
			} else {
				spin(1.0);
			}
			_exit(0);
		}
		waitpid(k, NULL, 0);
		getrusage(RUSAGE_CHILDREN, &r1);
		double d = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + (r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) +
			   ((r1.ru_utime.tv_usec - r0.ru_utime.tv_usec) + (r1.ru_stime.tv_usec - r0.ru_stime.tv_usec)) / 1e6;
		printf("     1 秒回って終わった子 (%s) の RUSAGE_CHILDREN の増え: %.2f 秒\n", threads ? "スレッド 2 本で 0.5 秒ずつ" : "1 スレッド", d);
		check(d >= 0.7 && d <= 1.3, threads ? "スレッドが終わった子の CPU 時間が親に 1 回だけ入る"
						      : "終わった子の CPU 時間が親に 1 回だけ入る");
	}

	/* 7. swap (Windows ではページファイル): 空きは総量以下 */
	long long swt = meminfo("SwapTotal:"), swf = meminfo("SwapFree:");
	check(swt >= 0 && swf >= 0 && swf <= swt, "SwapFree <= SwapTotal");

	printf("info ncpu=%d\n", ncpu);
	printf("info swap_total_kb=%lld\n", swt);
	printf("info swap_free_kb=%lld\n", swf);
	printf("info mem_total_kb=%lld\n", meminfo("MemTotal:"));
	printf("%s\n", fails ? "失敗あり" : "すべて ok");
	return fails ? 1 : 0;
}
