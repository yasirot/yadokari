/*
 * exec の確かめ (patches/lkl/0026、ydkd の take_leader とスロットの exec_fd)。exectest
 * - main でないスレッドからの exec: そのスレッドがリーダーの pid を引き継ぐ (gettid() == getpid())、/proc/self と
 *   ほかのプロセスからの /proc/<pid> が見える、親の wait4 が終了コードを受ける、回っているプログラムに kill が届く、
 *   setsid の後の pid / pgid / sid、2 回続けての exec (Go → Go → C の形)。root なら pid 名前空間の中でも
 * - fd での exec (execveat の AT_EMPTY_PATH): memfd (CLOEXEC あり・なし、封印)、O_CLOEXEC と O_PATH のファイル。
 *   memfd から動かしたプログラムの /proc/self/exe と、読み込みのために開いた fd が残らないこと。CLOEXEC の fd の
 *   スクリプトは ENOENT (Linux と同じ)
 * - root なら nvidia-cdi-hook の手順: 新しい名前空間で /proc を tmpfs で隠し、pivot_root してから封印した memfd を
 *   execveat する。setuid のプログラムへの exec が後から失敗したら、資格情報が元に戻る (パッチ 0026)
 * - プロセスの実行ファイル (パッチ 0026): ほかのプロセスの /proc/<pid>/exe、exec した子への setpgid が EACCES、
 *   memfd から動かしたプログラムが /proc/self/exe を開いて読み exec し直す。root なら、/proc を隠した所で
 *   /proc/self/exe が ENOENT になり O_PATH の fd の exec が通る、実行だけ許されたファイル (0111) を root でない
 *   ユーザーで exec できる (読めず、dumpable でない)、動かしたファイルのマウントを待たずに外せる (exec に失敗したもの、
 *   外のプログラムを exec したもの、SIGKILL で終わったもの、写像に書いて munmap せずに終わったもの。動いている間は
 *   EBUSY)
 * - AT_EXECFN (execve に渡した名前。fd なら /dev/fd/N、スクリプトならスクリプトの名前)
 * - ETXTBSY (パッチ 0025): 動いているプログラムは書くために開けず、書くために開いているファイルは exec できない。
 *   終わった後、SIGKILL の後、exec に失敗した後、スクリプトの後は書ける。写像に書いて munmap せずに終わった
 *   プロセスの出力 (mold などのリンカー) をすぐ exec できる
 * - root なら、実行だけ許されたインタプリタ (パッチ 0026) のプログラムを root でないユーザーで動かせ、dumpable でない
 * 結果は OK / NG の行。終了コードは NG の数
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "OK " : "NG "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

static char self[4096]; /* この実行ファイルの本当のパス */

static pid_t tid(void) { return (pid_t)syscall(SYS_gettid); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* main でないスレッドから execv する (Go の syscall.Exec と同じ形) */
static void *exec_fn(void *a)
{
	execv(self, (char **)a);
	_exit(97);
}

static void thread_exec(char **argv)
{
	pthread_t t;
	pthread_create(&t, NULL, exec_fn, argv);
	pthread_join(t, NULL);
	_exit(98);
}

static int wait_code(pid_t pid)
{
	int st;
	if (waitpid(pid, &st, 0) != pid)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* ディレクトリの項目の数 (. と .. は数えない) */
static int count_dir(const char *path)
{
	DIR *d = opendir(path);
	if (!d)
		return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d)))
		if (e->d_name[0] != '.')
			n++;
	closedir(d);
	return n;
}

/* 開いている fd の数。all が 0 なら CLOEXEC の無いものだけ (opendir の fd は数えない) */
static int count_fds(int all)
{
	DIR *d = opendir("/proc/self/fd");
	if (!d)
		return -1;
	int n = 0, dfd = dirfd(d);
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		int fd = atoi(e->d_name);
		if (fd == dfd)
			continue;
		if (all || !(fcntl(fd, F_GETFD) & FD_CLOEXEC))
			n++;
	}
	closedir(d);
	return n;
}

/* --- exec の後に動くもの -------------------------------------------------------- */
static int after_exec(char **argv)
{
	const char *m = argv[1];
	if (!strcmp(m, "true"))
		return 0;
	if (!strcmp(m, "leader")) {
		struct stat st;
		char p[64];
		int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
		snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
		int ok = tid() == getpid() && stat("/proc/self/ns/cgroup", &st) == 0 && stat(p, &st) == 0 &&
			 stat("/proc/self/cwd", &st) == 0 && count_dir("/proc/self/task") == 1;
		return ok ? 42 : 1;
	}
	if (!strcmp(m, "spin")) {
		if (write(1, "s", 1) != 1)
			return 1;
		for (;;)
			;
	}
	if (!strcmp(m, "ids")) {
		printf("%d %d %d %d\n", getpid(), getpgid(0), getsid(0), tid());
		return 0;
	}
	if (!strcmp(m, "again")) {
		if (tid() != getpid())
			return 2;
		char *a[] = {"exectest", "leader", NULL};
		thread_exec(a);
	}
	if (!strcmp(m, "exe")) {
		/* argv[2] は exec の前に開いていた CLOEXEC でない fd の数 */
		char l[256] = "";
		ssize_t n = readlink("/proc/self/exe", l, sizeof l - 1);
		if (n > 0)
			l[n] = 0;
		int fds = count_fds(1), want = argv[2] ? atoi(argv[2]) : -1;
		int ok = !strncmp(l, "/memfd:", 7) && strstr(l, " (deleted)") && fds == want;
		if (!ok)
			printf("   exe=%s fd=%d (前は %d)\n", l, fds, want);
		return ok ? 0 : 1;
	}
	if (!strcmp(m, "block")) {
		/* exec が済んだことを知らせ、標準入力が閉じられるまで待つ */
		char b;
		if (write(1, "r", 1) != 1)
			return 1;
		return read(0, &b, 1) < 0 ? 1 : 0;
	}
	if (!strcmp(m, "outexec")) {
		/* argv[2] (ほかの場所の自分) を「block」で exec する */
		char *a[] = {"exectest", "block", NULL};
		execv(argv[2], a);
		return 97;
	}
	if (!strcmp(m, "reexec")) {
		/* /proc/self/exe を開いて読み、exec し直す (memfd から動かしたとき) */
		char h[4];
		int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
		if (fd < 0 || read(fd, h, 4) != 4 || memcmp(h, "\177ELF", 4))
			return 2;
		close(fd);
		char *a[] = {"exectest", "true", NULL};
		execv("/proc/self/exe", a);
		return 3;
	}
	if (!strcmp(m, "xo")) {
		/* 実行だけ許されたファイルとして動いている: 自分を読めず、dumpable でない */
		int fd = open(self, O_RDONLY | O_CLOEXEC);
		int e = errno;
		int d = prctl(PR_GET_DUMPABLE);
		if (fd >= 0 || e != EACCES || d != 0) {
			printf("   %s: open %d (errno %d)、dumpable %d\n", self, fd, e, d);
			return 5;
		}
		return 0;
	}
	if (!strcmp(m, "execfn")) {
		/* AT_EXECFN (execve に渡された名前) を出す */
		const char *f = (const char *)getauxval(AT_EXECFN);
		printf("%s\n", f ? f : "(null)");
		return 0;
	}
	if (!strcmp(m, "nodump"))
		return prctl(PR_GET_DUMPABLE) == 0 ? 0 : 6;
	return 99;
}

/* --- main でないスレッドからの exec --------------------------------------------- */
static void test_leader(const char *pfx)
{
	pid_t pid = fork();
	if (!pid) {
		char *a[] = {"exectest", "leader", NULL};
		thread_exec(a);
	}
	int c = wait_code(pid);
	CHECK(c == 42, "%sスレッドから exec: tid == pid、/proc/self の ns・fd・cwd が見え、親が終了コードを受ける (%d)", pfx, c);

	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0)
		return;
	pid = fork();
	if (!pid) {
		signal(SIGTERM, SIG_DFL);
		dup2(pfd[1], 1);
		char *a[] = {"exectest", "spin", NULL};
		thread_exec(a);
	}
	close(pfd[1]);
	char b;
	ssize_t r = read(pfd[0], &b, 1);
	close(pfd[0]);
	char p[64];
	struct stat st;
	snprintf(p, sizeof p, "/proc/%d/ns/cgroup", pid);
	int seen = r == 1 && stat(p, &st) == 0;
	snprintf(p, sizeof p, "/proc/%d/task", pid);
	int ntask = count_dir(p);
	CHECK(seen && ntask == 1, "%sほかのプロセスから /proc/<pid>/ns が見え、スレッドは 1 つ (%d)", pfx, ntask);
	double t0 = now();
	kill(pid, SIGTERM);
	c = wait_code(pid);
	double dt = now() - t0;
	CHECK(c == 128 + SIGTERM && dt < 2, "%s回っているプログラムに kill が届く (%d、%.0f ms)", pfx, c, dt * 1000);

	if (pipe2(pfd, O_CLOEXEC) < 0)
		return;
	pid = fork();
	if (!pid) {
		setsid();
		dup2(pfd[1], 1);
		char *a[] = {"exectest", "ids", NULL};
		thread_exec(a);
	}
	close(pfd[1]);
	char buf[128] = "";
	r = read(pfd[0], buf, sizeof buf - 1);
	close(pfd[0]);
	wait_code(pid);
	int v[4] = {0};
	sscanf(buf, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]);
	CHECK(v[0] == pid && v[1] == pid && v[2] == pid && v[3] == pid, "%ssetsid の後の pid / pgid / sid / tid が同じ (%d %d %d %d)",
	      pfx, v[0], v[1], v[2], v[3]);

	pid = fork();
	if (!pid) {
		char *a[] = {"exectest", "again", NULL};
		thread_exec(a);
	}
	c = wait_code(pid);
	CHECK(c == 42, "%s2 回続けてスレッドから exec (%d)", pfx, c);
}

/* --- fd での exec --------------------------------------------------------------- */
static int memfd_of(const char *src, const char *text, unsigned flags, int seal)
{
	int fd = memfd_create("exectest", flags);
	if (fd < 0)
		return -1;
	if (text) {
		if (write(fd, text, strlen(text)) < 0)
			return -1;
	} else {
		int in = open(src, O_RDONLY | O_CLOEXEC);
		char buf[65536];
		ssize_t n;
		while (in >= 0 && (n = read(in, buf, sizeof buf)) > 0)
			if (write(fd, buf, n) != n)
				return -1;
		close(in);
	}
	if (seal)
		fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
	return fd;
}

/* fd を fork した子で execveat(fd, "", AT_EMPTY_PATH) する。終了コード (execveat の失敗は 100 + errno) */
static int fd_exec(int fd, char **argv)
{
	pid_t pid = fork();
	if (!pid) {
		syscall(SYS_execveat, fd, "", argv, environ, AT_EMPTY_PATH);
		_exit(100 + errno);
	}
	return wait_code(pid);
}

static void test_fd_exec(void)
{
	char *t[] = {"exectest", "true", NULL};
	struct {
		const char *name;
		unsigned flags;
		int seal;
	} m[] = {{"memfd (flags 0)", 0, 0}, {"memfd (MFD_CLOEXEC)", MFD_CLOEXEC, 0},
		 {"memfd (MFD_CLOEXEC | MFD_ALLOW_SEALING、封印)", MFD_CLOEXEC | MFD_ALLOW_SEALING, 1}};
	for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++) {
		int fd = memfd_of(self, NULL, m[i].flags, m[i].seal);
		int c = fd_exec(fd, t);
		close(fd);
		CHECK(c == 0, "fd で exec: %s (%d)", m[i].name, c);
	}
	int fd = open(self, O_RDONLY | O_CLOEXEC);
	int c = fd_exec(fd, t);
	close(fd);
	CHECK(c == 0, "fd で exec: O_CLOEXEC で開いたファイル (%d)", c);
	fd = open(self, O_PATH | O_CLOEXEC);
	c = fd_exec(fd, t);
	close(fd);
	CHECK(c == 0, "fd で exec: O_PATH | O_CLOEXEC で開いたファイル (%d)", c);

	/* memfd から動かしたプログラムの /proc/self/exe と、読み込みのための fd が残らないこと */
	pid_t pid = fork();
	if (!pid) {
		int x = memfd_of(self, NULL, MFD_CLOEXEC, 0);
		char want[16];
		snprintf(want, sizeof want, "%d", count_fds(0));
		char *a[] = {"exectest", "exe", want, NULL};
		syscall(SYS_execveat, x, "", a, environ, AT_EMPTY_PATH);
		_exit(100 + errno);
	}
	c = wait_code(pid);
	CHECK(c == 0, "memfd から動かしたプログラム: /proc/self/exe が /memfd:… (deleted)、開いた fd が残らない (%d)", c);

	/* fd で exec したスクリプト: fd が CLOEXEC なら ENOENT (インタプリタが読めない)、そうでなければ動く */
	fd = memfd_of(NULL, "#!/bin/sh\nexit 3\n", MFD_CLOEXEC, 0);
	c = fd_exec(fd, t);
	close(fd);
	CHECK(c == 100 + ENOENT, "CLOEXEC の fd のスクリプトは ENOENT (%d)", c);
	fd = memfd_of(NULL, "#!/bin/sh\nexit 3\n", 0, 0);
	c = fd_exec(fd, t);
	close(fd);
	CHECK(c == 3, "CLOEXEC でない fd のスクリプトは動く (%d)", c);
}

/* --- root のとき: 名前空間の中 ---------------------------------------------------- */
/* 新しい pid 名前空間の pid 1 で fn を動かし、その終了コードを返す (呼んだプロセスの名前空間は変えない) */
static int in_new_ns(int flags, int (*fn)(void))
{
	pid_t helper = fork();
	if (!helper) {
		if (unshare(flags) < 0)
			_exit(200);
		pid_t pid = fork();
		if (!pid)
			_exit(fn());
		_exit(wait_code(pid));
	}
	return wait_code(helper);
}

static int ns_leader(void)
{
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	if (mount("proc", "/proc", "proc", 0, NULL) < 0)
		return 201;
	fails = 0;
	test_leader("pid 名前空間の中: ");
	return fails;
}

/* nvidia-cdi-hook update-ldcache の手順: / を tmpfs にし、/proc を tmpfs で隠し、pivot_root して、封印した memfd を
 * execveat する。動的リンクの版のために /usr をつなぎ、/lib と /lib64 は usr の下へのリンクにする */
static int hook(void)
{
	char p[256];
	const char *r = "/tmp/exectest-root";
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	mkdir(r, 0755);
	if (mount("tmpfs", r, "tmpfs", 0, NULL) < 0)
		return 210;
	const char *dirs[] = {"proc", "old", "usr"};
	for (int i = 0; i < 3; i++) {
		snprintf(p, sizeof p, "%s/%s", r, dirs[i]);
		mkdir(p, 0755);
	}
	snprintf(p, sizeof p, "%s/usr", r);
	if (mount("/usr", p, NULL, MS_BIND | MS_REC, NULL) < 0)
		return 211;
	snprintf(p, sizeof p, "%s/lib", r);
	if (symlink("usr/lib", p) < 0)
		return 216;
	snprintf(p, sizeof p, "%s/lib64", r);
	if (symlink("usr/lib64", p) < 0)
		return 216;
	snprintf(p, sizeof p, "%s/exectest", r);
	close(open(p, O_CREAT | O_WRONLY, 0755));
	if (mount(self, p, NULL, MS_BIND, NULL) < 0)
		return 212;
	snprintf(p, sizeof p, "%s/proc", r);
	if (mount("proc", p, "proc", 0, NULL) < 0 || mount("tmpfs", p, "tmpfs", 0, NULL) < 0)
		return 213;
	if (chdir(r) < 0 || syscall(SYS_pivot_root, ".", "old") < 0 || chdir("/") < 0)
		return 214;
	umount2("/old", MNT_DETACH);
	if (access("/proc/self", F_OK) == 0)
		return 215; /* /proc が隠れていない */
	int fd = memfd_of("/exectest", NULL, MFD_CLOEXEC | MFD_ALLOW_SEALING, 1);
	char *a[] = {"exectest", "true", NULL};
	syscall(SYS_execveat, fd, "", a, environ, AT_EMPTY_PATH);
	return 100 + errno;
}

/*
 * setuid root のプログラムへの exec が、資格情報を確定した後に失敗しても、元のプログラムの資格情報は変わらない
 * (パッチ 0026)。短いリンク → setuid のプログラムを nobody で exec し、要求の大きさを yadokari のスロットのデータ部
 * (2MB - 4KB) の境目に合わせる。ydkd は開始情報を正規の (長い) パスで書き直すので、境目では書き直しだけが E2BIG に
 * なる。Linux では引数の合計が大きすぎて最初から E2BIG になり、やはり資格情報は変わらない。exec が失敗した後に euid が
 * 0 になった回数を返す (setuid のプログラムが無ければ -1)
 */
static int suid_revert(void)
{
	const char *cands[] = {"/usr/bin/passwd", "/usr/bin/su", "/bin/su", "/usr/bin/newgrp", NULL};
	const char *target = NULL;
	struct stat st;
	for (int i = 0; cands[i]; i++)
		if (stat(cands[i], &st) == 0 && (st.st_mode & S_ISUID) && st.st_uid == 0) {
			target = cands[i];
			break;
		}
	if (!target)
		return -1;
	const char *link = "/tmp/xs";
	unlink(link);
	if (symlink(target, link) < 0)
		return -1;
	const long DATA = 2 * 1024 * 1024 - 4096;
	int bad = 0;
	for (int k = 0; k < (int)(strlen(target) - strlen(link)) + 4; k++) {
		pid_t pid = fork();
		if (!pid) {
			if (setgid(65534) < 0 || setuid(65534) < 0)
				_exit(3);
			char *a[] = {"xs", "--help", NULL};
			long fixed = 8 + (long)strlen(link) + 1 + 3 + 7; /* argc / envc、パス、"xs"、"--help" */
			long pad = DATA - k - fixed;
			int n = (int)(pad / 60000) + 1;
			char **envp = calloc(n + 1, sizeof *envp);
			long left = pad;
			for (int i = 0; i < n; i++) {
				long len = i == n - 1 ? left : 60000; /* NUL を含む */
				envp[i] = malloc(len);
				memset(envp[i], 'x', len - 1);
				envp[i][0] = 'V';
				envp[i][1] = '=';
				envp[i][len - 1] = 0;
				left -= len;
			}
			int null = open("/dev/null", O_WRONLY);
			dup2(null, 1);
			dup2(null, 2);
			execve(link, a, envp);
			_exit(geteuid() == 0 ? 2 : 1);
		}
		if (wait_code(pid) == 2)
			bad++;
	}
	unlink(link);
	return bad;
}

/* --- プロセスの実行ファイル (パッチ 0026) -------------------------------------------- */
/* src を dst に写し、mode にする。0 か -1 */
static int copy_file(const char *src, const char *dst, mode_t mode)
{
	unlink(dst);
	int in = open(src, O_RDONLY | O_CLOEXEC), out = open(dst, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0700);
	char buf[65536];
	ssize_t n;
	int ok = in >= 0 && out >= 0;
	while (ok && (n = read(in, buf, sizeof buf)) > 0)
		ok = write(out, buf, n) == n;
	if (in >= 0)
		close(in);
	if (out >= 0)
		close(out);
	return ok && chmod(dst, mode) == 0 ? 0 : -1;
}

/* path を argv で動かす子を作り、「block」が動き出すまで待つ。*inw は子の標準入力 (閉じると子が終わる) */
static pid_t start_block(const char *path, char **argv, int *inw)
{
	int in[2], out[2];
	if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0)
		return -1;
	pid_t pid = fork();
	if (!pid) {
		dup2(in[0], 0);
		dup2(out[1], 1);
		execv(path, argv);
		_exit(97);
	}
	close(in[0]);
	close(out[1]);
	char b = 0;
	ssize_t r = read(out[0], &b, 1);
	close(out[0]);
	*inw = in[1];
	if (r == 1 && b == 'r')
		return pid;
	close(in[1]);
	wait_code(pid);
	return -1;
}

static void test_exe_file(void)
{
	/* ほかのプロセスの /proc/<pid>/exe (写したもので動かし、そのパスになる) と、exec した子への setpgid */
	const char *copy = "/tmp/exectest-copy";
	if (copy_file(self, copy, 0755) < 0) {
		CHECK(0, "%s に写せない", copy);
		return;
	}
	char *b[] = {"exectest", "block", NULL};
	int inw;
	pid_t pid = start_block(copy, b, &inw);
	char p[64], l[4096] = "";
	snprintf(p, sizeof p, "/proc/%d/exe", pid);
	ssize_t n = pid > 0 ? readlink(p, l, sizeof l - 1) : -1;
	if (n > 0)
		l[n] = 0;
	struct stat st;
	int opened = pid > 0 && stat(p, &st) == 0 && S_ISREG(st.st_mode);
	errno = 0;
	int sp = pid > 0 ? setpgid(pid, pid) : 0, sperr = errno;
	if (pid > 0) {
		close(inw);
		wait_code(pid);
	}
	CHECK(n > 0 && !strcmp(l, copy) && opened, "ほかのプロセスの /proc/<pid>/exe が実行ファイル (%s)", l);
	CHECK(sp < 0 && sperr == EACCES, "exec した子への setpgid は EACCES (%d、errno %d)", sp, sperr);
	int w[2];
	if (pipe2(w, O_CLOEXEC) == 0) {
		pid = fork();
		if (!pid) {
			char c;
			close(w[1]);
			_exit(read(w[0], &c, 1) < 0);
		}
		close(w[0]);
		sp = setpgid(pid, pid);
		close(w[1]);
		wait_code(pid);
		CHECK(sp == 0, "exec する前の子への setpgid は通る (%d)", sp);
	}
	unlink(copy);

	/* memfd から動かしたプログラムが /proc/self/exe を開いて読み、exec し直す (前は LKL が開けなかった) */
	pid = fork();
	if (!pid) {
		int x = memfd_of(self, NULL, MFD_CLOEXEC, 0);
		char *a[] = {"exectest", "reexec", NULL};
		syscall(SYS_execveat, x, "", a, environ, AT_EMPTY_PATH);
		_exit(100 + errno);
	}
	int c = wait_code(pid);
	CHECK(c == 0, "memfd から動かしたプログラムが /proc/self/exe を開いて読み、exec し直せる (%d)", c);
}

/* path に text を書き、mode にする。0 か -1 */
static int write_file(const char *path, const char *text, size_t len, mode_t mode)
{
	unlink(path);
	int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0700);
	int ok = fd >= 0 && write(fd, text, len) == (ssize_t)len;
	if (fd >= 0)
		close(fd);
	return ok && chmod(path, mode) == 0 ? 0 : -1;
}

/* fork した子で execveat(dirfd, path, a, flags) し、標準出力の 1 行目を out に受ける。終了コード (execveat の失敗は 100 + errno) */
static int exec_out(int dirfd, const char *path, char **a, int flags, char *out, size_t n)
{
	int p[2];
	out[0] = 0;
	if (pipe2(p, O_CLOEXEC) < 0)
		return -1;
	pid_t pid = fork();
	if (!pid) {
		dup2(p[1], 1);
		syscall(SYS_execveat, dirfd, path, a, environ, flags);
		_exit(100 + errno);
	}
	close(p[1]);
	size_t got = 0;
	for (ssize_t r; got < n - 1 && (r = read(p[0], out + got, n - 1 - got)) > 0;)
		got += r;
	close(p[0]);
	out[got] = 0;
	char *e = strchr(out, '\n');
	if (e)
		*e = 0;
	return wait_code(pid);
}

/* AT_EXECFN は execve に渡した名前 (Linux の bprm->filename)。argv[0] とは別、fd からなら /dev/fd/N[/名前] */
static void test_execfn(void)
{
	const char *copy = "/tmp/exectest-fn", *sh = "/tmp/exectest-fn.sh";
	char text[] = "#!/tmp/exectest-fn execfn\n";
	if (copy_file(self, copy, 0755) < 0 || write_file(sh, text, strlen(text), 0755) < 0) {
		CHECK(0, "%s と %s を作れない", copy, sh);
		return;
	}
	char out[4096], want[64];
	char *a[] = {"other-name", "execfn", NULL};
	int c = exec_out(AT_FDCWD, "/tmp/./exectest-fn", a, 0, out, sizeof out);
	CHECK(c == 0 && !strcmp(out, "/tmp/./exectest-fn"), "AT_EXECFN は execve に渡した名前で、argv[0] ではない (%s、%d)", out, c);
	int fd = open(copy, O_RDONLY | O_CLOEXEC);
	snprintf(want, sizeof want, "/dev/fd/%d", fd);
	c = exec_out(fd, "", a, AT_EMPTY_PATH, out, sizeof out);
	close(fd);
	CHECK(c == 0 && !strcmp(out, want), "fd で exec したときの AT_EXECFN は %s (%s、%d)", want, out, c);
	fd = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	snprintf(want, sizeof want, "/dev/fd/%d/exectest-fn", fd);
	c = exec_out(fd, "exectest-fn", a, 0, out, sizeof out);
	close(fd);
	CHECK(c == 0 && !strcmp(out, want), "ディレクトリの fd からの相対で exec したときの AT_EXECFN は %s (%s、%d)", want, out, c);
	char *s[] = {"script-name", NULL};
	c = exec_out(AT_FDCWD, sh, s, 0, out, sizeof out);
	CHECK(c == 0 && !strcmp(out, sh), "スクリプトの AT_EXECFN はスクリプトの名前 (%s、%d)", out, c);
	unlink(sh);
	unlink(copy);
}

/* path を書くために開けるか (開けたら閉じる)。0 か errno */
static int open_w(const char *path)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

/* fork した子で path を「true」で exec する。終了コード (失敗は 100 + errno) */
static int run_true(const char *path)
{
	char *t[] = {"exectest", "true", NULL};
	pid_t pid = fork();
	if (!pid) {
		execv(path, t);
		_exit(100 + errno);
	}
	return wait_code(pid);
}

/* ETXTBSY (パッチ 0025、Linux 6.13 から戻った動き) */
static void test_txtbsy(void)
{
	const char *copy = "/tmp/exectest-tb", *bad = "/tmp/exectest-tb-bad", *sh = "/tmp/exectest-tb.sh",
		   *out = "/tmp/exectest-tb-out";
	char text[] = "#!/tmp/exectest-tb true\n";
	if (copy_file(self, copy, 0755) < 0 || write_file(bad, "\177ELF", 4, 0755) < 0 ||
	    write_file(sh, text, strlen(text), 0755) < 0) {
		CHECK(0, "%s などを作れない", copy);
		return;
	}
	char *b[] = {"exectest", "block", NULL};
	int inw;
	pid_t pid = start_block(copy, b, &inw);
	int e = pid > 0 ? open_w(copy) : -1;
	if (pid > 0) {
		close(inw);
		wait_code(pid);
	}
	CHECK(pid > 0 && e == ETXTBSY, "動いているプログラムを書くために開くと ETXTBSY (errno %d)", e);
	e = open_w(copy);
	CHECK(e == 0, "終わった後は書くために開ける (errno %d)", e);

	int fd = open(copy, O_WRONLY | O_CLOEXEC);
	int c = run_true(copy);
	if (fd >= 0)
		close(fd);
	CHECK(fd >= 0 && c == 100 + ETXTBSY, "書くために開いているファイルの exec は ETXTBSY (%d)", c);
	c = run_true(copy);
	CHECK(c == 0, "閉じた後は exec できる (%d)", c);

	pid = start_block(copy, b, &inw);
	if (pid > 0) {
		kill(pid, SIGKILL);
		wait_code(pid);
		close(inw);
	}
	e = open_w(copy);
	CHECK(pid > 0 && e == 0, "SIGKILL で終わった後は書くために開ける (errno %d)", e);
	c = run_true(bad);
	e = open_w(bad);
	CHECK(c == 100 + ENOEXEC && e == 0, "exec に失敗した (ENOEXEC) ファイルは書くために開ける (%d、errno %d)", c, e);
	c = run_true(sh);
	int e1 = open_w(sh), e2 = open_w(copy);
	CHECK(c == 0 && e1 == 0 && e2 == 0, "スクリプトを動かした後は、スクリプトもインタプリタも書くために開ける (%d、errno %d %d)", c, e1, e2);

	/* mold などのリンカーの形: 出力を O_RDWR で開いて MAP_SHARED で写して書き、munmap も close もせずに終わる。
	 * 親はすぐそれを exec する (書いたプロセスはもういないので、Linux では ETXTBSY にならない) */
	int nb = 0, first = 0;
	for (int i = 0; i < 100; i++) {
		pid = fork();
		if (!pid) {
			int in = open(self, O_RDONLY | O_CLOEXEC);
			struct stat st;
			if (in < 0 || fstat(in, &st) < 0)
				_exit(2);
			int o = open(out, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
			if (o < 0 || ftruncate(o, st.st_size) < 0)
				_exit(100 + errno);
			char *m = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, o, 0);
			if (m == MAP_FAILED)
				_exit(3);
			for (off_t got = 0; got < st.st_size;) {
				ssize_t r = pread(in, m + got, st.st_size - got, got);
				if (r <= 0)
					_exit(4);
				got += r;
			}
			_exit(0);
		}
		c = wait_code(pid);
		if (c == 0)
			c = run_true(out);
		if (c != 0 && !nb++)
			first = c;
	}
	CHECK(nb == 0, "写像に書いて munmap せずに終わったプロセスの出力をすぐ exec できる (100 回中 %d 回失敗、最初は %d)", nb, first);
	unlink(out);
	unlink(sh);
	unlink(bad);
	unlink(copy);
}

/* root: /proc を tmpfs で隠した所。/proc/self/exe は ENOENT (Linux と同じ)、O_PATH の fd の exec は通る */
static int noproc(void)
{
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	if (mount("tmpfs", "/proc", "tmpfs", 0, NULL) < 0)
		return 220;
	char l[256];
	errno = 0;
	if (readlink("/proc/self/exe", l, sizeof l) >= 0 || errno != ENOENT)
		return 221;
	int fd = open(self, O_PATH | O_CLOEXEC);
	char *t[] = {"exectest", "true", NULL};
	int c = fd_exec(fd, t);
	return c == 0 ? 0 : c == 100 + ENOENT ? 222 : 223;
}

/* root: 実行だけ許されたファイル (0111) を nobody で exec する。開けない、exec できる、dumpable でない */
static void test_exec_only(void)
{
	const char *xo = "/tmp/exectest-xo";
	if (copy_file(self, xo, 0111) < 0) {
		CHECK(0, "%s に写せない", xo);
		return;
	}
	pid_t pid = fork();
	if (!pid) {
		if (setgroups(0, NULL) < 0 || setgid(65534) < 0 || setuid(65534) < 0)
			_exit(3);
		if (open(xo, O_RDONLY) >= 0 || errno != EACCES)
			_exit(4);
		char *a[] = {"exectest", "xo", NULL};
		execv(xo, a);
		_exit(100 + errno);
	}
	int c = wait_code(pid);
	unlink(xo);
	CHECK(c == 0, "実行だけ許されたファイル (0111) を root でないユーザーで exec でき、読めず、dumpable でない (%d)", c);
}

/*
 * src を dst に写し、PT_INTERP を interp に替える (元の長さに収まる名前。余りは NUL)。元のインタプリタの名前を
 * orig に返す。0、PT_INTERP が無ければ 1、失敗は -1
 */
static int copy_interp(const char *src, const char *dst, const char *interp, char *orig, size_t on)
{
	int in = open(src, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (in < 0 || fstat(in, &st) < 0)
		return -1;
	char *buf = malloc(st.st_size);
	off_t got = 0;
	for (ssize_t r; buf && got < st.st_size && (r = pread(in, buf + got, st.st_size - got, got)) > 0;)
		got += r;
	close(in);
	if (!buf || got != st.st_size || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
		free(buf);
		return -1;
	}
	Elf64_Ehdr *eh = (Elf64_Ehdr *)buf;
	int r = 1;
	for (int i = 0; i < eh->e_phnum; i++) {
		Elf64_Phdr *ph = (Elf64_Phdr *)(buf + eh->e_phoff + (size_t)i * eh->e_phentsize);
		if (ph->p_type != PT_INTERP)
			continue;
		if (strlen(interp) + 1 > ph->p_filesz) {
			r = -1;
			break;
		}
		snprintf(orig, on, "%.*s", (int)ph->p_filesz, buf + ph->p_offset);
		memset(buf + ph->p_offset, 0, ph->p_filesz);
		memcpy(buf + ph->p_offset, interp, strlen(interp));
		r = 0;
		break;
	}
	if (r == 0) {
		unlink(dst);
		int out = open(dst, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0755);
		r = out >= 0 && write(out, buf, st.st_size) == st.st_size ? 0 : -1;
		if (out >= 0)
			close(out);
	}
	free(buf);
	return r;
}

/* nobody で path を argv で exec する子の終了コード (exec の失敗は 100 + errno) */
static int run_nobody(const char *path, char **argv)
{
	pid_t pid = fork();
	if (!pid) {
		if (setgroups(0, NULL) < 0 || setgid(65534) < 0 || setuid(65534) < 0)
			_exit(3);
		execv(path, argv);
		_exit(100 + errno);
	}
	return wait_code(pid);
}

/*
 * root: 実行だけ許されたインタプリタ (0111 の ld.so の写し) のプログラムを nobody で動かす。Linux はインタプリタも
 * 実行の権限だけで読み込み、読めないインタプリタのプロセスは dumpable でない (would_dump)。動的リンクの /bin/true と、
 * 動的リンクなら自分の写しで確かめる
 */
static void test_exec_only_interp(void)
{
	const char *d = "/tmp/exectest-xi", *ld = "/tmp/exectest-xi/ld.so", *prog = "/tmp/exectest-xi/true",
		   *me = "/tmp/exectest-xi/exectest";
	char orig[256] = "";
	mkdir(d, 0755);
	chmod(d, 0755);
	int r = copy_interp("/bin/true", prog, ld, orig, sizeof orig);
	if (r != 0 || copy_file(orig, ld, 0111) < 0) {
		CHECK(0, "/bin/true と、そのインタプリタ (%s) を %s に写せない (%d)", orig, d, r);
		return;
	}
	char *t[] = {"true", NULL};
	int c = run_nobody(prog, t);
	CHECK(c == 0, "実行だけ許されたインタプリタのプログラムを root でないユーザーで動かせる (%d)", c);
	r = copy_interp(self, me, ld, orig, sizeof orig);
	if (r == 1) {
		printf("-- 静的リンクなので、読めないインタプリタの dumpable の試験は飛ばす\n");
	} else {
		char *a[] = {"exectest", "nodump", NULL};
		c = r == 0 ? run_nobody(me, a) : -1;
		CHECK(c == 0, "読めないインタプリタで動くプロセスは dumpable でない (%d)", c);
	}
	unlink(me);
	unlink(prog);
	unlink(ld);
	rmdir(d);
}

/*
 * root: tmpfs に置いたプログラムを動かした後に、待たずにマウントを外せる (LKL がプロセスの実行ファイルとして持つ参照も、
 * ydkd が写した区画のために持つ参照も残らない。大きい実行ファイルは ydkproc が mmap で写す)。
 * k = 0: 動かして終わった。1: exec に失敗した (実行ファイルを開いた後の ENOEXEC)。2: そこから外のプログラムを exec して
 * 動き続けている。3: 動いている間は EBUSY (Linux と同じ)、終われば外せる。4: SIGKILL で終わった。5: そこのファイルを
 * 写像に書いて、munmap せずに終わった
 */
static int mnt_case(int k)
{
	const char *d = "/tmp/exectest-mnt";
	char m[256];
	mkdir(d, 0755);
	if (mount("tmpfs", d, "tmpfs", 0, NULL) < 0)
		return 240;
	snprintf(m, sizeof m, "%s/exectest", d);
	char *t[] = {"exectest", "true", NULL};
	int bad = 0;
	if (k == 1) {
		int fd = open(m, O_CREAT | O_WRONLY | O_CLOEXEC, 0755);
		if (fd < 0 || write(fd, "\177ELF", 4) != 4)
			return 241;
		close(fd);
	} else if (copy_file(self, m, 0755) < 0) {
		return 241;
	}
	if (k <= 1) {
		pid_t pid = fork();
		if (!pid) {
			execv(m, t);
			_exit(errno == ENOEXEC ? 50 : 51);
		}
		int c = wait_code(pid);
		if (c != (k == 0 ? 0 : 50))
			bad = 242;
	} else if (k == 5) {
		pid_t pid = fork();
		if (!pid) {
			int o = open(m, O_RDWR | O_CLOEXEC);
			char *p = o < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, o, 0);
			if (p == MAP_FAILED)
				_exit(2);
			p[100] ^= 1;
			_exit(0);
		}
		if (wait_code(pid) != 0)
			bad = 247;
	} else {
		int inw;
		char *o[] = {"exectest", "outexec", self, NULL}, *b[] = {"exectest", "block", NULL};
		pid_t pid = start_block(m, k == 2 ? o : b, &inw);
		if (pid < 0)
			return 243;
		if (k == 3) {
			errno = 0;
			if (umount2(d, 0) == 0 || errno != EBUSY)
				bad = 244;
		} else if (k == 2 && umount2(d, 0) < 0) {
			bad = 245;
		}
		if (k == 4)
			kill(pid, SIGKILL);
		close(inw);
		wait_code(pid);
		if (k == 2)
			return bad;
	}
	if (umount2(d, 0) < 0 && !bad)
		bad = 246;
	return bad;
}

/* 6 つの場合を 5 回ずつ (終わったプロセスとの競り合いを見る) */
static int mnt_release(void)
{
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	for (int round = 0; round < 5; round++) {
		for (int k = 0; k < 6; k++) {
			errno = 0;
			int c = mnt_case(k);
			if (c) {
				printf("   マウントの場合 %d (%d 回目): %d (errno %d)\n", k, round + 1, c, errno);
				umount2("/tmp/exectest-mnt", MNT_DETACH);
				return c;
			}
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	/* フックの手順の exec の先は /proc が隠れているので、/proc に触る前に終わる */
	if (argc > 1 && !strcmp(argv[1], "true"))
		return 0;
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	if (n <= 0) {
		printf("NG /proc/self/exe が読めない\n");
		return 1;
	}
	self[n] = 0;
	if (argc > 1)
		return after_exec(argv);

	test_leader("");
	test_fd_exec();
	test_exe_file();
	test_execfn();
	test_txtbsy();
	if (geteuid() != 0) {
		printf("-- root でないので、名前空間の中の試験は飛ばす\n");
	} else {
		int c = in_new_ns(CLONE_NEWNS | CLONE_NEWPID, ns_leader);
		CHECK(c == 0, "pid 名前空間の中の試験に NG が無い (%d)", c);
		c = in_new_ns(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNET, hook);
		CHECK(c == 0, "nvidia-cdi-hook の手順: /proc を隠して pivot_root した後に、封印した memfd を execveat (%d)", c);
		c = suid_revert();
		if (c < 0)
			printf("-- setuid root のプログラムが無いので、資格情報を戻す試験は飛ばす\n");
		else
			CHECK(c == 0, "setuid のプログラムへの exec が失敗したら、資格情報は元のまま (root のまま戻った回数 %d)", c);
		c = in_new_ns(CLONE_NEWNS, noproc);
		CHECK(c == 0, "/proc を隠した所: /proc/self/exe は ENOENT、O_PATH の fd の exec は通る (%d)", c);
		test_exec_only();
		test_exec_only_interp();
		c = in_new_ns(CLONE_NEWNS, mnt_release);
		CHECK(c == 0, "動かしたプログラムのマウントを待たずに外せる: 終わった、exec に失敗した、外を exec した、SIGKILL、"
			      "写像に書いた。動いている間は EBUSY (%d)", c);
	}
	printf("%s: NG %d\n", fails ? "失敗" : "すべて OK", fails);
	return fails > 100 ? 100 : fails;
}
