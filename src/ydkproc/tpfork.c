/*
 * fork の子 (RtlCloneUserProcess) で、Windows の既定のスレッドプール (ntdll の TP_POOL) を使えるようにする。
 *
 * ntdll のプールは I/O 完了ポートと worker factory のハンドルを持つ。fork の子はプールの中身 (私有のメモリ) をそのまま
 * 受け継ぐが、この 2 つのハンドルは継承の印が無いので子に無い。子でプールに仕事を出しても作業スレッドが起きず、仕事は
 * 動かない (exp/clonetp.c)。WARP (d3d10warp.dll) は既定のプールで描くので、fork の子の vkWaitForFences が戻らなかった
 * (internal/vk32.md)。Windows の GPU の DLL を読むのは native_gpu のときだけなので、そのときだけ行う。
 *
 * 親は複製の前に、既定のプール (既定の環境で作った仕事が指すプール) の worker factory を探し、開始の関数と引数などを
 * 問い合わせ、プールの中にある I/O 完了ポートのハンドルを探す。子は複製の直後 (ほかのハンドルを作る前) に、同じ番号に
 * 新しい I/O 完了ポートと worker factory を作る。番号を選んで作る API は無いので、目標の番号が埋まるまで捨て駒 (イベント)
 * を作り、目標の番号の捨て駒を閉じた直後に作る (閉じた番号は次に作るハンドルに使われる)。ローダーのプールなどほかのプールは
 * 作り直さない (全部を作り直すと Waydroid の zygote の子が落ちた)。タイマーと待ち (IRTimer、WaitCompletionPacket) も作り直さない
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "ydkproc.h"

typedef LONG NTSTATUS;
typedef struct {
	USHORT Length, MaximumLength;
	PWSTR Buffer;
} USTR;
typedef struct {
	HANDLE HandleValue;
	ULONG_PTR HandleCount, PointerCount;
	ULONG GrantedAccess, ObjectTypeIndex, HandleAttributes, Reserved;
} HENTRY;
typedef struct {
	ULONG_PTR NumberOfHandles, Reserved;
	HENTRY Handles[1];
} HSNAP;
typedef struct {
	LARGE_INTEGER Timeout, RetryTimeout, IdleTimeout;
	BOOLEAN Paused, TimerSet, QueuedToExWorker, MayCreate, CreateInProgress, InsertedIntoQueue, Shutdown;
	ULONG BindingCount, ThreadMinimum, ThreadMaximum, PendingWorkerCount, WaitingWorkerCount, TotalWorkerCount, ReleaseCount;
	LONGLONG InfiniteWaitGoal;
	PVOID StartRoutine, StartParameter;
	HANDLE ProcessId;
	SIZE_T StackReserve, StackCommit;
	NTSTATUS LastThreadCreationStatus;
} WFINFO; /* WORKER_FACTORY_BASIC_INFORMATION */

typedef NTSTATUS(NTAPI *qip_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *qo_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *qwf_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *cwf_t)(PHANDLE, ACCESS_MASK, PVOID, HANDLE, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T);
typedef NTSTATUS(NTAPI *cic_t)(PHANDLE, ACCESS_MASK, PVOID, ULONG);
typedef NTSTATUS(NTAPI *swf_t)(HANDLE, ULONG, PVOID, ULONG);
static qip_t qip;
static qo_t qo;
static qwf_t qwf;
static cwf_t cwf;
static cic_t cic;
static swf_t swf;

static void *def_pool;             /* 既定のプールの番地 (一度だけ調べる) */
static SRWLOCK snap_lock = SRWLOCK_INIT; /* ハンドルの一覧のバッファ (同時に fork するスレッドの間) */
static ULONG idx_wf = ~0u;         /* TpWorkerFactory の型の番号 (ObjectTypeIndex) */

static int type_is(HANDLE h, const wchar_t *want)
{
	static union {
		USTR name;
		char b[1024];
	} t;
	if (qo(h, 2 /* ObjectTypeInformation */, &t, sizeof t, NULL) < 0)
		return 0;
	size_t n = wcslen(want);
	return t.name.Length == n * 2 && !memcmp(t.name.Buffer, want, n * 2);
}

static int load(void)
{
	if (cwf)
		return 1;
	HMODULE nt = GetModuleHandleA("ntdll.dll");
	qip = (qip_t)GetProcAddress(nt, "NtQueryInformationProcess");
	qo = (qo_t)GetProcAddress(nt, "NtQueryObject");
	qwf = (qwf_t)GetProcAddress(nt, "NtQueryInformationWorkerFactory");
	cic = (cic_t)GetProcAddress(nt, "NtCreateIoCompletion");
	swf = (swf_t)GetProcAddress(nt, "NtSetInformationWorkerFactory");
	cwf = (cwf_t)GetProcAddress(nt, "NtCreateWorkerFactory");
	return qip && qo && qwf && cic && swf && cwf;
}

static void CALLBACK noop(PTP_CALLBACK_INSTANCE i, void *c, PTP_WORK w)
{
	(void)i, (void)c, (void)w;
}

/* Windows の GPU の DLL を読むのは native_gpu のときだけ (ydkd が YDK_NATIVE_GPU で知らせる。dxg.c)。ほかのときは何もしない */
static int native_gpu(void)
{
	static int on = -1;
	if (on < 0) {
		char v[4] = "";
		on = GetEnvironmentVariableA("YDK_NATIVE_GPU", v, sizeof v) == 1 && v[0] == '1';
	}
	return on;
}

static void before(struct tp_fork *t);

/* 親: 複製の前に、既定のプールの worker factory と I/O 完了ポートを調べて t に入れる (t は lk_fork の手元の変数。子にも写る) */
void tp_fork_before(struct tp_fork *t)
{
	memset(t, 0, sizeof *t);
	if (!native_gpu() || !load())
		return;
	AcquireSRWLockExclusive(&snap_lock);
	before(t);
	ReleaseSRWLockExclusive(&snap_lock);
}

static void before(struct tp_fork *t)
{
	static char buf[1 << 18];
	if (qip(GetCurrentProcess(), 51 /* ProcessHandleInformation */, buf, sizeof buf, NULL) < 0)
		return;
	HSNAP *s = (HSNAP *)buf;
	/* worker factory の開始の引数がプールの番地。既定の環境で作った仕事の頭の方に、そのどれかが入っている */
	WFINFO cand[16];
	HANDLE candh[16];
	int nc = 0;
	for (ULONG_PTR i = 0; i < s->NumberOfHandles && nc < 16; i++) {
		HENTRY *e = &s->Handles[i];
		if (idx_wf == ~0u) {
			if (!type_is(e->HandleValue, L"TpWorkerFactory"))
				continue;
			idx_wf = e->ObjectTypeIndex;
		} else if (e->ObjectTypeIndex != idx_wf) {
			continue;
		}
		if (qwf(e->HandleValue, 7 /* WorkerFactoryBasicInformation */, &cand[nc], sizeof cand[nc], NULL) < 0 ||
		    !cand[nc].StartParameter)
			continue;
		candh[nc++] = e->HandleValue;
	}
	if (!nc)
		return;
	if (!def_pool) {
		PTP_WORK w = CreateThreadpoolWork(noop, NULL, NULL);
		for (int k = 0; w && k < 64 && !def_pool; k++)
			for (int c = 0; c < nc && !def_pool; c++)
				if (((void **)w)[k] == cand[c].StartParameter)
					def_pool = cand[c].StartParameter;
		if (w)
			CloseThreadpoolWork(w);
		if (!def_pool)
			return;
	}
	int c = 0;
	while (c < nc && cand[c].StartParameter != def_pool)
		c++;
	if (c == nc)
		return;
	/* プールの頭の方にある I/O 完了ポートのハンドル */
	HANDLE *p = (HANDLE *)def_pool, pool_iocp = NULL;
	for (int k = 0; k < 64 && !pool_iocp; k++) {
		ULONG_PTR v = (ULONG_PTR)p[k];
		if (!v || (v & 3) || v > 0x8000 || (HANDLE)v == candh[c])
			continue;
		for (ULONG_PTR j = 0; j < s->NumberOfHandles; j++)
			if (s->Handles[j].HandleValue == (HANDLE)v) {
				if (type_is((HANDLE)v, L"IoCompletion"))
					pool_iocp = (HANDLE)v;
				break;
			}
	}
	/* 子は目標の番号が埋まるまで捨て駒を作るので、番号の大きいものは作り直さない (8192 個まで) */
	if (!pool_iocp || (ULONG_PTR)candh[c] > 0x8000)
		return;
	t->iocp = pool_iocp;
	t->wf = candh[c];
	t->start = cand[c].StartRoutine;
	t->param = cand[c].StartParameter;
	t->min = cand[c].ThreadMinimum;
	t->max = cand[c].ThreadMaximum;
	t->reserve = cand[c].StackReserve;
	t->commit = cand[c].StackCommit;
}

/* 子: 複製の直後に、同じ番号の I/O 完了ポートと worker factory を作る */
void tp_fork_child(const struct tp_fork *t)
{
	if (!t->wf)
		return;
	HANDLE pool_iocp = t->iocp, pool_wf = t->wf;
	/* 子で既に使われている番号 (複製の途中で ntdll が作ったハンドルなど) なら作り直せない。捨て駒を作る前に見る */
	/* GetHandleInformation は使わない (閉じ込めた ydkproc は厳しいハンドルの確かめが掛かっていて、無効な番号で落ちる) */
	static char buf[1 << 16];
	int used = 0;
	if (qip(GetCurrentProcess(), 51 /* ProcessHandleInformation */, buf, sizeof buf, NULL) >= 0) {
		HSNAP *s = (HSNAP *)buf;
		for (ULONG_PTR i = 0; i < s->NumberOfHandles; i++)
			if (s->Handles[i].HandleValue == pool_iocp || s->Handles[i].HandleValue == pool_wf)
				used = 1;
	}
	if (used) {
		if (lkr_verbose)
			lkr_log("fork: 子の既定のスレッドプールの番号 (%p、%p) は使われているので作り直しません", pool_iocp, pool_wf);
		return;
	}
	/* 目標の 2 つの番号が捨て駒で埋まるまで作る (空きの番号は小さい順に使われるとは限らない) */
	size_t cap = 0x8000 / 4 + 256, n = 0;
	HANDLE *sp = malloc(cap * sizeof *sp);
	if (!sp)
		return;
	HANDLE *slot_iocp = NULL, *slot_wf = NULL;
	while (n < cap && (!slot_iocp || !slot_wf)) {
		HANDLE h = CreateEventA(NULL, FALSE, FALSE, NULL);
		if (!h)
			break;
		sp[n] = h;
		if (h == pool_iocp)
			slot_iocp = &sp[n];
		if (h == pool_wf)
			slot_wf = &sp[n];
		n++;
	}
	/* 目標の番号の捨て駒を閉じてから作る。別の番号に作られたら (ほかの空きが先に使われた)、それを取っておいて作り直す */
	int bad = 0;
	HANDLE extra[64];
	int nx = 0;
	for (int pass = 0; pass < 2 && !bad; pass++) {
		HANDLE want = pass == 0 ? pool_iocp : pool_wf;
		HANDLE *slot = pass == 0 ? slot_iocp : slot_wf;
		if (!slot) {
			bad = 1; /* 子では使われている番号 (複製の途中で ntdll が作ったハンドルなど) */
			break;
		}
		CloseHandle(*slot);
		*slot = NULL;
		for (;;) {
			HANDLE got = NULL;
			NTSTATUS st;
			if (pass == 0)
				st = cic(&got, 0x1f0003 /* IO_COMPLETION_ALL_ACCESS */, NULL, 0);
			else
				st = cwf(&got, 0xf00ff /* WORKER_FACTORY_ALL_ACCESS */, NULL, pool_iocp, GetCurrentProcess(), t->start,
					 t->param, t->max, t->reserve, t->commit);
			if (st < 0 || !got) {
				bad = 1;
				break;
			}
			if (got == want)
				break;
			if (nx == 64) {
				CloseHandle(got);
				bad = 1;
				break;
			}
			extra[nx++] = got;
		}
		if (!bad && pass == 1) {
			ULONG v = t->min;
			swf(want, 4 /* WorkerFactoryThreadMinimum */, &v, sizeof v);
		}
	}
	for (int i = 0; i < nx; i++)
		CloseHandle(extra[i]);
	for (size_t i = 0; i < n; i++)
		if (sp[i])
			CloseHandle(sp[i]);
	free(sp);
	if (bad)
		lkr_log("fork: 子の既定のスレッドプールを作り直せませんでした (Windows のスレッドプールを使う DLL が止まることがあります)");
}
