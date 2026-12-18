/*
 * futex (Phase 2d)。プロセスの中のスレッドどうしだけなので、LKL には渡さずここで処理する。
 *
 * 待っているスレッドの一覧 (番地、ビット集合、起こすイベント) を1つのロックで守る。
 * FUTEX_WAIT は、ロックの中で *uaddr == val を確かめてから一覧に入り、イベントで眠る。
 * FUTEX_WAKE は一覧から番地の合うものを外してイベントを鳴らす (起こした数を返す)。
 * 時間切れは高分解能の待機タイマーで、シグナルは監視スレッドが同じイベントを鳴らして中断する
 * (-ERESTARTSYS。ハンドラを呼ぶなら Linux と同じ規則で EINTR かやり直し)。
 * 対応: WAIT, WAKE, WAIT_BITSET, WAKE_BITSET, REQUEUE, CMP_REQUEUE, WAKE_OP, LOCK_PI(2), UNLOCK_PI,
 * TRYLOCK_PI (優先度の継承はしない)。WAIT_REQUEUE_PI / CMP_REQUEUE_PI は未対応。robust list も扱う。
 */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <x86intrin.h>
#include <lkl.h>
#include "runtime.h"
#include "../lkp.h"

#define EAGAIN_ 11
#define EFAULT_ 14
#define EINVAL_ 22
#define ENOSYS_ 38
#define ETIMEDOUT_ 110
#define ERESTARTSYS_ 512

enum {
	F_WAIT = 0, F_WAKE = 1, F_REQUEUE = 3, F_CMP_REQUEUE = 4, F_WAKE_OP = 5, F_LOCK_PI = 6, F_UNLOCK_PI = 7,
	F_TRYLOCK_PI = 8, F_WAIT_BITSET = 9, F_WAKE_BITSET = 10, F_LOCK_PI2 = 13,
};
#define F_PRIVATE 128
#define F_CLOCK_REALTIME 256

/*
 * 待っているものの種類 (kind): K_PRIV (FUTEX_PRIVATE_FLAG で待った) と K_PI (FUTEX_LOCK_PI で待った)。
 * Linux と同じく、private と shared は同じ番地でも別の鍵 (起こし合わない)。PI の待ちがいる番地への
 * 普通の WAKE / WAIT と、普通の待ちがいる番地への LOCK_PI は EINVAL
 */
#define K_PRIV 1
#define K_PI 2

struct waiter {
	struct waiter *next;
	u64 addr;
	u32 bitset;
	int woken;
	int kind;
	struct lthread *t;
	int sleeping; /* イベントで眠る前に立てる。立っていなければ起こす側は SetEvent を省く (wait の回りの間) */
};

/*
 * FUTEX_WAIT で眠る前に回る長さ (TSC のサイクル。既定 20000 は 3GHz で約 6.7µs)。2 つのスレッドが交互に起こし合う形
 * (条件変数、Go のランタイムの M の停止と再開) では、相手がすぐ起こすので眠らずに済む (眠るとイベントの待ちと起こしで
 * 数 µs)。環境変数 YDK_FUTEX_SPIN で変えられる (0 で回らない。sys_init が読む)
 */
u64 lkr_futex_spin = 20000;

static SRWLOCK lock = SRWLOCK_INIT;
static struct waiter *waiters;

/* 番地 addr の、private かどうかが kind と同じ待ちのうち、PI かどうかが違うものがあるか */
static int kind_conflict_locked(u64 addr, int kind)
{
	for (struct waiter *w = waiters; w; w = w->next)
		if (w->addr == addr && (w->kind & K_PRIV) == (kind & K_PRIV) && (w->kind & K_PI) != (kind & K_PI))
			return 1;
	return 0;
}

/* --- 起こす ------------------------------------------------------------------ */
/* n 個起こす。min1 なら n が 0 以下でも1つ (Linux の FUTEX_WAKE と WAKE_OP は「起こしてから数を比べる」) */
static int wake_locked(u64 addr, int n, u32 bitset, int kind, int min1)
{
	if (kind_conflict_locked(addr, kind))
		return -EINVAL_;
	int got = 0;
	if (n <= 0 && !min1)
		return 0;
	for (struct waiter **p = &waiters; *p;) {
		struct waiter *w = *p;
		if (w->addr == addr && w->kind == kind && (w->bitset & bitset)) {
			*p = w->next;
			/* 待つ側はまだ回っていれば woken を見て眠らない。sleeping を立ててから woken を見直すので、どちらかが
			 * 相手の書き込みを見る (w は待つ側のスタックにあるが、待つ側は戻る前に lock を取るので、ここでは有効) */
			__atomic_store_n(&w->woken, 1, __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST)) {
				SetEvent(w->t->futex_evt);
				lk_thread_poke(w->t->rpc); /* 起きたスレッドの次の syscall に備えて ydkd のサーバーも起こす */
			}
			if (++got >= n)
				break;
		} else {
			p = &w->next;
		}
	}
	return got;
}

/* shared の FUTEX_WAKE (clear_child_tid、robust list。Linux もこれらは shared で起こす) */
int futex_wake(u64 addr, int n, u32 bitset)
{
	AcquireSRWLockExclusive(&lock);
	int r = wake_locked(addr, n, bitset, 0, 0);
	ReleaseSRWLockExclusive(&lock);
	return r;
}

static int wake_kind(u64 addr, int n, u32 bitset, int kind)
{
	AcquireSRWLockExclusive(&lock);
	int r = wake_locked(addr, n, bitset, kind, 1);
	ReleaseSRWLockExclusive(&lock);
	return r;
}

/* addr1 で待っているものを n 個起こし、続く m 個を addr2 の待ちに移す。起こした数 + 移した数 */
static int requeue(u64 addr1, u64 addr2, int n, int m, int cmp, u32 val3, int kind)
{
	AcquireSRWLockExclusive(&lock);
	if (cmp && __atomic_load_n((u32 *)addr1, __ATOMIC_SEQ_CST) != val3) {
		ReleaseSRWLockExclusive(&lock);
		return -EAGAIN_;
	}
	int woken = wake_locked(addr1, n, ~0u, kind, 0), moved = 0;
	if (woken < 0) {
		ReleaseSRWLockExclusive(&lock);
		return woken;
	}
	for (struct waiter *w = waiters; w && moved < m; w = w->next)
		if (w->addr == addr1 && w->kind == kind) {
			w->addr = addr2;
			moved++;
		}
	ReleaseSRWLockExclusive(&lock);
	return woken + moved;
}

/* FUTEX_WAKE_OP: *addr2 を op で書き換え、addr1 を n 個起こし、古い値が条件を満たせば addr2 も m 個。
 * oparg と cmparg は 12 ビットの符号付きで、比べるのも符号付き (Linux 4.x から) */
static int wake_op(u64 addr1, u64 addr2, int n, int m, u32 op, int wkind)
{
	u32 kind = (op >> 28) & 0xf, cmp = (op >> 24) & 0xf;
	int oparg = ((int)(op << 8)) >> 20, cmparg = ((int)(op << 20)) >> 20;
	if (kind & 8) { /* FUTEX_OP_OPARG_SHIFT */
		oparg = (int)(1u << (oparg & 31));
		kind &= 7;
	}
	int *p = (int *)addr2, old, new;
	do {
		old = __atomic_load_n(p, __ATOMIC_SEQ_CST);
		switch (kind) {
		case 0: new = oparg; break;         /* SET */
		case 1: new = (int)((u32)old + (u32)oparg); break; /* ADD */
		case 2: new = old | oparg; break;   /* OR */
		case 3: new = old & ~oparg; break;  /* ANDN */
		case 4: new = old ^ oparg; break;   /* XOR */
		default: return -ENOSYS_;
		}
	} while (!__atomic_compare_exchange_n(p, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
	int cond;
	switch (cmp) {
	case 0: cond = old == cmparg; break;
	case 1: cond = old != cmparg; break;
	case 2: cond = old < cmparg; break;
	case 3: cond = old <= cmparg; break;
	case 4: cond = old > cmparg; break;
	case 5: cond = old >= cmparg; break;
	default: return -ENOSYS_;
	}
	AcquireSRWLockExclusive(&lock);
	int r = wake_locked(addr1, n, ~0u, wkind, 1);
	if (r >= 0 && cond) {
		int r2 = wake_locked(addr2, m, ~0u, wkind, 1);
		r = r2 < 0 ? r2 : r + r2;
	}
	ReleaseSRWLockExclusive(&lock);
	return r;
}

/* --- 待つ ------------------------------------------------------------------- */
static int thread_objects(struct lthread *t)
{
	if (!t->futex_evt)
		t->futex_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!t->futex_timer)
		t->futex_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
							TIMER_ALL_ACCESS);
	return t->futex_evt && t->futex_timer ? 0 : -1;
}

/* 時間切れまでの長さ (100ns 単位、負なら無期限) */
static i64 timeout_100ns(const i64 *ts, int absolute, int clk)
{
	if (!ts)
		return -1;
	/* ns にすると i64 を越える遠い先は無期限 (Mesa の WSI は無期限の待ちを約 584 年先の絶対時刻にする。
	 * 掛け算があふれて負になり、すぐ時間切れになっていた) */
	if (ts[0] > INT64_MAX / 1000000000ll - 1)
		return -1;
	i64 ns = ts[0] * 1000000000ll + ts[1];
	if (absolute) {
		struct lkl_timespec now;
		if (LK2(__lkl__NR_clock_gettime, clk, &now) < 0)
			return -1;
		ns -= (i64)now.tv_sec * 1000000000ll + now.tv_nsec;
	}
	if (ns < 0)
		ns = 0;
	return ns / 100;
}

static i64 wait(u64 addr, u32 val, const i64 *ts, int absolute, int clk, u32 bitset, int kind)
{
	struct lthread *t = lkr_cur;
	if (thread_objects(t) < 0)
		return -EAGAIN_;
	i64 left = timeout_100ns(ts, absolute, clk);
	struct waiter w = {.addr = addr, .bitset = bitset, .kind = kind, .t = t};

	AcquireSRWLockExclusive(&lock);
	if (kind_conflict_locked(addr, kind)) {
		ReleaseSRWLockExclusive(&lock);
		return -EINVAL_;
	}
	if (__atomic_load_n((u32 *)addr, __ATOMIC_SEQ_CST) != val) {
		ReleaseSRWLockExclusive(&lock);
		return -EAGAIN_;
	}
	w.next = waiters;
	waiters = &w;
	ReleaseSRWLockExclusive(&lock);

	i64 ret = 0;
	/* 眠る前に少し回る (時間切れが 0 のときは回らない)。起こされたら眠らずに終わる */
	if (left != 0 && lkr_futex_spin) {
		/* 初めの約 1µs は _mm_pause を挟まない (src/lkp.h の LKP_SPIN_TIGHT) */
		u64 t0 = __rdtsc(), dt;
		while (!__atomic_load_n(&w.woken, __ATOMIC_ACQUIRE) && (dt = __rdtsc() - t0) < lkr_futex_spin)
			if (dt > LKP_SPIN_TIGHT)
				_mm_pause();
	}
	__atomic_store_n(&w.sleeping, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&w.woken, __ATOMIC_SEQ_CST))
		goto done;
	HANDLE hs[2] = {t->futex_evt, t->futex_timer};
	if (left >= 0) {
		LARGE_INTEGER due;
		due.QuadPart = -(left ? left : 1);
		SetWaitableTimer(t->futex_timer, &due, 0, NULL, NULL, FALSE);
	}
	for (;;) {
		/* 監視スレッドは、シグナルが届いて in_futex が立っていれば futex_evt を鳴らす */
		__atomic_store_n(&t->in_futex, 1, __ATOMIC_SEQ_CST);
		if (sig_actionable()) {
			ret = -ERESTARTSYS_;
			break;
		}
		lk_native_wait(1);
		DWORD r = WaitForMultipleObjects(left >= 0 ? 2 : 1, hs, FALSE, INFINITE);
		lk_native_wait(0);
		__atomic_store_n(&t->in_futex, 0, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&w.woken, __ATOMIC_SEQ_CST))
			break; /* 起こされた (一覧からは外されている) */
		if (r == WAIT_OBJECT_0 + 1) {
			ret = -ETIMEDOUT_;
			break;
		}
		if (r != WAIT_OBJECT_0) {
			ret = -EAGAIN_;
			break;
		}
		/* シグナルか、起こされた直後に別の理由で鳴ったか。起こされていなければ待ち直す */
	}
	__atomic_store_n(&t->in_futex, 0, __ATOMIC_SEQ_CST);
	if (left >= 0)
		CancelWaitableTimer(t->futex_timer);
done:
	AcquireSRWLockExclusive(&lock);
	if (w.woken) {
		ret = 0; /* 外す前に起こされていた */
	} else {
		for (struct waiter **p = &waiters; *p; p = &(*p)->next)
			if (*p == &w) {
				*p = w.next;
				break;
			}
	}
	ReleaseSRWLockExclusive(&lock);
	return ret;
}

/* --- PI (優先度継承) の futex -------------------------------------------------- */
/*
 * FUTEX_LOCK_PI / UNLOCK_PI / TRYLOCK_PI (glibc の PTHREAD_PRIO_INHERIT のミューテックス)。値は持ち主の tid
 * と FUTEX_WAITERS (待つものがいる)。優先度の継承はしない (Windows のスレッドの優先度は変えない)。
 * 外すときは持ち主を 0 にして1つ起こし、起きたものが取り直す (Linux は待っているものに直接渡す)。
 * 取ったときに、まだ待っているものがいれば FUTEX_WAITERS を立てておく (次の外しがここに来るように)
 */
#define FX_WAITERS 0x80000000u
#define FX_OWNER_DIED 0x40000000u
#define FX_TID_MASK 0x3fffffffu
#define EDEADLK_ 35
#define EPERM_ 1
#define EINTR_ 4

static int has_waiters_locked(u64 addr)
{
	for (struct waiter *w = waiters; w; w = w->next)
		if (w->addr == addr)
			return 1;
	return 0;
}

/* 空いていれば取る (ロックの中で)。1 取った、0 取れない */
static int pi_take_locked(u32 *p, u32 tid)
{
	u32 v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
	if (v & FX_TID_MASK)
		return 0;
	u32 nv = tid | (v & FX_OWNER_DIED) | (has_waiters_locked((u64)p) ? FX_WAITERS : 0);
	return __atomic_compare_exchange_n(p, &v, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static i64 lock_pi(u64 addr, const i64 *ts, int try, int kind)
{
	u32 *p = (u32 *)addr, tid = (u32)lkr_cur->tid;
	for (;;) {
		AcquireSRWLockExclusive(&lock);
		if (kind_conflict_locked(addr, kind)) {
			ReleaseSRWLockExclusive(&lock);
			return -EINVAL_;
		}
		int got = pi_take_locked(p, tid);
		ReleaseSRWLockExclusive(&lock);
		if (got)
			return 0;
		u32 v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
		if ((v & FX_TID_MASK) == tid)
			return -EDEADLK_;
		if (!(v & FX_TID_MASK))
			continue;
		if (try)
			return -EAGAIN_;
		/* 待つものがいる印を立ててから待つ (持ち主の外しがここに来る) */
		if (!(v & FX_WAITERS) && !__atomic_compare_exchange_n(p, &v, v | FX_WAITERS, 0, __ATOMIC_SEQ_CST,
								     __ATOMIC_SEQ_CST))
			continue;
		/* 時間切れは CLOCK_REALTIME の絶対時刻 */
		i64 r = wait(addr, v | FX_WAITERS, ts, 1, 0, ~0u, kind);
		if (r == -ETIMEDOUT_ || r == -ERESTARTSYS_)
			return r == -ERESTARTSYS_ ? -EINTR_ : r;
		/* 起こされた、値が変わった: 取り直す */
	}
}

static i64 unlock_pi(u64 addr, int kind)
{
	u32 *p = (u32 *)addr, tid = (u32)lkr_cur->tid;
	AcquireSRWLockExclusive(&lock);
	if (kind_conflict_locked(addr, kind)) {
		ReleaseSRWLockExclusive(&lock);
		return -EINVAL_;
	}
	u32 v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
	if ((v & FX_TID_MASK) != tid) {
		ReleaseSRWLockExclusive(&lock);
		return -EPERM_;
	}
	__atomic_store_n(p, 0, __ATOMIC_SEQ_CST);
	wake_locked(addr, 1, ~0u, kind, 1);
	ReleaseSRWLockExclusive(&lock);
	return 0;
}

/* --- robust list ------------------------------------------------------------- */
/*
 * set_robust_list で登録した一覧 (glibc の robust ミューテックス) を、スレッドが終わるときにたどり、持っていた
 * futex に FUTEX_OWNER_DIED を立てて待っているものを1つ起こす (Linux の exit_robust_list と同じ)
 */
/* ydkd に終わらされる前 (futex_robust_kill) の集め先。NULL ならその場で起こす (スレッドとプロセスの終わり) */
struct robust_kill {
	u64 (*wake)[2];
	int n, max;
};

static void robust_one(u64 uaddr, u32 tid, struct robust_kill *k)
{
	u32 v;
	if (uaddr & 3 || uc_copy(&v, (void *)uaddr, 4) < 0)
		return;
	for (;;) {
		if ((v & FX_TID_MASK) != tid)
			return;
		u32 nv = (v & FX_WAITERS) | FX_OWNER_DIED;
		if (__atomic_compare_exchange_n((u32 *)uaddr, &v, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			break;
	}
	if (!(v & FX_WAITERS))
		return;
	u64 gid, off;
	if (k) {
		/* ほかのスレッドは止めてあり、写像の表のロックを持ったまま止まったかもしれないので、待ちすぎない */
		if (k->n < k->max && shm_lookup_try(uaddr, &gid, &off, 20) == 1) {
			k->wake[k->n][0] = gid;
			k->wake[k->n][1] = off;
			k->n++;
		}
		return;
	}
	if (shm_lookup(uaddr, &gid, &off))
		lk_futex_shared(LK_FX_WAKE, gid, off, ~0u, 1);
	else
		futex_wake(uaddr, 1, ~0u);
}

static void robust_walk(struct lthread *t, struct robust_kill *k)
{
	u64 head = t->robust_head;
	if (!head)
		return;
	t->robust_head = 0;
	u32 tid = (u32)t->tid;
	if (lkr_ia32) {
		/* i386: struct robust_list_head は 4 バイトのポインタと long (Linux の compat_exit_robust_list) */
		struct {
			u32 next;
			int32_t off;
			u32 pending;
		} h;
		if (uc_copy(&h, (void *)head, sizeof h) < 0)
			return;
		u32 e = h.next;
		for (int n = 0; e && e != (u32)head && n < 2048; n++) {
			u32 next = 0;
			if (uc_copy(&next, (void *)(uintptr_t)(e & ~1u), 4) < 0)
				break;
			if ((e & ~1u) != h.pending)
				robust_one((u32)((e & ~1u) + (u32)h.off), tid, k);
			e = next;
		}
		if (h.pending)
			robust_one((u32)((h.pending & ~1u) + (u32)h.off), tid, k);
		return;
	}
	struct {
		u64 next;
		i64 off;
		u64 pending;
	} h;
	if (uc_copy(&h, (void *)head, sizeof h) < 0)
		return;
	u64 e = h.next;
	for (int n = 0; e && e != head && n < 2048; n++) {
		u64 next = 0;
		if (uc_copy(&next, (void *)(e & ~1ull), 8) < 0)
			break;
		if ((e & ~1ull) != h.pending)
			robust_one((e & ~1ull) + h.off, tid, k);
		e = next;
	}
	if (h.pending)
		robust_one((h.pending & ~1ull) + h.off, tid, k);
}

void futex_robust_exit(struct lthread *t)
{
	robust_walk(t, NULL);
}

void futex_robust_kill(struct lthread *t, u64 (*wake)[2], int *n, int max)
{
	struct robust_kill k = {wake, *n, max};
	robust_walk(t, &k);
	*n = k.n;
}

/* --- プロセスをまたぐもの (共有の写像の上。Phase 3) -------------------------------- */
/*
 * 鍵は (区画の番号, 区画の中の位置) で、待ち行列は ydkd が持つ。Linux と同じく「並んでから値を
 * 確かめる」: 並んだ後に値が変わっていれば取り消して EAGAIN、変わっていなければ起こされるまで待つ。
 * 並んでから待つまでの間に起こされた分は、待つ要求がすぐ戻る
 */
static i64 shared_call(u32 op, u64 addr, u64 gid, u64 off, u32 val, const i64 *a, int clk_real)
{
	switch (op) {
	case F_WAIT:
	case F_WAIT_BITSET: {
		u32 bitset = op == F_WAIT ? ~0u : (u32)a[5];
		if (!bitset)
			return -EINVAL_;
		i64 left = op == F_WAIT ? timeout_100ns((const i64 *)a[3], 0, 0)
					: timeout_100ns((const i64 *)a[3], 1, clk_real ? 0 : 1);
		i64 r = lk_futex_shared(LK_FX_QUEUE, gid, off, bitset, 0);
		if (r < 0)
			return r;
		if (__atomic_load_n((u32 *)addr, __ATOMIC_SEQ_CST) != val) {
			lk_futex_shared(LK_FX_UNQUEUE, gid, off, 0, 0);
			return -EAGAIN_;
		}
		return lk_futex_shared(LK_FX_WAIT, gid, off, 0, left);
	}
	case F_WAKE:
		return lk_futex_shared(LK_FX_WAKE, gid, off, ~0u, (int)val);
	case F_WAKE_BITSET:
		if (!(u32)a[5])
			return -EINVAL_;
		return lk_futex_shared(LK_FX_WAKE, gid, off, (u32)a[5], (int)val);
	}
	static int warned;
	if (!warned++)
		lkr_log("共有メモリの上の futex (op %u) には対応していません", op);
	return -ENOSYS_;
}

/* --- 入口 ------------------------------------------------------------------- */
i64 futex_call(const i64 *a)
{
	u64 addr = (u64)a[0];
	int private = ((u32)a[1] & F_PRIVATE) != 0;
	u32 op = (u32)a[1] & ~(u32)F_PRIVATE;
	int clk_real = op & F_CLOCK_REALTIME;
	op &= ~(u32)F_CLOCK_REALTIME;
	u32 val = (u32)a[2];
	if (addr & 3)
		return -EINVAL_;
	/*
	 * Linux は時間切れと値を get_user で読み、読めなければ EFAULT (ここで直に読むと SIGSEGV になる。LTP の
	 * futex_wait06)。shared の futex は鍵を作るのにページを引くので、起こすだけでも番地が読めなければ EFAULT
	 * (futex_wake05)。private の WAKE・WAKE_OP・REQUEUE (CMP でない) は addr1 を読まない (gVisor の
	 * WakeOp0Set などは addr1 に NULL を渡す)。private の REQUEUE の移し先も読まない。WAKE_OP は addr2 を書き換える
	 */
	i64 b[6], ts[2];
	memcpy(b, a, sizeof b);
	u32 tmp;
	int has_to = op == F_WAIT || op == F_WAIT_BITSET || op == F_LOCK_PI || op == F_LOCK_PI2;
	if (has_to && b[3]) {
		if (uc_copy(ts, (const void *)b[3], sizeof ts) < 0)
			return -EFAULT_;
		b[3] = (i64)ts;
	}
	int known = op <= F_LOCK_PI2 && op != 2 /* FUTEX_FD */ && op != 11 && op != 12 /* REQUEUE_PI */;
	int noread = private && (op == F_WAKE || op == F_WAKE_BITSET || op == F_WAKE_OP || op == F_REQUEUE);
	if (known && !noread && uc_copy(&tmp, (const void *)addr, 4) < 0)
		return -EFAULT_;
	if ((op == F_WAKE_OP || (!private && (op == F_REQUEUE || op == F_CMP_REQUEUE))) &&
	    ((b[4] & 3) || uc_copy(&tmp, (const void *)b[4], 4) < 0))
		return (b[4] & 3) ? -EINVAL_ : -EFAULT_;
	a = b;
	u64 gid, off;
	if (!private && shm_lookup(addr, &gid, &off))
		return shared_call(op, addr, gid, off, val, a, clk_real);
	int kind = private ? K_PRIV : 0;
	switch (op) {
	case F_WAIT:
		return wait(addr, val, (const i64 *)a[3], 0, 0, ~0u, kind);
	case F_WAIT_BITSET:
		if (!(u32)a[5])
			return -EINVAL_;
		return wait(addr, val, (const i64 *)a[3], 1, clk_real ? 0 : 1, (u32)a[5], kind);
	case F_WAKE:
		return wake_kind(addr, (int)val, ~0u, kind);
	case F_WAKE_BITSET:
		if (!(u32)a[5])
			return -EINVAL_;
		return wake_kind(addr, (int)val, (u32)a[5], kind);
	case F_REQUEUE:
		return requeue(addr, (u64)a[4], (int)val, (int)a[3], 0, 0, kind);
	case F_CMP_REQUEUE:
		return requeue(addr, (u64)a[4], (int)val, (int)a[3], 1, (u32)a[5], kind);
	case F_WAKE_OP:
		return wake_op(addr, (u64)a[4], (int)val, (int)a[3], (u32)a[5], kind);
	case F_LOCK_PI:
	case F_LOCK_PI2:
		return lock_pi(addr, (const i64 *)a[3], 0, kind | K_PI);
	case F_TRYLOCK_PI:
		return lock_pi(addr, NULL, 1, kind | K_PI);
	case F_UNLOCK_PI:
		return unlock_pi(addr, kind | K_PI);
	}
	static u8 seen[16];
	if (op < 16 && !seen[op]) {
		seen[op] = 1;
		lkr_log("未対応の futex (op %u)", op);
	}
	return -ENOSYS_;
}

void futex_thread_cleanup(struct lthread *t)
{
	if (t->futex_evt)
		CloseHandle(t->futex_evt);
	if (t->futex_timer)
		CloseHandle(t->futex_timer);
	t->futex_evt = t->futex_timer = NULL;
}

void futex_after_fork(void)
{
	/* 待っていたのはほかのスレッド (子には無い)。ハンドルも親のものなので作り直す */
	waiters = NULL;
	InitializeSRWLock(&lock);
	struct lthread *t = lkr_cur;
	t->futex_evt = t->futex_timer = NULL;
	t->in_futex = 0;
}
