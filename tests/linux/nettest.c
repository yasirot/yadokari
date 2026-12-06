/*
 * Phase 3 の確認: ソケット (Winsock の中継)、epoll、eventfd / timerfd / signalfd、AF_UNIX、
 * プロセスをまたぐ共有メモリと futex、SysV IPC。Linux 向けに gcc -static でビルドして rootfs に入れる。
 * 項目ごとに ok / NG を出し、NG の数を終了コードにする。Linux の上でも同じ結果になる。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/un.h>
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

/* 127.0.0.1 (v6 なら ::1) の空いているポートで listen する。ポートを *port に */
static int listener(int v6, int *port)
{
	int s = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_storage ss;
	memset(&ss, 0, sizeof ss);
	socklen_t len;
	if (v6) {
		struct sockaddr_in6 *a = (void *)&ss;
		a->sin6_family = AF_INET6;
		a->sin6_addr = in6addr_loopback;
		len = sizeof *a;
	} else {
		struct sockaddr_in *a = (void *)&ss;
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		len = sizeof *a;
	}
	if (bind(s, (void *)&ss, len) < 0 || listen(s, 16) < 0)
		return -1;
	len = sizeof ss;
	getsockname(s, (void *)&ss, &len);
	*port = ntohs(v6 ? ((struct sockaddr_in6 *)&ss)->sin6_port : ((struct sockaddr_in *)&ss)->sin_port);
	return s;
}

static int connect_to(int v6, int port, int flags, int *err)
{
	int c = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM | flags, 0);
	struct sockaddr_in a4 = {AF_INET, htons(port), {htonl(INADDR_LOOPBACK)}};
	struct sockaddr_in6 a6 = {AF_INET6, htons(port)};
	a6.sin6_addr = in6addr_loopback;
	int r = v6 ? connect(c, (void *)&a6, sizeof a6) : connect(c, (void *)&a4, sizeof a4);
	*err = r < 0 ? errno : 0;
	return c;
}

/* --- TCP ----------------------------------------------------------------------- */
static void t_tcp(int v6)
{
	int port, err;
	int l = listener(v6, &port);
	CHECK(l >= 0 && port > 0, "TCP%s: listen (port %d)", v6 ? "6" : "", port);
	int c = connect_to(v6, port, 0, &err);
	CHECK(err == 0, "TCP%s: connect (%s)", v6 ? "6" : "", strerror(err));
	struct sockaddr_storage peer;
	socklen_t plen = sizeof peer;
	int a = accept(l, (void *)&peer, &plen);
	CHECK(a >= 0 && peer.ss_family == (v6 ? AF_INET6 : AF_INET), "TCP%s: accept (相手のファミリー %d)",
	      v6 ? "6" : "", peer.ss_family);
	char buf[64] = {0};
	ssize_t w = write(c, "hello", 5);
	ssize_t r = read(a, buf, sizeof buf);
	CHECK(w == 5 && r == 5 && !memcmp(buf, "hello", 5), "TCP%s: write -> read", v6 ? "6" : "");
	/* 大きなデータ (Winsock に渡す単位 64KB を超える) */
	size_t big = 1 << 20;
	char *src = malloc(big), *dst = malloc(big);
	for (size_t i = 0; i < big; i++)
		src[i] = (char)(i * 7);
	pid_t pid = fork();
	if (pid == 0) {
		_exit(write(c, src, big) == (ssize_t)big ? 0 : 1);
	}
	r = recv(a, dst, big, MSG_WAITALL);
	int st;
	waitpid(pid, &st, 0);
	CHECK(r == (ssize_t)big && !memcmp(src, dst, big) && WIFEXITED(st) && !WEXITSTATUS(st),
	      "TCP%s: 1MB を別のプロセスから送って MSG_WAITALL で受ける (%zd)", v6 ? "6" : "", r);
	close(c);
	r = read(a, buf, sizeof buf);
	CHECK(r == 0, "TCP%s: 相手が閉じると read は 0", v6 ? "6" : "");
	errno = 0;
	signal(SIGPIPE, SIG_IGN);
	ssize_t w1 = send(a, "x", 1, MSG_NOSIGNAL);
	usleep(100000);
	ssize_t w2 = send(a, "x", 1, MSG_NOSIGNAL);
	CHECK(w2 < 0 && (errno == EPIPE || errno == ECONNRESET), "TCP%s: 閉じた相手への送信は EPIPE / ECONNRESET (%zd %zd %s)",
	      v6 ? "6" : "", w1, w2, strerror(errno));
	signal(SIGPIPE, SIG_DFL);
	close(a);
	close(l);
	free(src);
	free(dst);
}

static void t_refused(void)
{
	int port, err;
	int l = listener(0, &port);
	close(l); /* このポートは閉じている */
	int c = connect_to(0, port, 0, &err);
	CHECK(err == ECONNREFUSED, "閉じたポートへの connect は ECONNREFUSED (%s)", strerror(err));
	close(c);
	c = connect_to(0, port, SOCK_NONBLOCK, &err);
	struct pollfd p = {c, POLLOUT};
	int r = poll(&p, 1, 5000);
	int soerr = 0;
	socklen_t sl = sizeof soerr;
	getsockopt(c, SOL_SOCKET, SO_ERROR, &soerr, &sl);
	CHECK(err == EINPROGRESS && r == 1 && soerr == ECONNREFUSED,
	      "ノンブロッキングの connect: EINPROGRESS、poll の後 SO_ERROR = ECONNREFUSED (%s, %d, %s)", strerror(err), r,
	      strerror(soerr));
	close(c);
}

/* ノンブロッキングと epoll (EPOLLET) */
static void t_epoll(void)
{
	int port, err;
	int l = listener(0, &port);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = {EPOLLIN, {.fd = l}};
	epoll_ctl(ep, EPOLL_CTL_ADD, l, &ev);
	int c = connect_to(0, port, SOCK_NONBLOCK, &err);
	struct epoll_event got[4];
	int n = epoll_wait(ep, got, 4, 5000);
	CHECK(err == EINPROGRESS && n == 1 && got[0].data.fd == l, "epoll: listen に接続が来る (%d)", n);
	int a = accept4(l, NULL, NULL, SOCK_NONBLOCK);
	ev.events = EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP;
	ev.data.fd = c;
	epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev);
	n = epoll_wait(ep, got, 4, 5000);
	int soerr = -1;
	socklen_t sl = sizeof soerr;
	getsockopt(c, SOL_SOCKET, SO_ERROR, &soerr, &sl);
	CHECK(n == 1 && (got[0].events & EPOLLOUT) && soerr == 0, "epoll: つながったら EPOLLOUT、SO_ERROR = 0");
	char buf[16];
	ssize_t r = read(c, buf, sizeof buf);
	CHECK(r < 0 && errno == EAGAIN, "ノンブロッキングの read は EAGAIN");
	/* エッジトリガー: EAGAIN まで読んだ後、新しいデータで1回だけ */
	int count = 0;
	for (int i = 0; i < 3; i++) {
		write(a, "abc", 3);
		n = epoll_wait(ep, got, 4, 2000);
		if (n == 1 && (got[0].events & EPOLLIN)) {
			count++;
			while (read(c, buf, sizeof buf) > 0)
				;
		}
	}
	n = epoll_wait(ep, got, 4, 100);
	CHECK(count == 3 && n == 0, "EPOLLET: 届くたびに1回ずつ (%d 回、余分 %d)", count, n);
	close(a);
	n = epoll_wait(ep, got, 4, 2000);
	CHECK(n == 1 && (got[0].events & (EPOLLRDHUP | EPOLLIN)), "epoll: 相手が閉じると EPOLLIN|EPOLLRDHUP (0x%x)",
	      n == 1 ? got[0].events : 0);
	close(c);
	close(l);
	close(ep);
}

/* listen したソケットを fork した子が accept する (nginx の形) */
static void t_fork_accept(void)
{
	int port, err;
	int l = listener(0, &port);
	pid_t pid = fork();
	if (pid == 0) {
		int a = accept(l, NULL, NULL);
		char buf[8];
		int ok = read(a, buf, sizeof buf) == 4 && write(a, "pong", 4) == 4;
		_exit(ok ? 0 : 1);
	}
	close(l);
	int c = connect_to(0, port, 0, &err);
	char buf[8] = {0};
	write(c, "ping", 4);
	ssize_t r = read(c, buf, sizeof buf);
	int st;
	waitpid(pid, &st, 0);
	CHECK(r == 4 && !memcmp(buf, "pong", 4) && WIFEXITED(st) && !WEXITSTATUS(st), "fork した子が accept する");
	close(c);
}

static void t_udp(void)
{
	int s1 = socket(AF_INET, SOCK_DGRAM, 0), s2 = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = {AF_INET, 0, {htonl(INADDR_LOOPBACK)}}, b = a, from;
	socklen_t len = sizeof a;
	bind(s1, (void *)&a, sizeof a);
	getsockname(s1, (void *)&a, &len);
	bind(s2, (void *)&b, sizeof b);
	len = sizeof b;
	getsockname(s2, (void *)&b, &len);
	ssize_t w = sendto(s2, "datagram", 8, 0, (void *)&a, sizeof a);
	char buf[64];
	len = sizeof from;
	ssize_t r = recvfrom(s1, buf, sizeof buf, 0, (void *)&from, &len);
	CHECK(w == 8 && r == 8 && from.sin_port == b.sin_port && len == sizeof from, "UDP: sendto -> recvfrom (送り元のポート)");
	sendto(s2, "0123456789", 10, 0, (void *)&a, sizeof a);
	struct iovec iov = {buf, 4};
	struct msghdr mh = {0};
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	r = recvmsg(s1, &mh, 0);
	CHECK(r == 4 && (mh.msg_flags & MSG_TRUNC), "UDP: 小さいバッファでは MSG_TRUNC");
	struct timeval tv = {0, 100000};
	setsockopt(s1, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	double t0 = now();
	r = recv(s1, buf, sizeof buf, 0);
	double dt = now() - t0;
	CHECK(r < 0 && errno == EAGAIN && dt > 0.08 && dt < 1.0, "SO_RCVTIMEO: 100ms で EAGAIN (%.3f 秒)", dt);
	close(s1);
	close(s2);
}

static void t_name(void)
{
	struct addrinfo hints = {0}, *res = NULL;
	hints.ai_socktype = SOCK_STREAM;
	int r = getaddrinfo("localhost", "80", &hints, &res);
	CHECK(r == 0 && res, "getaddrinfo(\"localhost\") (%s)", r ? gai_strerror(r) : "ok");
	if (res)
		freeaddrinfo(res);
}

/* --- AF_UNIX、eventfd、timerfd、signalfd ----------------------------------------------- */
static void t_unix(void)
{
	int sv[2];
	int r = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	CHECK(r == 0, "AF_UNIX: socketpair");
	int p[2];
	pipe(p);
	/* パイプの読み口を SCM_RIGHTS で渡す */
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = {"F", 1};
	struct msghdr mh = {0};
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cbuf;
	mh.msg_controllen = sizeof cbuf;
	struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &p[0], sizeof(int));
	sendmsg(sv[0], &mh, 0);
	char c;
	char rbuf[CMSG_SPACE(sizeof(int))];
	struct iovec riov = {&c, 1};
	struct msghdr rh = {0};
	rh.msg_iov = &riov;
	rh.msg_iovlen = 1;
	rh.msg_control = rbuf;
	rh.msg_controllen = sizeof rbuf;
	ssize_t n = recvmsg(sv[1], &rh, 0);
	int fd = -1;
	struct cmsghdr *rc = CMSG_FIRSTHDR(&rh);
	if (rc && rc->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(rc), sizeof fd);
	write(p[1], "via", 3);
	char buf[8] = {0};
	CHECK(n == 1 && fd >= 0 && read(fd, buf, 3) == 3 && !memcmp(buf, "via", 3), "AF_UNIX: SCM_RIGHTS で fd を渡す");
	close(fd);
	close(p[0]);
	close(p[1]);
	close(sv[0]);
	close(sv[1]);

	/* 名前付きの AF_UNIX (ファイルシステム上) */
	struct sockaddr_un ua = {AF_UNIX};
	strcpy(ua.sun_path, "/tmp/nettest.sock");
	unlink(ua.sun_path);
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	int ok = bind(l, (void *)&ua, sizeof ua) == 0 && listen(l, 4) == 0;
	int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
	ok = ok && connect(cfd, (void *)&ua, sizeof ua) == 0;
	int afd = accept(l, NULL, NULL);
	ok = ok && afd >= 0 && write(cfd, "u", 1) == 1 && read(afd, buf, 1) == 1;
	CHECK(ok, "AF_UNIX: /tmp のソケットで listen / connect / accept");
	close(afd);
	close(cfd);
	close(l);
	unlink(ua.sun_path);
}

static void t_fds(void)
{
	int ep = epoll_create1(0);
	int efd = eventfd(0, EFD_NONBLOCK);
	int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, NULL);
	int sfd = signalfd(-1, &m, 0);
	struct epoll_event ev = {EPOLLIN, {.u32 = 1}};
	epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
	ev.data.u32 = 2;
	epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
	ev.data.u32 = 3;
	epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev);

	uint64_t v = 5;
	write(efd, &v, 8);
	struct epoll_event got[4];
	int n = epoll_wait(ep, got, 4, 1000);
	v = 0;
	read(efd, &v, 8);
	CHECK(n == 1 && got[0].data.u32 == 1 && v == 5, "eventfd: epoll で読める、値 5");

	struct itimerspec its = {{0, 0}, {0, 50000000}};
	double t0 = now();
	timerfd_settime(tfd, 0, &its, NULL);
	n = epoll_wait(ep, got, 4, 2000);
	double dt = now() - t0;
	read(tfd, &v, 8);
	CHECK(n == 1 && got[0].data.u32 == 2 && dt > 0.04 && dt < 0.5, "timerfd: 50ms で epoll に来る (%.3f 秒)", dt);

	kill(getpid(), SIGUSR1);
	n = epoll_wait(ep, got, 4, 1000);
	struct signalfd_siginfo si;
	ssize_t r = read(sfd, &si, sizeof si);
	CHECK(n == 1 && got[0].data.u32 == 3 && r == sizeof si && si.ssi_signo == SIGUSR1 && si.ssi_pid == (uint32_t)getpid(),
	      "signalfd: ブロックした SIGUSR1 を epoll と read で受ける");
	sigprocmask(SIG_UNBLOCK, &m, NULL);
	close(ep);
	close(efd);
	close(tfd);
	close(sfd);
}

/* --- 共有メモリ -------------------------------------------------------------------- */
static void t_shared_anon(void)
{
	int *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED, "MAP_SHARED | MAP_ANONYMOUS");
	p[0] = 1;
	pid_t pid = fork();
	if (pid == 0) {
		p[1] = p[0] + 41;
		p[(1 << 18) - 1] = 7;
		_exit(0);
	}
	waitpid(pid, NULL, 0);
	CHECK(p[1] == 42 && p[(1 << 18) - 1] == 7, "MAP_SHARED: fork した子の書き込みが親に見える");

	/* pshared のセマフォ (futex を共有メモリの上で) で ping-pong */
	sem_t *s = (sem_t *)(p + 64);
	sem_init(&s[0], 1, 0);
	sem_init(&s[1], 1, 0);
	const int N = 2000;
	double t0 = now();
	pid = fork();
	if (pid == 0) {
		for (int i = 0; i < N; i++) {
			sem_wait(&s[0]);
			sem_post(&s[1]);
		}
		_exit(0);
	}
	for (int i = 0; i < N; i++) {
		sem_post(&s[0]);
		sem_wait(&s[1]);
	}
	int st;
	waitpid(pid, &st, 0);
	double dt = now() - t0;
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "プロセスをまたぐセマフォの ping-pong %d 往復 (%.1f µs/往復)", N,
	      dt * 1e6 / N);

	/* sem_timedwait の時間切れ */
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	t0 = now();
	int r = sem_timedwait(&s[0], &ts);
	dt = now() - t0;
	CHECK(r < 0 && errno == ETIMEDOUT && dt > 0.03 && dt < 0.5, "pshared の sem_timedwait: 50ms で ETIMEDOUT (%.3f 秒)", dt);
	munmap(p, 1 << 20);
}

static void t_shm_file(void)
{
	const char *path = "/dev/shm/nettest";
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	int ok = fd >= 0 && ftruncate(fd, 65536) == 0;
	char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ok = ok && p != MAP_FAILED;
	close(fd);
	pid_t pid = fork();
	if (pid == 0) {
		/* 子は開き直して写す (別々の mmap が同じ内容を見る) */
		int f2 = open(path, O_RDWR);
		char *q = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, f2, 0);
		if (q == MAP_FAILED)
			_exit(2);
		strcpy(q + 100, "from child");
		_exit(0);
	}
	int st;
	waitpid(pid, &st, 0);
	CHECK(ok && WIFEXITED(st) && !WEXITSTATUS(st) && !strcmp(p + 100, "from child"),
	      "/dev/shm のファイルの MAP_SHARED: 別々の mmap が同じ内容を見る (%d, 0x%x, \"%.10s\")", ok, st,
	      p != MAP_FAILED ? p + 100 : "");
	munmap(p, 65536);
	unlink(path);
}

static void t_sysv(void)
{
	int id = shmget(IPC_PRIVATE, 100000, IPC_CREAT | 0600);
	char *p = shmat(id, NULL, 0);
	CHECK(id >= 0 && p != (void *)-1, "SysV: shmget / shmat");
	pid_t pid = fork();
	if (pid == 0) {
		char *q = shmat(id, NULL, 0); /* 子でもう1つ写す */
		strcpy(q, "sysv");
		shmdt(q);
		_exit(0);
	}
	waitpid(pid, NULL, 0);
	struct shmid_ds ds;
	int r = shmctl(id, IPC_STAT, &ds);
	CHECK(!strcmp(p, "sysv") && r == 0 && ds.shm_segsz == 100000, "SysV: 子の書き込みが見える、IPC_STAT の大きさ");
	CHECK(shmdt(p) == 0 && shmctl(id, IPC_RMID, NULL) == 0 && shmat(id, NULL, 0) == (void *)-1, "SysV: shmdt、IPC_RMID の後は shmat できない");

	int sid = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
	unsigned short init[2] = {0, 3};
	union {
		int val;
		unsigned short *array;
		struct semid_ds *buf;
	} arg;
	arg.array = init;
	semctl(sid, 0, SETALL, arg);
	pid = fork();
	if (pid == 0) {
		usleep(50000);
		struct sembuf up = {0, 1, 0};
		semop(sid, &up, 1);
		_exit(0);
	}
	struct sembuf down = {0, -1, 0};
	double t0 = now();
	r = semop(sid, &down, 1);
	double dt = now() - t0;
	waitpid(pid, NULL, 0);
	struct semid_ds sds;
	arg.buf = &sds;
	int r2 = semctl(sid, 0, IPC_STAT, arg);
	CHECK(r == 0 && dt > 0.03 && semctl(sid, 1, GETVAL) == 3 && r2 == 0 && sds.sem_nsems == 2,
	      "SysV: semop で子を待つ、GETVAL、IPC_STAT (%.3f 秒)", dt);
	semctl(sid, 0, IPC_RMID);

	int mq = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	struct {
		long type;
		char text[16];
	} m1 = {7, "message"}, m2;
	r = msgsnd(mq, &m1, 8, 0);
	ssize_t n = msgrcv(mq, &m2, sizeof m2.text, 0, 0);
	CHECK(r == 0 && n == 8 && m2.type == 7 && !strcmp(m2.text, "message"), "SysV: msgsnd / msgrcv");
	msgctl(mq, IPC_RMID, NULL);
}

int main(int argc, char **argv)
{
	t_tcp(0);
	t_tcp(1);
	t_refused();
	t_epoll();
	t_fork_accept();
	t_udp();
	t_name();
	t_unix();
	t_fds();
	t_shared_anon();
	t_shm_file();
	t_sysv();
	printf("%s: NG %d\n", fails ? "失敗" : "完了", fails);
	return fails;
}
