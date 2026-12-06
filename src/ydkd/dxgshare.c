/*
 * /dev/dxg の共有の NT ハンドルを、プロセスをまたいで渡す (LKP_REQ_DXG_SHARE。src/runtime/dxg.c)。
 *
 * WSL2 の dxgkrnl は D3DKMTShareObjects の結果を fd で返し、その fd を fork や SCM_RIGHTS で受け取ったプロセスでも
 * 開き直せる (OpenResourceFromNtHandle)。fd が開いている間は資源も残る。yadokari の NT ハンドルは作った ydkproc の
 * 中にあり、ydkproc 同士は互いのプロセスを開けない (閉じ込め)。そこで ydkd が仲立ちする:
 * - 共有 (1): 呼んだ ydkproc の NT ハンドルを ydkd に複製する (種類が DxgkSharedResource か DxgkSharedSyncObject で
 *   なければ断る)。LKL の中で unix ソケットの組を作り、片方を呼んだプロセスの fd として返し、もう片方は見張りの
 *   スレッドが持つ。返した fd (とその複製) がどのプロセスからも閉じられると、見張りの側に POLLHUP が来るので、
 *   NT ハンドルを閉じる
 * - 取り出し (2): 呼んだプロセスの fd が 1 で返したソケットなら (デバイスと i ノードで引く。ほかのファイルシステムの\n *   ソケットのファイルの i ノードの番号が重なっても取り違えない)、NT ハンドルを呼んだ ydkproc に
 *   複製してその値を返す。fd を持っていることが資格 (Linux の dxgkrnl と同じ)
 *
 * ソケットの片方を見張りの fd にするのは、受け取りのスレッドが pidfd_getfd で行う (呼んだタスクの資格情報では
 * ydkd の fd の表に届かない。dxgevt.c と同じ)。受け取りのスレッドは Windows のイベントで待ち、見張りのスレッドは
 * LKL の ppoll で待つ。2 つは ydkd のふつうのスレッド (host0 と fd の表を分け合う)
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L_AF_UNIX 1
#define L_SOCK_STREAM 1
#define L_SOCK_CLOEXEC 02000000
#define L_O_CLOEXEC 02000000
#define L_O_NONBLOCK 04000
#define L_POLLIN 0x1
#define L_POLLHUP 0x10
#define L_S_IFMT 0170000
#define L_S_IFSOCK 0140000
#define MAX_ENTS 4096

struct ent {
	unsigned long long dev, ino; /* 返した fd (ソケット) のデバイスと i ノード */
	long long lfd;          /* 見張りの持つ相手の側 */
	HANDLE h;               /* ydkd の中の NT ハンドル */
	unsigned long long size; /* 資源の大きさ (共有したプロセスが付けたもの。無ければ 0)。dmabuf の lseek に答える */
	struct ent *next;
};

struct take {
	long pid;
	long long fd;           /* 呼んだプロセスの中の相手の側 */
	unsigned long long dev, ino;
	HANDLE h;
	unsigned long long size;
	HANDLE done;
	long long err;          /* 0 なら表に入れた (h は表のもの) */
	LONG refs;              /* 頼んだ側と受け取りのスレッド。0 になった方が解放する */
	struct take *next;
};

struct lpollfd {
	int fd;
	short events, revents;
};

static CRITICAL_SECTION lock;
static struct ent *ents;
static int nents;
static struct take *takes;
static HANDLE take_wake;
static long long pipe_w = -1;    /* 見張りを起こす (host0 の表) */
static HANDLE watch_ready;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

typedef LONG(NTAPI *ntqo_t)(HANDLE, int, void *, ULONG, ULONG *);
static ntqo_t ntqo;

static long long S4(long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return lkl_syscall(nr, p);
}

static void take_put(struct take *t)
{
	if (InterlockedDecrement(&t->refs) == 0) {
		CloseHandle(t->done);
		free(t);
	}
}

static DWORD WINAPI watcher(void *arg)
{
	(void)arg;
	long long p[2];
	if (S4(__lkl__NR_pipe2, (long long)p, L_O_CLOEXEC | L_O_NONBLOCK, 0, 0) < 0) {
		lkr_log("/dev/dxg: 共有の見張りの pipe を作れません");
		SetEvent(watch_ready);
		return 0;
	}
	/* pipe2 は int を 2 つ書く */
	int *pi = (int *)p;
	long long pr = pi[0];
	pipe_w = pi[1];
	SetEvent(watch_ready);
	struct lpollfd *pf = malloc(sizeof *pf * (MAX_ENTS + 1));
	struct ent **who = malloc(sizeof *who * (MAX_ENTS + 1));
	for (;;) {
		int n = 0;
		pf[n].fd = (int)pr, pf[n].events = L_POLLIN, pf[n].revents = 0, who[n++] = NULL;
		EnterCriticalSection(&lock);
		for (struct ent *e = ents; e && n <= MAX_ENTS; e = e->next)
			pf[n].fd = (int)e->lfd, pf[n].events = 0, pf[n].revents = 0, who[n++] = e;
		LeaveCriticalSection(&lock);
		long long r = S4(__lkl__NR_ppoll, (long long)pf, n, 0, 0);
		if (r < 0)
			continue;
		if (pf[0].revents & L_POLLIN) {
			char b[64];
			while (S4(__lkl__NR_read, pr, (long long)b, sizeof b, 0) > 0)
				;
		}
		for (int i = 1; i < n; i++) {
			if (!(pf[i].revents & L_POLLHUP))
				continue;
			/* 返した fd がどのプロセスからも閉じられた */
			EnterCriticalSection(&lock);
			for (struct ent **pp = &ents; *pp; pp = &(*pp)->next)
				if (*pp == who[i]) {
					*pp = who[i]->next;
					nents--;
					break;
				}
			LeaveCriticalSection(&lock);
			S4(__lkl__NR_close, who[i]->lfd, 0, 0, 0);
			CloseHandle(who[i]->h);
			free(who[i]);
		}
	}
	return 0;
}

static DWORD WINAPI taker(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(take_wake, INFINITE);
		EnterCriticalSection(&lock);
		struct take *list = takes;
		takes = NULL;
		LeaveCriticalSection(&lock);
		while (list) {
			struct take *t = list;
			list = t->next;
			long long pfd = S4(__lkl__NR_pidfd_open, t->pid, 0, 0, 0);
			long long lfd = pfd >= 0 ? S4(__lkl__NR_pidfd_getfd, pfd, t->fd, 0, 0) : pfd;
			if (pfd >= 0)
				S4(__lkl__NR_close, pfd, 0, 0, 0);
			struct ent *e = lfd >= 0 ? calloc(1, sizeof *e) : NULL;
			if (e) {
				e->dev = t->dev, e->ino = t->ino, e->lfd = lfd, e->h = t->h, e->size = t->size;
				EnterCriticalSection(&lock);
				int full = nents >= MAX_ENTS;
				if (!full) {
					e->next = ents;
					ents = e;
					nents++;
				}
				LeaveCriticalSection(&lock);
				if (full) {
					S4(__lkl__NR_close, lfd, 0, 0, 0);
					free(e);
					t->err = -24; /* EMFILE */
				} else {
					char one = 1;
					S4(__lkl__NR_write, pipe_w, (long long)&one, 1, 0);
					t->err = 0;
				}
			} else {
				if (lfd >= 0)
					S4(__lkl__NR_close, lfd, 0, 0, 0);
				t->err = lfd < 0 ? lfd : -12;
			}
			if (t->err < 0)
				CloseHandle(t->h); /* 頼んだ側は、頼んだ後は h を閉じない */
			SetEvent(t->done);
			take_put(t);
		}
	}
	return 0;
}

static BOOL CALLBACK start(INIT_ONCE *o, void *p, void **c)
{
	(void)o, (void)p, (void)c;
	InitializeCriticalSection(&lock);
	take_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
	watch_ready = CreateEventA(NULL, TRUE, FALSE, NULL);
	ntqo = (ntqo_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	HANDLE t = CreateThread(NULL, 0, watcher, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
	t = CreateThread(NULL, 0, taker, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
	WaitForSingleObject(watch_ready, 5000);
	return TRUE;
}

/* GPU の共有の NT ハンドルか (オブジェクトの種類の名前) */
static int dxgk_shared(HANDLE h)
{
	union {
		struct {
			USHORT Length, MaximumLength;
			PWSTR Buffer;
		} name; /* PUBLIC_OBJECT_TYPE_INFORMATION の先頭 (UNICODE_STRING) */
		BYTE b[1024];
	} u;
	ULONG rl = 0;
	if (!ntqo || ntqo(h, 2 /* ObjectTypeInformation */, &u, sizeof u, &rl) < 0 || !u.name.Buffer)
		return 0;
	int n = u.name.Length / 2;
	return (n == 18 && !wcsncmp(u.name.Buffer, L"DxgkSharedResource", 18)) ||
	       (n == 20 && !wcsncmp(u.name.Buffer, L"DxgkSharedSyncObject", 20));
}

static long long share(struct server *s, HANDLE theirs, unsigned long long size)
{
	HANDLE h = NULL;
	if (!DuplicateHandle(s->proc, theirs, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return -22;
	if (!dxgk_shared(h)) {
		CloseHandle(h);
		return -22;
	}
	if (pipe_w < 0) {
		CloseHandle(h);
		return -38; /* ENOSYS */
	}
	/* 呼んだタスクの中で作る (sv[0] を返す) */
	int sv[2];
	long long r = S4(__lkl__NR_socketpair, L_AF_UNIX, L_SOCK_STREAM | L_SOCK_CLOEXEC, 0, (long long)sv);
	if (r < 0) {
		CloseHandle(h);
		return r;
	}
	struct lkl_stat st;
	if (S4(__lkl__NR_newfstatat, sv[0], (long long)"", (long long)&st, LKL_AT_EMPTY_PATH) < 0) {
		S4(__lkl__NR_close, sv[0], 0, 0, 0);
		S4(__lkl__NR_close, sv[1], 0, 0, 0);
		CloseHandle(h);
		return -22;
	}
	struct take *t = calloc(1, sizeof *t);
	if (!t) {
		S4(__lkl__NR_close, sv[0], 0, 0, 0);
		S4(__lkl__NR_close, sv[1], 0, 0, 0);
		CloseHandle(h);
		return -12;
	}
	t->pid = s->pid, t->fd = sv[1], t->dev = st.st_dev, t->ino = st.st_ino, t->h = h, t->size = size;
	t->err = -110 /* ETIMEDOUT */, t->refs = 2;
	t->done = CreateEventA(NULL, TRUE, FALSE, NULL);
	EnterCriticalSection(&lock);
	t->next = takes;
	takes = t;
	LeaveCriticalSection(&lock);
	SetEvent(take_wake);
	DWORD w = WaitForSingleObject(t->done, 5000);
	long long err = w == WAIT_OBJECT_0 ? t->err : -110;
	S4(__lkl__NR_close, sv[1], 0, 0, 0);
	if (err < 0) {
		/* 表に入らなかった (h は受け取りのスレッドが閉じる。時間切れで後から入ったものは、sv[0] を閉じるので
		 * POLLHUP で消える) */
		S4(__lkl__NR_close, sv[0], 0, 0, 0);
		take_put(t);
		lkr_log("/dev/dxg: 共有のハンドルを ydkd の表に入れられません (%lld)", err);
		return err;
	}
	take_put(t);
	return sv[0];
}

/* 呼んだプロセスの fd が 1 で返したソケットなら、取り出し (dup が 1) か大きさ (0) を返す */
static long long import(struct server *s, long long fd, int dup)
{
	struct lkl_stat st;
	if (S4(__lkl__NR_newfstatat, fd, (long long)"", (long long)&st, LKL_AT_EMPTY_PATH) < 0)
		return -9; /* EBADF */
	if ((st.st_mode & L_S_IFMT) != L_S_IFSOCK)
		return -22;
	HANDLE out = NULL;
	EnterCriticalSection(&lock);
	struct ent *e = ents;
	while (e && (e->ino != st.st_ino || e->dev != st.st_dev))
		e = e->next;
	BOOL ok = e && (!dup || DuplicateHandle(GetCurrentProcess(), e->h, s->proc, &out, 0, FALSE, DUPLICATE_SAME_ACCESS));
	long long size = e ? (long long)e->size : 0;
	LeaveCriticalSection(&lock);
	if (!e)
		return -22; /* dxgkrnl も共有の fd でなければ EINVAL */
	if (!ok)
		return -12;
	return dup ? (long long)(uintptr_t)out : size;
}

long long dxg_share_request(struct server *s, const long long *a)
{
	InitOnceExecuteOnce(&once, start, NULL, NULL);
	if (a[0] == LKP_DXG_SHARE)
		return share(s, (HANDLE)(uintptr_t)a[1], (unsigned long long)a[2]);
	if (a[0] == LKP_DXG_IMPORT)
		return import(s, a[1], 1);
	if (a[0] == LKP_DXG_SIZE)
		return import(s, a[1], 0);
	return -22;
}
