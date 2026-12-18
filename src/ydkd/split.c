/*
 * ydkd を broker とカーネル側に分ける (docs/ydkd-split.md)。ydk.conf の split = true か ydkd serve --split のときだけ
 * 使う (既定は今までどおり 1 つのプロセス)。
 *
 * broker は ydk.exe が起動した ydkd serve のプロセス。LKL は起動せず、カーネル側 (同じ ydkd.exe を serve --kernel で)
 * を子として起動し、終わるのを待ってその終了コードで終わる。
 *
 * 寿命:
 * - カーネル側は broker が作ったジョブ (閉じたら中を終わらせる) に入る。broker が落ちるとジョブのハンドルが閉じて
 *   カーネル側も終わる。カーネル側は broker のハンドルも見張り、broker が終わったら自分で終わる
 * - ydkproc は broker が起動して broker のジョブに入れる。ydkproc はカーネル側を見張り、カーネル側が終わるとみな終わる
 * - カーネル側が終わると broker も終わる (パイプ ydkd-<名前> と中継のパイプは broker が作って待ち、一緒に消える)
 */
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <aclapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ydkd.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define LX_ENOSYS 38
#define LX_EBUSY 16
/* 眠る前に回って待つ時間 (µs)。hostfs の stat を続けるような使い方では、頼みと頼みの間 (ydkproc と LKL を通る間) が
 * 数十 µs あり、回る回数で決めていたときはその間に眠ってしまい、起こすのに 1 回 25µs ほどかかった */
#define SPIN_US 300

static LONGLONG spin_ticks;
static int split_stats; /* 環境変数 YDK_SPLIT_STATS=1: ホスト操作の時間をログに出す (調べるとき) */

/* *flag が want になるまで、SPIN_US の間回って待つ。なれば 1 */
static int spin_until(volatile long *flag, long want)
{
	LARGE_INTEGER t0, t;
	QueryPerformanceCounter(&t0);
	for (int k = 0;; k++) {
		if (*flag == want)
			return 1;
		YieldProcessor();
		if ((k & 63) == 63) {
			QueryPerformanceCounter(&t);
			if (t.QuadPart - t0.QuadPart > spin_ticks)
				return 0;
		}
	}
}

/* --- 受け渡しの場所 (両方) ---------------------------------------------------------- */
static struct bk_area *area;
static HANDLE req_ev[BK_SLOTS], resp_ev[BK_SLOTS];

/* --- broker -------------------------------------------------------------------------- */
static HANDLE kernel_proc;

int split_is_broker(void)
{
	return kernel_proc != NULL;
}

HANDLE split_kernel_process(void)
{
	return kernel_proc;
}

/* h をカーネル側に複製して値を返す (h は閉じる)。access が 0 なら同じアクセス。失敗なら 0 */
int64_t bk_give(HANDLE h, DWORD access)
{
	HANDLE k = NULL;
	if (!h || h == INVALID_HANDLE_VALUE)
		return 0;
	if (!DuplicateHandle(GetCurrentProcess(), h, kernel_proc, &k, access, FALSE,
			     DUPLICATE_CLOSE_SOURCE | (access ? 0 : DUPLICATE_SAME_ACCESS))) {
		lkr_log("broker: ハンドルをカーネル側に渡せません (err %lu)", GetLastError());
		CloseHandle(h);
		return 0;
	}
	return (int64_t)(uintptr_t)k;
}

/*
 * カーネル側のハンドル (値) を broker に複製する。失敗なら NULL。値はカーネル側が言うもので信用しない: 擬似ハンドル
 * (-1 は自分のプロセス、-2 は自分のスレッド、-4〜-6 はトークン) は、相手のプロセスから複製しても呼んだ側 (broker) の
 * ものとして解釈されうるので断る。ふつうのハンドルの値は 4 の倍数の正の数。種類は呼ぶ側が bk_handle_type で確かめる
 */
HANDLE bk_take(int64_t kh)
{
	HANDLE h = NULL;
	if (kh <= 0 || (kh & 3) || kh > 0x7fffffff)
		return NULL;
	if (!DuplicateHandle(kernel_proc, (HANDLE)(uintptr_t)kh, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return NULL;
	return h;
}

/* h の種類 (NtQueryObject の ObjectTypeInformation の名前) が want か */
int bk_handle_type(HANDLE h, const wchar_t *want)
{
	typedef LONG(NTAPI * query_fn)(HANDLE, int, void *, ULONG, ULONG *);
	static query_fn q;
	if (!q)
		q = (query_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	_Alignas(8) unsigned char buf[1024];
	ULONG n = 0;
	if (!q || q(h, 2 /* ObjectTypeInformation */, buf, sizeof buf, &n) < 0)
		return 0;
	/* OBJECT_TYPE_INFORMATION の先頭は UNICODE_STRING (長さ、最大、バッファ) */
	USHORT len = *(USHORT *)buf;
	const wchar_t *name = *(const wchar_t **)(buf + 8);
	size_t wl = wcslen(want);
	return name && len == wl * sizeof(wchar_t) && !memcmp(name, want, len);
}

static bk_handler handlers[16];
static unsigned handler_base[16];
static int nhandlers;

void split_register(unsigned base, bk_handler fn)
{
	if (nhandlers < 16) {
		handler_base[nhandlers] = base;
		handlers[nhandlers++] = fn;
	}
}

static void dispatch(struct bk_slot *c)
{
	c->r = -LX_ENOSYS;
	if (c->op == BK_PING) {
		c->r = c->a[0] + 1;
		return;
	}
	for (int i = 0; i < nhandlers; i++)
		if ((c->op & ~0xffu) == handler_base[i]) {
			handlers[i](c);
			return;
		}
	lkr_log("broker: 知らない要求 0x%x", c->op);
}

/* 枠 i の要求を待って処理する。枠の中身は 1 度だけコピーしてから使う (カーネル側はいつでも書き換えられる) */
static DWORD WINAPI slot_thread(void *arg)
{
	int i = (int)(uintptr_t)arg;
	struct bk_slot *s = &area->s[i];
	struct bk_slot *c = VirtualAlloc(NULL, sizeof *c, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!c)
		return 1;
	for (;;) {
		/* 次の頼みを少し回って待つ (続けて来る hostfs の stat などで、起こされるまでの時間を省く)。来なければ眠る
		 * 印を立ててから見直して眠る (印を立てた後に頼んだ側はイベントを鳴らす) */
		if (!spin_until(&s->state, 1)) {
			InterlockedExchange(&s->bsleep, 1);
			while (s->state != 1)
				if (WaitForSingleObject(req_ev[i], INFINITE) != WAIT_OBJECT_0)
					return 1;
			InterlockedExchange(&s->bsleep, 0);
		}
		c->op = s->op;
		uint32_t len = s->len;
		c->len = len > BK_DATA ? BK_DATA : len;
		memcpy(c->a, (const void *)s->a, sizeof c->a);
		memcpy(c->data, (const void *)s->data, c->len);
		memset(c->h, 0, sizeof c->h);
		LARGE_INTEGER d0, d1;
		if (split_stats)
			QueryPerformanceCounter(&d0);
		dispatch(c);
		if (split_stats && i == 0) {
			/* 調べるとき (YDK_SPLIT_STATS=1): LKL のホスト操作の枠で、broker が処理にかけた時間 */
			static LONGLONG sum;
			static int cnt;
			QueryPerformanceCounter(&d1);
			sum += d1.QuadPart - d0.QuadPart;
			if (++cnt == 5000) {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				lkr_log("broker: ホスト操作の処理 平均 %.1f µs (5000 回)", (double)sum * 1e6 / f.QuadPart / cnt);
				sum = 0, cnt = 0;
			}
		}
		if (c->len > BK_DATA)
			c->len = 0;
		memcpy((void *)s->data, c->data, c->len);
		s->len = c->len;
		s->r = c->r;
		memcpy((void *)s->h, c->h, sizeof c->h);
		InterlockedExchange(&s->state, 2);
		if (s->ksleep)
			SetEvent(resp_ev[i]);
	}
}

/* 受け渡しの場所とイベントを作る (継承できるもの)。section を返す */
static void spin_init(void)
{
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	/* YDK_SPLIT_SPIN (µs) で変えられる (比べるため) */
	const char *sp = getenv("YDK_SPLIT_SPIN");
	long us = sp ? atol(sp) : SPIN_US;
	spin_ticks = f.QuadPart * us / 1000000;
	const char *st = getenv("YDK_SPLIT_STATS");
	split_stats = st && *st && strcmp(st, "0");
}

static HANDLE make_area(void)
{
	spin_init();
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, (DWORD)sizeof(struct bk_area), NULL);
	if (!sec)
		return NULL;
	area = MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!area)
		return NULL;
	for (int i = 0; i < BK_SLOTS; i++) {
		req_ev[i] = CreateEventA(&sa, FALSE, FALSE, NULL);
		resp_ev[i] = CreateEventA(&sa, FALSE, FALSE, NULL);
		if (!req_ev[i] || !resp_ev[i])
			return NULL;
		area->req_ev[i] = (uint64_t)(uintptr_t)req_ev[i];
		area->resp_ev[i] = (uint64_t)(uintptr_t)resp_ev[i];
	}
	return sec;
}

/* --- カーネル側 ------------------------------------------------------------------------ */
static int kernel_side;
static volatile LONG slot_busy; /* 枠 1〜の使用中のビット */
static HANDLE slot_sem;         /* 空いている枠の数 (1〜) */

int split_is_kernel(void)
{
	return kernel_side;
}

static int64_t call_on(int i, uint32_t op, const int64_t *a, int na, const void *in, uint32_t inlen, void *out,
		       uint32_t outcap, uint32_t *outlen, int64_t *h)
{
	struct bk_slot *s = &area->s[i];
	s->op = op;
	memset((void *)s->a, 0, sizeof s->a);
	if (na)
		memcpy((void *)s->a, a, na * sizeof *a);
	if (inlen > BK_DATA)
		return -LX_EBUSY;
	if (inlen)
		memcpy((void *)s->data, in, inlen);
	s->len = inlen;
	InterlockedExchange(&s->state, 1);
	if (s->bsleep)
		SetEvent(req_ev[i]);
	/* 答えを少し回って待ち、来なければ眠る (slot_thread と同じ形) */
	if (!spin_until(&s->state, 2)) {
		InterlockedExchange(&s->ksleep, 1);
		while (s->state != 2)
			WaitForSingleObject(resp_ev[i], INFINITE);
		InterlockedExchange(&s->ksleep, 0);
	}
	uint32_t n = s->len;
	if (out && outcap) {
		if (n > outcap)
			n = outcap;
		memcpy(out, (const void *)s->data, n);
	}
	if (outlen)
		*outlen = n;
	if (h)
		memcpy(h, (const void *)s->h, sizeof s->h);
	int64_t r = s->r;
	InterlockedExchange(&s->state, 0);
	return r;
}

/* LKL のホスト操作 (LKL の CPU を持ったまま呼ばれる)。枠 0 を使う。CPU が複数だと同時に呼ばれるので 1 つずつにする */
static SRWLOCK host_slot_lock = SRWLOCK_INIT;

static int64_t bk_call_host_1(uint32_t op, const int64_t *a, int na, const void *in, uint32_t inlen, void *out,
			      uint32_t outcap, uint32_t *outlen, int64_t *h);

int64_t bk_call_host(uint32_t op, const int64_t *a, int na, const void *in, uint32_t inlen, void *out, uint32_t outcap,
		     uint32_t *outlen, int64_t *h)
{
	AcquireSRWLockExclusive(&host_slot_lock);
	int64_t r = bk_call_host_1(op, a, na, in, inlen, out, outcap, outlen, h);
	ReleaseSRWLockExclusive(&host_slot_lock);
	return r;
}

static int64_t bk_call_host_1(uint32_t op, const int64_t *a, int na, const void *in, uint32_t inlen, void *out,
			      uint32_t outcap, uint32_t *outlen, int64_t *h)
{
	if (!split_stats)
		return call_on(0, op, a, na, in, inlen, out, outcap, outlen, h);
	/* 調べるとき (YDK_SPLIT_STATS=1): 頼んでから答えを受け取るまでの時間 */
	static LONGLONG sum;
	static int cnt;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter(&t0);
	int64_t r = call_on(0, op, a, na, in, inlen, out, outcap, outlen, h);
	QueryPerformanceCounter(&t1);
	sum += t1.QuadPart - t0.QuadPart;
	if (++cnt == 5000) {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		lkr_log("カーネル側: ホスト操作のラウンドトリップ 平均 %.1f µs (5000 回)", (double)sum * 1e6 / f.QuadPart / cnt);
		sum = 0, cnt = 0;
	}
	return r;
}

/* そのほか (ydkd のスレッドから。空いている枠を取る。待つ要求もある) */
int64_t bk_call(uint32_t op, const int64_t *a, int na, const void *in, uint32_t inlen, void *out, uint32_t outcap,
		uint32_t *outlen, int64_t *h)
{
	WaitForSingleObject(slot_sem, INFINITE);
	int i;
	for (;;) {
		LONG cur = slot_busy;
		for (i = 1; i < BK_SLOTS && (cur & (1L << i)); i++)
			;
		if (i < BK_SLOTS && InterlockedCompareExchange(&slot_busy, cur | (1L << i), cur) == cur)
			break;
	}
	int64_t r = call_on(i, op, a, na, in, inlen, out, outcap, outlen, h);
	InterlockedAnd(&slot_busy, ~(1L << i));
	ReleaseSemaphore(slot_sem, 1, NULL);
	return r;
}

/* コマンド行の 1 つの引数を、CommandLineToArgvW / the C runtime が同じ値に戻せる形で足す */
static int quote_arg(char *out, size_t size, size_t *len, const char *a)
{
	size_t n = *len;
#define PUT(c)                                                                                                       \
	do {                                                                                                         \
		if (n + 1 >= size)                                                                                   \
			return -1;                                                                                   \
		out[n++] = (c);                                                                              \
	} while (0)
	if (n)
		PUT(' ');
	PUT('"');
	for (const char *p = a;; p++) {
		size_t bs = 0;
		while (*p == '\\')
			p++, bs++;
		if (!*p) {
			/* 終わりの " の前の \ は倍にする */
			for (size_t i = 0; i < bs * 2; i++)
				PUT('\\');
			break;
		}
		if (*p == '"') {
			for (size_t i = 0; i < bs * 2 + 1; i++)
				PUT('\\');
		} else {
			for (size_t i = 0; i < bs; i++)
				PUT('\\');
		}
		PUT(*p);
	}
	PUT('"');
	out[n] = 0;
	*len = n;
	return 0;
#undef PUT
}

/* broker: Ctrl-C などはカーネル側 (同じコンソール) が受けて止める。broker が先に終わると、ジョブでカーネル側が
 * 片付けをせずに終わってしまうので、broker はカーネル側の終わりを待つ */
static BOOL WINAPI broker_ctrl(DWORD type)
{
	if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) {
		if (kernel_proc)
			WaitForSingleObject(kernel_proc, 10000);
		return FALSE;
	}
	return type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT;
}

/* --- broker の受け付けるもの -------------------------------------------------------------- */
/* hostfs: パスの操作 (守りは broker の規則で判定する。src/boot/hostfs.c の hostfs_serve) */
static void on_hostfs(struct bk_slot *c)
{
	/* カーネル側は枠 0 だけから 1 つずつ頼む (bk_call_host) が、乗っ取られたカーネル側はほかの枠から同時に頼めるので、
	 * ここでも 1 つずつにする (broker の守りの判定を同時に動かすことを考えずに済ませる) */
	static SRWLOCK lock = SRWLOCK_INIT;
	void *oh = NULL;
	long long ov[4] = {0};
	unsigned len = c->len;
	AcquireSRWLockExclusive(&lock);
	c->r = hostfs_serve(c->op & 0xff, c->a, c->data, &len, &oh, ov);
	ReleaseSRWLockExclusive(&lock);
	c->len = len;
	if (oh) {
		c->h[0] = bk_give(oh, 0);
		c->h[1] = ov[1];
		if (!c->h[0])
			c->r = -5; /* EIO */
	}
}

/* ソケットと ICMP のハンドル (src/boot/hostsock.c の hostsock_serve)。ソケットは Winsock で閉じる */
static void on_socket(struct bk_slot *c)
{
	void *oh = NULL;
	c->len = 0;
	if (c->op == BK_ACCEPT) {
		/* カーネル側の listen のソケットを複製して受け付ける (AppContainer のカーネル側は受け付けられない)。
		 * 複製したものはソケットか確かめる (ほかのハンドルで accept を呼ばない) */
		HANDLE l = bk_take(c->a[0]);
		if (!l || !bk_handle_type(l, L"File") || GetFileType(l) != FILE_TYPE_PIPE) {
			if (l)
				CloseHandle(l);
			c->r = -WSAENOTSOCK;
			return;
		}
		c->r = hostsock_serve_accept(l, &oh);
		closesocket((SOCKET)(uintptr_t)l);
	} else {
		c->r = hostsock_serve(c->op, c->a, &oh);
	}
	if (!oh)
		return;
	HANDLE k = NULL;
	if (DuplicateHandle(GetCurrentProcess(), oh, kernel_proc, &k, 0, FALSE, DUPLICATE_SAME_ACCESS))
		c->h[0] = (int64_t)(uintptr_t)k;
	else
		c->r = -(int64_t)GetLastError();
	if (c->op == BK_ICMP)
		CloseHandle(oh);
	else
		closesocket((SOCKET)(uintptr_t)oh);
}

/*
 * 名前付きパイプの待ち受け (セッションの ydkd-<名前> と、中継の docker_engine など)。broker が作って待ち、つないで
 * きたものをカーネル側に渡す (BK_SESSION_ACCEPT、BK_RELAY_ACCEPT)。どのパイプを作るかは broker が ydk.conf から
 * 決める (カーネル側は番号で頼むだけ)。番号 0 はセッション、1 からは中継
 */
#define MAX_BPIPES 9
static struct bpipe {
	char name[256];
	DWORD open_mode, pipe_mode, bufsz;
	HANDLE next; /* 次につないでくるのを待つインスタンス */
	SRWLOCK lock;
} bpipes[MAX_BPIPES];
static int nbpipes;

int split_pipe_add(const char *name, DWORD open_mode, DWORD pipe_mode, DWORD bufsz)
{
	if (nbpipes == MAX_BPIPES)
		return -1;
	struct bpipe *p = &bpipes[nbpipes];
	snprintf(p->name, sizeof p->name, "%s", name);
	p->open_mode = open_mode, p->pipe_mode = pipe_mode, p->bufsz = bufsz;
	InitializeSRWLock(&p->lock);
	/* 最初のインスタンスを今作る (同じ名前のパイプがあれば失敗する。閉じてから作り直すと横取りされうるので、
	 * そのまま待ち受けに使う) */
	SECURITY_ATTRIBUTES *sa = pipe_user_sa();
	p->next = sa ? CreateNamedPipeA(p->name, p->open_mode | FILE_FLAG_FIRST_PIPE_INSTANCE, p->pipe_mode,
					  PIPE_UNLIMITED_INSTANCES, p->bufsz, p->bufsz, 0, sa)
		     : INVALID_HANDLE_VALUE;
	/* 作れなくても番号は使う (カーネル側は ydk.conf の順に番号を数えるので、ずらさない。待ち受けのたびに作り直す) */
	nbpipes++;
	if (p->next == INVALID_HANDLE_VALUE) {
		lkr_log("%s を作れません (同じ名前のものが動いているかもしれません。err %lu)", p->name, GetLastError());
		return -1;
	}
	return nbpipes - 1;
}

static void on_pipe_accept(struct bk_slot *c)
{
	c->len = 0;
	int i = c->op == BK_SESSION_ACCEPT ? 0 : (int)c->a[0];
	if (i < 0 || i >= nbpipes) {
		c->r = -22;
		return;
	}
	struct bpipe *p = &bpipes[i];
	AcquireSRWLockExclusive(&p->lock);
	for (;;) {
		if (!p->next || p->next == INVALID_HANDLE_VALUE)
			p->next = CreateNamedPipeA(p->name, p->open_mode, p->pipe_mode, PIPE_UNLIMITED_INSTANCES, p->bufsz,
						   p->bufsz, 0, pipe_user_sa());
		if (p->next == INVALID_HANDLE_VALUE) {
			c->r = -(int64_t)GetLastError();
			break;
		}
		OVERLAPPED ov;
		memset(&ov, 0, sizeof ov);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		BOOL ok = ConnectNamedPipe(p->next, &ov);
		DWORD e = ok ? 0 : GetLastError(), n;
		if (e == ERROR_IO_PENDING)
			ok = GetOverlappedResult(p->next, &ov, &n, TRUE);
		else if (e == ERROR_PIPE_CONNECTED)
			ok = TRUE;
		CloseHandle(ov.hEvent);
		HANDLE h = p->next;
		p->next = NULL;
		if (!ok) {
			CloseHandle(h);
			continue;
		}
		c->h[0] = bk_give(h, 0);
		c->r = c->h[0] ? 0 : -12;
		break;
	}
	ReleaseSRWLockExclusive(&p->lock);
}

static void on_broker_accept(struct bk_slot *c)
{
	if (c->op == BK_RDP_ACCEPT)
		rdp_on_accept(c);
	else
		on_pipe_accept(c);
}

/* カーネル側に渡す Windows の値 (src/boot/boot.c の boot_winenv_collect) */
static void on_env(struct bk_slot *c)
{
	c->len = boot_winenv_collect((char *)c->data, BK_DATA);
	c->r = 0;
}

/* 止めた子の RTL_USER_PROCESS_PARAMETERS.LoaderThreads (x64 で 0x40c) を 1 にする。AppContainer の子は、DLL を並列に
 * 読むワーカーのスレッドが起動の間のトークンを持たず、DLL が無い (0xC0000135) で落ちることがあった
 * (tests/split/splitprobe.c の one_loader_thread。docs/ydkd-split.md) */
static int one_loader_thread(HANDLE proc)
{
	typedef LONG(NTAPI * query_fn)(HANDLE, int, void *, ULONG, ULONG *);
	query_fn q = (query_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	struct {
		LONG_PTR exit_status;
		void *peb;
		ULONG_PTR affinity, base_priority, pid, parent_pid;
	} bi;
	ULONG n;
	if (!q || q(proc, 0, &bi, sizeof bi, &n) < 0)
		return -1;
	unsigned long long params = 0;
	ULONG len = 0, one = 1;
	SIZE_T got;
	if (!ReadProcessMemory(proc, (char *)bi.peb + 0x20, &params, sizeof params, &got) ||
	    !ReadProcessMemory(proc, (void *)(uintptr_t)(params + 4), &len, sizeof len, &got) || len < 0x410 ||
	    !WriteProcessMemory(proc, (void *)(uintptr_t)(params + 0x40c), &one, sizeof one, &got))
		return -1;
	return 0;
}

/*
 * カーネル側の AppContainer は、DACL にその SID (か ALL APPLICATION PACKAGES) の無いファイルを読めない。ydkd.exe が読む
 * exe のフォルダの DLL (lkl.dll と、--net の libslirp とその依存) に、その SID の読むことと実行を許す (無いときだけ
 * 足す)。ほかのものには何も許さない。できなければ負
 */
static int grant_dlls(PSID pkg, const char *exe)
{
	static const char *const dlls[] = {"lkl.dll", "libslirp-0.dll", "libglib-2.0-0.dll", "libiconv-2.dll", "libintl-8.dll",
					   "libpcre2-8-0.dll"};
	char dir[MAX_PATH], path[MAX_PATH + 32];
	snprintf(dir, sizeof dir, "%s", exe);
	char *sl = strrchr(dir, '\\');
	if (!sl)
		return -1;
	*sl = 0;
	const DWORD want = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
	for (size_t i = 0; i < sizeof dlls / sizeof dlls[0]; i++) {
		snprintf(path, sizeof path, "%s\\%s", dir, dlls[i]);
		if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
			continue;
		PACL dacl = NULL;
		PSECURITY_DESCRIPTOR sd = NULL;
		if (GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd))
			return -1;
		int have = 0;
		for (DWORD k = 0; dacl && k < dacl->AceCount && !have; k++) {
			ACCESS_ALLOWED_ACE *ace;
			if (GetAce(dacl, k, (void **)&ace) && ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
			    EqualSid((PSID)&ace->SidStart, pkg) && (ace->Mask & want) == want)
				have = 1;
		}
		if (!have) {
			EXPLICIT_ACCESS_A ea;
			memset(&ea, 0, sizeof ea);
			ea.grfAccessPermissions = want;
			ea.grfAccessMode = GRANT_ACCESS;
			ea.grfInheritance = NO_INHERITANCE;
			ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
			ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
			ea.Trustee.ptstrName = (LPSTR)pkg;
			PACL nd = NULL;
			DWORD e = SetEntriesInAclA(1, &ea, dacl, &nd);
			if (!e)
				e = SetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, nd, NULL);
			if (nd)
				LocalFree(nd);
			if (e) {
				lkr_log("broker: %s にカーネル側の読む権限を足せません (err %lu)", path, e);
				LocalFree(sd);
				return -1;
			}
		}
		LocalFree(sd);
	}
	return 0;
}

/* インスタンスの SID: 起動ごとに作る (権威は SECURITY_RESOURCE_MANAGER_AUTHORITY)。カーネル側の制限の SID と ydkproc の
 * 記述子の両方に入れ、カーネル側が自分の ydkproc (fork の子も) だけを開けるようにする */
static void make_instance_sid(char *out, size_t n)
{
	unsigned v[4];
	if (BCryptGenRandom(NULL, (PUCHAR)v, sizeof v, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		v[0] = GetCurrentProcessId(), v[1] = (unsigned)c.QuadPart, v[2] = (unsigned)(c.QuadPart >> 32), v[3] = GetTickCount();
	}
	snprintf(out, n, "S-1-9-%u-%u-%u-%u", v[0], v[1], v[2], v[3]);
}

int split_broker(const char *const *args, int nargs, HANDLE *inherit, int ninherit, int net)
{
	char exe[MAX_PATH];
	DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
	if (!n || n >= sizeof exe) {
		fprintf(stderr, "ydkd: 自分の場所が分かりません\n");
		return 1;
	}
	HANDLE cur = GetCurrentProcess(), self = NULL;
	if (!DuplicateHandle(cur, cur, cur, &self, SYNCHRONIZE, TRUE, 0)) {
		fprintf(stderr, "ydkd: 自分のハンドルを複製できません (err %lu)\n", GetLastError());
		return 1;
	}
	static char cmd[32768];
	size_t len = 0;
	if (quote_arg(cmd, sizeof cmd, &len, exe) < 0)
		return 1;
	for (int i = 0; i < nargs; i++)
		if (quote_arg(cmd, sizeof cmd, &len, args[i]) < 0) {
			fprintf(stderr, "ydkd: 引数が長すぎます\n");
			return 1;
		}
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	split_register(BK_HOSTFS, on_hostfs);
	split_register(BK_SOCKET, on_socket);
	split_register(BK_ENV, on_env);
	split_register(BK_SPAWN, server_on_broker);
	split_register(BK_SESSION_ACCEPT, on_broker_accept);
	split_register(BK_AUDIO, audio_on_broker);
	split_register(BK_SCANFILE, scan_on_broker);
	split_register(BK_INTEROP, interop_on_broker);
	split_register(BK_OPEN, open_on_broker);
	/* カーネル側を閉じ込める (既定)。環境変数 YDK_SPLIT_LOCK=0 なら閉じ込めない (調べるとき。分けたことによる違いと
	 * 閉じ込めによる違いを分ける) */
	const char *lk = getenv("YDK_SPLIT_LOCK");
	int lock = !(lk && !strcmp(lk, "0"));
	HANDLE kprimary = NULL, kinit = NULL;
	PSID kpkg = NULL;
	char kpkgs[200] = "", inst[100] = "";
	/* カーネル側の AppContainer には能力を渡さない。broker が作って渡したソケットは、能力が無くても外にも 127.0.0.1 にも
	 * つなげ、bind、listen、UDP も使える (受け付けだけは断られるので broker が行う。tests/split/splitprobe.c の run の
	 * appc)。カーネル側は自分ではソケットを作れない。--net の libslirp のソケットも broker に作ってもらう (netslirp.c) */
	(void)net;
	SID_AND_ATTRIBUTES capv[3];
	PSID capsid[3] = {NULL, NULL, NULL};
	DWORD ncap = 0;
	if (lock && getenv("YDK_SPLIT_NETCAPS")) {
		static const char *const cs[3] = {"S-1-15-3-1", "S-1-15-3-2", "S-1-15-3-3"};
		for (int i = 0; i < 3; i++)
			if (ConvertStringSidToSidA(cs[i], &capsid[i])) {
				capv[ncap].Sid = capsid[i];
				capv[ncap++].Attributes = SE_GROUP_ENABLED;
			}
	}
	if (lock) {
		make_instance_sid(inst, sizeof inst);
		if (sandbox_kernel_tokens(inst, &kprimary, &kinit, &kpkg, kpkgs, sizeof kpkgs, capv, ncap) < 0)
			return 1;
		if (grant_dlls(kpkg, exe) < 0) {
			fprintf(stderr, "ydkd: カーネル側の AppContainer に lkl.dll などを読ませられません\n");
			return 1;
		}
		/* ydkproc (fork の子も) をカーネル側が開けるように (ydkproc のトークンを作る前に) */
		sandbox_split_sids(inst, kpkgs);
		lkr_log("broker: カーネル側をサンドボックスに入れて動かします (制限トークン、Low、AppContainer %s、インスタンスの SID %s)", kpkgs,
			inst);
	} else {
		lkr_log("broker: YDK_SPLIT_LOCK=0。カーネル側をサンドボックスに入れません");
	}
	/* ydkproc は broker が起動する (閉じ込めのトークンとジョブを持つのは broker) */
	if (server_broker_init() < 0)
		return 1;
	HANDLE sec = make_area();
	if (!sec) {
		fprintf(stderr, "ydkd: 受け渡しの場所を作れません (err %lu)\n", GetLastError());
		return 1;
	}
	char tail[64];
	snprintf(tail, sizeof tail, "%llx,%llx", (unsigned long long)(uintptr_t)self, (unsigned long long)(uintptr_t)sec);
	if (quote_arg(cmd, sizeof cmd, &len, "--no-split") < 0 || quote_arg(cmd, sizeof cmd, &len, "--kernel") < 0 ||
	    quote_arg(cmd, sizeof cmd, &len, tail) < 0)
		return 1;

	/* 閉じたら中のプロセスを終わらせるジョブ。broker が落ちてもカーネル側が残らないように。閉じ込めるなら子プロセスを
	 * 作らせない (ydkproc は broker が作る) のと、UI の制限 */
	HANDLE job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (lock) {
		li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
		li.BasicLimitInformation.ActiveProcessLimit = 1;
	}
	if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
		fprintf(stderr, "ydkd: ジョブを作れません (err %lu)\n", GetLastError());
		return 1;
	}
	if (lock) {
		JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {
			JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_GLOBALATOMS |
			JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
			JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS};
		SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui);
	}

	/* 引き継ぐのは broker のハンドル、受け渡しの場所とイベント、イメージ、標準入出力だけ */
	HANDLE list[4 + 2 * BK_SLOTS + 1 + 16];
	int nh = 0;
	list[nh++] = self;
	list[nh++] = sec;
	for (int i = 0; i < BK_SLOTS; i++) {
		list[nh++] = req_ev[i];
		list[nh++] = resp_ev[i];
	}
	for (int i = 0; i < ninherit && i < 16; i++)
		list[nh++] = inherit[i];
	HANDLE std[3] = {GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)};
	HANDLE dup[3] = {NULL, NULL, NULL};
	for (int i = 0; i < 3; i++)
		if (std[i] && std[i] != INVALID_HANDLE_VALUE &&
		    DuplicateHandle(cur, std[i], cur, &dup[i], 0, TRUE, DUPLICATE_SAME_ACCESS))
			list[nh++] = dup[i];
	/* 閉じ込めるときのミティゲーション: 拡張ポイント、システム以外のフォント、リモートと Low のファイルからの DLL の
	 * 読み込みを切る。win32k は YDK_SPLIT_WIN32K=0 で切る (カーネル側は画面も音も使わない。読み込む DLL が user32 を
	 * 要るかを確かめてから既定にする)。動的なコードの禁止は付けない (ptrace の書き込みに要る。docs/ydkd-split.md の 10) */
	DWORD64 mitig = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
			PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON |
			PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
			PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
	const char *wk = getenv("YDK_SPLIT_WIN32K");
	if (wk && !strcmp(wk, "0"))
		mitig |= PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON;
	SECURITY_CAPABILITIES caps = {kpkg, ncap ? capv : NULL, ncap, 0};
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 4, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = HeapAlloc(GetProcessHeap(), 0, asz);
	if (!al || !InitializeProcThreadAttributeList(al, 4, 0, &asz) ||
	    !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, nh * sizeof(HANDLE), NULL, NULL) ||
	    !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, NULL, NULL) ||
	    (lock && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof caps, NULL,
						NULL)) ||
	    (lock && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitig, sizeof mitig, NULL,
						NULL))) {
		fprintf(stderr, "ydkd: カーネル側を起動する属性を作れません (err %lu)\n", GetLastError());
		return 1;
	}
	STARTUPINFOEXA si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = dup[0];
	si.StartupInfo.hStdOutput = dup[1];
	si.StartupInfo.hStdError = dup[2];
	si.lpAttributeList = al;
	PROCESS_INFORMATION pi;
	/* 作業フォルダは ydkd.exe のフォルダ (broker のものを受け継ぐと、ユーザーのフォルダを開いたハンドルが残る) */
	char dir[MAX_PATH];
	snprintf(dir, sizeof dir, "%s", exe);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	/* broker にコンソールが無い (ydk.exe が切り離して起動した) なら、カーネル側にもコンソールを持たせない。付けないと
	 * Windows が新しいコンソールを作ろうとし、閉じ込めたカーネル側は起動の途中で終わった */
	DWORD cf = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | (GetConsoleWindow() ? 0 : DETACHED_PROCESS);
	BOOL made = lock ? CreateProcessAsUserA(kprimary, exe, cmd, NULL, NULL, TRUE, cf, NULL, dir, &si.StartupInfo, &pi)
			 : CreateProcessA(exe, cmd, NULL, NULL, TRUE, cf, NULL, dir, &si.StartupInfo, &pi);
	if (!made) {
		fprintf(stderr, "ydkd: カーネル側を起動できません (err %lu)\n", GetLastError());
		return 1;
	}
	if (lock) {
		/* DLL は起動の間のトークンで読む (主のトークンではユーザーのファイルも exe のフォルダも読めない) */
		if (one_loader_thread(pi.hProcess) < 0)
			lkr_log("broker: カーネル側の LoaderThreads を 1 にできません (err %lu)", GetLastError());
		if (!SetThreadToken(&pi.hThread, kinit)) {
			fprintf(stderr, "ydkd: カーネル側に起動の間のトークンを付けられません (err %lu)\n", GetLastError());
			TerminateProcess(pi.hProcess, 1);
			return 1;
		}
		CloseHandle(kprimary);
		CloseHandle(kinit);
	}
	DeleteProcThreadAttributeList(al);
	HeapFree(GetProcessHeap(), 0, al);
	for (int i = 0; i < 3; i++)
		if (dup[i])
			CloseHandle(dup[i]);
	CloseHandle(self);
	/* イメージはカーネル側だけが持つ (broker は閉じる) */
	for (int i = 0; i < ninherit; i++)
		CloseHandle(inherit[i]);
	kernel_proc = pi.hProcess;
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	/* 受け継がせたハンドルは、broker の控えが継承できるままだとほかの子 (ydkproc) にも渡りうる。継承を外す */
	SetHandleInformation(sec, HANDLE_FLAG_INHERIT, 0);
	for (int i = 0; i < BK_SLOTS; i++) {
		SetHandleInformation(req_ev[i], HANDLE_FLAG_INHERIT, 0);
		SetHandleInformation(resp_ev[i], HANDLE_FLAG_INHERIT, 0);
		HANDLE t = CreateThread(NULL, 0, slot_thread, (void *)(uintptr_t)i, 0, NULL);
		if (!t) {
			lkr_log("broker: 受け付けのスレッドを作れません (err %lu)", GetLastError());
			TerminateProcess(kernel_proc, 1);
			return 1;
		}
		CloseHandle(t);
	}
	SetConsoleCtrlHandler(NULL, FALSE);
	SetConsoleCtrlHandler(broker_ctrl, TRUE);
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	return (int)code;
}

/*
 * 環境変数 YDK_SPLIT_SELFTEST=1: カーネル側が閉じ込められているかを、起動の間のトークンを捨てた後に自分で試してログに
 * 出す (どれも断られるはず。乗っ取られたカーネル側ができることの確かめ。docs/ydkd-split.md)
 */
static HANDLE broker_handle;

static void selftest_one(const char *what, int opened, DWORD err)
{
	lkr_log("自己試験: %s: %s (err %lu)", what, opened ? "できた (サンドボックスが効いていない)" : "断られた", err);
}

/* broker に悪い頼みを直接送る (乗っ取られたカーネル側がしうること)。どれも断られ、broker が動き続けるはず */
static void selftest_req(const char *what, long long r, const long long *h)
{
	int bad = r >= 0 || h[0];
	lkr_log("自己試験: broker に %s: %s (%lld)", what, bad ? "通った (セキュリティが効いていない)" : "断られた", r);
	if (h[0])
		CloseHandle((HANDLE)(uintptr_t)h[0]);
	if (h[1])
		CloseHandle((HANDLE)(uintptr_t)h[1]);
}

static DWORD WINAPI hostfs_flood(void *arg)
{
	(void)arg;
	static const char path[] = "/C://";
	for (int k = 0; k < 500; k++)
		bk_call(BK_HOSTFS | 1 /* HF_STAT */, NULL, 0, path, sizeof path, NULL, 0, NULL, NULL);
	return 0;
}

static void selftest_broker(void)
{
	long long h[4] = {0}, r;
	/* 1. 擬似ハンドル (-2 は呼んだ側のスレッドになりうる) を ydkproc に継がせる */
	unsigned char d[16] = {0};
	unsigned long long v = (unsigned long long)-2;
	memcpy(d + 1, &v, 8);
	d[9] = 1;
	long long a2[2] = {1, 0};
	r = bk_call(BK_SPAWN, a2, 2, d, 10, NULL, 0, NULL, h);
	selftest_req("擬似ハンドル (-2) を ydkproc に継がせる頼み", r, h);
	memset(h, 0, sizeof h);
	/* 2. 擬似ハンドル (-1、-2) で受け付ける */
	long long a1[1] = {-2};
	r = bk_call(BK_ACCEPT, a1, 1, NULL, 0, NULL, 0, NULL, h);
	selftest_req("擬似ハンドル (-2) で受け付ける頼み", r, h);
	memset(h, 0, sizeof h);
	a1[0] = -1;
	r = bk_call(BK_ACCEPT, a1, 1, NULL, 0, NULL, 0, NULL, h);
	selftest_req("擬似ハンドル (-1) で受け付ける頼み", r, h);
	memset(h, 0, sizeof h);
	/* 3. 決まっていないコマンド行で ydkproc を起動する */
	static const char fmt[] = "x --evil";
	r = bk_call(BK_SPAWN, (long long[2]){0, 0}, 2, fmt, sizeof fmt, NULL, 0, NULL, h);
	selftest_req("決まっていないコマンド行での起動", r, h);
	memset(h, 0, sizeof h);
	/* 4. 知らない頼み */
	r = bk_call(0x7777, NULL, 0, NULL, 0, NULL, 0, NULL, h);
	selftest_req("知らない頼み", r, h);
	memset(h, 0, sizeof h);
	/* 5. 長さが大きすぎる頼み (枠 0 に直接書く。broker はデータ部の大きさで切る) */
	struct bk_slot *s = &area->s[0];
	s->op = BK_PING;
	s->a[0] = 1;
	s->len = 0xffffffffu;
	InterlockedExchange(&s->state, 1);
	SetEvent(req_ev[0]);
	for (int k = 0; k < 200 && s->state != 2; k++)
		Sleep(10);
	lkr_log("自己試験: broker に 長さが大きすぎる頼み: %s (%lld)", s->state == 2 && s->r == 2 ? "切って答えた" : "答えない",
		(long long)s->r);
	InterlockedExchange(&s->state, 0);
	/* 6. hostfs を 2 つの枠から同時に (broker は 1 つずつ処理する) */
	HANDLE t = CreateThread(NULL, 0, hostfs_flood, NULL, 0, NULL);
	hostfs_flood(NULL);
	if (t) {
		WaitForSingleObject(t, 60000);
		CloseHandle(t);
	}
	lkr_log("自己試験: broker に hostfs を 2 つの枠から同時に: %s",
		WaitForSingleObject(broker_handle, 0) == WAIT_TIMEOUT ? "broker は動いている" : "broker が終わった");
}

static void kernel_selftest(void)
{
	wchar_t p[MAX_PATH + 64];
	HANDLE h;
	if (GetEnvironmentVariableW(L"USERPROFILE", p, MAX_PATH)) {
		h = CreateFileW(p, FILE_LIST_DIRECTORY, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
		selftest_one("ユーザーのフォルダを開く", h != INVALID_HANDLE_VALUE, GetLastError());
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
	}
	if (GetEnvironmentVariableW(L"TEMP", p, MAX_PATH)) {
		wcscat(p, L"\\ydk-split-selftest.txt");
		h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
		selftest_one("ユーザーの一時フォルダにファイルを作る", h != INVALID_HANDLE_VALUE, GetLastError());
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
	}
	if (GetModuleFileNameW(NULL, p, MAX_PATH)) {
		h = CreateFileW(p, GENERIC_READ, 7, NULL, OPEN_EXISTING, 0, NULL);
		selftest_one("ydkd.exe を読む", h != INVALID_HANDLE_VALUE, GetLastError());
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
	}
	HKEY k;
	LONG e = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_READ, &k);
	selftest_one("HKCU\\Software を開く", e == 0, (DWORD)e);
	if (!e)
		RegCloseKey(k);
	/* broker は親 (自分の PROCESS_BASIC_INFORMATION の InheritedFromUniqueProcessId) */
	typedef LONG(NTAPI * query_fn)(HANDLE, int, void *, ULONG, ULONG *);
	query_fn q = (query_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	struct {
		LONG_PTR exit_status;
		void *peb;
		ULONG_PTR affinity, base_priority, pid, parent_pid;
	} bi = {0};
	ULONG n;
	DWORD ppid = q && q(GetCurrentProcess(), 0, &bi, sizeof bi, &n) >= 0 ? (DWORD)bi.parent_pid : 0;
	HANDLE b = ppid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ppid) : NULL;
	selftest_one("broker (親) を pid で開く", b != NULL, GetLastError());
	if (b)
		CloseHandle(b);
	STARTUPINFOW si = {sizeof si};
	PROCESS_INFORMATION pi;
	wchar_t cmd[] = L"cmd.exe /c exit 0";
	BOOL made = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	selftest_one("cmd.exe を起動する", made, GetLastError());
	if (made) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	selftest_one("自分でソケットを作る", s != INVALID_SOCKET, (DWORD)WSAGetLastError());
	if (s != INVALID_SOCKET)
		closesocket(s);
	h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "Local\\ydk-split-selftest");
	selftest_one("名前付きのセクションを作る", h != NULL, GetLastError());
	if (h)
		CloseHandle(h);
	selftest_broker();
}

/*
 * カーネル側の最初: 閉じ込められていれば (起動の間のトークンでなりすましている)、後で要る DLL を今読み込んでから
 * RevertToSelf で捨てる。主のトークンでは exe のフォルダの DLL も読めない。Winsock のプロバイダはソケットを作るときに
 * 読まれる (AppContainer では作れないが、読み込みは済む。渡されたソケットを Winsock が知るのに要る)
 */
void split_kernel_enter(void)
{
	/* なりすましているかは調べない (閉じ込めた主のトークンでは、起動の間のトークンを OpenThreadToken で開けず、前は
	 * それで「なりすましていない」とみなして Winsock を温めずに進み、渡されたソケットが WSAENOTSOCK になった)。
	 * 閉じ込めていないときに RevertToSelf を呼んでも何も起きない */
	HANDLE t;
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	int fam[3] = {AF_INET, AF_INET, AF_INET6}, typ[3] = {SOCK_STREAM, SOCK_DGRAM, SOCK_STREAM};
	for (int i = 0; i < 3; i++) {
		SOCKET s = socket(fam[i], typ[i], 0);
		if (s != INVALID_SOCKET)
			closesocket(s);
	}
	unsigned char b[16];
	BCryptGenRandom(NULL, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
	/* 落ちたときの表示 (crashdump.o) と libslirp (--net) */
	LoadLibraryExA("dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	netslirp_preload();
	RevertToSelf();
	/* 捨てられたか (なりすましていなければ ERROR_NO_TOKEN)。残っていたら動かない */
	if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, FALSE, &t) || GetLastError() != ERROR_NO_TOKEN) {
		lkr_log("起動の間のトークンを捨てられません (err %lu)", GetLastError());
		TerminateProcess(GetCurrentProcess(), 1);
	}
	const char *st = getenv("YDK_SPLIT_SELFTEST");
	if (st && *st && strcmp(st, "0"))
		kernel_selftest();
}

/* カーネル側: broker が終わったら自分も終わる (ジョブでも終わるが、ジョブに入れられなかったときのため) */
static DWORD WINAPI watch_broker(void *arg)
{
	WaitForSingleObject((HANDLE)arg, INFINITE);
	lkr_log("broker が終わったので止まります");
	TerminateProcess(GetCurrentProcess(), 1);
	return 0;
}

int split_kernel_start(const char *arg)
{
	char *end;
	HANDLE b = (HANDLE)(uintptr_t)strtoull(arg, &end, 16);
	HANDLE sec = *end == ',' ? (HANDLE)(uintptr_t)strtoull(end + 1, NULL, 16) : NULL;
	if (!b || !sec || WaitForSingleObject(b, 0) != WAIT_TIMEOUT) {
		lkr_log("broker のハンドルが使えません: %s", arg);
		return -1;
	}
	broker_handle = b;
	area = MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!area) {
		lkr_log("受け渡しの場所をマップできません (err %lu)", GetLastError());
		return -1;
	}
	for (int i = 0; i < BK_SLOTS; i++) {
		req_ev[i] = (HANDLE)(uintptr_t)area->req_ev[i];
		resp_ev[i] = (HANDLE)(uintptr_t)area->resp_ev[i];
	}
	spin_init();
	slot_sem = CreateSemaphoreA(NULL, BK_SLOTS - 1, BK_SLOTS - 1, NULL);
	if (!slot_sem)
		return -1;
	kernel_side = 1;
	/* hostfs のパスの操作とソケットを作るのは broker に頼む (src/boot/hostfs.c、hostsock.c) */
	hostfs_broker = bk_call_host;
	hostsock_broker = bk_call_host;
	netslirp_broker = bk_call;
	int64_t a = 41;
	if (bk_call(BK_PING, &a, 1, NULL, 0, NULL, 0, NULL, NULL) != 42) {
		lkr_log("broker が答えません");
		return -1;
	}
	/* 調べるとき (-v): 往復の時間 (LKL のホスト操作の枠で 2000 回) */
	if (lkr_verbose) {
		LARGE_INTEGER f, t0, t1;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&t0);
		for (int k = 0; k < 2000; k++)
			bk_call_host(BK_PING, &a, 1, NULL, 0, NULL, 0, NULL, NULL);
		QueryPerformanceCounter(&t1);
		lkr_log("broker とのラウンドトリップ: %.2f µs", (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / 2000);
	}
	HANDLE t = CreateThread(NULL, 0, watch_broker, b, 0, NULL);
	if (!t)
		return -1;
	CloseHandle(t);
	return 0;
}
