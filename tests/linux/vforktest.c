/*
 * vfork と posix_spawn の確かめ (internal/history/perf-log.md の「vfork / posix_spawn を親のプロセスの中で」)。vforktest [回数]
 * 無いパスの ENOENT、vfork の子の _exit、子の getpid と親のメモリへの書き込み、別のスレッドがシグナルを受ける間の
 * posix_spawn と親のハンドラ、子の chdir と dup2、exec の前に止まった子への SIGKILL、子の execve の失敗、system()。
 * VFORKTEST_HOLD=秒 で終わる前に止まる (外からハンドルの数を見る)。YDK_NOVFORK=1 の ydkd (fork で代わりにする) では
 * ENOENT と親のメモリへの書き込みが NG になる (Linux と違う、前からの形)
 * clone(CLONE_VM|CLONE_VFORK|CLONE_FILES) の子が開いた fd を親が使う (pasta の NS_CALL の形)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static volatile int got_usr1, got_usr2, got_chld;
static void h_usr1(int s) { (void)s; got_usr1++; }
static void h_usr2(int s) { (void)s; got_usr2++; }
static void h_chld(int s) { (void)s; got_chld++; }
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "OK " : "NG "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static volatile int files_fd = -1, files_nl = -1;
static int files_child(void *a)
{
	(void)a;
	files_fd = open("/dev/null", O_RDONLY);
	files_nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
	return 0;
}
static int files_exec_child(void *a)
{
	(void)a;
	execl("/bin/true", "true", (char *)0);
	_exit(127);
}

static volatile int stop;
static void *pinger(void *a)
{
	(void)a;
	while (!stop) {
		kill(getpid(), SIGUSR2);
		usleep(200);
	}
	return NULL;
}

/* 自分の子を /proc から探して SIGKILL する (親は posix_spawn の中で止まっている) */
static void *killer(void *a)
{
	(void)a;
	usleep(300000);
	pid_t me = getpid();
	DIR *d = opendir("/proc");
	struct dirent *e;
	int n = 0;
	while (d && (e = readdir(d))) {
		char p[300], buf[512];
		snprintf(p, sizeof p, "/proc/%s/stat", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(buf, sizeof buf, f)) {
			char *q = strrchr(buf, ')');
			int ppid = 0;
			char st;
			if (q && sscanf(q + 2, "%c %d", &st, &ppid) == 2 && ppid == me) {
				kill(atoi(e->d_name), SIGKILL);
				n++;
			}
		}
		fclose(f);
	}
	if (d)
		closedir(d);
	return (void *)(long)n;
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 200;
	setvbuf(stdout, NULL, _IOLBF, 0);
	int st;
	pid_t p, c;
	char *tv[] = {"true", NULL};

	char *av[] = {"nope", NULL};
	int r = posix_spawn(&p, "/nonexistent/x", NULL, NULL, av, environ);
	CHECK(r == ENOENT, "無いパスの posix_spawn は ENOENT (%d)", r);
	if (r == 0)
		waitpid(p, &st, 0);

	c = vfork();
	if (c == 0)
		_exit(3);
	CHECK(c > 0 && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 3, "vfork の子の _exit(3) (0x%x)", st);

	volatile pid_t cp = 0;
	pid_t me = getpid();
	c = vfork();
	if (c == 0) {
		cp = getpid();
		_exit(0);
	}
	waitpid(c, &st, 0);
	CHECK(cp == c && cp != me && getpid() == me, "vfork の子の getpid は子の pid (%d、子 %d、親 %d)", (int)cp, (int)c, (int)me);

	/* 子は親のハンドラを SIG_DFL に戻す (glibc の __spawni_child)。親のものは残る */
	signal(SIGUSR1, h_usr1);
	signal(SIGUSR2, h_usr2);
	signal(SIGCHLD, h_chld);
	pthread_t th;
	pthread_create(&th, NULL, pinger, NULL);
	int bad = 0;
	double t0 = now();
	for (int i = 0; i < n; i++) {
		if (posix_spawn(&p, "/bin/true", NULL, NULL, tv, environ) != 0 || waitpid(p, &st, 0) != p || st != 0)
			bad++;
	}
	double t1 = now();
	stop = 1;
	pthread_join(th, NULL);
	raise(SIGUSR1);
	CHECK(bad == 0 && got_usr1 == 1 && got_usr2 > 0, "別のスレッドがシグナルを受けながら posix_spawn %d 回 (失敗 %d、USR1 %d、USR2 %d、CHLD %d)",
	      n, bad, got_usr1, got_usr2, got_chld);
	printf("posix_spawn /bin/true            %10.1f µs/回\n", (t1 - t0) / n * 1e6);

	/* 子の chdir と dup2 は親に及ばない */
	char cwd0[256], cwd1[256];
	if (!getcwd(cwd0, sizeof cwd0))
		cwd0[0] = 0;
	int pfd[2];
	if (pipe(pfd) < 0)
		return 2;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addchdir_np(&fa, "/");
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	char *pw[] = {"pwd", NULL};
	r = posix_spawn(&p, "/bin/pwd", &fa, NULL, pw, environ);
	close(pfd[1]);
	char out[64] = "";
	ssize_t k = read(pfd[0], out, sizeof out - 1);
	close(pfd[0]);
	waitpid(p, &st, 0);
	if (!getcwd(cwd1, sizeof cwd1))
		cwd1[0] = 0;
	CHECK(r == 0 && k > 0 && !strncmp(out, "/\n", 2) && !strcmp(cwd0, cwd1), "子の chdir と dup2 (子 '%.*s'、親 %s)", (int)(k > 0 ? k - 1 : 0), out, cwd1);
	posix_spawn_file_actions_destroy(&fa);

	/* exec の前に止まった子 (FIFO を開く) を SIGKILL: 親の posix_spawn が戻り、子はシグナルで終わる */
	unlink("/tmp/vforktest.fifo");
	mkfifo("/tmp/vforktest.fifo", 0600);
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/tmp/vforktest.fifo", O_RDONLY, 0);
	pthread_t kt;
	pthread_create(&kt, NULL, killer, NULL);
	t0 = now();
	r = posix_spawn(&p, "/bin/true", &fa, NULL, tv, environ);
	void *killed;
	pthread_join(kt, &killed);
	int w = r == 0 ? waitpid(p, &st, 0) : -1;
	CHECK(w == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "exec の前に止まった子を SIGKILL (r %d、%ld 個殺した、0x%x、%.0f ms)", r,
	      (long)killed, st, (now() - t0) * 1e3);
	posix_spawn_file_actions_destroy(&fa);
	unlink("/tmp/vforktest.fifo");

	/* 子が execve に失敗したら親に戻る (vfork の子で execve の失敗、その後 _exit) */
	c = vfork();
	if (c == 0) {
		execl("/nonexistent/y", "y", NULL);
		_exit(errno == ENOENT ? 42 : 1);
	}
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "vfork の子の execve の失敗から _exit (0x%x)", st);

	/* system() (posix_spawn で /bin/sh -c) */
	t0 = now();
	for (int i = 0; i < 20; i++)
		r = system("exit 5");
	CHECK(WIFEXITED(r) && WEXITSTATUS(r) == 5, "system(\"exit 5\") (0x%x、%.0f µs/回)", r, (now() - t0) / 20 * 1e6);

	/* CLONE_FILES: 子の開いた fd (ファイルと netlink のソケット) が親にある */
	static char stk[64 * 1024];
	c = clone(files_child, stk + sizeof stk, CLONE_VM | CLONE_VFORK | CLONE_FILES | SIGCHLD, NULL);
	int wc = c > 0 ? waitpid(c, &st, 0) : -1;
	int ok1 = files_fd >= 0 && fcntl(files_fd, F_GETFD) >= 0, ok2 = files_nl >= 0 && fcntl(files_nl, F_GETFD) >= 0;
	CHECK(wc == c && ok1 && ok2, "CLONE_VM|CLONE_VFORK|CLONE_FILES の子の fd が親にある (c %d、fd %d %d、nl %d %d)", (int)c, files_fd, ok1,
	      files_nl, ok2);
	if (files_fd >= 0)
		close(files_fd);
	if (files_nl >= 0)
		close(files_nl);
	/* 子の execve は fd の表を分けてから O_CLOEXEC を閉じる。親の O_CLOEXEC の fd は残る */
	int cfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	c = clone(files_exec_child, stk + sizeof stk, CLONE_VM | CLONE_VFORK | CLONE_FILES | SIGCHLD, NULL);
	wc = c > 0 ? waitpid(c, &st, 0) : -1;
	ok1 = cfd >= 0 && fcntl(cfd, F_GETFD) >= 0;
	CHECK(wc == c && WIFEXITED(st) && WEXITSTATUS(st) == 0 && ok1, "CLONE_FILES の子が exec しても親の O_CLOEXEC の fd は残る (c %d、0x%x、fd %d %d)",
	      (int)c, st, cfd, ok1);
	if (cfd >= 0)
		close(cfd);

	printf(fails ? "NG %d 件\n" : "全部 OK\n", fails);
	if (getenv("VFORKTEST_HOLD")) {
		/* 外 (PowerShell) からハンドルの数を見るために止まる */
		printf("READY\n");
		sleep(atoi(getenv("VFORKTEST_HOLD")));
	}
	return fails != 0;
}
