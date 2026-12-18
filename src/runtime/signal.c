/*
 * シグナル (Phase 2c、2d でスレッドごとに)。
 *
 * LKL にはシグナルを配送する処理 (do_signal / get_signal) が無い。そこで:
 *
 * - 処理方法とマスクはここで持ち、LKL のタスクにも同じものをコピーする。ハンドラだけはダミーの番地にする。
 *   SIG_DFL / SIG_IGN はそのままコピーするので、無視・SIGCHLD の扱い (ゾンビを残すか)・既定の動作が
 *   終了のシグナルによるグループの終了 (wait4 の状態もシグナルによる終了になる) は LKL がそのまま行う
 * - ハンドラを呼ぶ必要があるシグナルは LKL のタスクに保留されて止まっている syscall を中断させ、
 *   ydkd が rt_sigtimedwait で取り出してそのスレッドのスロットのキューに入れる (lk_sig_fetch で受け取る)
 * - 配送はここで行う。sigframe を Linux のスタックに積み (x86-64 の rt_sigframe と同じ形)、
 *   ハンドラに飛ぶ。sa_restorer が rt_sigreturn を呼んだら、積んだ状態に戻す
 * - 配送する場所: syscall から戻るとき (int3 の経路と速い経路)、rt_sigreturn の後、例外、
 *   それと Linux のコードを実行中のスレッドを監視スレッドが止めて書き換えたとき (非同期)
 * - 中断された syscall (-ERESTART*) は、Linux と同じ規則で再実行するか EINTR にする
 *
 * 配送はすべて VEH の中で、CONTEXT を書き換えて行う。処理方法 (act) はプロセスで共有し、
 * マスク・保留・代わりのスタック・配送中の印はスレッドごと (struct lthread)。
 * プロセス宛てのシグナルは、LKL がマスクしていないスレッドを選んで保留にするので、そのスレッドの
 * サーバースレッドが取り出し、そのスレッドで配送される。
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <x86intrin.h>
#include <lkl.h>
#include "runtime.h"

#define NSIG_ 64
#define BIT(s) (1ull << ((s) - 1))
enum {
	S_HUP = 1, S_INT, S_QUIT, S_ILL, S_TRAP, S_ABRT, S_BUS, S_FPE, S_KILL, S_USR1, S_SEGV, S_USR2,
	S_PIPE, S_ALRM, S_TERM, S_STKFLT, S_CHLD, S_CONT, S_STOP, S_TSTP, S_TTIN, S_TTOU, S_URG,
	S_XCPU, S_XFSZ, S_VTALRM, S_PROF, S_WINCH, S_IO, S_PWR, S_SYS,
};
#define SA_RESTORER 0x04000000ull
#define SA_ONSTACK 0x08000000ull
#define SA_RESTART 0x10000000ull
#define SA_NODEFER 0x40000000ull
#define SA_RESETHAND 0x80000000ull
/* Linux が覚えて返す sa_flags (include/linux/signal_types.h の UAPI_SA_FLAGS。x86 は SA_RESTORER も)。ほかのビットは
 * 覚えるときと返すときに落とす。プログラムは SA_UNSUPPORTED (0x400) が返らないことで、flags のビットを確かめられるかを知る */
#define UAPI_SA_FLAGS (0x1 /* SA_NOCLDSTOP */ | 0x2 /* SA_NOCLDWAIT */ | 0x4 /* SA_SIGINFO */ | SA_ONSTACK | SA_RESTART | \
		       SA_NODEFER | SA_RESETHAND | 0x800 /* SA_EXPOSE_TAGBITS */ | SA_RESTORER)
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define H_DFL 0
#define H_IGN 1
#define LKL_DUMMY_HANDLER 0x1000 /* LKL のタスクに書くハンドラ (呼ばれることはない) */

struct lthread;
static int on_altstack(const struct lthread *t, u64 sp);

#define EINTR_ 4
#define EAGAIN_ 11
#define EFAULT_ 14
#define EINVAL_ 22
#define ENOMEM_ 12
#define ERESTARTSYS 512
#define ERESTARTNOINTR 513
#define ERESTARTNOHAND 514
#define ERESTART_RESTARTBLOCK 516

static const u64 DEF_IGNORE = BIT(S_CHLD) | BIT(S_CONT) | BIT(S_URG) | BIT(S_WINCH);
static const u64 DEF_STOP = BIT(S_STOP) | BIT(S_TSTP) | BIT(S_TTIN) | BIT(S_TTOU);
static const u64 UNBLOCKABLE = BIT(S_KILL) | BIT(S_STOP);
static const u64 SYNC_MASK = BIT(S_SEGV) | BIT(S_BUS) | BIT(S_ILL) | BIT(S_TRAP) | BIT(S_FPE) | BIT(S_SYS);

/* x86-64 のカーネルの struct sigaction と、LKL (asm-generic、sa_restorer なし) の形 */
struct ksa {
	u64 handler, flags, restorer, mask;
};
struct lsa {
	u64 handler, flags, mask;
};

int lkr_sig_mirror;
/* プロセスで共有 (CLONE_SIGHAND)。ただし親のプロセスの中で動かす vfork の子 (thread.c の thread_vfork) は、Linux と同じく
 * 別のコピーを持つ (glibc の posix_spawn や Go の子はハンドラを SIG_DFL に戻してから execve する。共有の表を書き換えると、
 * 親のほかのスレッドが受けたシグナルが既定の動作になって親が死ぬ) */
static struct ksa act_proc[NSIG_ + 1];
static inline struct ksa *acts(void)
{
	struct lthread *t = lkr_cur;
	return t && t->sigacts ? (struct ksa *)t->sigacts : act_proc;
}
#define act (acts())
/* act の読み書き。配送は処理方法を1回だけコピーして使う (ハンドラを変え続けるスレッドと、シグナルを受けるスレッドが
 * 競ると、無視か既定かを確かめた後でハンドラの番地を読み直し、SIG_DFL (0) や SIG_IGN (1) に飛んでいた) */
static SRWLOCK act_lock = SRWLOCK_INIT;

static struct ksa act_get(int s)
{
	AcquireSRWLockShared(&act_lock);
	struct ksa a = act[s];
	ReleaseSRWLockShared(&act_lock);
	return a;
}

/* --- 処理方法とマスク ------------------------------------------------------ */
static int ignored(int s)
{
	u64 h = act[s].handler;
	/* 既定の動作が停止のものは ydkd (LKL の get_signal) が止めるので、ここには来ない。来るのは
	 * ydkd が取り出した後で処理方法を既定に戻したものだけで、無視する */
	return h == H_IGN || (h == H_DFL && ((DEF_IGNORE | DEF_STOP) & BIT(s)));
}

static void mirror_action(int s)
{
	if (!lkr_sig_mirror)
		return;
	struct lsa l = {act[s].handler > H_IGN ? LKL_DUMMY_HANDLER : act[s].handler,
			act[s].flags & ~SA_RESTORER, act[s].mask};
	LK4(__lkl__NR_rt_sigaction, s, &l, 0, 8);
}

static void set_blocked(u64 m)
{
	struct lthread *t = lkr_cur;
	m &= ~UNBLOCKABLE;
	t->blocked = m;
	/* 先に知らせる: ydkd は rt_sigprocmask の後に、このマスクで配送できるものを取り出す */
	lk_sig_mask_changed(m);
	if (lkr_sig_mirror && m != t->lkl_mask) {
		LK4(__lkl__NR_rt_sigprocmask, 2 /* SIG_SETMASK */, &m, 0, 8);
		t->lkl_mask = m;
	}
}

void sig_init_from_lkl(void)
{
	struct lthread *t = lkr_cur;
	/* 1 回の往復でまとめて読む (1 つずつだと起動のたびに 64 回) */
	u64 v[64][4], m = 0;
	if (lk_sig_init(v, &m) < 0)
		memset(v, 0xff, sizeof v); /* 読めなければ既定のまま (返り値を負にしておく) */
	for (int s = 1; s <= NSIG_; s++) {
		if (BIT(s) & UNBLOCKABLE)
			continue;
		if ((i64)v[s - 1][0] < 0)
			continue;
		struct lsa l = {v[s - 1][1], v[s - 1][2], v[s - 1][3]};
		/* execve の後は、ハンドラは SIG_DFL に戻っている (ydkd が戻す) */
		act[s].handler = l.handler == H_IGN ? H_IGN : H_DFL;
		act[s].flags = l.flags;
		act[s].mask = l.mask;
	}
	t->blocked = t->lkl_mask = m & ~UNBLOCKABLE;
	lk_sig_mask_changed(t->blocked);
}

/* clone3 の CLONE_CLEAR_SIGHAND (子で呼ぶ): ハンドラを既定に戻す。無視しているものはそのまま */
void sig_clear_handlers(void)
{
	for (int s = 1; s <= NSIG_; s++) {
		if (act[s].handler <= H_IGN)
			continue;
		act[s].handler = H_DFL;
		act[s].flags = 0;
		act[s].mask = 0;
		mirror_action(s);
	}
}

void *sig_actions_copy(void)
{
	struct ksa *c = malloc(sizeof act_proc);
	if (!c)
		return NULL;
	AcquireSRWLockShared(&act_lock);
	memcpy(c, act, sizeof act_proc);
	ReleaseSRWLockShared(&act_lock);
	return c;
}

void sig_actions_free(struct lthread *t)
{
	free(t->sigacts);
	t->sigacts = NULL;
}

void sig_actions_adopt(struct lthread *t)
{
	if (!t->sigacts)
		return;
	memcpy(act_proc, t->sigacts, sizeof act_proc);
	sig_actions_free(t);
}

void sig_init_thread(struct lthread *t, const struct lthread *parent)
{
	/* clone はマスクを引き継ぐ (LKL のタスクも複製元のマスクを受け継いでいる)。代わりのスタックは引き継がない */
	t->blocked = t->lkl_mask = parent->blocked;
	t->pending = 0;
	t->altstack.sp = t->altstack.size = 0;
	t->altstack.flags = SS_DISABLE;
}

/* LKL から届いたシグナルを受け取る */
static void drain(void)
{
	struct lthread *t = lkr_cur;
	struct lk_siginfo si;
	while (lk_sig_fetch(&si)) {
		int s = si.sig;
		if (lkr_verbose >= 2)
			lkr_log("スレッド %ld: シグナル %d を受け取りました (si_signo %d, si_code %d)", t->tid, s,
				*(int32_t *)si.info, *(int32_t *)(si.info + 8));
		if (s < 1 || s > NSIG_ || ignored(s))
			continue;
		t->pending |= BIT(s);
		memcpy(t->pinfo[s], si.info, 128);
	}
	u64 ls = __atomic_exchange_n(&t->local_sig, 0, __ATOMIC_SEQ_CST);
	u64 li = ls ? __atomic_fetch_and(&t->local_info_set, ~ls, __ATOMIC_SEQ_CST) & ls : 0;
	for (int s = 1; ls && s <= NSIG_; s++) {
		if (!(ls & BIT(s)) || ignored(s))
			continue;
		t->pending |= BIT(s);
		if (li & BIT(s)) {
			/* POSIX のタイマー (SI_TIMER、タイマーの番号、overrun、sigev_value。thread_post_info) */
			memcpy(t->pinfo[s], t->local_info[s], 128);
			continue;
		}
		memset(t->pinfo[s], 0, 128);
		*(int32_t *)t->pinfo[s] = s;
		*(int32_t *)(t->pinfo[s] + 8) = 0x80; /* SI_KERNEL */
	}
}

int sig_actionable(void)
{
	drain();
	return (lkr_cur->pending & ~lkr_cur->blocked) != 0;
}

/* --- 一時的なマスク (sigsuspend、ppoll、pselect6) --------------------------- */
void sig_tempmask_begin(u64 m)
{
	struct lthread *t = lkr_cur;
	t->saved_mask = t->blocked;
	t->saved_valid = 1;
	t->blocked = m & ~UNBLOCKABLE;
	/* LKL の syscall 自身が一時的なマスクを入れる。ydkd がシグナルを取り出すときのために知らせる */
	t->lkl_mask = t->blocked;
	lk_sig_mask_changed(t->blocked);
}

void sig_tempmask_end(i64 r)
{
	struct lthread *t = lkr_cur;
	if (!t->saved_valid)
		return;
	/* 配送のときに sigframe に元のマスクを積む。epoll_pwait はやり直しの値でなく -EINTR を返す (Linux も
	 * restore_saved_sigmask_unless(ret == -EINTR))。先に戻すと、ふだん全部ブロックするプログラム (foot) では
	 * ハンドラが呼ばれない */
	if ((sig_is_restart(r) || r == -EINTR_) && sig_actionable())
		return;
	t->saved_valid = 0;
	t->lkl_mask = ~0ull; /* LKL の側は一時的なマスクのままのことがあるので必ず入れ直す */
	set_blocked(t->saved_mask);
}

static i64 do_sigsuspend(u64 m)
{
	struct lthread *t = lkr_cur;
	sig_tempmask_begin(m);
	for (;;) {
		if (sig_actionable())
			return -ERESTARTNOHAND; /* 配送で EINTR になる */
		u64 lm = t->blocked;
		i64 r = LK2(__lkl__NR_rt_sigsuspend, &lm, 8);
		t->lkl_mask = t->blocked; /* LKL は sigsuspend のマスクを元に戻さない (戻すのは do_signal) */
		if (!sig_is_restart(r) && r != -EINTR_) {
			sig_tempmask_end(0);
			return r;
		}
	}
}

/* --- syscall --------------------------------------------------------------- */
enum {
	X_rt_sigaction = 13, X_rt_sigprocmask = 14, X_rt_sigreturn = 15, X_pause = 34,
	X_rt_sigpending = 127, X_rt_sigtimedwait = 128, X_rt_sigsuspend = 130, X_sigaltstack = 131,
};

int sig_syscall(u64 nr, const i64 *a, i64 *ret)
{
	struct lthread *t = lkr_cur;
	switch (nr) {
	case X_rt_sigaction: {
		int s = (int)a[0];
		if (a[3] != 8 || s < 1 || s > NSIG_ || (a[1] && (BIT(s) & UNBLOCKABLE))) {
			*ret = -EINVAL_;
			return 1;
		}
		struct ksa old = act_get(s), nw;
		if (a[1] && uc_copy(&nw, (void *)a[1], sizeof nw) < 0) {
			*ret = -14; /* EFAULT */
			return 1;
		}
		if (a[1]) {
			nw.flags &= UAPI_SA_FLAGS;
			AcquireSRWLockExclusive(&act_lock);
			old = act[s];
			act[s] = nw;
			act[s].mask &= ~UNBLOCKABLE;
			ReleaseSRWLockExclusive(&act_lock);
			if (ignored(s))
				t->pending &= ~BIT(s); /* 無視にしたら保留中のものは捨てる */
			mirror_action(s);
		}
		old.flags &= UAPI_SA_FLAGS;
		*ret = a[2] && uc_copy((void *)a[2], &old, sizeof old) < 0 ? -14 : 0;
		return 1;
	}
	case X_rt_sigprocmask: {
		if (a[3] != 8) {
			*ret = -EINVAL_;
			return 1;
		}
		u64 old = t->blocked;
		u64 set = 0;
		if (a[1] && uc_copy(&set, (void *)a[1], 8) < 0) {
			*ret = -14;
			return 1;
		}
		if (a[1]) {
			switch (a[0]) {
			case 0:
				set_blocked(t->blocked | set);
				break;
			case 1:
				set_blocked(t->blocked & ~set);
				break;
			case 2:
				set_blocked(set);
				break;
			default:
				*ret = -EINVAL_;
				return 1;
			}
		}
		*ret = a[2] && uc_copy((void *)a[2], &old, 8) < 0 ? -14 : 0;
		return 1;
	}
	case X_rt_sigpending: {
		u64 l = 0;
		if (lkr_sig_mirror)
			LK2(__lkl__NR_rt_sigpending, &l, 8);
		drain();
		l |= t->pending & t->blocked;
		*ret = uc_copy((void *)a[0], &l, 8) < 0 ? -14 : 0;
		return 1;
	}
	case X_rt_sigsuspend:
		{
			u64 m;
			*ret = a[1] != 8 ? -EINVAL_ : uc_copy(&m, (void *)a[0], 8) < 0 ? -14 : do_sigsuspend(m);
		}
		return 1;
	case X_pause:
		*ret = do_sigsuspend(t->blocked);
		return 1;
	case X_rt_sigtimedwait: {
		/* もう受け取ってあるものを先に返し、無ければ LKL で待つ */
		drain();
		u64 set;
		if (uc_copy(&set, (void *)a[0], 8) < 0) {
			*ret = -14;
			return 1;
		}
		set &= t->pending;
		if (set) {
			int s = __builtin_ctzll(set) + 1;
			t->pending &= ~BIT(s);
			*ret = a[1] && uc_copy((void *)a[1], t->pinfo[s], 128) < 0 ? -14 : s;
			return 1;
		}
		return 0;
	}
	case X_sigaltstack: {
		struct ss {
			u64 sp;
			u32 flags, pad;
			u64 size;
		} ssv, *ss = NULL;
		/* 代わりのスタックの上で呼ばれたら SS_ONSTACK を返し、変えようとしたら EPERM (Linux と同じ) */
		int onstack = on_altstack(t, t->sys_rsp);
		struct ss old = {t->altstack.sp, onstack ? SS_ONSTACK : t->altstack.flags, 0, t->altstack.size};
		if (a[0]) {
			if (uc_copy(&ssv, (void *)a[0], sizeof ssv) < 0) {
				*ret = -14;
				return 1;
			}
			ss = &ssv;
		}
		if (ss && onstack) {
			*ret = -1; /* EPERM */
			return 1;
		}
		if (ss) {
			if (ss->flags & ~(SS_DISABLE | 0x80000000u /* SS_AUTODISARM */)) {
				*ret = -EINVAL_;
				return 1;
			}
			if (ss->flags & SS_DISABLE) {
				t->altstack.sp = t->altstack.size = 0;
				t->altstack.flags = SS_DISABLE;
			} else {
				if (ss->size < 2048) {
					*ret = -ENOMEM_;
					return 1;
				}
				t->altstack.sp = ss->sp;
				t->altstack.size = ss->size;
				t->altstack.flags = 0;
				/* ハンドラはこのスタックの上で動く。予約だけ (遅延コミット) だと例外の記録を積めない */
				mem_commit_range(ss->sp, ss->size);
			}
		}
		*ret = a[1] && uc_copy((void *)a[1], &old, sizeof old) < 0 ? -14 : 0;
		return 1;
	}
	case X_rt_sigreturn:
		/* VEH の int3 の経路で処理する (速い経路には載せていない) */
		*ret = -ENOMEM_;
		return 1;
	}
	return 0;
}

/* --- sigframe -------------------------------------------------------------- */
struct sigcontext_x86 {
	u64 r8, r9, r10, r11, r12, r13, r14, r15;
	u64 rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
	u16 cs, gs, fs, ss;
	u64 err, trapno, oldmask, cr2;
	u64 fpstate;
	u64 reserved1[8];
};
struct ucontext_x86 {
	u64 uc_flags, uc_link;
	u64 ss_sp;
	u32 ss_flags, pad;
	u64 ss_size;
	struct sigcontext_x86 mc;
	u64 sigmask;
};
struct rt_sigframe {
	u64 pretcode;
	struct ucontext_x86 uc;
	u8 info[128];
};
_Static_assert(sizeof(struct sigcontext_x86) == 256, "sigcontext");
_Static_assert(sizeof(struct ucontext_x86) == 304, "ucontext");

/* fpstate: xsave の形 (legacy 512 + ヘッダ 64 + AVX 256) と末尾の FP_XSTATE_MAGIC2 */
#define FP_SIZE (512 + 64 + 256)
#define FP_MAGIC1 0x46505853u
#define FP_MAGIC2 0x46505845u

/*
 * CONTEXT の XSTATE の AVX (ymm の上位) の領域。XSTATE が無ければ NULL。*used に AVX が初期状態でないか (XSTATE のマスクの
 * ビット) を返す。初期状態 (ymm の上位が全部 0。VZEROUPPER の後や、Go の memclr のループの中) のとき、Windows は領域を
 * 書かないので前の中身 (ゴミ) が残っている。LocateXStateFeature はそれでも領域を返すので、マスクを見ないとゴミを
 * 積んで戻し、memclr が 0 のはずの ymm0 の上位で書いて、0 のはずのメモリの 32 バイトごとの後ろ半分にゴミが入った
 * (Go のコンパイラの internal compiler error、「bad map state」、GC の SIGSEGV)
 */
static u8 *avx_area(CONTEXT *c, int *used)
{
	DWORD64 m = 0;
	DWORD len = 0;
	*used = 0;
	if ((c->ContextFlags & CONTEXT_XSTATE) != CONTEXT_XSTATE || !GetXStateFeaturesMask(c, &m))
		return NULL;
	u8 *p = LocateXStateFeature(c, XSTATE_AVX, &len);
	if (!p || len < 256)
		return NULL;
	*used = (m & XSTATE_MASK_AVX) != 0;
	return p;
}

static void fp_save(CONTEXT *c, u8 *fp)
{
	memset(fp, 0, FP_SIZE + 4);
	memcpy(fp, &c->FltSave, 512);
	u64 features = 3; /* x87 | SSE */
	int used;
	u8 *y = avx_area(c, &used);
	/* AVX が初期状態なら積まない (xstate_bv のビットが 0 = 初期状態。Linux の XSAVE と同じ) */
	if (y && used) {
		memcpy(fp + 576, y, 256);
		features |= 4;
	}
	*(u32 *)(fp + 464) = FP_MAGIC1;
	*(u32 *)(fp + 468) = FP_SIZE + 4;
	*(u64 *)(fp + 472) = features;
	*(u32 *)(fp + 480) = FP_SIZE;
	*(u64 *)(fp + 512) = features; /* xstate_bv */
	*(u32 *)(fp + FP_SIZE) = FP_MAGIC2;
}

static void fp_restore(CONTEXT *c, const u8 *fp)
{
	memcpy(&c->FltSave, fp, 512);
	c->MxCsr = c->FltSave.MxCsr;
	int used;
	if (!avx_area(c, &used))
		return;
	/* フレームに AVX があれば戻し、無ければ初期状態 (ymm の上位を 0) にする (Linux の XRSTOR と同じ)。ハンドラが ymm を
	 * 使った後の状態のまま戻らないように */
	DWORD64 m = 0;
	GetXStateFeaturesMask(c, &m);
	if (*(const u32 *)(fp + 464) == FP_MAGIC1 && (*(const u64 *)(fp + 512) & 4)) {
		SetXStateFeaturesMask(c, m | XSTATE_MASK_AVX);
		DWORD len = 0;
		u8 *y = LocateXStateFeature(c, XSTATE_AVX, &len);
		if (y && len >= 256)
			memcpy(y, fp + 576, 256);
	} else {
		SetXStateFeaturesMask(c, m & ~XSTATE_MASK_AVX);
	}
}

/*
 * ハンドラへの入口。VEH が rsp を sigframe の位置に、rip をここに、rsi をそのスレッドの
 * struct sigtramp にして戻ってくる。組み立て済みの sigframe と fpstate を rsp の位置にコピーし、
 * ハンドラの引数を入れて飛ぶ。ydkproc の中のコードなので、監視スレッドはここで割り込まない (is_linux_code)
 */
_Static_assert(offsetof(struct sigtramp, buf) == 64, "sigtramp の配置");
void lkr_sig_tramp(void);
__asm__(".text\n"
	".globl lkr_sig_tramp\n"
	"lkr_sig_tramp:\n"
	"	cld\n"
	"	mov %rsi, %r11\n"
	"	mov 0(%r11), %rcx\n"
	"	lea 64(%r11), %rsi\n"
	"	mov %rsp, %rdi\n"
	"	rep movsb\n"
	"	mov 8(%r11), %rdi\n"
	"	mov 16(%r11), %rsi\n"
	"	mov 24(%r11), %rdx\n"
	"	mov 32(%r11), %r11\n"
	"	xor %eax, %eax\n"
	"	jmp *%r11\n");

static int on_altstack(const struct lthread *t, u64 sp)
{
	return !(t->altstack.flags & SS_DISABLE) && sp > t->altstack.sp && sp <= t->altstack.sp + t->altstack.size;
}

/*
 * ハンドラが動くスタックの、fork の子と共有している読むだけのページを書けるようにする (sys.c の mem_cow_stack)。代わりの
 * スタックならその全体 (上から 1MB まで)、ふつうのスタックなら新しい sp の下 64KB から元の rsp まで
 */
static void cow_stack_for(const struct lthread *t, u64 sp, u64 rsp, int onstack)
{
	u64 lo, hi;
	if (onstack) {
		hi = t->altstack.sp + t->altstack.size;
		lo = t->altstack.size > (1ull << 20) ? hi - (1ull << 20) : t->altstack.sp;
	} else {
		hi = rsp;
		lo = sp > (64ull << 10) ? sp - (64ull << 10) : 0;
	}
	mem_cow_stack(lo, hi);
}

/*
 * 中断された syscall をやり直すように c を書き換える (Linux は rax = 番号、rip を syscall 命令に戻す)。
 * 速い経路にした syscall 命令は int3 になっていて、そこからやり直すと VEH の経路になる (Windows が例外の記録を
 * Linux のスタックに積み、Go のゴルーチンのスタックからはみ出す)。トランポリンの中の、コピーした命令の次に戻す
 */
static void restart_syscall_at(CONTEXT *c, u64 sysnr)
{
	u64 site = c->Rip - 2, t = fast_restart_target(site);
	c->Rax = sysnr;
	c->Rip = t ? t : site;
}

/* --- i386 のシグナル (internal/ia32.md。Linux の arch/x86/kernel/signal_32.c と同じ形) ------------------------- */
struct sigcontext_32 {
	u16 gs, gsh, fs, fsh, es, esh, ds, dsh;
	u32 di, si, bp, sp, bx, dx, cx, ax;
	u32 trapno, err, ip;
	u16 cs, csh;
	u32 flags, sp_at_signal;
	u16 ss, ssh;
	u32 fpstate, oldmask, cr2;
};
struct ucontext_ia32 {
	u32 uc_flags, uc_link;
	u32 ss_sp;
	int32_t ss_flags;
	u32 ss_size;
	struct sigcontext_32 mc;
	u64 sigmask;
} __attribute__((packed));
struct rt_sigframe_ia32 {
	u32 pretcode;
	int32_t sig;
	u32 pinfo, puc;
	u8 info[128];
	struct ucontext_ia32 uc;
	u8 retcode[8];
} __attribute__((packed));
/* SA_SIGINFO の無いハンドラの古い形 (sigreturn 119 で戻る) */
struct sigframe_ia32 {
	u32 pretcode;
	int32_t sig;
	struct sigcontext_32 sc;
	u8 fpstate_unused[624];
	u32 extramask;
	u8 retcode[8];
} __attribute__((packed));
_Static_assert(sizeof(struct sigcontext_32) == 88, "sigcontext_32");
_Static_assert(sizeof(struct ucontext_ia32) == 116, "ucontext_ia32");
/* fpstate: 112 バイトの fsave の形 (ここでは 0。magic 0 は「後ろに fxsave あり」) と fxsave の 512 バイト */
#define FP32_SIZE (112 + 512)

/* x86-64 の siginfo を i386 の形に (共用体の始まりが 16 から 12 に、ポインタと long と clock_t が 4 バイトに) */
void sig_siginfo_to32(const u8 *si, u8 *o)
{
	memset(o, 0, 128);
	memcpy(o, si, 12);
	int32_t signo, code;
	memcpy(&signo, si, 4);
	memcpy(&code, si + 8, 4);
	if (code > 0 && (signo == S_SEGV || signo == S_BUS || signo == 4 || signo == 8 || signo == 5)) {
		memcpy(o + 12, si + 16, 4); /* si_addr */
	} else if (code > 0 && signo == 17) {
		memcpy(o + 12, si + 16, 12); /* pid uid status */
		int32_t ut = (int32_t) * (const i64 *)(si + 32), st = (int32_t) * (const i64 *)(si + 40);
		memcpy(o + 24, &ut, 4);
		memcpy(o + 28, &st, 4);
	} else if (signo == 31 && code == 1) { /* SYS_SECCOMP: call_addr (4 バイト)、syscall、arch */
		memcpy(o + 12, si + 16, 4);
		memcpy(o + 16, si + 24, 4);
		memcpy(o + 20, si + 28, 4);
	} else if (code > 0 && signo == 29) {
		int32_t band = (int32_t) * (const i64 *)(si + 16);
		memcpy(o + 12, &band, 4);
		memcpy(o + 16, si + 24, 4); /* fd */
	} else {
		memcpy(o + 12, si + 16, 12); /* pid uid (tid overrun) と sigval の下位 */
	}
}

/* 互換モードのハンドラへ: lkr_sig_tramp と同じくフレームを rsp にコピーし、eax = sig、edx = info、ecx = uc で lretq */
void lkr_sig_tramp32(void);
__asm__(".text\n"
	".globl lkr_sig_tramp32\n"
	"lkr_sig_tramp32:\n"
	"	cld\n"
	"	mov %rsi, %r11\n"
	"	mov 0(%r11), %rcx\n"
	"	lea 64(%r11), %rsi\n"
	"	mov %rsp, %rdi\n"
	"	rep movsb\n"
	"	mov 8(%r11), %eax\n"
	"	mov 16(%r11), %edx\n"
	"	mov 24(%r11), %ecx\n"
	"	pushq $0x23\n"
	"	pushq 32(%r11)\n"
	"	lretq\n");

static void fill_sc32(struct sigcontext_32 *m, const CONTEXT *c, u64 fpdst, u64 oldmask, int s, const u8 *info)
{
	m->gs = 0x63, m->fs = (u16)c->SegFs, m->es = 0x2b, m->ds = 0x2b;
	m->di = (u32)c->Rdi, m->si = (u32)c->Rsi, m->bp = (u32)c->Rbp, m->sp = (u32)c->Rsp;
	m->bx = (u32)c->Rbx, m->dx = (u32)c->Rdx, m->cx = (u32)c->Rcx, m->ax = (u32)c->Rax;
	m->ip = (u32)c->Rip, m->cs = 0x23, m->flags = c->EFlags, m->sp_at_signal = (u32)c->Rsp, m->ss = 0x2b;
	m->fpstate = (u32)fpdst;
	m->oldmask = (u32)oldmask;
	if (s == S_SEGV || s == S_BUS)
		m->cr2 = (u32) * (const u64 *)(info + 16);
}

static void setup_frame32(CONTEXT *c, int s, const struct ksa *a, const u8 *info)
{
	struct lthread *t = lkr_cur;
	int rt = (a->flags & 4 /* SA_SIGINFO */) != 0;
	t->busy = 1;
	u64 sp = (u32)c->Rsp;
	int onstack = on_altstack(t, sp);
	if ((a->flags & SA_ONSTACK) && !(t->altstack.flags & SS_DISABLE) && !onstack) {
		sp = t->altstack.sp + t->altstack.size;
		onstack = 1;
	}
	sp = (sp - FP32_SIZE) & ~63ull;
	u64 fpdst = sp;
	sp -= rt ? sizeof(struct rt_sigframe_ia32) : sizeof(struct sigframe_ia32);
	sp = ((sp + 4) & ~15ull) - 4; /* ハンドラの入口で (esp + 4) が 16 の倍数 */
	if (onstack && !on_altstack(t, sp))
		lk_sigexit(S_SEGV);
	cow_stack_for(t, sp, (u32)c->Rsp, onstack);
	struct sigtramp *tr = &t->tramp;
	u8 *fp = tr->buf + (fpdst - sp);
	memset(tr->buf, 0, fpdst + FP32_SIZE - sp);
	u64 oldmask = t->saved_valid ? t->saved_mask : t->blocked;
	t->saved_valid = 0;
	u32 pinfo = 0, puc = 0;
	if (rt) {
		struct rt_sigframe_ia32 *f = (struct rt_sigframe_ia32 *)tr->buf;
		/* retcode (movl $173,%eax; int $0x80) は gdb などが見る印として置くだけ */
		f->retcode[0] = 0xb8;
		f->retcode[1] = 173;
		f->retcode[5] = 0xcd;
		f->retcode[6] = 0x80;
		/* sa_restorer が無ければ vDSO の __kernel_rt_sigreturn (Linux の i386 と同じ。glibc は vDSO があると付けない) */
		f->pretcode = (a->flags & SA_RESTORER) ? (u32)a->restorer : (u32)ia32_vdso_base() + 0x800 + 0x110;
		f->sig = s;
		f->pinfo = pinfo = (u32)(sp + offsetof(struct rt_sigframe_ia32, info));
		f->puc = puc = (u32)(sp + offsetof(struct rt_sigframe_ia32, uc));
		sig_siginfo_to32(info, f->info);
		f->uc.ss_sp = (u32)t->altstack.sp;
		f->uc.ss_flags = on_altstack(t, (u32)c->Rsp) ? SS_ONSTACK : (int32_t)t->altstack.flags;
		f->uc.ss_size = (u32)t->altstack.size;
		struct sigcontext_32 m;
		memset(&m, 0, sizeof m);
		fill_sc32(&m, c, fpdst, oldmask, s, info);
		memcpy(&f->uc.mc, &m, sizeof m);
		f->uc.sigmask = oldmask;
	} else {
		/* 古い形: popl %eax; movl $119,%eax; int $0x80 */
		struct sigframe_ia32 *f = (struct sigframe_ia32 *)tr->buf;
		f->retcode[0] = 0x58;
		f->retcode[1] = 0xb8;
		f->retcode[2] = 119;
		f->retcode[6] = 0xcd;
		f->retcode[7] = 0x80;
		f->pretcode = (a->flags & SA_RESTORER) ? (u32)a->restorer : (u32)ia32_vdso_base() + 0x800 + 0x100;
		f->sig = s;
		struct sigcontext_32 m;
		memset(&m, 0, sizeof m);
		fill_sc32(&m, c, fpdst, oldmask, s, info);
		memcpy(&f->sc, &m, sizeof m);
		f->extramask = (u32)(oldmask >> 32);
	}
	memcpy(fp + 112, &c->FltSave, 512);
	t->busy = 0;

	u64 nb = t->blocked | a->mask;
	if (!(a->flags & SA_NODEFER))
		nb |= BIT(s);
	set_blocked(nb);
	if (a->flags & SA_RESETHAND) {
		AcquireSRWLockExclusive(&act_lock);
		if (act[s].handler == a->handler) {
			act[s].handler = H_DFL;
			act[s].flags &= ~SA_RESETHAND;
		}
		ReleaseSRWLockExclusive(&act_lock);
		mirror_action(s);
	}
	tr->len = fpdst + FP32_SIZE - sp;
	tr->rdi = (u64)s;
	tr->rsi = pinfo;
	tr->rdx = puc;
	tr->handler = (u32)a->handler;
	c->Rsp = sp;
	c->Rip = (u64)lkr_sig_tramp32;
	c->SegCs = 0x33; /* スタブは 64 ビット (ia32_fix_resume に触らせない) */
	c->Rsi = (u64)tr;
	c->EFlags &= ~(0x400ull | 0x100ull | 0x40000ull);
	c->MxCsr = 0x1f80;
	c->FltSave.MxCsr = 0x1f80;
	c->FltSave.ControlWord = 0x37f;
}

/* sigcontext_32 から戻す */
static void restore_sc32(CONTEXT *c, const struct sigcontext_32 *m)
{
	c->Rdi = m->di, c->Rsi = m->si, c->Rbp = m->bp, c->Rsp = m->sp;
	c->Rbx = m->bx, c->Rdx = m->dx, c->Rcx = m->cx, c->Rax = m->ax;
	c->Rip = m->ip;
	c->SegCs = 0x23;
	const u64 user = 0x0cd5ull | 0x40000ull;
	c->EFlags = (c->EFlags & ~user) | (m->flags & user);
	if (m->fpstate) {
		u8 fx[512];
		if (uc_copy(fx, (void *)(uintptr_t)(m->fpstate + 112), sizeof fx) >= 0) {
			memcpy(&c->FltSave, fx, 512);
			c->MxCsr = c->FltSave.MxCsr;
		}
	}
}

/* i386 の sigreturn (119、古い形): __restore が popl %eax をした後なので、フレームは esp - 8 */
void sig_sigreturn32_old(CONTEXT *c)
{
	struct sigframe_ia32 f;
	if (uc_copy(&f, (void *)(uintptr_t)((u32)c->Rsp - 8), sizeof f) < 0) {
		lkr_log("i386: sigreturn のフレームを読めません (esp 0x%llx)", (unsigned long long)c->Rsp);
		lk_sigexit(S_SEGV);
	}
	struct sigcontext_32 m;
	memcpy(&m, &f.sc, sizeof m);
	restore_sc32(c, &m);
	set_blocked((u64)m.oldmask | (u64)f.extramask << 32);
	sig_deliver(c, 0, 0);
}
/* i386 の rt_sigreturn: esp はハンドラの ret で pretcode を外した後 (フレームの 4 バイト先) */
void sig_sigreturn32(CONTEXT *c)
{
	struct rt_sigframe_ia32 f;
	if (uc_copy(&f, (void *)(uintptr_t)((u32)c->Rsp - 4), sizeof f) < 0) {
		lkr_log("i386: rt_sigreturn のフレームを読めません (esp 0x%llx)", (unsigned long long)c->Rsp);
		lk_sigexit(S_SEGV);
	}
	struct sigcontext_32 m;
	memcpy(&m, &f.uc.mc, sizeof m);
	restore_sc32(c, &m);
	set_blocked(f.uc.sigmask);
	sig_deliver(c, 0, 0);
}

/* シグナル s のハンドラを呼ぶように c を書き換える。from_syscall なら中断された syscall の再実行を決める */
static void setup_frame(CONTEXT *c, int s, const struct ksa *a, const u8 *info, int from_syscall, u64 sysnr)
{
	struct lthread *t = lkr_cur;
	if (from_syscall && sig_is_restart((i64)c->Rax)) {
		i64 r = (i64)c->Rax;
		if (r == -ERESTARTNOHAND || r == -ERESTART_RESTARTBLOCK ||
		    (r == -ERESTARTSYS && !(a->flags & SA_RESTART))) {
			c->Rax = (u64)-EINTR_;
		} else {
			/* ハンドラから戻ったら syscall をやり直す */
			restart_syscall_at(c, sysnr);
		}
	}
	if (c->SegCs == 0x23) {
		setup_frame32(c, s, a, info);
		return;
	}
	if (!(a->flags & SA_RESTORER)) {
		lkr_log("シグナル %d のハンドラに sa_restorer がありません", s);
		lk_sigexit(S_SEGV);
	}

	t->busy = 1;
	u64 sp = c->Rsp;
	int onstack = on_altstack(t, sp);
	if ((a->flags & SA_ONSTACK) && !(t->altstack.flags & SS_DISABLE) && !onstack) {
		sp = t->altstack.sp + t->altstack.size;
		onstack = 1;
	} else {
		sp -= 128; /* red zone */
	}
	sp = (sp - (FP_SIZE + 4)) & ~63ull;
	u64 fpdst = sp;
	sp -= sizeof(struct rt_sigframe);
	sp = (sp & ~15ull) - 8; /* ハンドラの入口で rsp+8 が16の倍数 (call の直後と同じ) */
	/* 代わりのスタックの上で、sigframe がその下端からはみ出す: Linux (x86) と同じく SIGSEGV で終わる
	 * (get_sigframe が -1 を返し、force_sigsegv で既定の動作になる) */
	if (onstack && !on_altstack(t, sp))
		lk_sigexit(S_SEGV);
	cow_stack_for(t, sp, c->Rsp, onstack);
	/*
	 * Linux のスタックの rsp より下は、いまこの VEH を実行している例外の処理 (CONTEXT を含む) が
	 * 使っているので、ここでは書けない。同じ形でスレッドのバッファに組み立てておき、VEH から戻った後に
	 * lkr_sig_tramp がコピーする
	 */
	struct sigtramp *tr = &t->tramp;
	struct rt_sigframe *f = (struct rt_sigframe *)tr->buf;
	u8 *fp = tr->buf + (fpdst - sp);

	memset(f, 0, sizeof *f);
	f->pretcode = a->restorer;
	f->uc.uc_flags = 0x1 | 0x2; /* UC_FP_XSTATE | UC_SIGCONTEXT_SS */
	f->uc.ss_sp = t->altstack.sp;
	f->uc.ss_flags = on_altstack(t, c->Rsp) ? SS_ONSTACK : t->altstack.flags;
	f->uc.ss_size = t->altstack.size;
	struct sigcontext_x86 *m = &f->uc.mc;
	m->r8 = c->R8, m->r9 = c->R9, m->r10 = c->R10, m->r11 = c->R11;
	m->r12 = c->R12, m->r13 = c->R13, m->r14 = c->R14, m->r15 = c->R15;
	m->rdi = c->Rdi, m->rsi = c->Rsi, m->rbp = c->Rbp, m->rbx = c->Rbx;
	m->rdx = c->Rdx, m->rax = c->Rax, m->rcx = c->Rcx, m->rsp = c->Rsp;
	m->rip = c->Rip, m->eflags = c->EFlags;
	m->cs = 0x33, m->ss = 0x2b;
	m->oldmask = t->saved_valid ? t->saved_mask : t->blocked;
	m->fpstate = fpdst;
	if (s == S_SEGV || s == S_BUS)
		m->cr2 = *(const u64 *)(info + 16);
	f->uc.sigmask = t->saved_valid ? t->saved_mask : t->blocked;
	t->saved_valid = 0;
	memcpy(f->info, info, 128);
	fp_save(c, fp);
	t->busy = 0;

	u64 nb = t->blocked | a->mask;
	if (!(a->flags & SA_NODEFER))
		nb |= BIT(s);
	set_blocked(nb);
	if (a->flags & SA_RESETHAND) {
		AcquireSRWLockExclusive(&act_lock);
		if (act[s].handler == a->handler) {
			act[s].handler = H_DFL;
			act[s].flags &= ~SA_RESETHAND;
		}
		ReleaseSRWLockExclusive(&act_lock);
		mirror_action(s);
	}

	/* VEH から戻ったら lkr_sig_tramp が組み立てた sigframe を sp にコピーし、ハンドラに飛ぶ */
	tr->len = fpdst + FP_SIZE + 4 - sp;
	tr->rdi = s;
	tr->rsi = sp + offsetof(struct rt_sigframe, info);
	tr->rdx = sp + offsetof(struct rt_sigframe, uc);
	tr->handler = a->handler;
	c->Rsp = sp;
	c->Rip = (u64)lkr_sig_tramp;
	c->Rsi = (u64)tr;
	c->EFlags &= ~(0x400ull | 0x100ull | 0x40000ull); /* DF TF AC */
	/* ハンドラは ABI の既定の浮動小数点の状態で始める */
	c->MxCsr = 0x1f80;
	c->FltSave.MxCsr = 0x1f80;
	c->FltSave.ControlWord = 0x37f;
}

static void die_by(int s)
{
	/* 既定の動作が終了 (core を含む)。プロセス全体が終わる */
	lk_sigexit(s);
}

/* ハンドラを呼ばずに syscall から戻る: 一時的なマスクを元に戻す (Linux の restore_saved_sigmask) */
static void restore_saved_mask(void)
{
	struct lthread *t = lkr_cur;
	if (!t->saved_valid)
		return;
	t->saved_valid = 0;
	t->lkl_mask = ~0ull;
	set_blocked(t->saved_mask);
}

void sig_deliver(CONTEXT *c, int from_syscall, u64 sysnr)
{
	struct lthread *t = lkr_cur;
	drain();
	u64 p = t->pending & ~t->blocked;
	if (!p) {
		if (from_syscall && sig_is_restart((i64)c->Rax)) {
			/* 配送するものが無くなった (処理方法が変わったなど): syscall をやり直す */
			restart_syscall_at(c, sysnr);
		}
		if (from_syscall)
			restore_saved_mask();
		return;
	}
	/* 同期的なシグナル (例外と seccomp の SIGSYS) を先に (Linux の next_signal の SYNCHRONOUS_MASK) */
	u64 sync = p & SYNC_MASK;
	int s = __builtin_ctzll(sync ? sync : p) + 1;
	t->pending &= ~BIT(s);
	struct ksa a = act_get(s);
	if (a.handler == H_IGN || (a.handler == H_DFL && ((DEF_IGNORE | DEF_STOP) & BIT(s)))) {
		if (from_syscall && sig_is_restart((i64)c->Rax)) {
			restart_syscall_at(c, sysnr);
		}
		if (from_syscall)
			restore_saved_mask();
		return;
	}
	if (a.handler == H_DFL)
		die_by(s);
	setup_frame(c, s, &a, t->pinfo[s], from_syscall, sysnr);
}

void sig_sigreturn(CONTEXT *c)
{
	struct rt_sigframe *f = (struct rt_sigframe *)(c->Rsp - 8);
	struct sigcontext_x86 *m = &f->uc.mc;
	c->R8 = m->r8, c->R9 = m->r9, c->R10 = m->r10, c->R11 = m->r11;
	c->R12 = m->r12, c->R13 = m->r13, c->R14 = m->r14, c->R15 = m->r15;
	c->Rdi = m->rdi, c->Rsi = m->rsi, c->Rbp = m->rbp, c->Rbx = m->rbx;
	c->Rdx = m->rdx, c->Rax = m->rax, c->Rcx = m->rcx, c->Rsp = m->rsp;
	c->Rip = m->rip;
	/* 戻してよいのは算術フラグと DF、AC だけ */
	const u64 user = 0x0cd5ull | 0x40000ull;
	c->EFlags = (c->EFlags & ~user) | (m->eflags & user);
	if (m->fpstate)
		fp_restore(c, (const u8 *)m->fpstate);
	set_blocked(f->uc.sigmask);
	/* マスクが戻ったことで配送できるようになったもの */
	sig_deliver(c, 0, 0);
}

int sig_handled(int s)
{
	struct lthread *t = lkr_cur;
	return !t->busy && !(t->blocked & BIT(s)) && act[s].handler > H_IGN;
}

void sig_force(CONTEXT *c, int s, int code, u64 addr)
{
	struct lthread *t = lkr_cur;
	struct ksa a = act_get(s);
	if (t->busy || (t->blocked & BIT(s)) || a.handler <= H_IGN) {
		/* ブロック中・無視・既定の動作 (Linux の force_sig と同じく死ぬ)。調べられるよう場所を残す */
		lkr_log("%s (tid %ld): シグナル %d (code %d) で終了します。rip 0x%llx、addr 0x%llx、rsp 0x%llx", lkr_exe, t->tid,
			s, code, (unsigned long long)c->Rip, (unsigned long long)addr, (unsigned long long)c->Rsp);
		die_by(s);
	}
	u8 info[128] = {0};
	*(int32_t *)(info + 0) = s;
	*(int32_t *)(info + 8) = code;
	*(u64 *)(info + 16) = addr;
	setup_frame(c, s, &a, info, 0, 0);
}

/*
 * seccomp の SECCOMP_RET_TRAP (Linux の force_sig_seccomp)。SIGSYS を保留にし、syscall から戻るところ (速い経路の
 * lkr_fast_sigtrap か int3 の経路の sig_deliver) で、ほかのシグナルより先に配送させる。呼んだ側は rax を syscall の番号に
 * する (Chrome のハンドラは si_syscall が rax と、si_call_addr が rip と同じかを確かめる)。ブロックか無視か既定の動作なら、
 * Linux の強制のシグナルと同じく既定の動作 (core を残す終了) になる
 */
void sig_seccomp_trap(u64 nr, u32 data, u64 ip)
{
	struct lthread *t = lkr_cur;
	struct ksa a = act_get(S_SYS);
	if ((t->blocked & BIT(S_SYS)) || a.handler <= H_IGN) {
		lkr_log("%s (tid %ld): seccomp のフィルタが syscall %llu で SIGSYS を送り、受けるハンドラが無いので終わります", lkr_exe,
			t->tid, (unsigned long long)nr);
		die_by(S_SYS);
	}
	u8 *info = t->pinfo[S_SYS];
	memset(info, 0, 128);
	*(int32_t *)(info + 0) = S_SYS;
	*(int32_t *)(info + 4) = (int32_t)data; /* si_errno: フィルタの SECCOMP_RET_DATA */
	*(int32_t *)(info + 8) = 1;            /* SYS_SECCOMP */
	*(u64 *)(info + 16) = ip;               /* si_call_addr: syscall 命令の次 */
	*(int32_t *)(info + 24) = (int32_t)nr;  /* si_syscall */
	*(u32 *)(info + 28) = lkr_ia32 ? 0x40000003u : 0xc000003eu; /* si_arch: AUDIT_ARCH_I386 / X86_64 */
	t->pending |= BIT(S_SYS);
}

/* --- 非同期の配送 (スレッドごとの監視スレッド) ---------------------------------- */
/*
 * 監視スレッドが向け直した場所から元に戻す。戻すのは rip、rsp、rflags だけで、ほかのレジスタは VEH の CONTEXT (int3 の
 * ときの値。監視スレッドは rip と rsp しか書き換えないので、止めたときと同じ) を使う。
 * 止めたときの GetThreadContext の整数のレジスタは信じられない: rt_sigreturn の VEH が NtContinue で戻った直後に止めると、
 * Windows の非揮発のレジスタ (rsi、rdi など) がその前の例外のとき (ハンドラの終わり) の値で返ってくる。Go のハンドラは
 * Linux の呼び出し規約で rbx、rbp、r12〜r15 だけを戻すので、rsi と rdi が違っていた。それを書き戻していたので、
 * ハンドラが差し込んだ asyncPreempt がハンドラの rsi (runtime.sig の番地) と rdi を積み、ゴルーチンが壊れた値で
 * 再開した (Go のコンパイラの internal compiler error、GC の「found bad pointer in Go heap」「bad map state」)
 */
void sig_async_restore(CONTEXT *c)
{
	struct lthread *t = lkr_cur;
	CONTEXT *a = &t->async_ctx;
	c->Rsp = a->Rsp;
	c->Rip = a->Rip;
	c->EFlags = a->EFlags;
	c->SegCs = a->SegCs; /* i386 のプログラムなら互換モード (0x23) に戻る (ia32_fix_resume) */
	t->async_pending = 0;
}

/* Linux のコード (ELF のイメージ、mmap した領域、トランポリン) か。PE のイメージ
 * (ydkproc.exe、ntdll など) にいるなら syscall や例外の処理の途中なので、そこで配送する */
static int is_linux_code(u64 ip)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)ip, &mi, sizeof mi))
		return 0;
	/* トランポリン (速い経路の入口、g の読み書きのスタブ) の中は割り込まない。g の書き込みのスタブは TEB の
	 * 作業用の枠に rax を退避していて、ハンドラの中の同じスタブが上書きする。すぐ抜けるので次の機会に配送する */
	/* ライブラリのコードは読むだけのファイルのビュー (MEM_MAPPED。shm.c の shm_mmap_private) のこともある */
	return mi.Type != MEM_IMAGE && mi.State == MEM_COMMIT && !fast_in_tramp(ip);
}

/*
 * Linux のスレッドを止め、Linux のコードを実行中なら lkr_async_sigtrap (int3) に向けて VEH に入らせる。
 * 1 なら向け直した、-1 ならスレッドが無い。0 なら Linux のコードにいなかったので、後でもう一度。
 *
 * 向け直しは失われることがある: スレッドが別の例外 (書き換えた syscall 命令の int3 など) を Windows が配る途中で
 * 止まっていると、止めたときの文脈は Linux のコードの場所で、VEH はその例外を処理して元の文脈で戻る。すると
 * async_pending が 1 のまま残り、このスレッドにはもう非同期に配送できなくなっていた (Go の CPU プロファイルの
 * サンプルが長く回すほど減って 0 になり、runtime/pprof の試験がやり直しで全部のコアを使い続けた)。向け直しが
 * 効いている間のスレッドは lkr_async_sigtrap か VEH の中 (ydkproc や ntdll) にいて、Linux のコードには戻らない
 * (sig_async_restore が async_pending を 0 にしてから戻る)。async_pending が 1 で Linux のコードにいれば失われた
 * ので、向け直し直す。監視スレッド (watch) は向け直した後も、シグナルが受け取られる (drain がキューと local_sig を
 * 空にする) まで間を空けて確かめる。前は向け直したらすぐ待ちに戻ったので、1 回しか来ないシグナル (stress-ng の
 * 子を止める SIGALRM) は失われたままになり、子が回り続けた
 */
static int try_interrupt(struct lthread *t)
{
	CONTEXT ctx;
	int ok = 0;
	if (SuspendThread(t->handle) == (DWORD)-1)
		return -1; /* スレッドが無い */
	/* rip と rsp だけを読み書きする (整数のレジスタは古い値が返ることがある。sig_async_restore) */
	ctx.ContextFlags = CONTEXT_CONTROL;
	/*
	 * 処理用のスタックの上にいるなら、Linux のコードではない (syscall の処理が呼んだ Windows の関数の中)。WHP は
	 * syscall の途中で、イメージでない実行のページ (ret だけのスタブ) を通る (/dev/kvm の KVM_SET_SREGS など)。
	 * is_linux_code はそれを Linux のコードと見て、向け直しが rsp を処理用のスタックの上端にし、使っている途中の
	 * フレームを上書きして ydkproc が落ちていた (QEMU を起動すると、スタックの上の番地を実行して SIGSEGV)
	 */
	/* i386 のプログラムは互換モード (cs 0x23) のときだけ。vDSO のページの 64 ビットのスタブ (ia32.c) も「イメージでない実行の
	 * ページ」なので、そこで止めると 64 ビットの文脈を i386 のハンドラのフレームにしてしまう */
	if (GetThreadContext(t->handle, &ctx) && is_linux_code(ctx.Rip) && (!lkr_ia32 || ctx.SegCs == 0x23) &&
	    !(t->kstack && ctx.Rsp >= (u64)t->kstack && ctx.Rsp < (u64)t->kstack + KSTACK_SIZE)) {
		static int warned;
		if (t->async_pending && !warned++)
			lkr_log("スレッド %ld: シグナルの向け直しが失われていたので、向け直し直します", t->tid);
		t->async_ctx = ctx;
		t->async_pending = 1;
		ctx.Rip = (u64)lkr_async_sigtrap;
		ctx.SegCs = 0x33; /* i386 のプログラムでも向け先は 64 ビット (元の cs は async_ctx にある) */
		/* VEH (Windows が積む例外の記録を含む) は処理用のスタックで動かす。無ければ red zone の下。
		 * 元の rsp は async_ctx にある */
		if (t->kstack)
			ctx.Rsp = (u64)(t->kstack + KSTACK_SIZE - 128) - 8;
		else
			ctx.Rsp = ((ctx.Rsp - 256) & ~15ull) - 8;
		ok = SetThreadContext(t->handle, &ctx);
		if (!ok)
			t->async_pending = 0;
	}
	ResumeThread(t->handle);
	return ok;
}

/* スロットのキューにシグナルが入っているか (監視スレッドから、そのスレッドの分を見る) */
static int queued(struct lthread *t)
{
	/* lk_sig_queued は呼んだスレッドの通信路を見るので、監視スレッドはそのスレッドの通信路につなぐ */
	return lk_sig_queued();
}

/*
 * 監視スレッドは Linux のスレッドが終わっても終わらせず、MON_MAX 個まで眠らせて次の Linux のスレッドに使い回す
 * (作って終わらせるのに、スレッドの作成と終了のたびに 50µs ほどかかっていた)。同じプロセスの中のことなので、守りの
 * 境界は変わらない。fork の子には眠っているものは無い (sig_after_fork が表を空にする)
 */
#define MON_MAX 16
struct mon {
	struct mon *next;
	HANDLE go;     /* t が決まった (眠っているときだけ鳴らす) */
	HANDLE parked; /* t を手放した (sig_monitor_stop が待つ) */
	struct lthread *volatile t;
	volatile LONG sleeping; /* go で眠っている (sig_monitor_start が見る) */
	volatile LONG quit;     /* 使い回さずに終わる */
	volatile LONG quit_sent; /* quit を立てた側が go を鳴らし終えた (それまで監視スレッドは go を閉じず、m を解放しない) */
};
/* 手放した後に次のスレッドを回って待つ長さ (TSC のサイクル。3GHz で約 50µs。thread.c の WORKER_SPIN と同じ考え) */
#define MON_SPIN 150000ull
static struct mon *mon_idle;
static int mon_n;
static SRWLOCK mon_lock = SRWLOCK_INIT;

static void watch(struct lthread *t);

static DWORD WINAPI sig_thread(void *arg)
{
	struct mon *m = arg;
	for (;;) {
		struct lthread *t = m->t;
		lk_thread_attach(t->rpc); /* lk_sig_queued のため (送受信はしない) */
		watch(t);
		lk_thread_attach(NULL);
		m->t = NULL;
		SetEvent(m->parked);
		/* 次のスレッドを少し回って待ち、来なければ眠る。sig_monitor_start は t を書いてから sleeping を見る */
		struct lthread *n = NULL;
		for (u64 t0 = __rdtsc(); !(n = __atomic_load_n(&m->t, __ATOMIC_ACQUIRE)) && !m->quit && __rdtsc() - t0 < MON_SPIN;)
			_mm_pause();
		while (!n && !m->quit) {
			__atomic_store_n(&m->sleeping, 1, __ATOMIC_SEQ_CST);
			if (!(n = __atomic_load_n(&m->t, __ATOMIC_SEQ_CST)) && !m->quit &&
			    WaitForSingleObject(m->go, INFINITE) != WAIT_OBJECT_0)
				break;
			__atomic_store_n(&m->sleeping, 0, __ATOMIC_SEQ_CST);
			n = __atomic_load_n(&m->t, __ATOMIC_SEQ_CST);
		}
		if (!n)
			break;
	}
	/* 回って待つ間に quit を見て抜けたとき、sig_monitor_stop はまだ go を鳴らしている途中かもしれない。先に閉じると
	 * 閉じたハンドルを鳴らし (厳しいハンドルの確かめで例外になり、Linux のプロセスに SIGSEGV が届いていた。stress-ng の
	 * pthread)、解放した m を読む */
	if (__atomic_load_n(&m->quit, __ATOMIC_SEQ_CST))
		while (!__atomic_load_n(&m->quit_sent, __ATOMIC_ACQUIRE))
			_mm_pause();
	CloseHandle(m->go);
	CloseHandle(m->parked);
	free(m);
	return 0;
}

static void watch(struct lthread *t)
{
	for (;;) {
		if (WaitForSingleObject(t->sig_evt, INFINITE) != WAIT_OBJECT_0 || t->exiting)
			break;
		/* ydkd がこのプロセスを外から終わらせるところ (SIGKILL など): 先に robust list をたどる (lkp.h の robust_req) */
		if (lk_kill_robust_requested()) {
			thread_robust_kill();
			continue;
		}
		/* Linux のスレッドが syscall の途中なら、戻るときに受け取るので待つだけでよい。
		 * futex で待っていれば起こし (-ERESTARTSYS で戻る)、Linux のコードにいるときは止めて書き換える。
		 * Linux のコードにいなければ (VEH の中、Windows の関数の中など) 間を空けてやり直す。1ms ごとに止めに行くと、
		 * 回り続けるスレッドが多いときに 1 秒に数千回スレッドを止めて書き換えることになる (Windows Defender が
		 * Behavior:Win32/DefenseEvasion.A!ml で lkl.dll を消した) ので、1ms から倍にして 16ms まで延ばす */
		DWORD delay = 1;
		while (!t->exiting) {
			int q = queued(t);
			if (!q && !__atomic_load_n(&t->local_sig, __ATOMIC_SEQ_CST))
				break;
			if (__atomic_load_n(&t->in_futex, __ATOMIC_SEQ_CST)) {
				SetEvent(t->futex_evt);
				break;
			}
			/* KVM_RUN でゲストを動かしている (kvm.c): WHvCancelRunVirtualProcessor で戻らせる。走らせる直前に止めたものが
			 * 失われることがあるので、受け取られる (drain がキューを空にする) まで間を空けて止め直す */
			if (__atomic_load_n(&t->in_kvm, __ATOMIC_SEQ_CST) && kvm_cancel_thread(t)) {
				Sleep(delay);
				if (delay < 16)
					delay *= 2;
				continue;
			}
			/* ydkproc の中のシグナル (thread_post_local) だけで、syscall の途中なら戻るときに受け取る
			 * (LKL の待ちは中断されないので、ここで止めに行くと戻るまで 1ms ごとに繰り返すことになる) */
			if (!q && __atomic_load_n(&t->in_sys, __ATOMIC_SEQ_CST))
				break;
			int r = try_interrupt(t);
			if (r < 0)
				break;
			if (r > 0)
				delay = 1; /* 向け直した。受け取られたかを 1ms 後に確かめる (受け取られていればここで終わる) */
			Sleep(delay);
			if (delay < 16)
				delay *= 2;
		}
	}
}

void sig_monitor_start(struct lthread *t)
{
	if (!t->handle)
		DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle, 0, FALSE,
				DUPLICATE_SAME_ACCESS);
	t->exiting = 0;
	if (!t->sig_evt || !t->handle)
		return;
	AcquireSRWLockExclusive(&mon_lock);
	struct mon *m = mon_idle;
	if (m) {
		mon_idle = m->next;
		mon_n--;
	}
	ReleaseSRWLockExclusive(&mon_lock);
	if (m) {
		t->monitor = m;
		__atomic_store_n(&m->t, t, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&m->sleeping, __ATOMIC_SEQ_CST))
			SetEvent(m->go);
		return;
	}
	m = calloc(1, sizeof *m);
	if (!m)
		return;
	m->go = CreateEventA(NULL, FALSE, FALSE, NULL);
	m->parked = CreateEventA(NULL, FALSE, FALSE, NULL);
	m->t = t;
	/* スタックは予約だけを指定し、使う分だけ Windows がガードページで伸ばす (Linux のスレッドごとにあるので、64KB を
	 * コミットすると Waydroid のスレッド 2000 本あまりで 150MB ほどになっていた) */
	HANDLE h = m->go && m->parked ? CreateThread(NULL, 256 << 10, sig_thread, m, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) : NULL;
	if (!h) {
		if (m->go)
			CloseHandle(m->go);
		if (m->parked)
			CloseHandle(m->parked);
		free(m);
		return;
	}
	/* 止めて書き換える側も優先度を上げる (全部のコアで Linux のスレッドが回っていても配送が遅れないように。
	 * 待つのは sig_evt と Sleep (16ms まで) だけで、回り続けることはない) */
	SetThreadPriority(h, THREAD_PRIORITY_HIGHEST);
	CloseHandle(h);
	t->monitor = m;
}

/*
 * 終わるスレッドは、止めるように知らせてから (sig_monitor_stop_begin) LKL の exit を往復し、通信路を閉じる前に
 * sig_monitor_stop で手放したのを待つ。前は知らせてすぐ待っていて、監視スレッドを起こして手放したと知らされるまでの
 * 2 回の起こしの間 (10µs ほど) 何もしていなかった。往復の間に監視スレッドは手放し終えている
 */
void sig_monitor_stop_begin(struct lthread *t)
{
	if (!t->monitor)
		return;
	t->exiting = 1;
	SetEvent(t->sig_evt);
}

void sig_monitor_stop(struct lthread *t)
{
	struct mon *m = t->monitor;
	if (!m)
		return;
	if (!t->exiting) {
		t->exiting = 1;
		SetEvent(t->sig_evt);
	}
	WaitForSingleObject(m->parked, INFINITE); /* もう t を触らない */
	t->monitor = NULL;
	AcquireSRWLockExclusive(&mon_lock);
	int keep = mon_n < MON_MAX;
	if (keep) {
		m->next = mon_idle;
		mon_idle = m;
		mon_n++;
	}
	ReleaseSRWLockExclusive(&mon_lock);
	if (!keep) {
		__atomic_store_n(&m->quit, 1, __ATOMIC_SEQ_CST); /* t が NULL のまま起こすと終わる */
		SetEvent(m->go);
		__atomic_store_n(&m->quit_sent, 1, __ATOMIC_RELEASE); /* この後 m を触らない */
	}
}

void sig_after_fork(void)
{
	struct lthread *t = lkr_cur;
	/* 子には親の保留中のシグナルは引き継がれない。監視スレッドは複製されず (眠っているものも)、スレッドのハンドルも
	 * 親のスレッドを指しているので作り直す */
	t->pending = 0;
	t->async_pending = 0;
	t->in_futex = 0;
	t->in_kvm = NULL;
	t->monitor = NULL;
	t->handle = NULL;
	InitializeSRWLock(&mon_lock);
	mon_idle = NULL; /* 表の中身 (親の眠っている監視スレッドの印) は捨てる (少し漏れるが、ハンドルは子にも複製されている) */
	mon_n = 0;
	sig_monitor_start(t);
}
