/*
 * Weston の RDP (ydk --desktop weston) を、ydkd を動かしている Windows のユーザーだけにする。
 *
 * Weston の RDP には認証が無い。前は Weston が 127.0.0.1:3390 で待ち (hostsock で Windows のポート)、同じマシンの
 * ほかの Windows のユーザーも、LKL の中のどのプロセス (nobody も) もつないで、デスクトップの端末からコマンドを打てた。
 * mstsc は TCP でしかつなげないので、unix ソケットにはできない。そこで:
 * - ydkd が起動のときに、ネットワーク名前空間を作って lo を上げ、システムディストリの RDP_NETNS に見せる。
 *   ydkg-weston は nsenter でその中に入り、Weston はその 127.0.0.1:3390 で待つ (初めの名前空間でないので hostsock を
 *   通らず、LKL の TCP/IP だけ。Windows からは見えない)
 * - ydkd は Windows の 127.0.0.1:3390 で待つ。つないできたプロセス (ループバックの TCP の一覧の持ち主) のトークンを見て、
 *   ydkd と同じユーザーで、制限トークンでなく、ydkproc のジョブにも入っていないときだけ、名前空間の中の Weston に
 *   中継する。ydkd 自身からも受けない (LKL の中のプログラムのソケットは hostsock で ydkd のものになるので、Linux の
 *   プロセスからのつなぎはこれで断る)。確かめられないものは断る
 * - Weston がまだ待っていなければ (mstsc が先につないだ)、しばらくつなぎ直す
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "ydkd.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define BUFSZ (64 << 10)
#define CONNECT_WAIT_MS 30000

static PSID my_sid;

struct lx_sockaddr_in {
	unsigned short family, port;
	unsigned int addr;
	unsigned char zero[8];
};

/* 名前空間を作って lo を上げ、システムディストリに見せる (このスレッドのホストタスクだけが入る) */
static DWORD WINAPI netns_setup(void *arg)
{
	int *ok = arg;
	*ok = 0;
	if (L(__lkl__NR_unshare, 0x40000000 /* CLONE_NEWNET */, 0, 0, 0) < 0) {
		lkr_log("RDP: ネットワーク名前空間を作れません");
		goto out;
	}
	long long s = boot_hi_fd(L(__lkl__NR_socket, 2 /* AF_INET */, 2 /* SOCK_DGRAM */ | 02000000, 0, 0));
	struct {
		char name[16];
		short flags;
		char pad[22];
	} ifr;
	memset(&ifr, 0, sizeof ifr);
	strcpy(ifr.name, "lo");
	ifr.flags = 0x1 | 0x8 | 0x40; /* IFF_UP | IFF_LOOPBACK | IFF_RUNNING */
	long long r = s >= 0 ? L(__lkl__NR_ioctl, s, 0x8914 /* SIOCSIFFLAGS */, &ifr, 0) : s;
	if (s >= 0)
		L(__lkl__NR_close, s, 0, 0, 0);
	if (r < 0) {
		lkr_log("RDP: 名前空間の lo を上げられません (%lld)", r);
		goto out;
	}
	/* システムディストリの /run/ydkg/rdp-netns に bind する (ydkg-weston の nsenter と、中継の setns が使う)。/run/ydkg の
	 * 持ち主とモードは ydkg-init が決める */
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG_ROOT "/run/ydkg", 0700, 0);
	long long f = boot_hi_fd(L(__lkl__NR_openat, LKL_AT_FDCWD, YDKG_ROOT RDP_NETNS, 0100 /* O_CREAT */ | 02000000, 0600));
	if (f >= 0)
		L(__lkl__NR_close, f, 0, 0, 0);
	r = L(__lkl__NR_mount, "/proc/thread-self/ns/net", YDKG_ROOT RDP_NETNS, 0, 4096 /* MS_BIND */);
	if (r < 0)
		lkr_log("RDP: 名前空間を %s に見せられません (%lld)", RDP_NETNS, r);
	else
		*ok = 1;
out:
	boot_thread_done();
	return 0;
}

static PSID process_user(HANDLE proc, int *restricted)
{
	HANDLE tok;
	if (!OpenProcessToken(proc, TOKEN_QUERY, &tok))
		return NULL;
	DWORD n = 0;
	GetTokenInformation(tok, TokenUser, NULL, 0, &n);
	TOKEN_USER *tu = n ? malloc(n) : NULL;
	PSID sid = NULL;
	if (tu && GetTokenInformation(tok, TokenUser, tu, n, &n)) {
		DWORD sl = GetLengthSid(tu->User.Sid);
		sid = malloc(sl);
		if (sid)
			CopySid(sl, sid, tu->User.Sid);
	}
	if (restricted)
		*restricted = IsTokenRestricted(tok);
	free(tu);
	CloseHandle(tok);
	return sid;
}

/* つないできたプロセスが ydkd と同じユーザーで、閉じ込めた ydkproc でも ydkproc のジョブの中でもないか */
static int peer_allowed(SOCKET c, DWORD *pid_out)
{
	struct sockaddr_in peer;
	int pl = sizeof peer;
	*pid_out = 0;
	if (getpeername(c, (struct sockaddr *)&peer, &pl) != 0 || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
		return 0;
	DWORD size = 0;
	GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
	size += 4096;
	MIB_TCPTABLE_OWNER_PID *t = malloc(size);
	DWORD pid = 0;
	if (t && GetExtendedTcpTable(t, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) == NO_ERROR)
		for (DWORD i = 0; i < t->dwNumEntries; i++) {
			MIB_TCPROW_OWNER_PID *r = &t->table[i];
			/* 相手の側の行 (相手のポートが自分、行き先が RDP_PORT) */
			if (r->dwLocalAddr == peer.sin_addr.s_addr && (u_short)r->dwLocalPort == peer.sin_port &&
			    (u_short)r->dwRemotePort == htons(RDP_PORT)) {
				pid = r->dwOwningPid;
				break;
			}
		}
	free(t);
	*pid_out = pid;
	/* ydkd 自身 (LKL の中の hostsock のソケットも ydkd のもの。分けたときは broker が作るので broker のもの) とカーネル側
	 * からは受けない。中継が自分につなぎ直して回らないように */
	if (!pid || pid == GetCurrentProcessId() ||
	    (split_is_broker() && pid == GetProcessId(split_kernel_process())))
		return 0;
	HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!p)
		return 0;
	int restricted = 1;
	BOOL in_job = TRUE;
	PSID sid = process_user(p, &restricted);
	if (!IsProcessInJob(p, server_job(), &in_job))
		in_job = TRUE;
	CloseHandle(p);
	int ok = sid && my_sid && EqualSid(sid, my_sid) && !restricted && !in_job;
	free(sid);
	return ok;
}

struct conn {
	SOCKET s;
	long long fd;
	volatile LONG refs;
};

static void conn_put(struct conn *c)
{
	if (InterlockedDecrement(&c->refs) == 0) {
		L(__lkl__NR_close, c->fd, 0, 0, 0);
		closesocket(c->s);
		free(c);
	}
}

/* Weston → mstsc */
static DWORD WINAPI lkl_to_win(void *arg)
{
	struct conn *c = arg;
	char *buf = malloc(BUFSZ);
	long long n = 0;
	for (; buf && ((n = L(__lkl__NR_read, c->fd, buf, BUFSZ, 0)) > 0 || boot_interrupted(n));) {
		if (n < 0) {
			boot_host0_drain(); /* host0 に保留されたシグナルで中断されただけ (boot.h) */
			continue;
		}
		for (long long off = 0; off < n;) {
			int w = send(c->s, buf + off, (int)(n - off), 0);
			if (w <= 0)
				goto out;
			off += w;
		}
	}
out:
	if (n < 0)
		lkr_log("RDP: Weston から読めません (%lld)", n);
	free(buf);
	shutdown(c->s, SD_BOTH); /* もう片方の recv を戻らせる */
	conn_put(c);
	boot_thread_done();
	return 0;
}

/* 中継は小さな書き込みを続けて渡すので、Nagle だと Weston の遅延 ACK (約 40 ms) を待つことがある (LKL の lo で
 * 100 バイトを 2 回書いて応答を待つと、1 往復 50 ms。TCP_NODELAY で 0.24 ms)。前の形 (Weston のソケットが hostsock で
 * Windows のソケット) では Weston が付けた TCP_NODELAY が効いていた */
static long long lkl_nodelay(long long fd)
{
	int one = 1;
	long long p[6] = {fd, 6 /* IPPROTO_TCP */, 1 /* TCP_NODELAY */, (long long)&one, sizeof one, 0};
	return lkl_syscall(__lkl__NR_setsockopt, p);
}

/* 名前空間の中の Weston (127.0.0.1:RDP_PORT) につなぐ。待っていなければしばらくつなぎ直す */
static long long weston_connect(void)
{
	/* bind したパスを開いて入る。fd はどれも 100 番以上に移す (ホストのタスクは fd の表を共有し、セッションが 0〜2 番を
	 * 上書きする。boot_hi_fd) */
	long long nfd = boot_hi_fd(L(__lkl__NR_openat, LKL_AT_FDCWD, YDKG_ROOT RDP_NETNS, 02000000 /* CLOEXEC */, 0));
	long long e = nfd < 0 ? nfd : L(__lkl__NR_setns, nfd, 0x40000000 /* CLONE_NEWNET */, 0, 0);
	if (nfd >= 0)
		L(__lkl__NR_close, nfd, 0, 0, 0);
	if (e < 0) {
		lkr_log("RDP: 名前空間に入れません (%lld)", e);
		return e;
	}
	struct lx_sockaddr_in a = {2, htons(RDP_PORT), htonl(INADDR_LOOPBACK), {0}};
	for (DWORD t = 0;; t += 500) {
		long long fd = boot_hi_fd(L(__lkl__NR_socket, 2 /* AF_INET */, 1 /* SOCK_STREAM */ | 02000000, 0, 0));
		if (fd < 0)
			return fd;
		long long r = L(__lkl__NR_connect, fd, &a, sizeof a, 0);
		if (r == 0) {
			long long e2 = lkl_nodelay(fd);
			if (e2 < 0)
				lkr_log("RDP: Weston へのソケットに TCP_NODELAY を付けられません (%lld)", e2);
			return fd;
		}
		L(__lkl__NR_close, fd, 0, 0, 0);
		if (t >= CONNECT_WAIT_MS) {
			lkr_log("RDP: Weston に接続できません (%lld。ydk --system cat /run/ydkg/weston.log)", r);
			return r;
		}
		Sleep(500);
	}
}

/* mstsc → Weston (接続ごと)。Weston につないでから逆向きのスレッドを作る */
static DWORD WINAPI conn_thread(void *arg)
{
	struct conn *c = arg;
	c->fd = weston_connect();
	if (c->fd < 0) {
		closesocket(c->s);
		free(c);
		boot_thread_done();
		return 0;
	}
	c->refs = 2;
	HANDLE t = CreateThread(NULL, 0, lkl_to_win, c, 0, NULL);
	if (t)
		CloseHandle(t);
	else
		conn_put(c);
	char *buf = malloc(BUFSZ);
	for (int n; buf && (n = recv(c->s, buf, BUFSZ, 0)) > 0;) {
		for (long long off = 0; off < n;) {
			long long w = L(__lkl__NR_write, c->fd, buf + off, n - off, 0);
			if (boot_interrupted(w)) {
				boot_host0_drain();
				continue;
			}
			if (w <= 0) {
				lkr_log("RDP: Weston に書けません (fd %lld、%lld)", c->fd, w);
				goto out;
			}
			off += w;
		}
	}
out:
	free(buf);
	L(__lkl__NR_shutdown, c->fd, 2 /* SHUT_RDWR */, 0, 0); /* もう片方の read を 0 で戻らせる */
	conn_put(c);
	boot_thread_done();
	return 0;
}

/* 待っているソケットから、確かめたつなぎを 1 つ受け取る */
static SOCKET accept_allowed(SOCKET ls)
{
	for (;;) {
		SOCKET c = accept(ls, NULL, NULL);
		if (c == INVALID_SOCKET) {
			Sleep(100);
			continue;
		}
		DWORD pid;
		int allowed = peer_allowed(c, &pid);
		if (lkr_verbose)
			lkr_log("RDP: pid %lu から (%s)", (unsigned long)pid, allowed ? "中継する" : "断る");
		if (!allowed) {
			lkr_log("RDP: 127.0.0.1:%d への接続を断りました (pid %lu。ydkd のユーザーのプロセスでないか、Linux のプロセスです)",
				RDP_PORT, (unsigned long)pid);
			closesocket(c);
			continue;
		}
		/* 前の形と同じく、mstsc の側も遅らせない */
		BOOL one = TRUE;
		if (setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one) != 0)
			lkr_log("RDP: mstsc へのソケットに TCP_NODELAY を付けられません (%d)", WSAGetLastError());
		return c;
	}
}

static SOCKET listen_socket(void)
{
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return INVALID_SOCKET;
	/* WSA_FLAG_OVERLAPPED: 受け入れたソケットに引き継がれる。同期のソケットは、片方のスレッドの recv が待っている間、
	 * もう片方の send が止まる (Weston の応答が mstsc に届かなかった) */
	SOCKET ls = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	BOOL one = TRUE;
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons(RDP_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	/* SO_EXCLUSIVEADDRUSE: ほかのプロセスが同じポートを横取りして待てないように */
	if (ls == INVALID_SOCKET || setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof one) != 0 ||
	    bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 8) != 0) {
		lkr_log("RDP: 127.0.0.1:%d で待てません (%d。ほかの ydkd が使っているかもしれません)。ydk --desktop weston は使えません", RDP_PORT,
			WSAGetLastError());
		if (ls != INVALID_SOCKET)
			closesocket(ls);
		return INVALID_SOCKET;
	}
	return ls;
}

/* broker (分けたとき): Windows の 127.0.0.1:RDP_PORT で待ち、確かめたつなぎを 1 つカーネル側に渡す。待ち受けは最初の
 * 頼みのときに作る (システムディストリがあって、カーネル側が名前空間を用意できたときだけ頼んでくる) */
void rdp_on_accept(struct bk_slot *c)
{
	static SOCKET ls = INVALID_SOCKET;
	static SRWLOCK lock = SRWLOCK_INIT;
	AcquireSRWLockExclusive(&lock);
	c->len = 0;
	if (ls == INVALID_SOCKET) {
		if (!my_sid)
			my_sid = process_user(GetCurrentProcess(), NULL);
		ls = listen_socket();
	}
	if (ls == INVALID_SOCKET) {
		c->r = -98; /* EADDRINUSE */
	} else {
		SOCKET s = accept_allowed(ls);
		HANDLE k = NULL;
		c->r = DuplicateHandle(GetCurrentProcess(), (HANDLE)s, split_kernel_process(), &k, 0, FALSE, DUPLICATE_SAME_ACCESS)
			       ? 0
			       : -12;
		c->h[0] = (long long)(uintptr_t)k;
		closesocket(s);
	}
	ReleaseSRWLockExclusive(&lock);
}

static DWORD WINAPI listen_thread(void *arg)
{
	SOCKET ls = (SOCKET)(uintptr_t)arg;
	for (;;) {
		SOCKET c;
		if (split_is_kernel()) {
			long long h[4] = {0};
			long long e = bk_call(BK_RDP_ACCEPT, NULL, 0, NULL, 0, NULL, 0, NULL, h);
			if (e == -98)
				break;
			if (e < 0 || !h[0]) {
				Sleep(100);
				continue;
			}
			c = (SOCKET)h[0];
		} else {
			c = accept_allowed(ls);
		}
		struct conn *cn = calloc(1, sizeof *cn);
		if (cn)
			cn->s = c;
		HANDLE t = cn ? CreateThread(NULL, 0, conn_thread, cn, 0, NULL) : NULL;
		if (!t) {
			free(cn);
			closesocket(c);
			continue;
		}
		CloseHandle(t);
	}
	return 0;
}

int rdp_start(void)
{
	my_sid = process_user(GetCurrentProcess(), NULL);
	int ok = 0;
	HANDLE t = CreateThread(NULL, 0, netns_setup, &ok, 0, NULL);
	if (!t || !my_sid)
		return -1;
	WaitForSingleObject(t, INFINITE);
	CloseHandle(t);
	if (!ok)
		return -1;
	/* 分けたときは broker が待つ (rdp_on_accept) */
	SOCKET ls = INVALID_SOCKET;
	if (!split_is_kernel() && (ls = listen_socket()) == INVALID_SOCKET)
		return -1;
	t = CreateThread(NULL, 0, listen_thread, (void *)(uintptr_t)ls, 0, NULL);
	if (!t)
		return -1;
	CloseHandle(t);
	return 0;
}
