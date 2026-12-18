/*
 * スレッド (Phase 2d)。
 *
 * Linux のスレッド1つを Windows のスレッド1つで動かす。スレッドごとの状態は struct lthread
 * (runtime.h) にまとめ、lkr_cur で指す。通信路 (ydkproc ではスロット) もスレッドごとに1つで、
 * lk_thread_* (rpc.c) で作る。
 *
 * - clone(CLONE_THREAD): ydkd にスレッドのタスクとスロットを作らせ、Windows のスレッドを作る。
 *   子は親の CONTEXT (int3 の経路で処理中の syscall のもの) を rsp = 新しいスタック、rax = 0 にして
 *   RtlRestoreContext で始める。clone は速い経路に載せていない (CONTEXT が要るため)
 * - exit: スレッドを終える。LKL のタスクを exit で終え、clear_child_tid に 0 を書いて futex で起こし、
 *   Windows のスレッドを終える。最後のスレッドなら exit_group (lk_exit) にする
 *   (Linux では最後のスレッドの exit でプロセスが終わる)。glibc は tid が 0 になるとそのスレッドの
 *   スタックを次の pthread_create に使い回すので、終了処理は struct lthread の中のスタックで行い、
 *   0 を書くのは最後にする。struct lthread はスレッドが終わった後で (次の clone のときに) 解放する
 * - fork: 呼んだスレッドだけが子に残る (RtlCloneUserProcess も呼んだスレッドだけを複製する)。
 *   ほかのスレッドの通信路を外し、監視スレッドを作り直す
 */
#include <windows.h>
#include <malloc.h>
#include <x86intrin.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"
#include "../lkp.h"
#include "../tt.h"

#define EINVAL_ 22
#define EAGAIN_ 11

#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

__thread struct lthread *lkr_cur;

static SRWLOCK list_lock = SRWLOCK_INIT;
/*
 * 終わるスレッドはスロットを閉じて (lk_thread_exit) から一覧を外れる。その間に fork すると、子の thread_after_fork が
 * 閉じたハンドル (子には受け継がれていない) と解放した rpc に触る。AppContainer の fork の子は厳しいハンドルの
 * 確かめで落ちる (ydkd の sandbox.c) ので、終わるスレッドが共有で、fork が排他で持つ
 */
static SRWLOCK exit_fork_lock = SRWLOCK_INIT;
static struct lthread *threads;
static struct lthread *vkids;    /* 動いている vfork の子 (vnext でつなぐ。list_lock の下) */
static struct lthread *dead;     /* 終わったスレッド (Windows のスレッドが終わってから解放する) */
static volatile LONG nthreads;
static struct lthread *leader;
static volatile int leader_exited;

/*
 * 終わったスレッドの lthread を LT_KEEP 個まで取っておき、次のスレッドに使い回す。lthread は exit_stack を含めて約 87KB
 * あり、毎回 _aligned_malloc と _aligned_free をすると、ヒープが解放した塊のページを返し、次の確保の memset がページを
 * 1 枚ずつ触り直していた (pthread の create + join の 1 周の中で中央値 38µs)
 */
#define LT_KEEP 16
static struct lthread *lt_pool;
static int lt_n;
static SRWLOCK lt_lock = SRWLOCK_INIT;

static void thread_free(struct lthread *t)
{
	if (!t)
		return;
	kstack_free(t);
	AcquireSRWLockExclusive(&lt_lock);
	if (lt_n < LT_KEEP) {
		t->next = lt_pool;
		lt_pool = t;
		lt_n++;
		t = NULL;
	}
	ReleaseSRWLockExclusive(&lt_lock);
	_aligned_free(t);
}

/* 終わったスレッドのうち、Windows のスレッドが終わったか、使い回すために exit_stack を離れたものを解放する */
static void reap(void)
{
	AcquireSRWLockExclusive(&list_lock);
	for (struct lthread **p = &dead; *p;) {
		struct lthread *t = *p;
		if (__atomic_load_n(&t->released, __ATOMIC_ACQUIRE) || WaitForSingleObject(t->handle, 0) == WAIT_OBJECT_0) {
			*p = t->next;
			CloseHandle(t->handle);
			thread_free(t);
		} else {
			p = &t->next;
		}
	}
	ReleaseSRWLockExclusive(&list_lock);
}

/* kstack: 使い回す処理用のスタック (NULL なら作る) */
static struct lthread *thread_alloc_ks(u8 *kstack)
{
	AcquireSRWLockExclusive(&lt_lock);
	struct lthread *t = lt_pool;
	if (t) {
		lt_pool = t->next;
		lt_n--;
	}
	ReleaseSRWLockExclusive(&lt_lock);
	if (!t)
		t = _aligned_malloc(sizeof *t, 64);
	if (!t)
		return NULL;
	/* exit_stack (最後のメンバー。スタックなので中身は要らない) の手前までを 0 にする */
	memset(t, 0, offsetof(struct lthread, exit_stack));
	t->altstack.flags = 2; /* SS_DISABLE */
	t->kstack = kstack;
	if (!kstack && kstack_alloc(t) < 0) {
		_aligned_free(t);
		return NULL;
	}
	return t;
}

static struct lthread *thread_alloc(void)
{
	return thread_alloc_ks(NULL);
}

static inline u64 ft_100(FILETIME f)
{
	return ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

int thread_times(struct lthread *t, HANDLE h, u64 *k, u64 *u)
{
	FILETIME c, e, kf, uf;
	if (!GetThreadTimes(h, &c, &e, &kf, &uf))
		return 0;
	u64 kk = ft_100(kf), uu = ft_100(uf);
	*k = t && kk > t->base_k ? kk - t->base_k : t ? 0 : kk;
	*u = t && uu > t->base_u ? uu - t->base_u : t ? 0 : uu;
	return 1;
}

static void thread_link(struct lthread *t)
{
	AcquireSRWLockExclusive(&list_lock);
	/* seccomp のフィルタは一覧に入るのと同じロックの下で受け継ぐ (ほかのスレッドの TSYNC が、一覧に無い間に入れたものを
	 * 取りこぼさないように) */
	if (lkr_cur && lkr_cur != t)
		sc_inherit(t, lkr_cur);
	t->next = threads;
	threads = t;
	ReleaseSRWLockExclusive(&list_lock);
}

void thread_list_lock(int lock)
{
	if (lock)
		AcquireSRWLockExclusive(&list_lock);
	else
		ReleaseSRWLockExclusive(&list_lock);
}

struct lthread *thread_list_first(void)
{
	return threads;
}

int thread_count(void)
{
	return (int)nthreads;
}

static void thread_unlink(struct lthread *t)
{
	AcquireSRWLockExclusive(&list_lock);
	for (struct lthread **p = &threads; *p; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			break;
		}
	ReleaseSRWLockExclusive(&list_lock);
}

void thread_init_main(void *rpc)
{
	struct lthread *t = thread_alloc();
	t->rpc = rpc;
	lkr_cur = t;
	kstack_enter(t);
	lk_thread_attach(rpc);
	lk_thread_owner();
	t->tid = (long)LK1(__lkl__NR_gettid, 0);
	t->sig_evt = lk_thread_sigevent(rpc);
	sc_inherit(t, NULL); /* execve の前のプログラムの seccomp のフィルタ */
	leader = t;
	nthreads = 1;
	thread_link(t);
	sig_monitor_start(t);
}

int thread_leader_exited(void)
{
	return leader_exited;
}

/* --- clone ------------------------------------------------------------------ */
struct clone_start {
	CONTEXT ctx;       /* 先頭 (16 バイト境界) */
	struct lthread *t;
	u64 tls, ctid;
	u64 gs; /* %gs のベース (Linux の copy_thread と同じく親のものを受け継ぐ。gs.c) */
	int settls;
	int clear_sighand; /* vfork の子: 始める前にハンドラを既定に戻す (clone3 の CLONE_CLEAR_SIGHAND) */
	u32 gs32;          /* i386: 子の %gs のベース (gs32.c の TLS の枠に入れる) */
};

/*
 * Windows はこのスレッドのスタックを TEB の StackBase / StackLimit で知る。Linux のスタック
 * (glibc が mmap したもの) に移るので、その範囲に合わせておく (例外の処理がこのスタックで動く)
 */
static void set_stack_bounds(u64 sp)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)(sp - 1), &mi, sizeof mi) || mi.State == MEM_FREE)
		return;
	u8 *base = mi.AllocationBase, *end = (u8 *)mi.BaseAddress + mi.RegionSize;
	while (VirtualQuery(end, &mi, sizeof mi) && mi.AllocationBase == base && mi.State != MEM_FREE)
		end = (u8 *)mi.BaseAddress + mi.RegionSize;
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib)); /* NtCurrentTeb() (ヘッダのものは配列境界の警告が出る) */
	tib->StackBase = end;
	tib->StackLimit = base;
}

/*
 * Windows のスレッドの使い回し。Linux のスレッドが終わったら Windows のスレッドは終わらせず、exit_stack から Windows の
 * スタックに戻って WORKER_MAX 個まで眠り、次の clone の Linux のスレッドを動かす (Windows のスレッドを作って終わらせるだけで
 * 50µs ほどかかっていた)。同じプロセスの中のことなので守りの境界は変わらない。使い回すときに戻すもの: TEB のスタックの範囲、
 * FS base と処理用のスタックの TLS (trap_reset_thread)、GS (clone_body が必ず入れ直す)、親和性と優先度、CPU 時間の起点
 * (thread_times が引く)。処理用のスタックは次の Linux のスレッドに渡す。fork の子には眠っているものは無い
 */
#define WORKER_MAX 16
/* 眠る前に次の clone を回って待つ長さ (TSC のサイクル。3GHz で約 100µs。ydkd の SPOOL_SPIN と同じ考え。眠っていると、起こして動き出すまで 4µs ほど) */
#define WORKER_SPIN 300000ull
struct worker {
	struct worker *next;
	DWORD tid;               /* Windows のスレッドの id (vfork の子を動かすとき ydkd に知らせる) */
	HANDLE go;               /* cs が決まった (眠っているときだけ鳴らす) */
	struct clone_start *volatile cs;
	volatile LONG sleeping;  /* go で眠っている (thread_clone が見る) */
	u64 stack_top;           /* Windows のスタックの、眠るときに戻る所 */
	void *teb_base, *teb_limit; /* Windows のスタックの範囲 (TEB の StackBase / StackLimit) */
	u64 teb_dealloc;            /* TEB の DeallocationStack (mem_stack_lazy が Linux のスタックに書き換える) */
	struct lthread *done;    /* 終わった Linux のスレッド (Windows のスタックに戻ってから released にする) */
	u8 *kstack;              /* 次の Linux のスレッドに渡す処理用のスタック */
};
static __thread struct worker *cur_worker;
static struct worker *wk_idle;
static int wk_n;
static SRWLOCK wk_lock = SRWLOCK_INIT;

static void __attribute__((noreturn)) clone_body(struct clone_start *cs);
LONG lkr_call_on_stack(void *arg, LONG (*fn)(void *), u64 sp); /* trap.c */

/* Windows のスタックに戻る前に、TEB のスタックの範囲 (StackBase、StackLimit、DeallocationStack) を Windows のスタックの
 * ものに戻す。Windows のスタックは予約だけで、カーネルがガードページで伸ばすには範囲が合っている必要がある */
static void teb_to_worker(struct worker *w)
{
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib));
	tib->StackBase = w->teb_base;
	tib->StackLimit = w->teb_limit;
	*(u64 *)((u8 *)tib + 0x1478) = w->teb_dealloc;
}

static DWORD WINAPI clone_thread(void *arg)
{
	struct worker *w = calloc(1, sizeof *w);
	if (w && (w->go = CreateEventA(NULL, FALSE, FALSE, NULL))) {
		NT_TIB *tib;
		__asm__("mov %%gs:0x30, %0" : "=r"(tib));
		w->teb_base = tib->StackBase;
		w->teb_limit = tib->StackLimit;
		w->teb_dealloc = *(u64 *)((u8 *)tib + 0x1478);
		w->stack_top = ((u64)__builtin_frame_address(0) - 4096) & ~15ull;
		w->tid = GetCurrentThreadId();
		cur_worker = w;
	} else {
		free(w);
	}
	clone_body(arg);
}

/* 終わった Linux のスレッド w->done から離れ、眠って次の clone を待つ (Windows のスタックの上で動く) */
static LONG worker_park(void *arg)
{
	struct worker *w = arg;
	TT(47);
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib));
	tib->StackBase = w->teb_base;
	tib->StackLimit = w->teb_limit;
	*(u64 *)((u8 *)tib + 0x1478) = w->teb_dealloc;
	struct lthread *t = w->done;
	w->done = NULL;
	w->kstack = t->kstack; /* もう使わない (処理用のスタックの上ではない) */
	t->kstack = NULL;
	static DWORD_PTR pmask;
	if (!pmask) {
		DWORD_PTR sm;
		if (!GetProcessAffinityMask(GetCurrentProcess(), &pmask, &sm))
			pmask = 0;
	}
	if (pmask)
		SetThreadAffinityMask(GetCurrentThread(), pmask);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
	__atomic_store_n(&t->released, 1, __ATOMIC_RELEASE); /* ここから reap が t を解放してよい */
	w->cs = NULL;
	AcquireSRWLockExclusive(&wk_lock);
	int keep = wk_n < WORKER_MAX;
	if (keep) {
		w->next = wk_idle;
		wk_idle = w;
		wk_n++;
	}
	ReleaseSRWLockExclusive(&wk_lock);
	TT(48);
	if (!keep) {
		if (w->kstack)
			VirtualFree(w->kstack, 0, MEM_RELEASE);
		CloseHandle(w->go);
		free(w);
		cur_worker = NULL;
		ExitThread(0);
	}
	/* 次の clone を少し回って待ち、来なければ眠る。thread_clone は cs を書いてから sleeping を見る (lkp_post と同じ形) */
	struct clone_start *cs = NULL;
	for (u64 t0 = __rdtsc(); !(cs = __atomic_load_n(&w->cs, __ATOMIC_ACQUIRE)) && __rdtsc() - t0 < WORKER_SPIN;)
		_mm_pause();
	while (!cs) {
		__atomic_store_n(&w->sleeping, 1, __ATOMIC_SEQ_CST);
		if (!(cs = __atomic_load_n(&w->cs, __ATOMIC_SEQ_CST)))
			WaitForSingleObject(w->go, INFINITE);
		__atomic_store_n(&w->sleeping, 0, __ATOMIC_SEQ_CST);
		cs = __atomic_load_n(&w->cs, __ATOMIC_SEQ_CST); /* 前の知らせの残りで起きたなら NULL のまま (眠り直す) */
	}
	clone_body(cs);
}

static void __attribute__((noreturn)) clone_body(struct clone_start *cs)
{
	struct lthread *t = cs->t;
	TT(30);
	lkr_cur = t;
	{
		/* 使い回した Windows のスレッドの前の分を CPU 時間から引く (thread_times) */
		u64 k = 0, u = 0;
		thread_times(NULL, GetCurrentThread(), &k, &u);
		t->base_k = k;
		t->base_u = u;
		ULONG64 cyc = 0;
		QueryThreadCycleTime(GetCurrentThread(), &cyc);
		t->cpu_seen[0] = t->cpu_seen[1] = cyc;
		t->base_cyc = cyc;
	}
	TT(31);
	lk_thread_attach(t->rpc);
	lk_thread_owner();
	lk_sig_mask_changed(t->blocked);
	TT(32);
	if (cs->clear_sighand)
		sig_clear_handlers(); /* vfork の子のコピー (t->sigacts) と、子の LKL のタスクに */
	if (cs->settls)
		trap_set_fsbase(cs->tls);
	gs_set_thread(cs->gs); /* 0 でも入れる (使い回したスレッドに前の値が残っている) */
	if (lkr_ia32) {
		/* i386: %gs のベースは TEB の枠。TEB が 4GB より上だと互換モードの %gs: が TEB を読めない */
		if (!ia32_capable())
			lkr_log("i386: スレッド %ld の TEB %p が 4GB より上です (%%gs の命令がおかしくなります)", t->tid,
				(void *)NtCurrentTeb());
		gs32_set(cs->gs32);
	}
	if (cs->ctid)
		*(u32 *)cs->ctid = (u32)t->tid;
	set_stack_bounds(cs->ctx.Rsp);
	kstack_enter(t); /* StackLimit を下げるので set_stack_bounds の後 */
	TT(33);
	/* スタックの下を遅延にし、syscall のたびに伸ばす (sys.c)。vfork の子は親のスタックの下で動くことがあるので除く */
	if (!t->vfork)
		mem_stack_lazy(t, cs->ctx.Rsp);
	TT(34);
	sig_monitor_start(t);
	TT(35);
	if (lkr_verbose)
		lkr_log("%s %ld を開始します (rip 0x%llx, rsp 0x%llx)", t->vfork ? "vfork の子" : "スレッド", t->tid,
			(unsigned long long)cs->ctx.Rip, (unsigned long long)cs->ctx.Rsp);
	CONTEXT ctx = cs->ctx;
	_aligned_free(cs);
	ia32_fix_resume(&ctx); /* i386 なら 64 ビットのスタブを通して互換モードへ */
	RtlRestoreContext(&ctx, NULL);
	__builtin_unreachable();
}

i64 thread_clone(u64 flags, u64 newsp, u64 ptid, u64 ctid, u64 tls)
{
	CONTEXT *c = lkr_cur->ctx;
	if (!c || !newsp)
		return -EINVAL_;
	TT(20);
	reap();
	TT(25);
	/* 新しいスレッドのスタックが遅延コミットの範囲なら今コミットする (例外の記録を積めるように。sys.c) */
	mem_commit_stack(newsp);
	TT(21);
	long tid;
	void *rpc = lk_thread_new(&tid);
	TT(22);
	if (!rpc)
		return tid;
	/* 眠っている Windows のスレッドがあれば使い回す (処理用のスタックも) */
	AcquireSRWLockExclusive(&wk_lock);
	struct worker *w = wk_idle;
	if (w) {
		wk_idle = w->next;
		wk_n--;
	}
	ReleaseSRWLockExclusive(&wk_lock);
	u8 *ks = w ? w->kstack : NULL;
	if (w)
		w->kstack = NULL;
	struct lthread *t = thread_alloc_ks(ks);
	struct clone_start *cs = _aligned_malloc(sizeof *cs, 16);
	if (!t || !cs) {
		lk_thread_exit(rpc, 0);
		if (!t && ks)
			VirtualFree(ks, 0, MEM_RELEASE);
		thread_free(t);
		_aligned_free(cs);
		if (w) {
			AcquireSRWLockExclusive(&wk_lock);
			w->next = wk_idle;
			wk_idle = w;
			wk_n++;
			ReleaseSRWLockExclusive(&wk_lock);
		}
		return -EAGAIN_;
	}
	t->rpc = rpc;
	t->tid = tid;
	/* 動いている間の CPU 時間の知らせ (sys.c の sys_call1) は 1 秒後から。0 のままだと最初の syscall で往復が 1 回増える */
	t->cpu_report_at = GetTickCount64();
	t->sig_evt = lk_thread_sigevent(rpc);
	sig_init_thread(t, lkr_cur);
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_child_tid = ctid;

	memset(cs, 0, sizeof *cs);
	cs->t = t;
	/* CLONE_SETTLS が無ければ親の FS base を受け継ぐ (Linux の copy_thread と同じ)。入れないと新しいスレッドの
	 * %fs は 0 で、glibc の errno やスタック保護 (%fs:0x28) で落ちた (gVisor の wait_test の生の clone) */
	cs->settls = 1;
	cs->tls = (flags & CLONE_SETTLS) ? tls : trap_get_fsbase();
	cs->gs = gs_get();
	cs->ctid = (flags & CLONE_CHILD_SETTID) ? ctid : 0;
	/* 子は syscall の次の命令から、rax = 0 で始まる (VEH が親に対してすることと同じ) */
	cs->ctx = *c;
	cs->ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS | CONTEXT_FLOATING_POINT;
	cs->ctx.Rax = 0;
	cs->ctx.Rsp = newsp;
	cs->ctx.Rip = c->Rip + 2;
	if (lkr_ia32) {
		/* i386 (int $0x80 も 2 バイト): ecx などはそのまま。tls はベース (ia32.c が user_desc から作る)、%fs は受け継ぐ。
		 * set_thread_area の枠も受け継ぐ (Linux の copy_thread) */
		cs->tls = trap_get_fsbase();
		cs->gs32 = (flags & CLONE_SETTLS) ? (u32)tls : gs32_get();
		memcpy(t->ia32_tls, lkr_cur->ia32_tls, sizeof t->ia32_tls);
		memcpy(t->ia32_tls_set, lkr_cur->ia32_tls_set, sizeof t->ia32_tls_set);
		t->ia32_gs_idx = lkr_cur->ia32_gs_idx;
		int k = lkr_cur->ia32_settls_idx;
		if ((flags & CLONE_SETTLS) && k >= 0 && k < 3) {
			t->ia32_tls[k] = (u32)tls;
			t->ia32_tls_set[k] = 1;
		}
	} else {
		cs->ctx.Rcx = cs->ctx.Rip;
		cs->ctx.R11 = c->EFlags;
	}

	/* CLONE_VFORK: 子のスレッドが終わるまで (exit_on_own_stack が鳴らす) このスレッドを止める (Linux の
	 * wait_for_vfork_done。gVisor の seccomp_test は TSYNC と KILL_PROCESS をこれで確かめる)。execve の成功ではプロセスごと終わる */
	HANDLE vdone = (flags & 0x4000 /* CLONE_VFORK */) ? CreateEventA(NULL, TRUE, FALSE, NULL) : NULL;
	t->vfork_done = vdone;

	InterlockedIncrement(&nthreads);
	thread_link(t);
	if (flags & CLONE_PARENT_SETTID)
		*(u32 *)ptid = (u32)tid;
	TT(23);
	if (w) {
		__atomic_store_n(&w->cs, cs, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST)) {
			TT(60);
			SetEvent(w->go);
		} else {
			TT(61);
		}
		TT(24);
	} else {
		/* Windows のスタックは Linux のスタックに移るまでと、眠るとき (worker_park) しか使わない (使うのは 8KB ほど)。コミットは
		 * 64KB (以前は 256KB で、Waydroid のスレッド 1200 本あまりで 0.3GB ほどになっていた)。予約だけにしてガードページで
		 * 伸ばすことはしない: clone_body は TEB のスタックの範囲を Linux のスタックにした後もこのスタックの上で動き、
		 * 番地の並びによってはカーネルがガードページで伸ばせずに落ちた */
		TT(62);
		HANDLE h = CreateThread(NULL, 64 << 10, clone_thread, cs, 0, NULL);
		if (!h) {
			lkr_log("スレッドを作れません (err %lu)", GetLastError());
			thread_unlink(t);
			InterlockedDecrement(&nthreads);
			lk_thread_exit(rpc, 0);
			thread_free(t);
			_aligned_free(cs);
			if (vdone)
				CloseHandle(vdone);
			return -EAGAIN_;
		}
		CloseHandle(h);
	}
	if (vdone) {
		lk_native_wait(1);
		WaitForSingleObject(vdone, INFINITE);
		lk_native_wait(0);
		CloseHandle(vdone);
	}
	return tid;
}

/* --- vfork ------------------------------------------------------------------ */
/*
 * vfork (CLONE_VM | CLONE_VFORK。posix_spawn、glibc の vfork、Go の os/exec、Python の subprocess) を、RtlCloneUserProcess
 * で複製せず、このプロセスの中の新しいスレッドで子を動かす。Linux の vfork の子は親のメモリをそのまま使い、親は子が
 * execve するか終わるまで止まるので、同じ Windows のプロセスの中のスレッドで動かしても見え方は同じ (子のメモリへの
 * 書き込みや mmap は親にも見える)。複製 (0.5〜0.7ms。Defender のリアルタイム保護があると 3〜5ms) と、大きな親のコピーの
 * 分が無くなる。子が execve に失敗したときのエラーも親のメモリに書けるので、posix_spawn が ENOENT を返せる (fork で
 * 代わりにしていたときは、子が 127 で終わっていた)。
 *
 * 子は LKL では別のプロセス (ydkd が fork と同じく host_task_clone で作る) で、スロットとサーバースレッドも別。ydkproc の
 * 中では thread_clone と同じく lthread と監視スレッドを持つが、スレッドの一覧 (threads) と nthreads には入れない
 * (プロセスあてのシグナル、exit_group の対象にしない)。プロセスで共有している状態のうち、子が syscall で変えうるものは
 * 子の分を別に持つ: シグナルの処理方法 (t->sigacts)、getpid と CPU 時間の知らせ (sys.c)、/dev/dxg の fd の表 (子では追わない)。
 *
 * 親はこのスレッドで子の vfork_done を待つ。親の LKL のタスクは syscall の外にいるので、その間に親あてのシグナルはスロットの
 * キューに入るが、このスレッドは Linux のコードにいないので配送は戻ってから (Linux も vfork の間は配送しない)。子は
 * exit / exit_group / execve の成功 / シグナルによる死で thread_vfork_end に入り、自分のスロットを外して親を起こし、Windows の
 * スレッドを眠らせて使い回す。
 *
 * Linux と違うところ: 子が execve する前に親のプロセスが終わる (exit_group、SIGKILL) か、親のほかのスレッドが execve
 * すると、子も終わる (同じ Windows のプロセスのため)。子が Linux のコードを回り続けている間にシグナルで死んだときは、
 * 次の syscall で終わる (それまで親は待つ)
 *
 * CLONE_VFORK の無い CLONE_VM だけの clone (メモリを共有する別のプロセス。stress-ng の clone、LTP の clone など) も
 * 同じ形で動かす。違うのは親が待たないことだけで、親と子は同じメモリで並んで動く (Linux と同じ)。上の「Linux と違う
 * ところ」は、親が待たないぶん起きやすい
 */
int lkr_novfork; /* YDK_NOVFORK (sys_init が読む): fork で代わりにする */

int thread_vfork_ok(u64 flags, u64 newsp)
{
	/* 終了シグナル、tid を書く場所、TLS、CLONE_FS と CLONE_FILES (root、作業ディレクトリ、fd の表は LKL の中で、ydkd が
	 * host_task_clone に渡す) のほか (CLONE_NEW*、CLONE_PARENT など) は fork のまま。Chrome のサンドボックスは
	 * clone(CLONE_VM|CLONE_FS|CLONE_VFORK) の子に chroot させる。pasta (passt。Podman 5 の rootless の既定の
	 * ネットワーク) は clone(CLONE_VM|CLONE_VFORK|CLONE_FILES) の子にコンテナの名前空間で netlink のソケットを開かせ、
	 * 子が書いた fd の値を親が読む。fork で代用すると親のメモリに届かず「Failed to get netlink socket」になった */
	const u64 ok = 0xff | 0x100 /* CLONE_VM */ | 0x200 /* CLONE_FS */ | 0x400 /* CLONE_FILES */ |
		       0x800 /* CLONE_SIGHAND */ | 0x4000 /* CLONE_VFORK */ | CLONE_SETTLS | CLONE_PARENT_SETTID |
		       CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID;
	/* CLONE_VFORK の無い CLONE_VM だけの子は fork で代われない (メモリを共有しない) ので、ほかの旗もここで受ける:
	 * 名前空間 (CLONE_NEW*) と CLONE_PARENT は ydkd が host_task_clone に渡す (LKL のタスクの側で効く)。CLONE_SYSVSEM、
	 * CLONE_IO、CLONE_PTRACE、CLONE_UNTRACED は fork の道 (server.c の do_fork) と同じく何もしない */
	const u64 vm_only = 0x7e020000 /* CLONE_NEW* */ | 0x8000 /* CLONE_PARENT */ | 0x40000 /* CLONE_SYSVSEM */ |
			    0x80000000 /* CLONE_IO */ | 0x2000 /* CLONE_PTRACE */ | 0x800000 /* CLONE_UNTRACED */;
	u64 allow = (flags & 0x4000 /* CLONE_VFORK */) ? ok : ok | vm_only;
	struct lthread *me = lkr_cur;
	/* vfork の子がさらに vfork するときと、トレースされているとき (PTRACE_O_TRACEVFORK などの停止) も fork のまま */
	if (lkr_novfork || !me || me->vfork || !me->ctx || (flags & ~allow) || lk_ptrace_flags())
		return 0;
	/*
	 * 子が親と同じスタックで続く (newsp が 0。glibc の vfork()、gcc のドライバ、Go) ときは、親の CONTEXT が処理用の
	 * スタックの上にあるとき (速い経路の build_ctx) だけ。int3 の経路では、Windows が例外の記録と CONTEXT を Linux の
	 * スタックの rsp のすぐ下に積んでいて (VEH はそれで戻る)、子がそこを上書きする (--no-fast で gcc が落ちた)
	 */
	if (!newsp && !(me->kstack && (u8 *)me->ctx >= me->kstack && (u8 *)me->ctx < me->kstack + KSTACK_SIZE))
		return 0;
	return 1;
}

int thread_vkid_pid(long pid)
{
	int r = 0;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = vkids; t && !r; t = t->vnext)
		r = t->vk_pid == pid && !t->dying;
	ReleaseSRWLockShared(&list_lock);
	return r;
}

static void worker_put_back(struct worker *w)
{
	AcquireSRWLockExclusive(&wk_lock);
	w->next = wk_idle;
	wk_idle = w;
	wk_n++;
	ReleaseSRWLockExclusive(&wk_lock);
}

i64 thread_vfork(u64 flags, u64 newsp, u64 ptid, u64 ctid, u64 tls, int clear_sighand)
{
	struct lthread *me = lkr_cur;
	CONTEXT *c = me->ctx;
	reap();
	if (newsp)
		mem_commit_stack(newsp); /* 例外の記録を積めるように (thread_clone と同じ) */
	/* 子のスロットを写してから vkids に入れるまで fork させない (fork の子が外す一覧に載らないスロットを持たないように) */
	AcquireSRWLockShared(&exit_fork_lock);
	long tid;
	void *rpc = lk_vfork_new(flags, &tid);
	if (!rpc) {
		ReleaseSRWLockShared(&exit_fork_lock);
		return tid;
	}
	/* 子を動かす Windows のスレッド: 眠っているものか、止めた形で作る (ydkd に id を知らせてから動かす) */
	AcquireSRWLockExclusive(&wk_lock);
	struct worker *w = wk_idle;
	if (w) {
		wk_idle = w->next;
		wk_n--;
	}
	ReleaseSRWLockExclusive(&wk_lock);
	u8 *ks = w ? w->kstack : NULL;
	if (w)
		w->kstack = NULL;
	struct lthread *t = thread_alloc_ks(ks);
	struct clone_start *cs = _aligned_malloc(sizeof *cs, 16);
	/* CLONE_VFORK の無い CLONE_VM だけの子では、親は待たない (done は作らない) */
	int wait = (flags & 0x4000 /* CLONE_VFORK */) != 0;
	HANDLE done = wait ? CreateEventA(NULL, TRUE, FALSE, NULL) : NULL;
	/* CLONE_SIGHAND: 処理方法は親と共有 (コピーを持たず、プロセスの表を使う。LKL のタスクも ydkd が共有にする) */
	int share_act = (flags & 0x800 /* CLONE_SIGHAND */) != 0;
	void *act = share_act ? NULL : sig_actions_copy();
	HANDLE h = NULL;
	DWORD wtid = w ? w->tid : 0;
	int ok = t && cs && (done || !wait) && (act || share_act);
	if (ok && !w)
		h = CreateThread(NULL, 64 << 10, clone_thread, cs, CREATE_SUSPENDED, &wtid);
	i64 r = (ok && (w || h)) ? 0 : -EAGAIN_;
	if (r == 0) {
		t->rpc = rpc;
		t->tid = tid;
		t->vfork = 1;
		t->vfork_files = (flags & 0x400 /* CLONE_FILES */) != 0;
		t->vfork_done = done;
		t->sigacts = act;
		t->cpu_report_at = GetTickCount64();
		t->sig_evt = lk_thread_sigevent(rpc);
		sig_init_thread(t, me);
		sc_inherit(t, me); /* 別のプロセスなので、このあと親のスレッドの TSYNC は届かない (Linux と同じ) */
		if (flags & CLONE_CHILD_CLEARTID)
			t->clear_child_tid = ctid;
		memset(cs, 0, sizeof *cs);
		cs->t = t;
		cs->settls = 1;
		cs->tls = (flags & CLONE_SETTLS) ? tls : trap_get_fsbase();
		cs->gs = gs_get();
		cs->ctid = (flags & CLONE_CHILD_SETTID) ? ctid : 0;
		cs->clear_sighand = clear_sighand;
		/* 子は syscall の次の命令から rax = 0 で始まる。スタックは newsp か、無ければ親と同じ番地 (vfork()、Go。親は
		 * この syscall の中で止まっていて処理用のスタックで動いているので、Linux のスタックの rsp より下は使っていない) */
		cs->ctx = *c;
		cs->ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS | CONTEXT_FLOATING_POINT;
		cs->ctx.Rax = 0;
		cs->ctx.Rsp = newsp ? newsp : c->Rsp;
		cs->ctx.Rip = c->Rip + 2;
		if (lkr_ia32) {
			/* i386: ecx などはそのまま、%fs は受け継ぎ、%gs の枠のベースは CLONE_SETTLS か親のもの (thread_clone と同じ) */
			cs->tls = trap_get_fsbase();
			cs->gs32 = (flags & CLONE_SETTLS) ? (u32)tls : gs32_get();
			memcpy(t->ia32_tls, me->ia32_tls, sizeof t->ia32_tls);
			memcpy(t->ia32_tls_set, me->ia32_tls_set, sizeof t->ia32_tls_set);
			t->ia32_gs_idx = me->ia32_gs_idx;
			int k = me->ia32_settls_idx;
			if ((flags & CLONE_SETTLS) && k >= 0 && k < 3) {
				t->ia32_tls[k] = (u32)tls;
				t->ia32_tls_set[k] = 1;
			}
		} else {
			cs->ctx.Rcx = cs->ctx.Rip;
			cs->ctx.R11 = c->EFlags;
		}
		r = lk_vfork_done(rpc, wtid); /* 失敗なら子のタスクは終わり、通信路は閉じてある */
	} else {
		lk_vfork_done(rpc, 0);
	}
	if (r < 0) {
		ReleaseSRWLockShared(&exit_fork_lock);
		if (h) {
			TerminateThread(h, 0); /* まだ動き出していない */
			CloseHandle(h);
		}
		if (t && t->kstack && w) {
			w->kstack = t->kstack; /* 使い回すスタックは返す */
			t->kstack = NULL;
		} else if (!t && ks && w) {
			w->kstack = ks;
		}
		if (w)
			worker_put_back(w);
		if (t)
			t->sigacts = NULL;
		thread_free(t);
		_aligned_free(cs);
		if (done)
			CloseHandle(done);
		free(act);
		return r;
	}
	t->vk_pid = (long)r; /* 親から見える pid (子の名前空間の tid とは CLONE_NEWPID で違う) */
	AcquireSRWLockExclusive(&list_lock);
	t->vnext = vkids;
	vkids = t;
	ReleaseSRWLockExclusive(&list_lock);
	ReleaseSRWLockShared(&exit_fork_lock);
	if (flags & CLONE_PARENT_SETTID) {
		u32 v = (u32)r;
		uc_copy((void *)ptid, &v, 4); /* 子が動く前に (Linux の copy_process と同じ) */
	}
	if (lkr_verbose)
		lkr_log("%s: 子 %lld (tid %ld) を同じプロセスのスレッドで動かします", wait ? "vfork" : "clone(CLONE_VM)",
			(long long)r, tid);
	if (w) {
		__atomic_store_n(&w->cs, cs, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST))
			SetEvent(w->go);
	} else {
		ResumeThread(h);
		CloseHandle(h);
	}
	if (!wait)
		return r;
	/* 親は子が execve するか終わるまで待つ (Linux では vfork の中で眠る) */
	lk_native_wait(1);
	WaitForSingleObject(done, INFINITE);
	lk_native_wait(0);
	CloseHandle(done);
	return r;
}

/* vfork の子の片付け (t->exit_stack の上)。arg は終了コード | how << 8 */
static void __attribute__((noreturn)) vfork_end_on_own_stack(struct lthread *t, i64 arg)
{
	int code = (int)(arg & 0xff), how = (int)(arg >> 8);
	/* CLONE_CHILD_CLEARTID: Linux は execve でも終了でも (mm_release で) 書いて起こす */
	if (t->clear_child_tid) {
		u32 z = 0;
		if (uc_copy((void *)t->clear_child_tid, &z, 4) == 0)
			futex_wake(t->clear_child_tid, 1, ~0u);
		t->clear_child_tid = 0;
	}
	sig_monitor_stop(t); /* 監視スレッドはスロットを見るので、execve の exec_ack より前に止める */
	futex_thread_cleanup(t);
	AcquireSRWLockShared(&exit_fork_lock);
	lk_vfork_release(t->rpc, how, code);
	lk_thread_attach(NULL);
	t->rpc = NULL;
	HANDLE done = t->vfork_done;
	AcquireSRWLockExclusive(&list_lock);
	for (struct lthread **p = &vkids; *p; p = &(*p)->vnext)
		if (*p == t) {
			*p = t->vnext;
			break;
		}
	t->dying = 1;
	t->next = dead;
	dead = t;
	ReleaseSRWLockExclusive(&list_lock);
	ReleaseSRWLockShared(&exit_fork_lock);
	sig_actions_free(t);
	lkr_cur = NULL;
	mem_stack_teb_restore(t);
	if (done)
		SetEvent(done); /* 親が続く (done は親が閉じる。もう触らない)。CLONE_VM だけの子は親が待っていない */
	struct worker *w = cur_worker;
	if (w) {
		trap_reset_thread();
		w->done = t;
		teb_to_worker(w);
		lkr_call_on_stack(w, worker_park, w->stack_top);
	}
	trap_exit_thread(0);
}

void thread_vfork_end(int code, int how)
{
	struct lthread *t = lkr_cur;
	t->vfork_ending = 1;
	if (how == 0)
		sys_report_cputime(0);
	if (lkr_verbose)
		lkr_log("vfork の子 %ld が%s", t->tid, how == 1 ? " execve しました" : how == 2 ? "死にました" : "終わります");
	u64 sp = ((u64)t->exit_stack + sizeof t->exit_stack - 64) & ~15ull;
	__asm__ volatile("mov %0, %%rsp\n\t"
			 "call *%1\n\t"
			 "ud2\n\t"
			 : : "r"(sp), "r"(vfork_end_on_own_stack), "c"(t), "d"((i64)((code & 0xff) | (how << 8))) : "memory");
	__builtin_unreachable();
}

void thread_vfork_dead(void)
{
	struct lthread *t = lkr_cur;
	if (t && t->vfork && !t->vfork_ending)
		thread_vfork_end(0, 2);
}

/* --- exit ------------------------------------------------------------------- */
/* 終了処理 (t->exit_stack の上で動く)。Linux のスレッドのスタックはもう使わない */
static void __attribute__((noreturn)) exit_on_own_stack(struct lthread *t, int code)
{
	if (t == leader)
		leader_exited = 1;
	/* thread_post_local にもう選ばせない (この後でスロットを閉じ、sig_evt も閉じる)。受け取っていない
	 * プロセスあてのシグナルはほかのスレッドに回す (Linux ではプロセスの保留に残る) */
	AcquireSRWLockExclusive(&list_lock);
	t->dying = 1;
	ReleaseSRWLockExclusive(&list_lock);
	u64 ls = __atomic_exchange_n(&t->local_sig, 0, __ATOMIC_SEQ_CST);
	for (int s = 1; ls && s <= 64; s++)
		if (ls & (1ull << (s - 1)))
			thread_post_local(s, 0);
	/*
	 * pthread_join を待つ側を起こす (ここから先は Linux のスレッドのスタックが使い回されてよい。この関数は t->exit_stack
	 * の上で動く)。前は監視スレッドを止めて LKL の exit を往復した後 (70µs ほど) で起こしていた。Linux でも
	 * CLONE_CHILD_CLEARTID はタスクが終わりきる前 (exit_mm) に書かれる
	 */
	if (t->clear_child_tid) {
		__atomic_store_n((u32 *)t->clear_child_tid, 0, __ATOMIC_SEQ_CST);
		futex_wake(t->clear_child_tid, 1, ~0u);
		t->clear_child_tid = 0;
	}
	/* CLONE_VFORK で作られたスレッド: 止めている親のスレッドを起こす (Linux も exit_mm の mm_release。閉じるのは親) */
	if (t->vfork_done) {
		SetEvent(t->vfork_done);
		t->vfork_done = NULL;
	}
	TT(44);
	sig_monitor_stop_begin(t); /* 待つのは exit の往復の後 */
	futex_thread_cleanup(t);
	AcquireSRWLockShared(&exit_fork_lock);
	int kept = lk_thread_exit_call(t->rpc, code, t->exit_cpu[0] * 100, t->exit_cpu[1] * 100);
	TT(46);
	sig_monitor_stop(t); /* 監視スレッドはスロットと sig_evt を見るので、閉じる前に手放したのを待つ */
	TT(53);
	if (kept) {
		/* 次のスレッドに使い回す (閉じない)。この監視スレッドは手放す前に、もう次のスレッドあてになったかもしれないシグナルの
		 * 知らせ (sig_evt は自動で戻るイベントで、同じものを使い回す) を取ったかもしれないので、鳴らし直して見直させる */
		SetEvent(lk_thread_sigevent(t->rpc));
		lk_thread_detach(t->rpc);
	} else {
		lk_thread_close(t->rpc);
	}
	TT(54);
	t->rpc = NULL;
	AcquireSRWLockExclusive(&list_lock);
	for (struct lthread **p = &threads; *p; p = &(*p)->next)
		if (*p == t) {
			*p = t->next;
			break;
		}
	t->next = dead;
	dead = t;
	ReleaseSRWLockExclusive(&list_lock);
	ReleaseSRWLockShared(&exit_fork_lock);
	lkr_cur = NULL;
	if (t == leader) {
		/*
		 * 最初のスレッドの Linux のスタックは Windows のスレッドのスタック (linux_start) で、ExitThread で
		 * 解放される。Linux では最初のスレッドが終わってもスタック (argv、environ、そこに置いたほかのスレッドの
		 * スタック) は残るので、Windows のスレッドは終わらせずに眠らせる (プロセスの終わりに消える)。
		 * gVisor の wait_test で、最初のスレッドのスタックの上の配列をスタックにしたスレッドが落ちていた。
		 * この lthread は dead に入るが、スレッドが終わらないので reap は解放しない
		 */
		for (;;)
			SleepEx(INFINITE, FALSE);
	}
	mem_stack_teb_restore(t); /* Windows のスタックに戻る前、Windows のスレッドが終わる前に */
	struct worker *w = cur_worker;
	if (w) {
		/* Windows のスレッドを使い回す: Windows のスタックに戻って眠る (worker_park) */
		trap_reset_thread();
		w->done = t;
		teb_to_worker(w);
		lkr_call_on_stack(w, worker_park, w->stack_top);
	}
	trap_exit_thread(0);
}

/* [lo, hi) がどれかの Linux のスレッドのスタックか (直近の syscall の rsp か、伸ばすスタックの範囲が入る)。sys.c の cow が除く */
int thread_stack_hit(u64 lo, u64 hi)
{
	int r = 0;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t && !r; t = t->next)
		r = (t->sys_rsp >= lo && t->sys_rsp < hi) || (t->stk_top && t->stk_lo < hi && lo < t->stk_top) ||
		    /* シグナルの代わりのスタック (sigaltstack。2 は SS_DISABLE) */
		    (!(t->altstack.flags & 2) && t->altstack.size && t->altstack.sp < hi && lo < t->altstack.sp + t->altstack.size);
	ReleaseSRWLockShared(&list_lock);
	return r;
}

struct lthread *thread_find(long tid)
{
	struct lthread *r = NULL;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next)
		if (t->tid == tid)
			r = t;
	ReleaseSRWLockShared(&list_lock);
	return r;
}

/* スレッドが使った CPU のサイクル数。GetThreadTimes はクロックの刻み (15.6ms) ごとに動いていたスレッドに
 * まとめて足すので、25ms の窓では2つのスレッドが同じ値になりやすく、比べるのに使えなかった */
static u64 thread_cycles(struct lthread *t)
{
	ULONG64 c = 0;
	if (!t->handle || !QueryThreadCycleTime(t->handle, &c))
		return 0;
	return c;
}

/*
 * プロセスあてのシグナル s を ydkproc の中から送る (ITIMER_VIRTUAL / PROF。LKL を通さない)。受けるスレッドに
 * local_sig の印を付け、監視スレッドに知らせる (Linux のコードを実行中なら止めて配送し、futex で待っていれば
 * 起こす。ほかの syscall の途中なら戻るときに受け取る。LKL は知らないので、LKL の中の待ちは中断しない)。
 * 受けるスレッドは Linux の complete_signal にならい、s を止めていないものから選ぶ:
 * - cpu が 1 / 2 (CPU 時間のタイマー) なら、前に見たときからいちばん CPU を使ったスレッド (Linux ではタイマーが
 *   切れたときに動いていたスレッドが受けるので、CPU を使うスレッドに散らばる)
 * - それが無ければ最初のスレッド、最初のスレッドが止めていればほかのスレッド。どれも止めていれば最初のスレッド
 * 選んでから知らせ終わるまで一覧のロックを持つ (終わりの処理に入ったスレッドは dying で、選ばない)
 */
void thread_post_local(int s, int cpu)
{
	u64 bit = 1ull << (s - 1), best = 0;
	struct lthread *r = NULL, *any = NULL;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next) {
		if (t->dying)
			continue;
		if (!any || t == leader)
			any = t;
		if (cpu != 1 && cpu != 2)
			continue;
		/* cpu_seen を書くのはタイマーのスレッド (cpu_timer_main) だけ */
		u64 now = thread_cycles(t), d = now - t->cpu_seen[cpu - 1];
		t->cpu_seen[cpu - 1] = now;
		if (!(t->blocked & bit) && d > best)
			best = d, r = t;
	}
	/* 終わった最初のスレッドは選ばない (lthread は眠ったまま残る。exit_on_own_stack) */
	if (!r && leader && !leader_exited && !leader->dying && !(leader->blocked & bit))
		r = leader;
	for (struct lthread *t = threads; t && !r; t = t->next)
		if (!t->dying && !(t->blocked & bit))
			r = t;
	if (!r)
		r = any;
	if (r) {
		__atomic_or_fetch(&r->local_sig, bit, __ATOMIC_SEQ_CST);
		if (r->sig_evt)
			SetEvent(r->sig_evt);
	}
	ReleaseSRWLockShared(&list_lock);
}

int thread_post_info(long tid, int s, const u8 *info)
{
	u64 bit = 1ull << (s - 1);
	struct lthread *r = NULL;
	AcquireSRWLockShared(&list_lock);
	if (tid) {
		for (struct lthread *t = threads; t; t = t->next)
			if (t->tid == tid && !t->dying)
				r = t;
	} else {
		/* プロセスあて: thread_post_local と同じく、最初のスレッドか、s を止めていないスレッド */
		if (leader && !leader_exited && !leader->dying && !(leader->blocked & bit))
			r = leader;
		for (struct lthread *t = threads; t && !r; t = t->next)
			if (!t->dying && !(t->blocked & bit))
				r = t;
		for (struct lthread *t = threads; t && !r; t = t->next)
			if (!t->dying)
				r = t;
	}
	if (r) {
		memcpy(r->local_info[s], info, 128);
		__atomic_or_fetch(&r->local_info_set, bit, __ATOMIC_SEQ_CST);
		__atomic_or_fetch(&r->local_sig, bit, __ATOMIC_SEQ_CST);
		if (r->sig_evt)
			SetEvent(r->sig_evt);
	}
	ReleaseSRWLockShared(&list_lock);
	return r ? 0 : -1;
}

/* スレッドの CPU 時間 (100ns)。CLOCK_THREAD_CPUTIME_ID (vdso.c の cpu_ns) と同じく、TSC の速さが分かれば CPU の
 * サイクル数から。スレッドが無ければ ~0 */
u64 thread_cpu_time(long tid)
{
	u64 r = ~0ull, kk, uu;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next)
		if (t->tid == tid && !t->dying && t->handle) {
			ULONG64 cyc = 0;
			u64 ns;
			if (QueryThreadCycleTime(t->handle, &cyc) && cpu_cyc_ns(cyc > t->base_cyc ? cyc - t->base_cyc : 0, &ns))
				r = ns / 100;
			else if (thread_times(t, t->handle, &kk, &uu))
				r = kk + uu;
		}
	ReleaseSRWLockShared(&list_lock);
	return r;
}

void thread_robust_exit_all(void)
{
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next)
		futex_robust_exit(t);
	ReleaseSRWLockShared(&list_lock);
}

/*
 * ydkd がこのプロセスを外から終わらせる前 (SIGKILL など。lkp.h の robust_req)。監視スレッドから呼ぶ。Linux はスレッドが
 * 死んでから robust list をたどるので、待っている側が FUTEX_OWNER_DIED を見たときに持ち主はもう動いていない。同じに
 * するため、Linux のスレッドを全部止めてからたどる (ydkd がこの後すぐ終わらせるので、止めたまま戻さない)
 */
static volatile LONG kill_state; /* 0: まだ、1: たどっている、2: たどり終えた (プロセスで 1 回) */

void thread_robust_kill(void)
{
	u64 wake[LKP_ROBUST_WAKE][2];
	int n = 0;
	/* 複数のスレッドのタスクが死ぬと、ydkd のそれぞれのサーバーが頼み、監視スレッドが同時にここに来る。2 つ目からは、
	 * 1 つ目がたどり終えて自分のスロットに返すまで待ってから 0 個を返す (先に返すと、ydkd がそれを見てすぐ終わらせ、
	 * たどっている途中で切られる) */
	if (InterlockedCompareExchange(&kill_state, 1, 0) != 0) {
		while (__atomic_load_n(&kill_state, __ATOMIC_ACQUIRE) != 2)
			Sleep(1);
		lk_kill_robust_done((const u64 (*)[2])wake, 0);
		return;
	}
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next)
		if (t->handle && SuspendThread(t->handle) != (DWORD)-1) {
			CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
			GetThreadContext(t->handle, &c); /* 止まりきるのを待つ (SuspendThread は止めに行くだけ) */
		}
	for (struct lthread *t = threads; t; t = t->next)
		futex_robust_kill(t, wake, &n, LKP_ROBUST_WAKE);
	ReleaseSRWLockShared(&list_lock);
	lk_kill_robust_done((const u64 (*)[2])wake, n);
	__atomic_store_n(&kill_state, 2, __ATOMIC_RELEASE);
}

/*
 * execve が成功した後 (ydkd が新しい ydkproc を作り、戻れない地点を越えた後)。Linux は exec するスレッドの robust list
 * (exec_mm_release) と、de_thread で終わるほかのスレッドの robust list をたどる。このプロセスはこの後終わるので、
 * ほかのスレッドを止めてから全部をたどる。もう ydkd に頼めない (古いスロットは応答を返したところ) ので、ほかのプロセスと
 * 共有の futex は起こす先をスロットに書き (lk_kill_robust_done)、ydkd が新しい ydkproc を動かす前に起こす。SIGKILL などで
 * 先にたどり始めていたら (kill_state) そちらに任せる
 */
void thread_robust_exec(void)
{
	u64 wake[LKP_ROBUST_WAKE][2];
	int n = 0;
	if (InterlockedCompareExchange(&kill_state, 1, 0) != 0)
		return;
	struct lthread *me = lkr_cur;
	AcquireSRWLockShared(&list_lock);
	for (struct lthread *t = threads; t; t = t->next)
		if (t != me && t->handle && SuspendThread(t->handle) != (DWORD)-1) {
			CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
			GetThreadContext(t->handle, &c);
		}
	for (struct lthread *t = threads; t; t = t->next)
		futex_robust_kill(t, wake, &n, LKP_ROBUST_WAKE);
	ReleaseSRWLockShared(&list_lock);
	lk_kill_robust_done((const u64 (*)[2])wake, n);
	__atomic_store_n(&kill_state, 2, __ATOMIC_RELEASE);
}

void thread_exit(int code)
{
	TT(40);
	struct lthread *t = lkr_cur;
	if (t->vfork)
		thread_vfork_end(code, 0); /* 親のプロセスのスレッドの数には入っていない */
	futex_robust_exit(t);
	if (InterlockedDecrement(&nthreads) == 0) {
		sys_report_cputime(1);
		lk_exit(code); /* 最後のスレッド: プロセスの終了 */
	}
	/* CPU 時間は exit の要求に載せる (lk_thread_exit_call) */
	sys_thread_exit_cputime(&t->exit_cpu[0], &t->exit_cpu[1]);
	if (lkr_verbose)
		lkr_log("スレッド %ld が終わります (%d)", t->tid, code);
	/* exit_stack に移って続ける (rcx, edx が引数。call の前に 16 バイト境界と影の領域) */
	u64 sp = ((u64)t->exit_stack + sizeof t->exit_stack - 64) & ~15ull;
	__asm__ volatile("mov %0, %%rsp\n\t"
			 "call *%1\n\t"
			 "ud2\n\t"
			 : : "r"(sp), "r"(exit_on_own_stack), "c"(t), "d"((i64)code) : "memory");
	__builtin_unreachable();
}

/* --- fork の子 ---------------------------------------------------------------- */
void thread_fork_lock(int lock)
{
	/* 取っておいた lthread の一覧 (lt_lock) も、書き換えている途中で複製しない */
	if (lock) {
		AcquireSRWLockExclusive(&exit_fork_lock);
		AcquireSRWLockExclusive(&lt_lock);
	} else {
		ReleaseSRWLockExclusive(&lt_lock);
		ReleaseSRWLockExclusive(&exit_fork_lock);
	}
}

void thread_after_fork(void)
{
	/* 取っておいた lthread の一覧のロック: 下の thread_free が使うので最初に作り直す (複製は thread_fork_lock で一覧の
	 * 書き換えの外で行い、子でも放してあるが、念のため。取っておいたものは子のメモリにもあるので、そのまま使える) */
	InitializeSRWLock(&lt_lock);
	kill_state = 0; /* 親が終わらされる途中で複製されても、子は子でたどる */
	struct lthread *me = lkr_cur;
	/* ほかのスレッドは子には無い。親のスロットを指している通信路を外す */
	for (struct lthread *t = threads, *n; t; t = n) {
		n = t->next;
		if (t == me)
			continue;
		lk_thread_drop(t->rpc);
		thread_free(t);
	}
	for (struct lthread *t = dead, *n; t; t = n) {
		n = t->next;
		thread_free(t);
	}
	dead = NULL;
	/* 親の中で動いていた vfork の子のスロットも外す (スレッドは複製されていない)。自分が vfork の子だったなら (子がさらに
	 * fork した)、ここからはふつうのプロセスで、処理方法のコピーがプロセスのものになる */
	for (struct lthread *t = vkids, *n; t; t = n) {
		n = t->vnext;
		if (t == me)
			continue;
		if (t->rpc)
			lk_thread_drop(t->rpc);
		t->sigacts = NULL; /* コピーは親のヒープの複製の中 (解放しない) */
		thread_free(t);
	}
	vkids = NULL;
	if (me->vfork) {
		sig_actions_adopt(me);
		me->vfork = 0;
		me->vfork_ending = 0;
		me->vfork_done = NULL;
	}
	threads = me;
	me->next = NULL;
	nthreads = 1;
	leader = me;
	leader_exited = 0;
	kstack_enter(me);
	InitializeSRWLock(&list_lock); /* 複製のときに別のスレッドが持っていたかもしれない */
	/* 眠っている Windows のスレッドは子に無い。このスレッドの worker (イベントは受け継がれていない) も使わない */
	InitializeSRWLock(&wk_lock);
	wk_idle = NULL;
	wk_n = 0;
	cur_worker = NULL;
	futex_after_fork();
	sys_after_fork();
	me->sig_evt = lk_thread_sigevent(me->rpc);
	sig_after_fork();
}
