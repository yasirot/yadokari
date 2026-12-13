// SPDX-License-Identifier: GPL-2.0
/*
 * seccomp (strict とフィルタ)。
 *
 * フィルタの確かめ (code_ok、check_mem、check_filter) と const_allow は、Linux の kernel/seccomp.c の
 * seccomp_check_filter と seccomp_is_const_allow、net/core/filter.c の bpf_check_classic と check_load_and_stores を
 * 写して書き換えたものなので、このファイルは Linux と同じ GPL-2.0 にする (NOTICE.md)。
 *
 * LKL は asm-generic の番号で syscall を受け、ydkproc の中で済む syscall (mmap、futex など) は LKL を通らないので、
 * x86-64 の番号と引数で書かれたフィルタは LKL では評価できない。そこで sys.c の sys_call が、syscall の入口ごとに
 * 1 回 (Linux の __secure_computing と同じく ptrace の入口の報告の後。sys_call_plain の中のやり直しでは見ない)、
 * sc_check でここの classic BPF の解釈系を走らせる。アプリと同じプロセスで評価するので守りにはならない (アプリは
 * フィルタのメモリを書き換えられる)。seccomp を使うプログラム (Chrome や Firefox のサンドボックス、runc、bwrap) が、
 * seccomp のある Linux と同じ道を通るようにするためのもの。
 *
 * - フィルタはスレッドごと (lthread の sc と sc_mode。Linux の task->seccomp)。足すフィルタは前の鎖を prev にして作り、
 *   一度作ったものは変えず、解放もしない (TSYNC でほかのスレッドの鎖を入れ替えても、読んでいる途中のものが消えない)。
 *   鎖を変えるのはスレッドの一覧のロック (thread.c の list_lock) の下で、スレッドの作成 (thread_link) と競らない
 * - 受け継ぎ: clone のスレッドと vfork の子は作るとき (thread.c)、fork はメモリの複製でそのまま、execve は ydkd を
 *   通して新しい ydkproc に渡す (sc_exec_put と sc_exec_get。lkp.h の sc_len)
 * - 結果: ALLOW と LOG は通す、ERRNO はそのエラー、TRAP は SIGSYS (signal.c の sig_seccomp_trap)、KILL_THREAD と
 *   KILL_PROCESS は SIGSYS で終わる。TRACE は PTRACE_O_TRACESECCOMP の停止を扱わないので、トレーサーがいないときと
 *   同じく -ENOSYS。USER_NOTIF の受け手 (SECCOMP_FILTER_FLAG_NEW_LISTENER) は作れないので、知らない flags として
 *   EINVAL にし、SECCOMP_GET_ACTION_AVAIL も USER_NOTIF を無いと答える
 * - 使えるかを確かめるプログラム (Chrome、Docker、libseccomp) は、フィルタを NULL にして EFAULT が返るかを見るので、
 *   エラーの順は kernel/seccomp.c の seccomp_set_mode_filter に合わせる
 * - Linux と違うところ: rt_sigreturn はフィルタを通さない (int3 の経路が sys_call の前に処理する)。TSYNC で立てるほかの
 *   スレッドの no_new_privs は、そのスレッドが次の syscall の前に自分で立てる (LKL のタスクの印で、ほかのタスクの分は
 *   変えられない)。/proc/<pid>/status に Seccomp の行は無い (LKL の CONFIG_SECCOMP は無い)
 *
 * 環境変数 YDK_NOSECCOMP があれば、前と同じく seccomp の無い Linux に見せる (sys_init が読む)
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"

int lkr_noseccomp;

#define EPERM_ 1
#define ESRCH_ 3
#define ENOMEM_ 12
#define EACCES_ 13
#define EFAULT_ 14
#define EINVAL_ 22
#define ENOSYS_ 38
#define EOPNOTSUPP_ 95

#define MODE_STRICT 1
#define MODE_FILTER 2
#define OP_SET_MODE_STRICT 0
#define OP_SET_MODE_FILTER 1
#define OP_GET_ACTION_AVAIL 2
#define OP_GET_NOTIF_SIZES 3
#define FLAG_TSYNC 1u
#define FLAG_LOG 2u
#define FLAG_SPEC_ALLOW 4u
#define FLAG_TSYNC_ESRCH 16u
/* 受ける flags。NEW_LISTENER (8) と WAIT_KILLABLE_RECV (32) は受け手を作れないので知らないものとして EINVAL にする
 * (libseccomp は flags を NULL のフィルタで試し、EFAULT なら使えるとみる) */
#define FLAG_KNOWN (FLAG_TSYNC | FLAG_LOG | FLAG_SPEC_ALLOW | FLAG_TSYNC_ESRCH)

#define RET_KILL_PROCESS 0x80000000u
#define RET_KILL_THREAD 0x00000000u
#define RET_TRAP 0x00030000u
#define RET_ERRNO 0x00050000u
#define RET_USER_NOTIF 0x7fc00000u
#define RET_TRACE 0x7ff00000u
#define RET_LOG 0x7ffc0000u
#define RET_ALLOW 0x7fff0000u
#define RET_ACTION_FULL 0xffff0000u
#define RET_DATA 0x0000ffffu
#define ACTION_ONLY(r) ((int32_t)((r) & RET_ACTION_FULL))

#define AUDIT_ARCH_X86_64 0xc000003eu
#define AUDIT_ARCH_I386 0x40000003u
/* このプロセスの arch (i386 のプログラムは ia32.c が i386 の番号で sc_check を呼ぶ) */
#define AUDIT_ARCH_SELF (lkr_ia32 ? AUDIT_ARCH_I386 : AUDIT_ARCH_X86_64)
#define BPF_MAXINSNS 4096
#define MAX_INSNS_PER_PATH 32768
#define BPF_MEMWORDS 16
#define SC_NR_CACHE 512 /* x86-64 の syscall の番号 (今は 463 まで) より大きく */

/* classic BPF の命令 (linux/filter.h、linux/bpf_common.h) */
#define BPF_LD 0x00
#define BPF_LDX 0x01
#define BPF_ST 0x02
#define BPF_STX 0x03
#define BPF_ALU 0x04
#define BPF_JMP 0x05
#define BPF_RET 0x06
#define BPF_MISC 0x07
#define BPF_W 0x00
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR 0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_XOR 0xa0
#define BPF_JA 0x00
#define BPF_JEQ 0x10
#define BPF_JGT 0x20
#define BPF_JGE 0x30
#define BPF_JSET 0x40
#define BPF_K 0x00
#define BPF_X 0x08
#define BPF_A 0x10
#define BPF_TAX 0x00
#define BPF_TXA 0x80

struct sock_filter {
	u16 code;
	u8 jt, jf;
	u32 k;
};

struct sc_filter {
	struct sc_filter *prev;
	u32 len;
	u32 log;                     /* SECCOMP_FILTER_FLAG_LOG (execve で渡すだけ。記録はしない) */
	u64 allow[SC_NR_CACHE / 64]; /* この鎖で、番号と arch だけで ALLOW と決まる syscall (Linux の action_cache) */
	struct sock_filter insn[];
};

/* struct seccomp_data */
struct sc_data {
	int32_t nr;
	u32 arch;
	u64 ip;
	u64 args[6];
};
_Static_assert(sizeof(struct sc_data) == 64, "seccomp_data");

/* --- 確かめ (net/core/filter.c の bpf_check_classic と kernel/seccomp.c の seccomp_check_filter) ------------- */
/* seccomp で使える命令か (seccomp_check_filter の一覧。MOD、LD の H と B、IND、MSH は使えない) */
static int code_ok(u16 code)
{
	switch (code) {
	case BPF_LD | BPF_W | BPF_ABS:
	case BPF_LD | BPF_W | BPF_LEN:
	case BPF_LDX | BPF_W | BPF_LEN:
	case BPF_RET | BPF_K:
	case BPF_RET | BPF_A:
	case BPF_ALU | BPF_ADD | BPF_K:
	case BPF_ALU | BPF_ADD | BPF_X:
	case BPF_ALU | BPF_SUB | BPF_K:
	case BPF_ALU | BPF_SUB | BPF_X:
	case BPF_ALU | BPF_MUL | BPF_K:
	case BPF_ALU | BPF_MUL | BPF_X:
	case BPF_ALU | BPF_DIV | BPF_K:
	case BPF_ALU | BPF_DIV | BPF_X:
	case BPF_ALU | BPF_AND | BPF_K:
	case BPF_ALU | BPF_AND | BPF_X:
	case BPF_ALU | BPF_OR | BPF_K:
	case BPF_ALU | BPF_OR | BPF_X:
	case BPF_ALU | BPF_XOR | BPF_K:
	case BPF_ALU | BPF_XOR | BPF_X:
	case BPF_ALU | BPF_LSH | BPF_K:
	case BPF_ALU | BPF_LSH | BPF_X:
	case BPF_ALU | BPF_RSH | BPF_K:
	case BPF_ALU | BPF_RSH | BPF_X:
	case BPF_ALU | BPF_NEG:
	case BPF_LD | BPF_IMM:
	case BPF_LDX | BPF_IMM:
	case BPF_MISC | BPF_TAX:
	case BPF_MISC | BPF_TXA:
	case BPF_LD | BPF_MEM:
	case BPF_LDX | BPF_MEM:
	case BPF_ST:
	case BPF_STX:
	case BPF_JMP | BPF_JA:
	case BPF_JMP | BPF_JEQ | BPF_K:
	case BPF_JMP | BPF_JEQ | BPF_X:
	case BPF_JMP | BPF_JGE | BPF_K:
	case BPF_JMP | BPF_JGE | BPF_X:
	case BPF_JMP | BPF_JGT | BPF_K:
	case BPF_JMP | BPF_JGT | BPF_X:
	case BPF_JMP | BPF_JSET | BPF_K:
	case BPF_JMP | BPF_JSET | BPF_X:
		return 1;
	}
	return 0;
}

static int is_cond_jump(u16 code)
{
	return (code & 0x07) == BPF_JMP && (code & 0xf0) != BPF_JA;
}

/* M[] を書く前に読む道が無いか (check_load_and_stores)。どの分岐でも */
static int check_mem(const struct sock_filter *f, u32 len)
{
	u16 *masks = malloc(len * sizeof *masks), valid = 0;
	if (!masks)
		return -ENOMEM_;
	memset(masks, 0xff, len * sizeof *masks);
	int r = 0;
	for (u32 pc = 0; pc < len && !r; pc++) {
		valid &= masks[pc];
		u16 code = f[pc].code;
		if (code == BPF_ST || code == BPF_STX) {
			valid |= (u16)(1u << f[pc].k);
		} else if (code == (BPF_LD | BPF_MEM) || code == (BPF_LDX | BPF_MEM)) {
			if (!(valid & (1u << f[pc].k)))
				r = -EINVAL_;
		} else if (code == (BPF_JMP | BPF_JA)) {
			masks[pc + 1 + f[pc].k] &= valid;
			valid = 0xffff;
		} else if (is_cond_jump(code)) {
			masks[pc + 1 + f[pc].jt] &= valid;
			masks[pc + 1 + f[pc].jf] &= valid;
			valid = 0xffff;
		}
	}
	free(masks);
	return r;
}

/* 確かめて、LEN の読み込みを seccomp_data の大きさの即値に直す (seccomp_check_filter と同じ)。0 か -EINVAL */
static int check_filter(struct sock_filter *f, u32 len)
{
	if (len == 0 || len > BPF_MAXINSNS)
		return -EINVAL_;
	for (u32 pc = 0; pc < len; pc++) {
		struct sock_filter *i = &f[pc];
		if (!code_ok(i->code))
			return -EINVAL_;
		switch (i->code) {
		case BPF_ALU | BPF_DIV | BPF_K:
			if (i->k == 0)
				return -EINVAL_;
			break;
		case BPF_ALU | BPF_LSH | BPF_K:
		case BPF_ALU | BPF_RSH | BPF_K:
			if (i->k >= 32)
				return -EINVAL_;
			break;
		case BPF_LD | BPF_MEM:
		case BPF_LDX | BPF_MEM:
		case BPF_ST:
		case BPF_STX:
			if (i->k >= BPF_MEMWORDS)
				return -EINVAL_;
			break;
		case BPF_JMP | BPF_JA:
			if (i->k >= len - pc - 1)
				return -EINVAL_;
			break;
		case BPF_LD | BPF_W | BPF_ABS:
			/* 4 バイト境界で、seccomp_data の中 */
			if (i->k >= sizeof(struct sc_data) || (i->k & 3))
				return -EINVAL_;
			break;
		default:
			if (is_cond_jump(i->code) && (pc + i->jt + 1 >= len || pc + i->jf + 1 >= len))
				return -EINVAL_;
			break;
		}
	}
	u16 last = f[len - 1].code;
	if (last != (BPF_RET | BPF_K) && last != (BPF_RET | BPF_A))
		return -EINVAL_;
	int r = check_mem(f, len);
	if (r)
		return r;
	for (u32 pc = 0; pc < len; pc++) {
		if (f[pc].code == (BPF_LD | BPF_W | BPF_LEN)) {
			f[pc].code = BPF_LD | BPF_IMM;
			f[pc].k = sizeof(struct sc_data);
		} else if (f[pc].code == (BPF_LDX | BPF_W | BPF_LEN)) {
			f[pc].code = BPF_LDX | BPF_IMM;
			f[pc].k = sizeof(struct sc_data);
		}
	}
	return 0;
}

/* --- 実行 ---------------------------------------------------------------- */
/* フィルタ 1 つを走らせる。A と X は 32 ビット、0 から。X で 0 で割ると 0 を返す (Linux の cBPF を eBPF に直したものと同じ) */
static u32 run(const struct sc_filter *f, const struct sc_data *d)
{
	const u8 *data = (const u8 *)d;
	u32 A = 0, X = 0, M[BPF_MEMWORDS] = {0};
	for (u32 pc = 0; pc < f->len; pc++) {
		const struct sock_filter *i = &f->insn[pc];
		u32 k = i->k;
		switch (i->code) {
		case BPF_LD | BPF_W | BPF_ABS:
			memcpy(&A, data + k, 4);
			break;
		case BPF_LD | BPF_IMM:
			A = k;
			break;
		case BPF_LDX | BPF_IMM:
			X = k;
			break;
		case BPF_LD | BPF_MEM:
			A = M[k];
			break;
		case BPF_LDX | BPF_MEM:
			X = M[k];
			break;
		case BPF_ST:
			M[k] = A;
			break;
		case BPF_STX:
			M[k] = X;
			break;
		case BPF_MISC | BPF_TAX:
			X = A;
			break;
		case BPF_MISC | BPF_TXA:
			A = X;
			break;
		case BPF_ALU | BPF_ADD | BPF_K: A += k; break;
		case BPF_ALU | BPF_ADD | BPF_X: A += X; break;
		case BPF_ALU | BPF_SUB | BPF_K: A -= k; break;
		case BPF_ALU | BPF_SUB | BPF_X: A -= X; break;
		case BPF_ALU | BPF_MUL | BPF_K: A *= k; break;
		case BPF_ALU | BPF_MUL | BPF_X: A *= X; break;
		case BPF_ALU | BPF_DIV | BPF_K: A /= k; break;
		case BPF_ALU | BPF_DIV | BPF_X:
			if (!X)
				return 0;
			A /= X;
			break;
		case BPF_ALU | BPF_AND | BPF_K: A &= k; break;
		case BPF_ALU | BPF_AND | BPF_X: A &= X; break;
		case BPF_ALU | BPF_OR | BPF_K: A |= k; break;
		case BPF_ALU | BPF_OR | BPF_X: A |= X; break;
		case BPF_ALU | BPF_XOR | BPF_K: A ^= k; break;
		case BPF_ALU | BPF_XOR | BPF_X: A ^= X; break;
		case BPF_ALU | BPF_LSH | BPF_K: A <<= k; break;
		case BPF_ALU | BPF_LSH | BPF_X: A <<= (X & 31); break;
		case BPF_ALU | BPF_RSH | BPF_K: A >>= k; break;
		case BPF_ALU | BPF_RSH | BPF_X: A >>= (X & 31); break;
		case BPF_ALU | BPF_NEG: A = 0u - A; break;
		case BPF_JMP | BPF_JA: pc += k; break;
		case BPF_JMP | BPF_JEQ | BPF_K: pc += A == k ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JEQ | BPF_X: pc += A == X ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JGT | BPF_K: pc += A > k ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JGT | BPF_X: pc += A > X ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JGE | BPF_K: pc += A >= k ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JGE | BPF_X: pc += A >= X ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JSET | BPF_K: pc += (A & k) ? i->jt : i->jf; break;
		case BPF_JMP | BPF_JSET | BPF_X: pc += (A & X) ? i->jt : i->jf; break;
		case BPF_RET | BPF_K:
			return k;
		case BPF_RET | BPF_A:
			return A;
		default:
			return 0; /* 確かめたので来ない */
		}
	}
	return 0;
}

/* 番号 nr と arch だけで ALLOW に決まるか (Linux の seccomp_is_const_allow と同じ見方) */
static int const_allow(const struct sc_filter *f, u32 nr)
{
	u32 reg = 0;
	for (u32 pc = 0; pc < f->len; pc++) {
		const struct sock_filter *i = &f->insn[pc];
		u32 k = i->k;
		int res;
		switch (i->code) {
		case BPF_LD | BPF_W | BPF_ABS:
			if (k == 0)
				reg = nr;
			else if (k == 4)
				reg = AUDIT_ARCH_SELF;
			else
				return 0;
			break;
		case BPF_RET | BPF_K:
			return k == RET_ALLOW;
		case BPF_JMP | BPF_JA:
			pc += k;
			break;
		case BPF_JMP | BPF_JEQ | BPF_K:
		case BPF_JMP | BPF_JGE | BPF_K:
		case BPF_JMP | BPF_JGT | BPF_K:
		case BPF_JMP | BPF_JSET | BPF_K:
			switch (i->code & 0xf0) {
			case BPF_JEQ: res = reg == k; break;
			case BPF_JGE: res = reg >= k; break;
			case BPF_JGT: res = reg > k; break;
			default: res = (reg & k) != 0; break;
			}
			pc += res ? i->jt : i->jf;
			break;
		case BPF_ALU | BPF_AND | BPF_K:
			reg &= k;
			break;
		default:
			return 0;
		}
	}
	return 0;
}

/* 鎖の allow を作る (前の鎖の allow のうち、このフィルタでも決まるもの) */
static void cache_prepare(struct sc_filter *f)
{
	for (u32 w = 0; w < SC_NR_CACHE / 64; w++)
		f->allow[w] = f->prev ? f->prev->allow[w] : ~0ull;
	for (u32 nr = 0; nr < SC_NR_CACHE; nr++)
		if (((f->allow[nr >> 6] >> (nr & 63)) & 1) && !const_allow(f, nr))
			f->allow[nr >> 6] &= ~(1ull << (nr & 63));
}

/* 鎖の全部を走らせ、いちばん強い結果を返す (seccomp_run_filters。同じ強さなら新しいフィルタのもの) */
static u32 run_chain(const struct sc_filter *f, const struct sc_data *d)
{
	if ((u32)d->nr < SC_NR_CACHE && ((f->allow[(u32)d->nr >> 6] >> ((u32)d->nr & 63)) & 1))
		return RET_ALLOW;
	u32 ret = RET_ALLOW;
	for (; f; f = f->prev) {
		u32 cur = run(f, d);
		if (ACTION_ONLY(cur) < ACTION_ONLY(ret))
			ret = cur;
	}
	return ret;
}

/* KILL_THREAD と strict の違反: ほかのスレッドがあればこのスレッドだけ、無ければプロセスがシグナル s で終わる。親の中で
 * 動かしている vfork の子は 1 スレッドのプロセスなので、子だけが終わる (lk_sigexit) */
static void __attribute__((noreturn)) kill_thread(struct lthread *t, int s)
{
	if (!t->vfork && thread_count() > 1)
		thread_exit(0);
	lk_sigexit(s);
}

int sc_check(u64 nr, const i64 *args, i64 *ret)
{
	struct lthread *t = lkr_cur;
	int mode = __atomic_load_n(&t->sc_mode, __ATOMIC_ACQUIRE);
	if (mode == MODE_STRICT) {
		/* read、write、exit、rt_sigreturn だけ。ほかは SIGKILL (__secure_computing_strict)。i386 は 3、4、1、119 と 173 */
		if (lkr_ia32 ? (nr == 3 || nr == 4 || nr == 1 || nr == 119 || nr == 173)
			     : (nr == 0 || nr == 1 || nr == 60 || nr == 15))
			return 0;
		lkr_log("%s (tid %ld): seccomp の strict で許されない syscall %llu を呼んだので終わります", lkr_exe, t->tid,
			(unsigned long long)nr);
		kill_thread(t, 9 /* SIGKILL */);
	}
	if (__builtin_expect(t->sc_nnp, 0)) {
		/* TSYNC で受けたフィルタの no_new_privs (attach)。自分のタスクのものなので、ここで立てる */
		t->sc_nnp = 0;
		LK2(__lkl__NR_prctl, 38 /* PR_SET_NO_NEW_PRIVS */, 1);
	}
	const struct sc_filter *f = __atomic_load_n(&t->sc, __ATOMIC_ACQUIRE);
	if (!f)
		return 0;
	struct sc_data d = {(int32_t)nr, AUDIT_ARCH_SELF, t->sys_ip,
			    {(u64)args[0], (u64)args[1], (u64)args[2], (u64)args[3], (u64)args[4], (u64)args[5]}};
	u32 r = run_chain(f, &d), data = r & RET_DATA;
	switch (r & RET_ACTION_FULL) {
	case RET_ALLOW:
	case RET_LOG:
		return 0;
	case RET_ERRNO:
		if (lkr_verbose >= 2)
			lkr_log("seccomp: syscall %llu を errno %u にします", (unsigned long long)nr, data);
		*ret = -(i64)(data > 4095 ? 4095 : data);
		return 1;
	case RET_TRAP:
		if (lkr_verbose >= 2)
			lkr_log("seccomp: syscall %llu で SIGSYS を送ります (data %u)", (unsigned long long)nr, data);
		/* ハンドラには syscall の前のレジスタを見せる (rax は番号。Linux の syscall_rollback) */
		sig_seccomp_trap(nr, data, t->sys_ip);
		*ret = (i64)nr;
		return 1;
	case RET_TRACE:
	case RET_USER_NOTIF:
		*ret = -ENOSYS_;
		return 1;
	case RET_KILL_THREAD:
		lkr_log("%s (tid %ld): seccomp のフィルタで syscall %llu のスレッドを終わらせます", lkr_exe, t->tid,
			(unsigned long long)nr);
		kill_thread(t, 31 /* SIGSYS */);
	default: /* KILL_PROCESS と知らない結果 */
		lkr_log("%s (tid %ld): seccomp のフィルタで syscall %llu のプロセスを終わらせます", lkr_exe, t->tid,
			(unsigned long long)nr);
		lk_sigexit(31);
	}
}

/* --- 入れる ---------------------------------------------------------------- */
/* フィルタを入れてよいか: no_new_privs (2) か、自分のユーザー名前空間の CAP_SYS_ADMIN (1)。どちらも無ければ 0
 * (seccomp_prepare_filter)。ydkd が確かめ、CAP_SYS_ADMIN で入れたことを覚える (権限が上がる execve にフィルタを渡すため。
 * ydkd の seccomp_may) */
static int may_install(u32 flags)
{
	i64 r = lk_seccomp_may((flags & FLAG_TSYNC) != 0);
	return r > 0 ? (int)r : 0;
}

/* NULL は根 (どの鎖の先祖でもある) */
static int is_ancestor(const struct sc_filter *a, const struct sc_filter *f)
{
	if (!a)
		return 1;
	for (; f; f = f->prev)
		if (f == a)
			return 1;
	return 0;
}

static void publish(struct lthread *t, struct sc_filter *f, int mode)
{
	__atomic_store_n(&t->sc, f, __ATOMIC_RELEASE);
	__atomic_store_n(&t->sc_mode, mode, __ATOMIC_RELEASE);
}

/*
 * スレッドの一覧のロックの下で、呼んだスレッドに nf を足す (seccomp_attach_filter)。TSYNC ならプロセスのほかのスレッドにも。
 * 呼んだスレッドが no_new_privs (nnp) なら、Linux の seccomp_sync_threads と同じくほかのスレッドにも立てる。ほかのタスクの
 * 印は変えられないので、そのスレッドが次の syscall の前に自分で立てる (sc_check)
 */
static i64 attach(struct sc_filter *nf, u32 flags, int nnp)
{
	thread_list_lock(1);
	struct lthread *me = lkr_cur;
	i64 r = 0;
	if (me->sc_mode && me->sc_mode != MODE_FILTER) {
		r = -EINVAL_;
		goto out;
	}
	u64 total = nf->len;
	for (const struct sc_filter *w = me->sc; w; w = w->prev)
		total += w->len + 4;
	if (total > MAX_INSNS_PER_PATH) {
		r = -ENOMEM_;
		goto out;
	}
	nf->prev = me->sc;
	nf->log = (flags & FLAG_LOG) != 0;
	cache_prepare(nf);
	/* 親の中で動かしている vfork の子は別のプロセスで、スレッドの一覧に入っていない (自分だけ) */
	int tsync = (flags & FLAG_TSYNC) && !me->vfork;
	if (tsync) {
		for (struct lthread *t = thread_list_first(); t; t = t->next) {
			if (t == me || t->dying)
				continue;
			if (t->sc_mode == 0 || (t->sc_mode == MODE_FILTER && is_ancestor(t->sc, nf)))
				continue;
			r = (flags & FLAG_TSYNC_ESRCH) ? -ESRCH_ : t->tid;
			goto out;
		}
	}
	publish(me, nf, MODE_FILTER);
	if (tsync)
		for (struct lthread *t = thread_list_first(); t; t = t->next)
			if (t != me && !t->dying) {
				if (nnp)
					__atomic_store_n(&t->sc_nnp, 1, __ATOMIC_RELAXED);
				publish(t, nf, MODE_FILTER);
			}
out:
	thread_list_lock(0);
	return r;
}

static i64 set_mode_filter(u32 flags, u64 uargs)
{
	if (flags & ~FLAG_KNOWN)
		return -EINVAL_;
	struct {
		u16 len;
		u16 pad[3];
		u64 filter;
	} fp;
	if (uc_copy(&fp, (void *)uargs, sizeof fp) < 0)
		return -EFAULT_;
	if (fp.len == 0 || fp.len > BPF_MAXINSNS)
		return -EINVAL_;
	int may = may_install(flags);
	if (!may)
		return -EACCES_;
	struct sc_filter *nf = malloc(sizeof *nf + (u64)fp.len * sizeof(struct sock_filter));
	if (!nf)
		return -ENOMEM_;
	memset(nf, 0, sizeof *nf);
	nf->len = fp.len;
	i64 r = uc_copy(nf->insn, (void *)fp.filter, (u64)fp.len * sizeof(struct sock_filter)) < 0 ? -EFAULT_
											  : check_filter(nf->insn, fp.len);
	if (r == 0)
		r = attach(nf, flags, may == 2);
	if (r) {
		free(nf);
		return r;
	}
	if (lkr_verbose)
		lkr_log("seccomp: フィルタ (%u 命令、flags 0x%x) を入れました", nf->len, flags);
	return 0;
}

static i64 set_mode_strict(void)
{
	thread_list_lock(1);
	struct lthread *me = lkr_cur;
	i64 r = 0;
	if (me->sc_mode && me->sc_mode != MODE_STRICT)
		r = -EINVAL_;
	else
		publish(me, NULL, MODE_STRICT);
	thread_list_lock(0);
	return r;
}

i64 sc_seccomp(u64 op, u64 flags, u64 uargs)
{
	if (lkr_noseccomp)
		return -ENOSYS_;
	switch ((u32)op) {
	case OP_SET_MODE_STRICT:
		if ((u32)flags || uargs)
			return -EINVAL_;
		return set_mode_strict();
	case OP_SET_MODE_FILTER:
		return set_mode_filter((u32)flags, uargs);
	case OP_GET_ACTION_AVAIL: {
		if ((u32)flags)
			return -EINVAL_;
		u32 a;
		if (uc_copy(&a, (void *)uargs, 4) < 0)
			return -EFAULT_;
		switch (a) {
		case RET_KILL_PROCESS:
		case RET_KILL_THREAD:
		case RET_TRAP:
		case RET_ERRNO:
		case RET_TRACE:
		case RET_LOG:
		case RET_ALLOW:
			return 0;
		}
		return -EOPNOTSUPP_; /* USER_NOTIF も (受け手を作れない) */
	}
	case OP_GET_NOTIF_SIZES: {
		if ((u32)flags)
			return -EINVAL_;
		u16 sz[3] = {80 /* seccomp_notif */, 24 /* seccomp_notif_resp */, 64 /* seccomp_data */};
		return uc_copy((void *)uargs, sz, sizeof sz) < 0 ? -EFAULT_ : 0;
	}
	}
	return -EINVAL_;
}

i64 sc_prctl(u64 option, u64 mode, u64 filter)
{
	if (option == 21) /* PR_GET_SECCOMP */
		return lkr_noseccomp ? 0 : lkr_cur->sc_mode;
	/* PR_SET_SECCOMP */
	if (lkr_noseccomp)
		return -EINVAL_;
	if (mode == MODE_STRICT)
		return set_mode_strict(); /* filter は見ない (prctl_set_seccomp) */
	if (mode == MODE_FILTER)
		return set_mode_filter(0, filter);
	return -EINVAL_;
}

/* --- 受け継ぎ -------------------------------------------------------------- */
/* execve で受け取ったもの (sc_exec_get)。最初のスレッドが thread_init_main で受け取る */
static struct sc_filter *exec_chain;
static int exec_mode;

void sc_inherit(struct lthread *child, const struct lthread *parent)
{
	if (!parent) {
		child->sc = exec_chain;
		child->sc_mode = exec_mode;
		return;
	}
	child->sc = __atomic_load_n(&parent->sc, __ATOMIC_ACQUIRE);
	child->sc_mode = __atomic_load_n(&parent->sc_mode, __ATOMIC_ACQUIRE);
}

/* execve で渡す形: 頭 (SC_MAGIC、mode、フィルタの数) に続けて、新しいフィルタから順に {len、log、命令} */
#define SC_MAGIC 0x504d4353u /* "SCMP" */
struct sc_blob {
	u32 magic, mode, n, pad;
};

i64 sc_exec_put(u8 *dst, u64 room)
{
	struct lthread *t = lkr_cur;
	int mode = t ? __atomic_load_n(&t->sc_mode, __ATOMIC_ACQUIRE) : 0;
	if (!mode)
		return 0;
	const struct sc_filter *head = __atomic_load_n(&t->sc, __ATOMIC_ACQUIRE);
	u64 need = sizeof(struct sc_blob);
	u32 n = 0;
	for (const struct sc_filter *f = head; f; f = f->prev, n++)
		need += 8 + (u64)f->len * sizeof(struct sock_filter);
	if (need > room)
		return -1;
	struct sc_blob b = {SC_MAGIC, (u32)mode, n, 0};
	memcpy(dst, &b, sizeof b);
	u8 *p = dst + sizeof b;
	for (const struct sc_filter *f = head; f; f = f->prev) {
		u32 h[2] = {f->len, f->log};
		memcpy(p, h, 8);
		memcpy(p + 8, f->insn, (u64)f->len * sizeof(struct sock_filter));
		p += 8 + (u64)f->len * sizeof(struct sock_filter);
	}
	return (i64)need;
}

int sc_exec_get(const u8 *src, u64 len)
{
	struct sc_blob b;
	if (len < sizeof b)
		return -1;
	memcpy(&b, src, sizeof b);
	if (b.magic != SC_MAGIC || (b.mode != MODE_STRICT && b.mode != MODE_FILTER) || b.n > MAX_INSNS_PER_PATH)
		return -1;
	struct sc_filter **v = calloc(b.n + 1, sizeof *v);
	if (!v)
		return -1;
	const u8 *p = src + sizeof b, *end = src + len;
	for (u32 i = 0; i < b.n; i++) {
		u32 h[2];
		if (end - p < 8)
			return -1;
		memcpy(h, p, 8);
		u64 sz = (u64)h[0] * sizeof(struct sock_filter);
		if (h[0] == 0 || h[0] > BPF_MAXINSNS || (u64)(end - p - 8) < sz)
			return -1;
		struct sc_filter *f = malloc(sizeof *f + sz);
		if (!f)
			return -1;
		memset(f, 0, sizeof *f);
		f->len = h[0];
		f->log = h[1];
		memcpy(f->insn, p + 8, sz);
		/* 古い ydkproc が書いたものなので確かめ直す (確かめたものをもう一度直しても変わらない) */
		if (check_filter(f->insn, f->len))
			return -1;
		v[i] = f;
		p += 8 + sz;
	}
	/* 古いものから鎖にして allow を作る */
	for (u32 i = b.n; i-- > 0;) {
		v[i]->prev = v[i + 1];
		cache_prepare(v[i]);
	}
	exec_chain = b.n ? v[0] : NULL;
	exec_mode = (int)b.mode;
	free(v);
	return 0;
}
