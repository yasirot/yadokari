/*
 * LKL のソケット中継 (patches/lkl/0006 の lkl_hostsock_ops) の Windows 側: Winsock。
 *
 * Linux の AF_INET / AF_INET6 のソケット1つを、ydkd の中のノンブロッキングの Winsock のソケット1つで
 * 表す。LKL のカーネル (arch/lkl/kernel/hostsock.c) がファイル記述子・待ち・epoll を受け持ち、ここは
 * Linux の形 (アドレス、オプション、フラグ、errno) と Winsock の形を相互に直すだけ。
 *
 * 待ち: カーネルは操作が EAGAIN になったら arm でそのソケットの「読める / 書ける」を頼む。監視スレッドが
 * 頼まれたソケットを WSAPoll で見張り、起きたら (1回限り) 事象のキューに入れて LKL の割り込みを起こす。
 * 割り込みの処理がキューを読み、そのソケットの待ち行列を起こす。WSAPoll は状態を見る (レベル) ので、
 * 頼む前に起きていたことも取りこぼさない。監視中の WSAPoll に入っているソケットは閉じられないので、
 * close はそのときだけ監視スレッドに任せる。
 *
 * ここの関数は LKL のカーネルの中 (CPU を持った状態) から呼ばれるので、待たない・LKL を呼ばない。
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "boot.h"
#include "../runtime/runtime.h"
#include "../lkp.h"

/* mingw のヘッダに無いもの (Windows SDK の値) */
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET 0x9800000C
#endif
#ifndef TCP_MAXSEG
#define TCP_MAXSEG 4
#endif
#ifndef TCP_KEEPIDLE
#define TCP_KEEPIDLE 3
#endif
#ifndef TCP_KEEPCNT
#define TCP_KEEPCNT 16
#endif
#ifndef TCP_KEEPINTVL
#define TCP_KEEPINTVL 17
#endif

/* --- Linux の値 ------------------------------------------------------------- */
#define LX_AF_INET 2
#define LX_AF_INET6 10
#define LX_SOL_SOCKET 1
#define LX_SO_ERROR 4
#define LX_SO_BROADCAST 6
#define LX_SO_SNDBUF 7
#define LX_SO_RCVBUF 8
#define LX_SO_KEEPALIVE 9
#define LX_SO_OOBINLINE 10
#define LX_SO_LINGER 13
#define LX_MSG_OOB 1
#define LX_MSG_PEEK 2
#define LX_MSG_DONTROUTE 4
#define LX_MSG_TRUNC 0x20
#define LX_MSG_DONTWAIT 0x40
#define LX_SIOCINQ 0x541B
#define LX_SIOCOUTQ 0x5411
#define LX_SIOCATMARK 0x8905

#define EP_IN 0x001
#define EP_OUT 0x004
#define EP_ERR 0x008
#define EP_HUP 0x010
#define EP_RDNORM 0x040
#define EP_WRNORM 0x100
#define EP_RDHUP 0x2000

enum {
	LE_PERM = 1, LE_INTR = 4, LE_IO = 5, LE_BADF = 9, LE_AGAIN = 11, LE_NOMEM = 12, LE_ACCES = 13,
	LE_FAULT = 14, LE_INVAL = 22, LE_MFILE = 24, LE_PIPE = 32, LE_NOTSOCK = 88, LE_DESTADDRREQ = 89,
	LE_MSGSIZE = 90, LE_PROTOTYPE = 91, LE_NOPROTOOPT = 92, LE_PROTONOSUPPORT = 93,
	LE_SOCKTNOSUPPORT = 94, LE_OPNOTSUPP = 95, LE_PFNOSUPPORT = 96, LE_AFNOSUPPORT = 97,
	LE_ADDRINUSE = 98, LE_ADDRNOTAVAIL = 99, LE_NETDOWN = 100, LE_NETUNREACH = 101, LE_NETRESET = 102,
	LE_CONNABORTED = 103, LE_CONNRESET = 104, LE_NOBUFS = 105, LE_ISCONN = 106, LE_NOTCONN = 107,
	LE_TIMEDOUT = 110, LE_CONNREFUSED = 111, LE_HOSTDOWN = 112, LE_HOSTUNREACH = 113, LE_ALREADY = 114,
	LE_INPROGRESS = 115,
};

static int lx_errno(int w)
{
	switch (w) {
	case WSAEINTR: return LE_INTR;
	case WSAEBADF: return LE_BADF;
	case WSAEACCES: return LE_ACCES;
	case WSAEFAULT: return LE_FAULT;
	case WSAEINVAL: return LE_INVAL;
	case WSAEMFILE: return LE_MFILE;
	case WSAEWOULDBLOCK: return LE_AGAIN;
	case WSAEINPROGRESS: return LE_INPROGRESS;
	case WSAEALREADY: return LE_ALREADY;
	case WSAENOTSOCK: return LE_NOTSOCK;
	case WSAEDESTADDRREQ: return LE_DESTADDRREQ;
	case WSAEMSGSIZE: return LE_MSGSIZE;
	case WSAEPROTOTYPE: return LE_PROTOTYPE;
	case WSAENOPROTOOPT: return LE_NOPROTOOPT;
	case WSAEPROTONOSUPPORT: return LE_PROTONOSUPPORT;
	case WSAESOCKTNOSUPPORT: return LE_SOCKTNOSUPPORT;
	case WSAEOPNOTSUPP: return LE_OPNOTSUPP;
	case WSAEPFNOSUPPORT: return LE_PFNOSUPPORT;
	case WSAEAFNOSUPPORT: return LE_AFNOSUPPORT;
	case WSAEADDRINUSE: return LE_ADDRINUSE;
	case WSAEADDRNOTAVAIL: return LE_ADDRNOTAVAIL;
	case WSAENETDOWN: return LE_NETDOWN;
	case WSAENETUNREACH: return LE_NETUNREACH;
	case WSAENETRESET: return LE_NETRESET;
	case WSAECONNABORTED: return LE_CONNRESET; /* Windows の側で切った (時間切れなど) */
	case WSAECONNRESET: return LE_CONNRESET;
	case WSAENOBUFS: return LE_NOBUFS;
	case WSAEISCONN: return LE_ISCONN;
	case WSAENOTCONN: return LE_NOTCONN;
	case WSAESHUTDOWN: return LE_PIPE;
	case WSAETIMEDOUT: return LE_TIMEDOUT;
	case WSAECONNREFUSED: return LE_CONNREFUSED;
	case WSAEHOSTDOWN: return LE_HOSTDOWN;
	case WSAEHOSTUNREACH: return LE_HOSTUNREACH;
	case WSA_NOT_ENOUGH_MEMORY: return LE_NOMEM;
	}
	return LE_IO;
}

static long long werr(void)
{
	return -(long long)lx_errno(WSAGetLastError());
}

/* --- ソケット ---------------------------------------------------------------- */
/* ICMP のエコー (ping のソケット) の届いた応答 */
struct icmp_reply {
	struct icmp_reply *next;
	struct sockaddr_storage from;
	int ttl;
	int len;
	unsigned char data[]; /* ICMP のヘッダから (Linux の ping のソケットが返す形) */
};

struct hsock {
	struct hsock *next, *prev;  /* すべてのソケット (lock の下) */
	SOCKET s;                   /* ICMP のエコーでは INVALID_SOCKET */
	int family;                 /* Windows の AF_* */
	int type;
	int bound, listening;
	unsigned armed;             /* 頼まれている EP_IN / EP_OUT */
	unsigned cookie;
	int inflight;               /* 監視スレッドの WSAPoll に入っている */
	int closing;                /* inflight の間に閉じられた。監視スレッドが閉じる */
	/* ICMP のエコー: IcmpSendEcho2Ex / Icmp6SendEcho2 で送り、応答をキューに入れる */
	int icmp;
	HANDLE icmph;
	int refs;                   /* 自分 + 送信中の要求の数 (lock の下) */
	int closed;
	int connected;
	struct sockaddr_storage peer;
	int ttl;
	/* UDP の IP_PKTINFO / IPV6_RECVPKTINFO: WSARecvMsg で受け、最後のデータグラムの宛先を recv_last に持つ (recv_dst) */
	int pktinfo;
	struct icmp_reply *rq, **rq_tail;
};

static SRWLOCK lock = SRWLOCK_INIT;
static struct hsock all = {&all, &all};

/*
 * 最後に受け取ったもの: ICMP の応答の TTL (recv_ttl) と、データグラムの宛先 (recv_dst)。カーネルは recv の後に同じスレッドで
 * 聞く。ソケットに持つと、LKL の CPU が複数のとき、ほかのスレッドの受け取りが間で書き換えるので、スレッドごとに持つ
 */
static __thread struct {
	struct hsock *h;
	int ttl;
	int dst_ok;
	struct sockaddr_storage dst;
} recv_last;

static void recv_last_set(struct hsock *h, const struct sockaddr_storage *dst, int ttl)
{
	recv_last.h = h;
	recv_last.ttl = ttl;
	recv_last.dst_ok = dst != NULL;
	if (dst)
		recv_last.dst = *dst;
}
static int irq_no;
hostfs_broker_fn hostsock_broker; /* 分けたときのカーネル側 (下の new_socket) */
static SOCKET wake_r, wake_s;
static int wake_sent;

/* 起きた事象のキュー (lock の下) */
struct hevent {
	unsigned cookie, events;
};
static struct hevent *evq;
static size_t evq_head, evq_len, evq_cap;

static void evq_push(unsigned cookie, unsigned events)
{
	if (evq_len == evq_cap) {
		size_t ncap = evq_cap ? evq_cap * 2 : 256;
		struct hevent *n = malloc(ncap * sizeof *n);
		for (size_t i = 0; i < evq_len; i++)
			n[i] = evq[(evq_head + i) % evq_cap];
		free(evq);
		evq = n;
		evq_cap = ncap;
		evq_head = 0;
	}
	evq[(evq_head + evq_len++) % evq_cap] = (struct hevent){cookie, events};
}

/* 監視スレッドを起こす (lock の下で呼ぶ) */
static void wake_watcher(void)
{
	if (wake_sent)
		return;
	wake_sent = 1;
	char c = 0;
	send(wake_s, &c, 1, 0);
}

/* WSAPoll の結果を EPOLL* に */
static unsigned ev_from_poll(short re, int listening)
{
	unsigned m = 0;
	if (re & (POLLRDNORM | POLLRDBAND))
		m |= EP_IN | EP_RDNORM;
	if (re & POLLWRNORM)
		m |= EP_OUT | EP_WRNORM;
	if (re & (POLLERR | POLLNVAL))
		m |= EP_ERR;
	if (re & POLLHUP) {
		/* 相手が閉じた。Linux の半分閉じた状態 (読むと EOF、書くのは試せる) に合わせる */
		m |= EP_IN | EP_RDNORM | EP_RDHUP;
		if (!listening)
			m |= EP_OUT | EP_WRNORM;
	}
	return m;
}

static DWORD WINAPI watcher(void *arg)
{
	(void)arg;
	WSAPOLLFD *pf = NULL;
	struct hsock **ps = NULL;
	size_t cap = 0;
	for (;;) {
		AcquireSRWLockExclusive(&lock);
		size_t n = 1, total = 1;
		for (struct hsock *h = all.next; h != &all; h = h->next)
			total++;
		if (total > cap) {
			cap = total * 2;
			pf = realloc(pf, cap * sizeof *pf);
			ps = realloc(ps, cap * sizeof *ps);
		}
		pf[0].fd = wake_r;
		pf[0].events = POLLRDNORM;
		pf[0].revents = 0;
		for (struct hsock *h = all.next, *nx; h != &all; h = nx) {
			nx = h->next;
			if (h->closing) {
				h->prev->next = h->next;
				h->next->prev = h->prev;
				closesocket(h->s);
				free(h);
				continue;
			}
			if (!h->armed || h->icmp)
				continue;
			pf[n].fd = h->s;
			pf[n].events = (short)(((h->armed & EP_IN) ? POLLRDNORM : 0) |
					       ((h->armed & EP_OUT) && !h->listening ? POLLWRNORM : 0));
			pf[n].revents = 0;
			ps[n] = h;
			h->inflight = 1;
			n++;
		}
		wake_sent = 0;
		ReleaseSRWLockExclusive(&lock);

		int r = WSAPoll(pf, (ULONG)n, -1);
		if (r < 0) {
			static int warned;
			if (!warned++)
				lkr_log("WSAPoll に失敗しました (%d)", WSAGetLastError());
			Sleep(1);
		}
		int fired = 0;
		AcquireSRWLockExclusive(&lock);
		for (size_t i = 1; i < n; i++) {
			struct hsock *h = ps[i];
			h->inflight = 0;
			if (h->closing || !pf[i].revents)
				continue;
			unsigned ev = ev_from_poll(pf[i].revents, h->listening);
			unsigned bits = (ev & (EP_ERR | EP_RDHUP)) ? h->armed : (h->armed & ev);
			if (!bits)
				continue;
			h->armed &= ~bits;
			evq_push(h->cookie, ev | bits);
			fired = 1;
			if (lkr_verbose >= 2)
				lkr_log("hostsock: %u に 0x%x (待ち 0x%x)", h->cookie, ev, bits);
		}
		/* ICMP の応答 (ほかのスレッドがキューに入れて起こした) */
		if (evq_len)
			fired = 1;
		ReleaseSRWLockExclusive(&lock);
		if (pf[0].revents) {
			char buf[64];
			while (recv(wake_r, buf, sizeof buf, 0) > 0)
				;
		}
		if (fired)
			lkl_trigger_irq(irq_no);
	}
	return 0;
}

static SOCKET new_socket(int wf, int type, int protocol, long long *err);

static int hs_init(int irq)
{
	irq_no = irq;
	/* 監視スレッドを起こすためのソケット: 127.0.0.1 の UDP で、監視スレッドが待つ側 (wake_r) と
	 * 送る側 (wake_s) を分ける。WSA_FLAG_OVERLAPPED が無い (同期の) ソケットは、別のスレッドが
	 * WSAPoll している間ほかの操作が止まるので付ける */
	long long err = 0;
	wake_r = new_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, &err);
	wake_s = new_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, &err);
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int alen = sizeof a;
	u_long nb = 1;
	if (wake_r == INVALID_SOCKET || wake_s == INVALID_SOCKET || bind(wake_r, (struct sockaddr *)&a, sizeof a) ||
	    getsockname(wake_r, (struct sockaddr *)&a, &alen) || connect(wake_s, (struct sockaddr *)&a, alen) ||
	    ioctlsocket(wake_r, FIONBIO, &nb) || ioctlsocket(wake_s, FIONBIO, &nb)) {
		lkr_log("ソケットの中継を用意できません (%d)", WSAGetLastError());
		return -LE_IO;
	}
	HANDLE t = CreateThread(NULL, 0, watcher, NULL, 0, NULL);
	if (!t)
		return -LE_NOMEM;
	CloseHandle(t);
	return 0;
}

static struct hsock *H(long long h)
{
	return (struct hsock *)(uintptr_t)h;
}

static void setup_socket(struct hsock *h)
{
	u_long nb = 1;
	ioctlsocket(h->s, FIONBIO, &nb);
	if (h->type == SOCK_DGRAM) {
		/* 届かなかった送信の ICMP で、後の recvfrom が WSAECONNRESET にならないように */
		BOOL f = FALSE;
		DWORD n;
		WSAIoctl(h->s, SIO_UDP_CONNRESET, &f, sizeof f, NULL, 0, &n, NULL, NULL);
	}
}

static struct hsock *add(SOCKET s, int family, int type)
{
	struct hsock *h = calloc(1, sizeof *h);
	h->s = s;
	h->family = family;
	h->type = type;
	AcquireSRWLockExclusive(&lock);
	h->next = &all;
	h->prev = all.prev;
	all.prev->next = h;
	all.prev = h;
	ReleaseSRWLockExclusive(&lock);
	return h;
}

/* --- ICMP のエコー (ping) ---------------------------------------------------------- */
/*
 * Linux の ping のソケット (SOCK_DGRAM, IPPROTO_ICMP / IPPROTO_ICMPV6) を、Windows の ICMP の API
 * (IcmpSendEcho2Ex / Icmp6SendEcho2。管理者の権限が要らない) で作る。送信 (エコー要求の ICMP のヘッダと
 * データ) ごとにスレッドプールで同期の API を呼び、応答が来たらエコー応答の形にしてキューに入れ、待っていれば
 * 監視スレッドに LKL の割り込みを起こさせる。時間切れや到達不能は何も返さない (Linux も、IP_RECVERR の
 * エラーキューを除けば同じ)
 */
#define ICMP_TIMEOUT_MS 5000

struct icmp_req {
	struct hsock *h;
	struct sockaddr_storage dst;
	unsigned char id[2], seq[2];
	int ttl, len;
	unsigned char data[];
};

static unsigned short icmp_cksum(const unsigned char *p, int n)
{
	unsigned long s = 0;
	for (; n > 1; p += 2, n -= 2)
		s += (unsigned)p[0] << 8 | p[1];
	if (n)
		s += (unsigned)p[0] << 8;
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (unsigned short)~s;
}

/* lock の下で呼ぶ。最後の参照なら解放する */
static void icmp_put(struct hsock *h)
{
	if (--h->refs)
		return;
	for (struct icmp_reply *r = h->rq, *n; r; r = n) {
		n = r->next;
		free(r);
	}
	if (h->icmph && h->icmph != INVALID_HANDLE_VALUE)
		IcmpCloseHandle(h->icmph);
	free(h);
}

static DWORD WINAPI icmp_worker(void *arg)
{
	struct icmp_req *q = arg;
	struct hsock *h = q->h;
	DWORD rsz = sizeof(ICMPV6_ECHO_REPLY) + sizeof(ICMP_ECHO_REPLY) + q->len + 1024;
	unsigned char *rb = malloc(rsz);
	IP_OPTION_INFORMATION opt;
	memset(&opt, 0, sizeof opt);
	opt.Ttl = (UCHAR)(q->ttl ? q->ttl : 64);
	struct icmp_reply *r = NULL;
	if (h->family == AF_INET) {
		struct sockaddr_in *d = (struct sockaddr_in *)&q->dst;
		DWORD n = IcmpSendEcho2Ex(h->icmph, NULL, NULL, NULL, 0, d->sin_addr.s_addr, q->data, (WORD)q->len,
					  &opt, rb, rsz, ICMP_TIMEOUT_MS);
		ICMP_ECHO_REPLY *e = (ICMP_ECHO_REPLY *)rb;
		if (n > 0 && e->Status == IP_SUCCESS) {
			r = malloc(sizeof *r + 8 + e->DataSize);
			memset(&r->from, 0, sizeof r->from);
			struct sockaddr_in *f = (struct sockaddr_in *)&r->from;
			f->sin_family = AF_INET;
			f->sin_addr.s_addr = e->Address;
			r->ttl = e->Options.Ttl;
			unsigned char *p = r->data;
			p[0] = 0; /* ICMP_ECHOREPLY */
			p[1] = 0;
			p[2] = p[3] = 0;
			memcpy(p + 4, q->id, 2);
			memcpy(p + 6, q->seq, 2);
			if (e->DataSize)
				memcpy(p + 8, e->Data, e->DataSize);
			r->len = 8 + e->DataSize;
			unsigned short c = icmp_cksum(p, r->len);
			p[2] = (unsigned char)(c >> 8);
			p[3] = (unsigned char)c;
		}
	} else {
		struct sockaddr_in6 src;
		memset(&src, 0, sizeof src);
		src.sin6_family = AF_INET6;
		DWORD n = Icmp6SendEcho2(h->icmph, NULL, NULL, NULL, &src, (struct sockaddr_in6 *)&q->dst, q->data,
					 (WORD)q->len, &opt, rb, rsz, ICMP_TIMEOUT_MS);
		ICMPV6_ECHO_REPLY *e = (ICMPV6_ECHO_REPLY *)rb;
		if (n > 0 && e->Status == IP_SUCCESS) {
			/* データは応答の構造体の後ろに続く */
			int dl = q->len;
			r = malloc(sizeof *r + 8 + dl);
			memset(&r->from, 0, sizeof r->from);
			struct sockaddr_in6 *f = (struct sockaddr_in6 *)&r->from;
			f->sin6_family = AF_INET6;
			/* IPV6_ADDRESS_EX は1バイト詰め (Windows SDK の pshpack1)。mingw のヘッダは詰めていないので
			 * 位置で読む: port (2)、flowinfo (4)、addr (16)、scope_id (4) */
			memcpy(&f->sin6_addr, rb + 6, 16);
			memcpy(&f->sin6_scope_id, rb + 22, 4);
			r->ttl = -1; /* Windows は返さない */
			unsigned char *p = r->data;
			p[0] = 129; /* ICMPV6_ECHO_REPLY。チェックサムは Linux もカーネルが確かめて 0 のまま渡さない */
			p[1] = 0;
			p[2] = p[3] = 0;
			memcpy(p + 4, q->id, 2);
			memcpy(p + 6, q->seq, 2);
			memcpy(p + 8, rb + sizeof *e, dl);
			r->len = 8 + dl;
		}
	}
	free(rb);
	AcquireSRWLockExclusive(&lock);
	if (r && !h->closed) {
		r->next = NULL;
		*h->rq_tail = r;
		h->rq_tail = &r->next;
		r = NULL;
		if (h->armed & EP_IN) {
			h->armed &= ~EP_IN;
			evq_push(h->cookie, EP_IN | EP_RDNORM);
			wake_watcher(); /* 監視スレッドが LKL の割り込みを起こす */
		}
	}
	icmp_put(h);
	ReleaseSRWLockExclusive(&lock);
	free(r);
	free(q);
	return 0;
}

/*
 * ICMP の送信は専用のスレッドプール (ICMP_THREADS 本まで) で行う。前は共有のスレッドプールで同期の IcmpSendEcho2Ex を
 * 呼んでいて、stress-ng の ping-sock が送った分が溜まり (1 つに時間切れの 5 秒までかかる)、終わった後も 768 本のワーカーが
 * 長く塞がった。その間は ydkd のプロセスの終わりの知らせ (server.c の on_proc_exit) が走れず、サーバーとスロット (1 つ 2MB の
 * 区画) が溜まり Windows のコミットを使い切った。待ちが ICMP_QUEUE_MAX を超えたら送らずに捨てる (返事が無いのと同じ)
 */
#define ICMP_THREADS 16
#define ICMP_QUEUE_MAX 256
static PTP_POOL icmp_pool;
static TP_CALLBACK_ENVIRON icmp_env;
static volatile LONG icmp_queued;
static INIT_ONCE icmp_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK icmp_pool_init(INIT_ONCE *once, void *param, void **ctx)
{
	(void)once, (void)param, (void)ctx;
	icmp_pool = CreateThreadpool(NULL);
	if (!icmp_pool)
		return TRUE;
	SetThreadpoolThreadMaximum(icmp_pool, ICMP_THREADS);
	InitializeThreadpoolEnvironment(&icmp_env);
	SetThreadpoolCallbackPool(&icmp_env, icmp_pool);
	return TRUE;
}

static VOID CALLBACK icmp_cb(PTP_CALLBACK_INSTANCE inst, void *arg)
{
	(void)inst;
	icmp_worker(arg);
	InterlockedDecrement(&icmp_queued);
}

static long long icmp_socket(int wf)
{
	HANDLE ih;
	if (hostsock_broker) {
		long long a[1] = {wf}, hh[4] = {0};
		ih = hostsock_broker(0x201 /* BK_ICMP */, a, 1, NULL, 0, NULL, 0, NULL, hh) < 0 || !hh[0]
			     ? INVALID_HANDLE_VALUE
			     : (HANDLE)(uintptr_t)hh[0];
	} else {
		ih = wf == AF_INET ? IcmpCreateFile() : Icmp6CreateFile();
	}
	if (ih == INVALID_HANDLE_VALUE)
		return -LE_PROTONOSUPPORT;
	struct hsock *h = calloc(1, sizeof *h);
	h->s = INVALID_SOCKET;
	h->family = wf;
	h->type = SOCK_DGRAM;
	h->icmp = 1;
	h->icmph = ih;
	h->refs = 1;
	h->rq_tail = &h->rq;
	AcquireSRWLockExclusive(&lock);
	h->next = &all;
	h->prev = all.prev;
	all.prev->next = h;
	all.prev = h;
	ReleaseSRWLockExclusive(&lock);
	return (long long)(uintptr_t)h;
}

static void icmp_close(struct hsock *h)
{
	AcquireSRWLockExclusive(&lock);
	h->prev->next = h->next;
	h->next->prev = h->prev;
	h->armed = 0;
	h->closed = 1;
	icmp_put(h);
	ReleaseSRWLockExclusive(&lock);
}

static int addr_to_win(struct hsock *h, const void *la, int len, struct sockaddr_storage *wa);
static int addr_to_lx(const struct sockaddr_storage *wa, void *la, int max);

static long long icmp_send(struct hsock *h, const unsigned char *buf, unsigned long long len, const void *addr,
			   int alen)
{
	struct sockaddr_storage dst;
	if (addr && alen) {
		int wl = addr_to_win(h, addr, alen, &dst);
		if (wl < 0)
			return wl;
		if (dst.ss_family != h->family)
			return -LE_AFNOSUPPORT;
	} else {
		AcquireSRWLockShared(&lock);
		int c = h->connected;
		if (c)
			dst = h->peer;
		ReleaseSRWLockShared(&lock);
		if (!c)
			return -LE_DESTADDRREQ;
	}
	/* エコー要求だけ (Linux の ping のソケットと同じ) */
	if (len < 8 || len > 65500 || buf[0] != (h->family == AF_INET ? 8 : 128) || buf[1] != 0)
		return -LE_INVAL;
	struct icmp_req *q = malloc(sizeof *q + len - 8);
	q->h = h;
	q->dst = dst;
	memcpy(q->id, buf + 4, 2);
	memcpy(q->seq, buf + 6, 2);
	q->ttl = h->ttl;
	q->len = (int)(len - 8);
	memcpy(q->data, buf + 8, len - 8);
	InitOnceExecuteOnce(&icmp_once, icmp_pool_init, NULL, NULL);
	if (!icmp_pool) {
		free(q);
		return -LE_NOBUFS;
	}
	if (InterlockedIncrement(&icmp_queued) > ICMP_QUEUE_MAX) {
		InterlockedDecrement(&icmp_queued);
		free(q);
		return (long long)len; /* 送らずに捨てる (返事が無いのと同じ) */
	}
	AcquireSRWLockExclusive(&lock);
	h->refs++;
	ReleaseSRWLockExclusive(&lock);
	if (!TrySubmitThreadpoolCallback(icmp_cb, q, &icmp_env)) {
		InterlockedDecrement(&icmp_queued);
		AcquireSRWLockExclusive(&lock);
		icmp_put(h);
		ReleaseSRWLockExclusive(&lock);
		free(q);
		return -LE_NOBUFS;
	}
	return (long long)len;
}

static long long icmp_recv(struct hsock *h, void *buf, unsigned long long len, int *flags, void *addr, int *alen)
{
	int peek = (*flags & LX_MSG_PEEK) != 0;
	*flags = 0;
	AcquireSRWLockExclusive(&lock);
	struct icmp_reply *r = h->rq;
	if (!r) {
		ReleaseSRWLockExclusive(&lock);
		return -LE_AGAIN;
	}
	if (!peek) {
		h->rq = r->next;
		if (!h->rq)
			h->rq_tail = &h->rq;
		ReleaseSRWLockExclusive(&lock);
	}
	/* 覗くだけなら、ほかの CPU の受け取りが r を外して解放しうるので、ロックを持ったまま写す */
	long long n = (unsigned long long)r->len < len ? r->len : (long long)len;
	memcpy(buf, r->data, n);
	recv_last_set(h, NULL, r->ttl);
	if (n < r->len)
		*flags = LX_MSG_TRUNC;
	if (addr && alen)
		*alen = addr_to_lx(&r->from, addr, *alen);
	if (peek)
		ReleaseSRWLockExclusive(&lock);
	else
		free(r);
	return n;
}

/*
 * 分けたとき (src/ydkd/split.c。docs/ydkd-split.md) のカーネル側は、ソケットと ICMP のハンドルを broker に作って
 * もらう (閉じ込めたカーネル側は自分では作れない)。broker は hostsock_serve で作る。エラーは Winsock の番号を負にして返す
 * (hostsock_broker は boot.h)
 */
#define HS_OP_SOCKET 0x200 /* BK_SOCKET (src/split.h) */
#define HS_OP_ICMP 0x201   /* BK_ICMP */

static SOCKET new_socket(int wf, int type, int protocol, long long *err)
{
	if (hostsock_broker) {
		long long a[3] = {wf, type, protocol}, h[4] = {0};
		long long r = hostsock_broker(HS_OP_SOCKET, a, 3, NULL, 0, NULL, 0, NULL, h);
		if (r < 0 || !h[0]) {
			*err = r < 0 ? -lx_errno((int)-r) : -LE_IO;
			return INVALID_SOCKET;
		}
		return (SOCKET)h[0];
	}
	SOCKET s = WSASocketW(wf, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	if (s == INVALID_SOCKET)
		*err = werr();
	return s;
}

/* broker: カーネル側の頼みでソケットか ICMP のハンドルを作る。*oh に入れて 0、失敗なら Winsock か Win32 の番号を負にして */
long long hostsock_serve(unsigned op, const long long *a, void **oh)
{
	*oh = NULL;
	if (op == HS_OP_SOCKET) {
		int wf = (int)a[0], type = (int)a[1], proto = (int)a[2];
		if ((wf != AF_INET && wf != AF_INET6) || (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW))
			return -WSAEAFNOSUPPORT;
		SOCKET s = WSASocketW(wf, type, proto, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
		if (s == INVALID_SOCKET)
			return -WSAGetLastError();
		*oh = (void *)(uintptr_t)s;
		return 0;
	}
	if (op == HS_OP_ICMP) {
		HANDLE ih = a[0] == AF_INET ? IcmpCreateFile() : a[0] == AF_INET6 ? Icmp6CreateFile() : INVALID_HANDLE_VALUE;
		if (ih == INVALID_HANDLE_VALUE)
			return -WSAEPROTONOSUPPORT;
		*oh = ih;
		return 0;
	}
	return -WSAEINVAL;
}

/* broker: カーネル側の listen のソケット (broker に複製したもの) で受け付ける。listen のソケットは非ブロッキングなので、
 * 待っているものが無ければ WSAEWOULDBLOCK */
long long hostsock_serve_accept(void *listen_dup, void **oh)
{
	*oh = NULL;
	SOCKET c = accept((SOCKET)(uintptr_t)listen_dup, NULL, NULL);
	if (c == INVALID_SOCKET)
		return -WSAGetLastError();
	*oh = (void *)(uintptr_t)c;
	return 0;
}

static long long hs_socket(int family, int type, int protocol)
{
	int wf = family == LX_AF_INET ? AF_INET : family == LX_AF_INET6 ? AF_INET6 : -1;
	if (wf < 0)
		return -LE_AFNOSUPPORT;
	if (type == SOCK_DGRAM && protocol == (wf == AF_INET ? IPPROTO_ICMP : IPPROTO_ICMPV6))
		return icmp_socket(wf);
	long long err = 0;
	SOCKET s = new_socket(wf, type, protocol, &err);
	if (s == INVALID_SOCKET)
		return err;
	if (wf == AF_INET6) {
		/* Linux の既定は IPv4 も受ける (bindv6only = 0)。Windows の既定は IPv6 だけ */
		DWORD v = 0;
		setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&v, sizeof v);
	}
	struct hsock *h = add(s, wf, type);
	setup_socket(h);
	return (long long)(uintptr_t)h;
}

static void hs_close(long long hd)
{
	struct hsock *h = H(hd);
	if (h->icmp) {
		icmp_close(h);
		return;
	}
	AcquireSRWLockExclusive(&lock);
	h->armed = 0;
	if (h->inflight) {
		h->closing = 1;
		wake_watcher();
		ReleaseSRWLockExclusive(&lock);
		return;
	}
	h->prev->next = h->next;
	h->next->prev = h->prev;
	ReleaseSRWLockExclusive(&lock);
	closesocket(h->s);
	free(h);
}

/* --- アドレス ----------------------------------------------------------------- */
/* Linux の sockaddr を Windows の形に。長さか負のエラー */
static int addr_to_win(struct hsock *h, const void *la, int len, struct sockaddr_storage *wa)
{
	memset(wa, 0, sizeof *wa);
	if (len < 2)
		return -LE_INVAL;
	unsigned short fam;
	memcpy(&fam, la, 2);
	if (fam == LX_AF_INET) {
		if (len < (int)sizeof(struct sockaddr_in))
			return -LE_INVAL;
		memcpy(wa, la, sizeof(struct sockaddr_in));
		wa->ss_family = AF_INET;
		return sizeof(struct sockaddr_in);
	}
	if (fam == LX_AF_INET6) {
		if (len < 24)
			return -LE_INVAL;
		memcpy(wa, la, len < (int)sizeof(struct sockaddr_in6) ? len : (int)sizeof(struct sockaddr_in6));
		wa->ss_family = AF_INET6;
		return sizeof(struct sockaddr_in6);
	}
	if (fam == 0) {
		/* AF_UNSPEC (UDP のつながりを解く): そのファミリーの何でもないアドレス */
		wa->ss_family = (ADDRESS_FAMILY)h->family;
		return h->family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
	}
	return -LE_AFNOSUPPORT;
}

/* Windows の sockaddr を Linux の形で la (max バイト) に書く。Linux での長さを返す */
static int addr_to_lx(const struct sockaddr_storage *wa, void *la, int max)
{
	char tmp[sizeof(struct sockaddr_in6)];
	int n;
	memset(tmp, 0, sizeof tmp);
	if (wa->ss_family == AF_INET6) {
		n = sizeof(struct sockaddr_in6);
		memcpy(tmp, wa, n);
		unsigned short f = LX_AF_INET6;
		memcpy(tmp, &f, 2);
	} else {
		n = sizeof(struct sockaddr_in);
		memcpy(tmp, wa, n);
		unsigned short f = LX_AF_INET;
		memcpy(tmp, &f, 2);
	}
	memcpy(la, tmp, n < max ? n : max);
	return n;
}

static int hs_bind(long long hd, const void *addr, int len)
{
	struct hsock *h = H(hd);
	struct sockaddr_storage wa;
	int wl = addr_to_win(h, addr, len, &wa);
	if (wl < 0)
		return wl;
	if (h->icmp) {
		h->bound = 1; /* 送り元は Windows が選ぶ */
		return 0;
	}
	if (bind(h->s, (struct sockaddr *)&wa, wl))
		return (int)werr();
	h->bound = 1;
	return 0;
}

/*
 * 行き先が「何でもないアドレス」(0.0.0.0、::、::ffff:0.0.0.0) なら loopback にする。Linux は connect / sendto の
 * 行き先の 0.0.0.0 を自分 (127.0.0.1) とみなすが、Windows は WSAEADDRNOTAVAIL にする (Go の net の試験の
 * Dial(":port") が失敗した。WSL1 も同じく直している)
 */
static void any_to_loopback(struct sockaddr_storage *wa)
{
	if (wa->ss_family == AF_INET) {
		struct sockaddr_in *s = (struct sockaddr_in *)wa;
		if (s->sin_addr.s_addr == 0)
			s->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	} else if (wa->ss_family == AF_INET6) {
		struct sockaddr_in6 *s = (struct sockaddr_in6 *)wa;
		static const unsigned char any[16], mapped_any[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0};
		if (!memcmp(&s->sin6_addr, any, 16))
			s->sin6_addr = in6addr_loopback;
		else if (!memcmp(&s->sin6_addr, mapped_any, 16))
			((unsigned char *)&s->sin6_addr)[15] = 1, ((unsigned char *)&s->sin6_addr)[12] = 127;
	}
}

static int hs_connect(long long hd, const void *addr, int len)
{
	struct hsock *h = H(hd);
	struct sockaddr_storage wa;
	int wl = addr_to_win(h, addr, len, &wa);
	if (wl < 0)
		return wl;
	if (h->icmp) {
		/* icmp_send がほかの CPU から同時に読むので、ロックの下で */
		AcquireSRWLockExclusive(&lock);
		h->connected = wa.ss_family == h->family;
		h->peer = wa;
		ReleaseSRWLockExclusive(&lock);
		return 0;
	}
	any_to_loopback(&wa);
	if (connect(h->s, (struct sockaddr *)&wa, wl) == 0) {
		h->bound = 1;
		return 0;
	}
	int e = WSAGetLastError();
	h->bound = 1;
	if (e == WSAEWOULDBLOCK)
		return -LE_INPROGRESS;
	if (e == WSAEINVAL && h->type == SOCK_STREAM)
		return -LE_ALREADY; /* つなぐ途中の古い挙動 */
	if (lkr_verbose)
		lkr_log("hostsock: connect (family %d) が Windows のエラー %d", wa.ss_family, e);
	return -lx_errno(e);
}

static int hs_listen(long long hd, int backlog)
{
	struct hsock *h = H(hd);
	if (!h->bound) {
		/* Linux は bind していなければ空いているポートを割り当てる */
		struct sockaddr_storage wa;
		memset(&wa, 0, sizeof wa);
		wa.ss_family = (ADDRESS_FAMILY)h->family;
		if (bind(h->s, (struct sockaddr *)&wa,
			 h->family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6)))
			return (int)werr();
		h->bound = 1;
	}
	if (listen(h->s, backlog < 0 || backlog > SOMAXCONN ? SOMAXCONN : backlog))
		return (int)werr();
	h->listening = 1;
	return 0;
}

static long long hs_accept(long long hd)
{
	struct hsock *h = H(hd);
	SOCKET c;
	if (hostsock_broker) {
		/* 分けたとき: AppContainer のカーネル側は受け付けたソケット (新しい端点) を作れない (WSAEACCES)。broker が
		 * listen のソケットを複製して受け付け、渡してくる */
		long long a[1] = {(long long)h->s}, hh[4] = {0};
		long long r = hostsock_broker(0x202 /* BK_ACCEPT */, a, 1, NULL, 0, NULL, 0, NULL, hh);
		if (r < 0) {
			if (-r == WSAECONNRESET)
				return -LE_CONNABORTED;
			return -lx_errno((int)-r);
		}
		c = (SOCKET)hh[0];
	} else {
		c = accept(h->s, NULL, NULL);
	}
	if (c == INVALID_SOCKET) {
		int e = WSAGetLastError();
		if (e == WSAECONNRESET)
			return -LE_CONNABORTED; /* 受け付ける前に切れた */
		return -lx_errno(e);
	}
	struct hsock *n = add(c, h->family, h->type);
	n->bound = 1;
	setup_socket(n);
	return (long long)(uintptr_t)n;
}

static long long hs_send(long long hd, const void *buf, unsigned long long len, int flags, const void *addr,
			 int alen)
{
	struct hsock *h = H(hd);
	/* Winsock は予約だけのスロットのページで失敗する (lkp.h) */
	lkp_slot_commit(buf, (size_t)len);
	if (h->icmp)
		return icmp_send(h, buf, len, addr, alen);
	int wf = ((flags & LX_MSG_OOB) ? MSG_OOB : 0) | ((flags & LX_MSG_DONTROUTE) ? MSG_DONTROUTE : 0);
	int n = len > 0x7fffffff ? 0x7fffffff : (int)len;
	int r;
	if (addr && alen) {
		struct sockaddr_storage wa;
		int wl = addr_to_win(h, addr, alen, &wa);
		if (wl < 0)
			return wl;
		any_to_loopback(&wa);
		r = sendto(h->s, buf, n, wf, (struct sockaddr *)&wa, wl);
	} else {
		r = send(h->s, buf, n, wf);
	}
	if (r < 0) {
		int e = WSAGetLastError();
		if (e == WSAEFAULT)
			lkr_log("hostsock: 送る元 %p を読めません (WSAEFAULT)", buf);
		if (e == WSAENOTCONN && h->type == SOCK_DGRAM)
			return -LE_DESTADDRREQ;
		if (e == WSAENOTCONN && h->type == SOCK_STREAM)
			return -LE_PIPE; /* Linux は切れた後の送信で EPIPE */
		return -lx_errno(e);
	}
	return r;
}

/*
 * IP_PKTINFO を付けた UDP のソケットの受け取り。WSARecvMsg で受け、制御データの IN_PKTINFO / IN6_PKTINFO から宛先の
 * アドレスを recv_last に持つ (カーネルが recv_dst で聞く)。切り詰めたときは *flags に LX_MSG_TRUNC。戻り値は recvfrom と
 * 同じ (失敗は SOCKET_ERROR と WSAGetLastError)
 */
static LPFN_WSARECVMSG wsarecvmsg;

static int recv_pktinfo(struct hsock *h, char *buf, int n, int wf, struct sockaddr_storage *wa, int *wl, int *flags)
{
	if (!wsarecvmsg) {
		GUID g = WSAID_WSARECVMSG;
		LPFN_WSARECVMSG fn = NULL;
		DWORD got = 0;
		if (WSAIoctl(h->s, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof g, &fn, sizeof fn, &got, NULL, NULL) || !fn)
			return recvfrom(h->s, buf, n, wf, (struct sockaddr *)wa, wl);
		wsarecvmsg = fn;
	}
	char ctl[128];
	WSABUF wb = {(ULONG)n, buf};
	WSAMSG msg;
	memset(&msg, 0, sizeof msg);
	msg.name = (struct sockaddr *)wa;
	msg.namelen = *wl;
	msg.lpBuffers = &wb;
	msg.dwBufferCount = 1;
	msg.Control.buf = ctl;
	msg.Control.len = sizeof ctl;
	msg.dwFlags = wf;
	DWORD got = 0;
	int r = wsarecvmsg(h->s, &msg, &got, NULL, NULL);
	if (r == SOCKET_ERROR && WSAGetLastError() != WSAEMSGSIZE) {
		recv_last_set(h, NULL, -1);
		return SOCKET_ERROR;
	}
	struct sockaddr_storage dst;
	int dst_ok = 0;
	for (WSACMSGHDR *c = WSA_CMSG_FIRSTHDR(&msg); c; c = WSA_CMSG_NXTHDR(&msg, c)) {
		if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
			IN_PKTINFO pi;
			memcpy(&pi, WSA_CMSG_DATA(c), sizeof pi);
			struct sockaddr_in *d = (struct sockaddr_in *)&dst;
			memset(&dst, 0, sizeof dst);
			d->sin_family = AF_INET;
			d->sin_addr = pi.ipi_addr;
			dst_ok = 1;
		} else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
			IN6_PKTINFO pi;
			memcpy(&pi, WSA_CMSG_DATA(c), sizeof pi);
			struct sockaddr_in6 *d = (struct sockaddr_in6 *)&dst;
			memset(&dst, 0, sizeof dst);
			d->sin6_family = AF_INET6;
			d->sin6_addr = pi.ipi6_addr;
			dst_ok = 1;
		}
	}
	recv_last_set(h, dst_ok ? &dst : NULL, -1);
	*wl = msg.namelen;
	if (r == SOCKET_ERROR || (msg.dwFlags & MSG_TRUNC)) {
		*flags = LX_MSG_TRUNC;
		return n; /* 切り詰められた (hs_recv の WSAEMSGSIZE と同じ) */
	}
	return (int)got;
}

static long long hs_recv(long long hd, void *buf, unsigned long long len, int *flags, void *addr, int *alen)
{
	struct hsock *h = H(hd);
	lkp_slot_commit(buf, (size_t)len);
	if (h->icmp)
		return icmp_recv(h, buf, len, flags, addr, alen);
	int wf = ((*flags & LX_MSG_OOB) ? MSG_OOB : 0) | ((*flags & LX_MSG_PEEK) ? MSG_PEEK : 0);
	int nowait = (*flags & LX_MSG_DONTWAIT) != 0;
	int n = len > 0x7fffffff ? 0x7fffffff : (int)len;
	int r, e = 0;
	*flags = 0;
	if (h->type == SOCK_DGRAM) {
		struct sockaddr_storage wa;
		int wl = sizeof wa;
		char dummy;
		memset(&wa, 0, sizeof wa);
		/* 長さ 0 (pasta はアドレスと宛先だけを覗く): Winsock に NULL を渡さない */
		if (!buf)
			buf = &dummy;
		if (h->pktinfo)
			r = recv_pktinfo(h, buf, n, wf, &wa, &wl, flags);
		else
			r = recvfrom(h->s, buf, n, wf, (struct sockaddr *)&wa, &wl);
		if (r < 0) {
			e = WSAGetLastError();
			/* bind していない UDP: Winsock は WSAEINVAL、Linux は届くまで待つ (待たない呼び出しは EAGAIN)。
			 * 待つ呼び出しは今まで通り EINVAL (待つと、別のスレッドの shutdown で起きない) */
			if (e == WSAEINVAL && nowait)
				return -LE_AGAIN;
			if (e != WSAEMSGSIZE)
				return -lx_errno(e);
			r = n; /* 切り詰められた */
			*flags = LX_MSG_TRUNC;
		}
		if (addr && alen)
			*alen = addr_to_lx(&wa, addr, *alen);
		return r;
	}
	r = recv(h->s, buf, n, wf);
	if (r < 0) {
		if (WSAGetLastError() == WSAEFAULT)
			lkr_log("hostsock: 受け先 %p に書けません (WSAEFAULT)", buf);
		return werr();
	}
	if (alen)
		*alen = 0;
	return r;
}

static int hs_shutdown(long long hd, int how)
{
	if (H(hd)->icmp)
		return 0;
	if (shutdown(H(hd)->s, how))
		return (int)werr();
	return 0;
}

static int hs_getname(long long hd, void *addr, int len, int peer)
{
	struct hsock *h = H(hd);
	struct sockaddr_storage wa;
	int wl = sizeof wa;
	memset(&wa, 0, sizeof wa);
	if (h->icmp) {
		/* 自分の側は何でもないアドレス (Linux では port が ICMP の識別子) */
		if (peer) {
			AcquireSRWLockShared(&lock);
			int c = h->connected;
			if (c)
				wa = h->peer;
			ReleaseSRWLockShared(&lock);
			if (!c)
				return -LE_NOTCONN;
		} else {
			wa.ss_family = (ADDRESS_FAMILY)h->family;
		}
		return addr_to_lx(&wa, addr, len);
	}
	int r = peer ? getpeername(h->s, (struct sockaddr *)&wa, &wl) : getsockname(h->s, (struct sockaddr *)&wa, &wl);
	if (r) {
		int e = WSAGetLastError();
		if (peer || e != WSAEINVAL)
			return -lx_errno(e);
		/* bind していない: Linux は 0.0.0.0:0 を返す */
		memset(&wa, 0, sizeof wa);
		wa.ss_family = (ADDRESS_FAMILY)h->family;
	}
	return addr_to_lx(&wa, addr, len);
}

/* --- オプション --------------------------------------------------------------- */
/* Linux の (level, name) を Windows のものに。0: 対応する、1: 受け付けて何もしない、-1: 知らない */
static int map_opt(struct hsock *h, int level, int opt, int *wl, int *wo)
{
	*wl = level;
	switch (level) {
	case LX_SOL_SOCKET:
		*wl = SOL_SOCKET;
		switch (opt) {
		case LX_SO_BROADCAST: *wo = SO_BROADCAST; return 0;
		case LX_SO_SNDBUF: *wo = SO_SNDBUF; return 0;
		case LX_SO_RCVBUF: *wo = SO_RCVBUF; return 0;
		case LX_SO_KEEPALIVE: *wo = SO_KEEPALIVE; return 0;
		case LX_SO_OOBINLINE: *wo = SO_OOBINLINE; return 0;
		case LX_SO_LINGER: *wo = SO_LINGER; return 0;
		case LX_SO_ERROR: *wo = SO_ERROR; return 0;
		}
		return 1;
	case IPPROTO_TCP:
		switch (opt) {
		case 1: *wo = TCP_NODELAY; return 0;
		case 2: *wo = TCP_MAXSEG; return 0;
		case 4: *wo = TCP_KEEPIDLE; return 0;  /* TCP_KEEPIDLE */
		case 5: *wo = TCP_KEEPINTVL; return 0; /* TCP_KEEPINTVL */
		case 6: *wo = TCP_KEEPCNT; return 0;   /* TCP_KEEPCNT */
		case 3:  /* TCP_CORK */
		case 9:  /* TCP_DEFER_ACCEPT */
		case 12: /* TCP_QUICKACK */
		case 18: /* TCP_USER_TIMEOUT */
		case 23: /* TCP_FASTOPEN */
		case 30: /* TCP_FASTOPEN_CONNECT */
			return 1;
		}
		return -1;
	case IPPROTO_IP:
		switch (opt) {
		case 1: *wo = IP_TOS; return 0;
		case 2: *wo = IP_TTL; return 0;
		case 32: *wo = IP_MULTICAST_IF; return 0;
		case 33: *wo = IP_MULTICAST_TTL; return 0;
		case 34: *wo = IP_MULTICAST_LOOP; return 0;
		case 35: *wo = IP_ADD_MEMBERSHIP; return 0;
		case 36: *wo = IP_DROP_MEMBERSHIP; return 0;
		case 8:  /* IP_PKTINFO */
		case 10: /* IP_MTU_DISCOVER */
		case 11: /* IP_RECVERR */
		case 12: /* IP_RECVTTL (制御データは返さない) */
		case 13: /* IP_RECVTOS */
		case 15: /* IP_FREEBIND */
		case 24: /* IP_BIND_ADDRESS_NO_PORT */
			return 1;
		}
		return -1;
	case IPPROTO_IPV6:
		switch (opt) {
		case 26: *wo = IPV6_V6ONLY; return 0;
		case 16: *wo = IPV6_UNICAST_HOPS; return 0;
		case 17: *wo = IPV6_MULTICAST_IF; return 0;
		case 18: *wo = IPV6_MULTICAST_HOPS; return 0;
		case 19: *wo = IPV6_MULTICAST_LOOP; return 0;
		case 20: *wo = IPV6_ADD_MEMBERSHIP; return 0;
		case 21: *wo = IPV6_DROP_MEMBERSHIP; return 0;
		case 23: /* IPV6_MTU_DISCOVER */
		case 25: /* IPV6_RECVERR */
		case 49: /* IPV6_RECVPKTINFO */
		case 51: /* IPV6_RECVHOPLIMIT */
		case 67: /* IPV6_TCLASS */
			return 1;
		}
		return -1;
	}
	return -1;
}

static void unknown_opt(int level, int opt)
{
	static int n;
	if (n++ < 16)
		lkr_log("中継しないソケットのオプション (level %d, %d)", level, opt);
}

static int hs_setsockopt(long long hd, int level, int opt, const void *val, int len)
{
	struct hsock *h = H(hd);
	int wl, wo;
	if (h->icmp) {
		/* IP_TTL / IPV6_UNICAST_HOPS だけ使う。ほかは受け付けて何もしない */
		if (((level == IPPROTO_IP && opt == 2) || (level == IPPROTO_IPV6 && opt == 16)) && len >= 4) {
			int v;
			memcpy(&v, val, 4);
			h->ttl = v < 0 ? 0 : v > 255 ? 255 : v;
		}
		return 0;
	}
	/* IP_PKTINFO / IPV6_RECVPKTINFO (UDP): Windows のソケットにも付け、宛先のアドレスを受け取る (hs_recv)。IPv6 の
	 * ソケットは IPv4 のデータグラムも受けるので両方に付ける。カーネル (パッチ 0006) が制御データにする */
	if (((level == IPPROTO_IP && opt == 8) || (level == IPPROTO_IPV6 && opt == 49)) && h->type == SOCK_DGRAM &&
	    len >= 4) {
		int v;
		memcpy(&v, val, 4);
		DWORD on = v != 0;
		setsockopt(h->s, IPPROTO_IP, IP_PKTINFO, (char *)&on, sizeof on);
		if (h->family == AF_INET6)
			setsockopt(h->s, IPPROTO_IPV6, IPV6_PKTINFO, (char *)&on, sizeof on);
		h->pktinfo = v != 0;
		return 0;
	}
	int m = map_opt(h, level, opt, &wl, &wo);
	if (m < 0) {
		unknown_opt(level, opt);
		return -LE_NOPROTOOPT;
	}
	if (m > 0)
		return 0;
	if (wl == SOL_SOCKET && wo == SO_LINGER) {
		if (len < 8)
			return -LE_INVAL;
		int lv[2];
		memcpy(lv, val, 8);
		/* ノンブロッキングのソケットに時間付きの linger を付けると closesocket が失敗するので、
		 * 0 (切って閉じる) 以外は Windows の既定 (裏で送り終える) にする */
		struct linger l = {(u_short)(lv[0] && lv[1] == 0), 0};
		return setsockopt(h->s, SOL_SOCKET, SO_LINGER, (char *)&l, sizeof l) ? (int)werr() : 0;
	}
	lkp_slot_commit(val, (size_t)len);
	if (setsockopt(h->s, wl, wo, val, len)) {
		/* TCP_MAXSEG は Windows では読むだけ。Linux は付けられる (pasta が付ける) ので、受け付けて何もしない */
		if (wl == IPPROTO_TCP && wo == TCP_MAXSEG)
			return 0;
		return (int)werr();
	}
	return 0;
}

/*
 * TCP_INFO (Linux の struct tcp_info。6.12 で 248 バイト)。Windows の SIO_TCP_INFO (TCP_INFO_v0。Windows 10 1703 から) で
 * 分かるものを埋め、ほかは 0 にする。pasta (passt。Podman 5 の rootless の既定のネットワーク) は外への接続のたびに読み、
 * 失敗すると接続を閉じていた。pasta が使うのは tcpi_bytes_acked (コンテナのデータに返す ACK)、tcpi_snd_wnd、
 * tcpi_snd_mss、tcpi_snd_wscale、tcpi_min_rtt。窓の大きさの倍率 (wscale) は Windows が教えないので 0
 */
struct win_tcp_info_v0 { /* mstcpip.h の TCP_INFO_v0 (MinGW のヘッダには無い) */
	int State;
	ULONG Mss;
	ULONG64 ConnectionTimeMs;
	BOOLEAN TimestampsEnabled;
	ULONG RttUs, MinRttUs, BytesInFlight, Cwnd, SndWnd, RcvWnd, RcvBuf;
	ULONG64 BytesOut, BytesIn;
	ULONG BytesReordered, BytesRetrans, FastRetrans, DupAcksIn, TimeoutEpisodes;
	UCHAR SynRetrans;
};

static void put32(unsigned char *p, unsigned long long v)
{
	unsigned int x = (unsigned int)v;
	memcpy(p, &x, 4);
}

static int tcp_info(struct hsock *h, void *val, int *len)
{
	/* Windows の TCPSTATE (CLOSED、LISTEN、SYN_SENT、…、TIME_WAIT) から Linux の TCP_* へ */
	static const unsigned char st[] = {7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6};
	unsigned char li[248];
	struct win_tcp_info_v0 w;
	DWORD ver = 0, got = 0;
	memset(li, 0, sizeof li);
	memset(&w, 0, sizeof w);
	if (*len < 0)
		return -LE_INVAL;
	if (!WSAIoctl(h->s, SIO_TCP_INFO, &ver, sizeof ver, &w, sizeof w, &got, NULL, NULL) &&
	    got >= offsetof(struct win_tcp_info_v0, SynRetrans)) {
		unsigned long long acked = w.BytesOut > w.BytesInFlight ? w.BytesOut - w.BytesInFlight : 0;
		li[0] = w.State >= 0 && w.State < (int)sizeof st ? st[w.State] : 7; /* tcpi_state */
		li[5] = w.TimestampsEnabled ? 1 : 0;                                /* tcpi_options: TCPI_OPT_TIMESTAMPS */
		put32(li + 16, w.Mss);                                              /* tcpi_snd_mss */
		put32(li + 20, w.Mss);                                              /* tcpi_rcv_mss */
		put32(li + 60, w.Mss ? w.Mss + (h->family == AF_INET6 ? 60 : 40) : 0); /* tcpi_pmtu */
		put32(li + 68, w.RttUs);                                            /* tcpi_rtt */
		put32(li + 80, w.Mss ? w.Cwnd / w.Mss : 0);                         /* tcpi_snd_cwnd (セグメントの数) */
		put32(li + 84, w.Mss);                                              /* tcpi_advmss */
		put32(li + 100, w.FastRetrans + w.TimeoutEpisodes);                 /* tcpi_total_retrans */
		memcpy(li + 120, &acked, 8);                                        /* tcpi_bytes_acked */
		memcpy(li + 128, &w.BytesIn, 8);                                    /* tcpi_bytes_received */
		put32(li + 148, w.MinRttUs);                                        /* tcpi_min_rtt */
		memcpy(li + 200, &w.BytesOut, 8);                                   /* tcpi_bytes_sent */
		unsigned long long re = w.BytesRetrans;
		memcpy(li + 208, &re, 8);                                           /* tcpi_bytes_retrans */
		put32(li + 228, w.SndWnd);                                          /* tcpi_snd_wnd */
		put32(li + 232, w.RcvWnd);                                          /* tcpi_rcv_wnd */
	} else {
		/* つないでいない (Windows は SIO_TCP_INFO を断る) */
		li[0] = h->listening ? 10 /* TCP_LISTEN */ : 7 /* TCP_CLOSE */;
	}
	if (*len > (int)sizeof li)
		*len = sizeof li;
	memcpy(val, li, *len);
	return 0;
}

static int hs_getsockopt(long long hd, int level, int opt, void *val, int *len)
{
	struct hsock *h = H(hd);
	int wl, wo;
	if (h->icmp) {
		int v;
		if (level == LX_SOL_SOCKET && opt == LX_SO_ERROR)
			v = 0;
		else if ((level == IPPROTO_IP && opt == 2) || (level == IPPROTO_IPV6 && opt == 16))
			v = h->ttl ? h->ttl : 64;
		else
			return -LE_NOPROTOOPT;
		if (*len > 4)
			*len = 4;
		memcpy(val, &v, *len);
		return 0;
	}
	/* IPv4 のソケットの知らない level は、Linux の ip_getsockopt と同じく EOPNOTSUPP (IPv6 は ENOPROTOOPT のまま。
	 * LTP の getsockopt01) */
	if (h->family == AF_INET && level != LX_SOL_SOCKET && level != IPPROTO_IP &&
	    level != (h->type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP))
		return -LE_OPNOTSUPP;
	if (level == IPPROTO_TCP && opt == 11 /* TCP_INFO */ && h->type == SOCK_STREAM)
		return tcp_info(h, val, len);
	if (((level == IPPROTO_IP && opt == 8) || (level == IPPROTO_IPV6 && opt == 49)) && h->type == SOCK_DGRAM) {
		int v = h->pktinfo;
		if (*len > 4)
			*len = 4;
		memcpy(val, &v, *len);
		return 0;
	}
	int m = map_opt(h, level, opt, &wl, &wo);
	if (m != 0) {
		if (m < 0)
			unknown_opt(level, opt);
		return -LE_NOPROTOOPT;
	}
	char buf[256];
	int n = sizeof buf;
	memset(buf, 0, sizeof buf);
	if (getsockopt(h->s, wl, wo, buf, &n))
		return (int)werr();
	int v;
	if (wl == SOL_SOCKET && wo == SO_ERROR) {
		memcpy(&v, buf, 4);
		v = v ? lx_errno(v) : 0;
		n = 4;
		memcpy(buf, &v, 4);
	} else if (n == 1) {
		/* 1バイトで返すもの (IP_TOS など) は Linux では int */
		v = (unsigned char)buf[0];
		memcpy(buf, &v, 4);
		n = 4;
	}
	if (*len > n)
		*len = n;
	memcpy(val, buf, *len);
	return 0;
}

static int hs_ioctl(long long hd, unsigned int cmd, int *arg)
{
	struct hsock *h = H(hd);
	u_long v = 0;
	switch (cmd) {
	case LX_SIOCINQ:
		if (h->icmp) {
			AcquireSRWLockShared(&lock);
			*arg = h->rq ? h->rq->len : 0;
			ReleaseSRWLockShared(&lock);
			return 0;
		}
		if (ioctlsocket(h->s, FIONREAD, &v))
			return (int)werr();
		*arg = (int)v;
		return 0;
	case LX_SIOCOUTQ:
	case LX_SIOCATMARK:
		*arg = 0;
		return 0;
	}
	return -LE_INVAL;
}

/* --- 状態と待ち ----------------------------------------------------------------- */
static unsigned int hs_poll(long long hd)
{
	struct hsock *h = H(hd);
	if (h->icmp) {
		AcquireSRWLockShared(&lock);
		unsigned m = EP_OUT | EP_WRNORM | (h->rq ? EP_IN | EP_RDNORM : 0);
		ReleaseSRWLockShared(&lock);
		return m;
	}
	WSAPOLLFD p = {h->s, (short)(POLLRDNORM | (h->listening ? 0 : POLLWRNORM)), 0};
	if (WSAPoll(&p, 1, 0) < 0)
		return h->type == SOCK_DGRAM ? EP_OUT | EP_WRNORM : EP_ERR;
	return ev_from_poll(p.revents, h->listening);
}

static void hs_arm(long long hd, unsigned int events, unsigned int cookie)
{
	struct hsock *h = H(hd);
	events &= EP_IN | EP_OUT;
	if (lkr_verbose >= 2)
		lkr_log("hostsock: %u を 0x%x で待つ", cookie, events);
	AcquireSRWLockExclusive(&lock);
	h->cookie = cookie;
	if (h->icmp) {
		/* 書くのはいつでもできる。読むのは応答がもう来ていればすぐ知らせる */
		unsigned now = (events & EP_OUT) | (h->rq ? (events & EP_IN) : 0);
		h->armed |= events & ~now;
		if (now) {
			evq_push(cookie, (now & EP_OUT ? EP_OUT | EP_WRNORM : 0) | (now & EP_IN ? EP_IN | EP_RDNORM : 0));
			wake_watcher();
		}
		ReleaseSRWLockExclusive(&lock);
		return;
	}
	if ((h->armed | events) != h->armed) {
		h->armed |= events;
		wake_watcher();
	}
	ReleaseSRWLockExclusive(&lock);
}

static int hs_get_event(unsigned int *cookie, unsigned int *events)
{
	int r = 0;
	AcquireSRWLockExclusive(&lock);
	if (evq_len) {
		struct hevent e = evq[evq_head];
		evq_head = (evq_head + 1) % evq_cap;
		evq_len--;
		*cookie = e.cookie;
		*events = e.events;
		r = 1;
	}
	ReleaseSRWLockExclusive(&lock);
	return r;
}

static int hs_recv_ttl(long long hd)
{
	struct hsock *h = H(hd);
	return h->icmp && recv_last.h == h ? recv_last.ttl : -1;
}

/* 最後に受け取ったデータグラムの宛先 (IP_PKTINFO / IPV6_PKTINFO の制御データ。カーネルが聞く) */
static int hs_recv_dst(long long hd, void *addr, int len)
{
	struct hsock *h = H(hd);
	if (h->icmp || recv_last.h != h || !recv_last.dst_ok)
		return -LE_NOPROTOOPT;
	return addr_to_lx(&recv_last.dst, addr, len);
}

static struct lkl_hostsock_ops ops = {
	.recv_dst = hs_recv_dst,
	.recv_ttl = hs_recv_ttl,
	.init = hs_init,
	.socket = hs_socket,
	.close = hs_close,
	.bind = hs_bind,
	.connect = hs_connect,
	.listen = hs_listen,
	.accept = hs_accept,
	.send = hs_send,
	.recv = hs_recv,
	.shutdown = hs_shutdown,
	.getname = hs_getname,
	.setsockopt = hs_setsockopt,
	.getsockopt = hs_getsockopt,
	.ioctl = hs_ioctl,
	.poll = hs_poll,
	.arm = hs_arm,
	.get_event = hs_get_event,
};

struct lkl_hostsock_ops *hostsock_ops(void)
{
	WSADATA wd;
	if (WSAStartup(MAKEWORD(2, 2), &wd)) {
		lkr_log("WSAStartup に失敗しました");
		return NULL;
	}
	return &ops;
}
