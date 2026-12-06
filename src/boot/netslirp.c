/*
 * LKL のネットワークデバイス eth0 を libslirp (ユーザーモードの NAT。QEMU の -netdev user と同じもの) に
 * つなぐ (ydkd --net)。Docker の bridge ネットワークのように、LKL の TCP/IP (コンテナのネットワーク名前空間)
 * から外へ出る通信は、veth → docker0 → MASQUERADE → eth0 → slirp → Windows のソケットと流れる。
 * 初期のネットワーク名前空間のアプリケーションのソケットは今までどおり hostsock (patches/lkl/0006) で
 * Windows のソケットになり、eth0 は通らない。
 *
 * - 番地は QEMU と同じ: ネットワーク 10.0.2.0/24、eth0 は 10.0.2.15、ゲートウェイ (Windows の
 *   127.0.0.1 に当たる) は 10.0.2.2、DNS は 10.0.2.3 (Windows の DNS に中継する)
 * - libslirp は MSYS2 の ucrt64 のもの (glib に依存する)。ydkd は msvcrt なので、DLL を LoadLibrary で読み
 *   (CRT をまたいでメモリを渡さない)、--net を使わなければ読み込まない。DLL は ydkd.exe と同じ場所に置く
 *   (tools/build/build-progs.sh がコピーする)
 * - slirp はスレッドに安全でないので、呼ぶときは lock を持つ。Windows のソケットの待ち (WSAPoll) は
 *   専用のスレッド。LKL からの送信 (tx) は LKL の中から呼ばれ、その場で slirp_input し、待ちを起こす
 *   (新しいソケットを待ちに加えるため)。slirp からの受信は待ち行列に入れ、LKL の virtio-net の受信の
 *   スレッド (poll / rx) が取り出す。slirp のコールバックの中では LKL を呼ばない
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <lkl.h>
#include <lkl_host.h>
#include "boot.h"
#include "../runtime/runtime.h"

/* --- libslirp の API (libslirp.h 4.9 から必要なものだけコピーする) ---------------------------------- */
typedef struct Slirp Slirp;
typedef long long (*SlirpWriteCb)(const void *buf, size_t len, void *opaque);
typedef void (*SlirpTimerCb)(void *opaque);
typedef int (*SlirpAddPollSocketCb)(SOCKET fd, int events, void *opaque);
typedef int (*SlirpGetREventsCb)(int idx, void *opaque);
enum { SLIRP_POLL_IN = 1, SLIRP_POLL_OUT = 2, SLIRP_POLL_PRI = 4, SLIRP_POLL_ERR = 8, SLIRP_POLL_HUP = 16 };
typedef enum { SLIRP_TIMER_RA, SLIRP_TIMER_NUM } SlirpTimerId;

typedef struct {
	SlirpWriteCb send_packet;
	void (*guest_error)(const char *msg, void *opaque);
	int64_t (*clock_get_ns)(void *opaque);
	void *(*timer_new)(SlirpTimerCb cb, void *cb_opaque, void *opaque);
	void (*timer_free)(void *timer, void *opaque);
	void (*timer_mod)(void *timer, int64_t expire_time, void *opaque);
	void (*register_poll_fd)(int fd, void *opaque);
	void (*unregister_poll_fd)(int fd, void *opaque);
	void (*notify)(void *opaque);
	void (*init_completed)(Slirp *slirp, void *opaque);
	void *(*timer_new_opaque)(SlirpTimerId id, void *cb_opaque, void *opaque);
	void (*register_poll_socket)(SOCKET socket, void *opaque);
	void (*unregister_poll_socket)(SOCKET socket, void *opaque);
} SlirpCb;

typedef struct {
	uint32_t version;
	int restricted;
	bool in_enabled;
	struct in_addr vnetwork, vnetmask, vhost;
	bool in6_enabled;
	struct in6_addr vprefix_addr6;
	uint8_t vprefix_len;
	struct in6_addr vhost6;
	const char *vhostname, *tftp_server_name, *tftp_path, *bootfile;
	struct in_addr vdhcp_start, vnameserver;
	struct in6_addr vnameserver6;
	const char **vdnssearch;
	const char *vdomainname;
	size_t if_mtu, if_mru;
	bool disable_host_loopback, enable_emu;
	struct sockaddr_in *outbound_addr;
	struct sockaddr_in6 *outbound_addr6;
	bool disable_dns;
	bool disable_dhcp;
	uint32_t mfr_id;
	uint8_t oob_eth_addr[6];
} SlirpConfig;

static Slirp *(*p_slirp_new)(const SlirpConfig *, const SlirpCb *, void *);
static void (*p_slirp_input)(Slirp *, const uint8_t *, int);
static void (*p_slirp_pollfds_fill_socket)(Slirp *, uint32_t *, SlirpAddPollSocketCb, void *);
static void (*p_slirp_pollfds_poll)(Slirp *, int, SlirpGetREventsCb, void *);
static void (*p_slirp_handle_timer)(Slirp *, SlirpTimerId, void *);
static const char *(*p_slirp_version_string)(void);

/* --- 状態 --------------------------------------------------------------------------------- */
#define NET_ADDR   0x0f02000a /* 10.0.2.15 (ネットワークのバイト順) */
#define NET_GW     0x0202000a /* 10.0.2.2 */
#define RXQ_MAX    1024       /* LKL が受け取らないときに溜める上限 (超えたら捨てる。TCP は再送する) */

struct pkt {
	struct pkt *next;
	int len;
	unsigned char data[];
};

struct stimer {
	SlirpTimerId id;
	void *cb_opaque;
	int64_t expire; /* ms。-1 なら止まっている */
	struct stimer *next;
};

static struct {
	Slirp *slirp;
	CRITICAL_SECTION lock;     /* slirp を呼ぶとき */
	SOCKET wake;               /* 待ちを起こす UDP ソケット (自分に送る) */
	struct sockaddr_in wake_addr;
	WSAPOLLFD *pfd;
	int npfd, cap;
	struct stimer *timers;
	/* slirp → LKL の待ち行列 */
	CRITICAL_SECTION qlock;
	HANDLE qevt;
	struct pkt *head, *tail;
	int qlen;
	unsigned long long taken; /* rx で取り出した数 (poll の空回りを避ける) */
	volatile LONG hup;
	struct lkl_netdev nd;
	int id;
} ns;

static int enabled;

void boot_enable_net(void)
{
	enabled = 1;
}

/* --- slirp のコールバック ------------------------------------------------------------------- */
static long long cb_send_packet(const void *buf, size_t len, void *opaque)
{
	(void)opaque;
	struct pkt *p = malloc(sizeof *p + len);
	if (!p)
		return (long long)len;
	p->next = NULL;
	p->len = (int)len;
	memcpy(p->data, buf, len);
	EnterCriticalSection(&ns.qlock);
	if (ns.qlen >= RXQ_MAX) {
		LeaveCriticalSection(&ns.qlock);
		free(p);
		return (long long)len;
	}
	if (ns.tail)
		ns.tail->next = p;
	else
		ns.head = p;
	ns.tail = p;
	ns.qlen++;
	LeaveCriticalSection(&ns.qlock);
	SetEvent(ns.qevt);
	return (long long)len;
}

static void cb_guest_error(const char *msg, void *opaque)
{
	(void)opaque;
	lkr_log("slirp: %s", msg);
}

static int64_t now_ns(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER c;
	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&c);
	return (int64_t)((double)c.QuadPart * 1e9 / (double)freq.QuadPart);
}

static int64_t cb_clock_get_ns(void *opaque)
{
	(void)opaque;
	return now_ns();
}

static void wake_loop(void)
{
	char b = 0;
	sendto(ns.wake, &b, 1, 0, (struct sockaddr *)&ns.wake_addr, sizeof ns.wake_addr);
}

static void cb_notify(void *opaque)
{
	(void)opaque;
	wake_loop();
}

static void *cb_timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque)
{
	(void)opaque;
	struct stimer *t = calloc(1, sizeof *t);
	if (!t)
		return NULL;
	t->id = id;
	t->cb_opaque = cb_opaque;
	t->expire = -1;
	t->next = ns.timers;
	ns.timers = t;
	return t;
}

static void cb_timer_free(void *timer, void *opaque)
{
	(void)opaque;
	for (struct stimer **pp = &ns.timers; *pp; pp = &(*pp)->next)
		if (*pp == timer) {
			*pp = ((struct stimer *)timer)->next;
			free(timer);
			return;
		}
}

static void cb_timer_mod(void *timer, int64_t expire_time, void *opaque)
{
	(void)opaque;
	((struct stimer *)timer)->expire = expire_time;
	wake_loop();
}

static void cb_poll_socket(SOCKET s, void *opaque)
{
	(void)s, (void)opaque;
}

static int add_poll(SOCKET fd, int events, void *opaque)
{
	(void)opaque;
	if (ns.npfd == ns.cap) {
		int cap = ns.cap ? ns.cap * 2 : 64;
		WSAPOLLFD *n = realloc(ns.pfd, cap * sizeof *n);
		if (!n)
			return -1;
		ns.pfd = n;
		ns.cap = cap;
	}
	/* WSAPoll は POLLPRI を受け付けない (WSAEINVAL)。帯域外のデータは POLLRDBAND で */
	short ev = 0;
	if (events & SLIRP_POLL_IN)
		ev |= POLLRDNORM;
	if (events & SLIRP_POLL_OUT)
		ev |= POLLWRNORM;
	if (events & SLIRP_POLL_PRI)
		ev |= POLLRDBAND;
	ns.pfd[ns.npfd].fd = fd;
	ns.pfd[ns.npfd].events = ev;
	ns.pfd[ns.npfd].revents = 0;
	return ns.npfd++;
}

static int get_revents(int idx, void *opaque)
{
	(void)opaque;
	if (idx < 0 || idx >= ns.npfd)
		return 0;
	short r = ns.pfd[idx].revents;
	int ev = 0;
	if (r & POLLRDNORM)
		ev |= SLIRP_POLL_IN;
	if (r & POLLWRNORM)
		ev |= SLIRP_POLL_OUT;
	if (r & POLLRDBAND)
		ev |= SLIRP_POLL_PRI;
	if (r & (POLLERR | POLLNVAL))
		ev |= SLIRP_POLL_ERR;
	if (r & POLLHUP)
		ev |= SLIRP_POLL_HUP;
	return ev;
}

/* Windows のソケットを待って slirp に知らせるスレッド */
static DWORD WINAPI slirp_loop(void *arg)
{
	(void)arg;
	for (;;) {
		uint32_t timeout = 1000;
		EnterCriticalSection(&ns.lock);
		ns.npfd = 0;
		add_poll(ns.wake, SLIRP_POLL_IN, NULL);
		p_slirp_pollfds_fill_socket(ns.slirp, &timeout, add_poll, NULL);
		int64_t now = now_ns() / 1000000;
		for (struct stimer *t = ns.timers; t; t = t->next)
			if (t->expire >= 0) {
				int64_t d = t->expire - now;
				if (d < 0)
					d = 0;
				if ((uint64_t)d < timeout)
					timeout = (uint32_t)d;
			}
		int n = ns.npfd;
		LeaveCriticalSection(&ns.lock);
		/* pfd は待ちの間このスレッドだけが使う (add_poll は lock の下でこのスレッドだけが呼ぶ) */
		int r = WSAPoll(ns.pfd, (ULONG)n, (INT)timeout);
		if (r > 0 && (ns.pfd[0].revents & POLLRDNORM)) {
			char buf[64];
			while (recv(ns.wake, buf, sizeof buf, 0) > 0)
				;
		}
		EnterCriticalSection(&ns.lock);
		p_slirp_pollfds_poll(ns.slirp, r < 0, get_revents, NULL);
		now = now_ns() / 1000000;
		for (struct stimer *t = ns.timers; t; t = t->next)
			if (t->expire >= 0 && t->expire <= now) {
				t->expire = -1;
				p_slirp_handle_timer(ns.slirp, t->id, t->cb_opaque);
			}
		LeaveCriticalSection(&ns.lock);
	}
	return 0;
}

/* --- LKL のネットワークデバイス (lkl_dev_net_ops) ----------------------------------------------- */
static int nd_tx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	(void)nd;
	static unsigned char buf[65536 + 64]; /* LKL の送信は lock の下で1つずつ (virtio のキューの lock) */
	size_t len = 0;
	for (int i = 0; i < cnt; i++) {
		size_t n = iov[i].iov_len;
		if (len + n > sizeof buf)
			n = sizeof buf - len;
		memcpy(buf + len, iov[i].iov_base, n);
		len += n;
	}
	EnterCriticalSection(&ns.lock);
	p_slirp_input(ns.slirp, buf, (int)len);
	LeaveCriticalSection(&ns.lock);
	wake_loop();
	return (int)len;
}

static int nd_rx(struct lkl_netdev *nd, struct iovec *iov, int cnt)
{
	(void)nd;
	EnterCriticalSection(&ns.qlock);
	struct pkt *p = ns.head;
	if (p) {
		ns.head = p->next;
		if (!ns.head)
			ns.tail = NULL;
		ns.qlen--;
		ns.taken++;
	}
	LeaveCriticalSection(&ns.qlock);
	if (!p)
		return -1;
	int done = 0;
	for (int i = 0; i < cnt && done < p->len; i++) {
		int n = (int)iov[i].iov_len;
		if (n > p->len - done)
			n = p->len - done;
		memcpy(iov[i].iov_base, p->data + done, n);
		done += n;
	}
	free(p);
	return done;
}

static int nd_poll(struct lkl_netdev *nd)
{
	(void)nd;
	static unsigned long long last_taken = ~0ull;
	for (;;) {
		if (ns.hup)
			return LKL_DEV_NET_POLL_HUP;
		EnterCriticalSection(&ns.qlock);
		int have = ns.head != NULL;
		unsigned long long taken = ns.taken;
		LeaveCriticalSection(&ns.qlock);
		if (have) {
			/* 前に RX を返してから1つも取り出されていない (LKL の受信のバッファが無い): 少し待つ */
			if (taken == last_taken)
				WaitForSingleObject(ns.qevt, 1);
			last_taken = taken;
			return LKL_DEV_NET_POLL_RX;
		}
		WaitForSingleObject(ns.qevt, INFINITE);
	}
}

static void nd_poll_hup(struct lkl_netdev *nd)
{
	(void)nd;
	ns.hup = 1;
	SetEvent(ns.qevt);
}

static void nd_free(struct lkl_netdev *nd)
{
	(void)nd;
}

static struct lkl_dev_net_ops nd_ops = {
	.tx = nd_tx,
	.rx = nd_rx,
	.poll = nd_poll,
	.poll_hup = nd_poll_hup,
	.free = nd_free,
};

/* --- 分けたとき (src/ydkd/split.c。docs/ydkd-split.md) ---------------------------------------
 * 閉じ込めたカーネル側は自分ではソケットを作れず、受け付けもできない (AppContainer)。libslirp が呼ぶ socket、accept、
 * GetNetworkParams、IcmpCreateFile を、broker に頼むもの (DNS サーバーは broker が調べて渡した値) に差し替える
 * (libslirp の取り込み表を書き換える。ほかの関数は渡されたソケットでそのまま使える)。broker への頼みは slirp の
 * スレッドから来るので、LKL のホスト操作の枠ではなく空いている枠を使う
 */
hostfs_broker_fn netslirp_broker;

static SOCKET WSAAPI brk_socket(int af, int type, int proto)
{
	long long a[3] = {af, type, proto}, h[4] = {0};
	long long r = netslirp_broker(0x200 /* BK_SOCKET */, a, 3, NULL, 0, NULL, 0, NULL, h);
	if (r < 0 || !h[0]) {
		WSASetLastError(r < 0 ? (int)-r : WSAEACCES);
		return INVALID_SOCKET;
	}
	return (SOCKET)h[0];
}

static SOCKET WSAAPI brk_accept(SOCKET s, struct sockaddr *addr, int *alen)
{
	long long a[1] = {(long long)s}, h[4] = {0};
	long long r = netslirp_broker(0x202 /* BK_ACCEPT */, a, 1, NULL, 0, NULL, 0, NULL, h);
	if (r < 0 || !h[0]) {
		WSASetLastError(r < 0 ? (int)-r : WSAEACCES);
		return INVALID_SOCKET;
	}
	SOCKET c = (SOCKET)h[0];
	if (addr && alen)
		getpeername(c, addr, alen);
	return c;
}

/* DNS サーバー (10.0.2.3 の行き先): broker が調べて渡した値 (boot.c)。閉じ込めたカーネル側の GetNetworkParams は失敗する */
static DWORD WINAPI brk_GetNetworkParams(PFIXED_INFO fi, PULONG len)
{
	char dns[3][64];
	int n = boot_winenv_dns(dns);
	ULONG need = sizeof(FIXED_INFO) + (n > 1 ? (ULONG)(n - 1) * sizeof(IP_ADDR_STRING) : 0);
	if (!len)
		return ERROR_INVALID_PARAMETER;
	if (!fi || *len < need) {
		*len = need;
		return ERROR_BUFFER_OVERFLOW;
	}
	memset(fi, 0, need);
	snprintf(fi->HostName, sizeof fi->HostName, "yadokari");
	IP_ADDR_STRING *extra = (IP_ADDR_STRING *)(fi + 1);
	IP_ADDR_STRING *cur = &fi->DnsServerList;
	for (int i = 0; i < n; i++) {
		snprintf(cur->IpAddress.String, sizeof cur->IpAddress.String, "%.15s", dns[i]); /* IPv4 だけ (boot.c) */
		if (i + 1 < n) {
			cur->Next = &extra[i];
			cur = cur->Next;
		}
	}
	fi->CurrentDnsServer = &fi->DnsServerList;
	return ERROR_SUCCESS;
}

/* ICMP のハンドル (ping の中継): broker に作らせる */
static HANDLE WINAPI brk_IcmpCreateFile(void)
{
	long long a[1] = {AF_INET}, h[4] = {0};
	long long r = netslirp_broker(0x201 /* BK_ICMP */, a, 1, NULL, 0, NULL, 0, NULL, h);
	return r < 0 || !h[0] ? INVALID_HANDLE_VALUE : (HANDLE)(uintptr_t)h[0];
}

/* m の取り込み表で、dll の fn を repl に替える */
static void patch_import(HMODULE m, const char *dll, const char *fn, void *repl)
{
	unsigned char *base = (unsigned char *)m;
	IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
	IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dd->VirtualAddress)
		return;
	for (IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dd->VirtualAddress); imp->Name; imp++) {
		if (_stricmp((const char *)base + imp->Name, dll) || !imp->OriginalFirstThunk)
			continue;
		IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + imp->OriginalFirstThunk);
		IMAGE_THUNK_DATA *iat = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
		for (; names->u1.AddressOfData; names++, iat++) {
			if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
				continue;
			IMAGE_IMPORT_BY_NAME *n = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
			if (strcmp((const char *)n->Name, fn))
				continue;
			DWORD old;
			if (VirtualProtect(&iat->u1.Function, sizeof iat->u1.Function, PAGE_READWRITE, &old)) {
				iat->u1.Function = (ULONG_PTR)repl;
				VirtualProtect(&iat->u1.Function, sizeof iat->u1.Function, old, &old);
			}
		}
	}
}

/* --- 起動 --------------------------------------------------------------------------------- */
static int load_slirp(void);

/* 分けたときのカーネル側: 閉じ込める前に読み込んでおく (--net のときだけ) */
void netslirp_preload(void)
{
	if (enabled)
		load_slirp();
}

static int load_slirp(void)
{
	static int loaded;
	if (loaded)
		return 0;
	char path[MAX_PATH];
	DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
	char *slash = n ? strrchr(path, '\\') : NULL;
	if (!slash || (size_t)(slash - path) + 20 >= sizeof path)
		return -1;
	strcpy(slash + 1, "libslirp-0.dll");
	/* 依存する DLL (glib など) も同じ場所から */
	HMODULE h = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!h) {
		lkr_log("%s を読み込めません (err %lu)", path, GetLastError());
		return -1;
	}
#define SYM(name) (p_##name = (typeof(p_##name))(void *)GetProcAddress(h, #name))
	if (!SYM(slirp_new) || !SYM(slirp_input) || !SYM(slirp_pollfds_fill_socket) || !SYM(slirp_pollfds_poll) ||
	    !SYM(slirp_handle_timer) || !SYM(slirp_version_string)) {
		lkr_log("libslirp-0.dll に必要な関数がありません (4.8 以降が要ります)");
		return -1;
	}
#undef SYM
	if (netslirp_broker) {
		patch_import(h, "WS2_32.dll", "socket", (void *)brk_socket);
		patch_import(h, "WS2_32.dll", "accept", (void *)brk_accept);
		patch_import(h, "IPHLPAPI.DLL", "GetNetworkParams", (void *)brk_GetNetworkParams);
		patch_import(h, "IPHLPAPI.DLL", "IcmpCreateFile", (void *)brk_IcmpCreateFile);
	}
	loaded = 1;
	return 0;
}

static SlirpCb callbacks = {
	.send_packet = cb_send_packet,
	.guest_error = cb_guest_error,
	.clock_get_ns = cb_clock_get_ns,
	.timer_free = cb_timer_free,
	.timer_mod = cb_timer_mod,
	.notify = cb_notify,
	.timer_new_opaque = cb_timer_new_opaque,
	.register_poll_socket = cb_poll_socket,
	.unregister_poll_socket = cb_poll_socket,
};

int netslirp_add(void)
{
	if (!enabled)
		return 0;
	ns.id = -1;
	if (load_slirp() < 0)
		return -1;
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	InitializeCriticalSection(&ns.lock);
	InitializeCriticalSection(&ns.qlock);
	ns.qevt = CreateEventA(NULL, FALSE, FALSE, NULL);
	ns.wake = netslirp_broker ? brk_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	memset(&ns.wake_addr, 0, sizeof ns.wake_addr);
	ns.wake_addr.sin_family = AF_INET;
	ns.wake_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int alen = sizeof ns.wake_addr;
	u_long nb = 1;
	if (ns.wake == INVALID_SOCKET || bind(ns.wake, (struct sockaddr *)&ns.wake_addr, sizeof ns.wake_addr) ||
	    getsockname(ns.wake, (struct sockaddr *)&ns.wake_addr, &alen) || ioctlsocket(ns.wake, FIONBIO, &nb)) {
		lkr_log("slirp: 待ちを起こすソケットを作れません (%d)", WSAGetLastError());
		return -1;
	}

	SlirpConfig cfg;
	memset(&cfg, 0, sizeof cfg);
	cfg.version = 6;
	cfg.in_enabled = true;
	cfg.vnetwork.s_addr = 0x0002000a;  /* 10.0.2.0 */
	cfg.vnetmask.s_addr = 0x00ffffff;  /* 255.255.255.0 */
	cfg.vhost.s_addr = NET_GW;
	cfg.vdhcp_start.s_addr = NET_ADDR;
	cfg.vnameserver.s_addr = 0x0302000a; /* 10.0.2.3 */
	cfg.if_mtu = 1500;
	cfg.if_mru = 1500;
	ns.slirp = p_slirp_new(&cfg, &callbacks, NULL);
	if (!ns.slirp) {
		lkr_log("slirp_new に失敗しました");
		return -1;
	}

	static unsigned char mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
	struct lkl_netdev_args args;
	memset(&args, 0, sizeof args);
	args.mac = mac;
	ns.nd.ops = &nd_ops;
	ns.id = lkl_netdev_add(&ns.nd, &args);
	if (ns.id < 0) {
		lkr_log("lkl_netdev_add に失敗しました (%d)", ns.id);
		return -1;
	}
	HANDLE t = CreateThread(NULL, 0, slirp_loop, NULL, 0, NULL);
	if (!t)
		return -1;
	CloseHandle(t);
	lkr_log("slirp %s: eth0 10.0.2.15/24、ゲートウェイ 10.0.2.2、DNS 10.0.2.3", p_slirp_version_string());
	return 0;
}

/* カーネルの起動の後: eth0 を上げて番地と既定の経路を入れる */
void netslirp_up(void)
{
	if (!enabled || ns.id < 0)
		return;
	int ifindex = lkl_netdev_get_ifindex(ns.id);
	if (ifindex < 0) {
		lkr_log("eth0 がありません (%d)", ifindex);
		return;
	}
	int r = lkl_if_up(ifindex);
	if (!r)
		r = lkl_if_set_ipv4(ifindex, NET_ADDR, 24);
	if (!r)
		r = lkl_set_ipv4_gateway(NET_GW);
	if (r)
		lkr_log("eth0 を設定できません (%d)", r);
}
