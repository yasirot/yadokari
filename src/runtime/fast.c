/*
 * syscall の速い経路。
 *
 * glibc の syscall はほとんどが `mov $NR,%eax` (b8 imm32) の直後に `syscall` (0f 05) が並ぶ。
 * この7バイトを
 *     e9 rel32        jmp トランポリン      (mov の位置)
 *     cc 90           int3; nop             (syscall の位置。ここに直接飛んでくる経路は従来どおり VEH へ)
 * に書き換える。mov の即値の途中に飛び込むコードは存在しないので安全に置き換えられる。
 *
 * トランポリン (イメージから ±2GB 以内に置く、1つ32バイト):
 *     mov  $NR,%eax
 *     lea  syscall命令の次(%rip),%rcx
 *     jmp  *lkr_fast_entry(%rip)  (トランポリン領域の先頭に置いた絶対アドレス経由)
 *
 * Linux のスタックには何も積まない (call もしない)。Go のゴルーチンは rsp がスタックの下端の近くで
 * syscall することがあり、red zone を避けて 0x80 下に戻り先を積むだけでも隣のスタックを壊した。
 * 戻り先は rcx で渡し、lkr_fast_entry は処理用のスタックに移ってから動き、jmp *%rcx で戻る。
 * Linux の syscall と同じく、戻ったとき rcx は次の命令の番地、r11 は rflags で、ほかのレジスタ
 * (rax の戻り値を除く) は保存する。Windows の ABI で壊れうる汎用レジスタは push で、ベクタレジスタ
 * (ymm/zmm の上位を含む) は xsave で退避する。
 * VEH を通らないので、1回あたりの費用は int3 の約 0.9µs から大きく下がる。
 */
#include <windows.h>
#include <string.h>
#include <cpuid.h>
#include <lkl.h>
#include <lkl_host.h>
#include "runtime.h"

int lkr_nofast;
u64 lkr_xsave_size;
u32 lkr_xsave_mask;

i64 lkr_fast_syscall(u64 nr, i64 *args, const u8 *xsave);
void lkr_fast_entry(void);

/*
 * 入口で処理用のスタック (trap.c。スレッドごと、TEB の TLS の枠に上端) に移る。rcx は戻り先。
 * 処理用のスタックが使えないとき (TLS の枠が 64 番以降) は速い経路を使わない (fast_install)。
 *
 * 処理用のスタックの形 (rbp からの位置): +0 rbp, +8 rbx, +16..+56 引数 (rdi rsi rdx r10 r8 r9),
 * +64, +72 (使わない。args[6..7])、+80 rflags, +88 シグナルの印 (args[9])、+96 戻り先 (args[10])、
 * +104 Linux のスタックの rsp (args[11])、-8..-32 r12 r13 r14 r15、その下に xsave の領域 (3つ目の引数)。
 * clone はここから CONTEXT を組み立てる (build_ctx)。
 * lkr_fast_syscall が印を立てたら、全部のレジスタを戻した後、処理用のスタックの +96 を指したまま
 * lkr_fast_sigtrap の int3 で VEH に入り、VEH が完全な CONTEXT でシグナルを配送する (trap.c)。
 * フラグを変える命令は rflags を積むまで使わない
 */
__asm__(
	".text\n"
	".globl lkr_fast_entry\n"
	"lkr_fast_entry:\n"
	"	xchg %rcx, %r11\n"                /* r11 = 戻り先 */
	"	mov lkr_kstack_teb(%rip), %ecx\n"
	"	mov %gs:(%rcx), %rcx\n"           /* 処理用のスタックの上端 */
	"	jrcxz 3f\n"                       /* 無い (起きないはず。フラグを変えずに調べる) */
	"	jmp 4f\n"
	"3:	ud2\n"                            /* Linux のスタックのまま VEH で SIGILL として報告させる */
	"4:	xchg %rcx, %rsp\n"                /* rcx = Linux のスタック */
	"	push %rcx\n"
	"	push %r11\n"
	"	push $0\n"
	"	pushfq\n"
	"	push %r11\n"
	"	push %rcx\n"
	"	push %r9\n"   /* 引数を args[0..5] = rdi rsi rdx r10 r8 r9 の順に並べる */
	"	push %r8\n"
	"	push %r10\n"
	"	push %rdx\n"
	"	push %rsi\n"
	"	push %rdi\n"
	"	push %rbx\n"
	"	push %rbp\n"
	"	mov %rsp, %rbp\n"             /* rbp+16 が args */
	"	push %r12\n"                  /* CONTEXT を組み立てるため (C の関数は保存するので戻さない) */
	"	push %r13\n"
	"	push %r14\n"
	"	push %r15\n"
	"	mov %rax, %rbx\n"             /* syscall 番号 */
	"	sub lkr_xsave_size(%rip), %rsp\n"
	"	and $-64, %rsp\n"
	"	movq $0, 512(%rsp)\n"         /* XSAVE ヘッダを 0 にしておく (XRSTOR の検査のため) */
	"	movq $0, 520(%rsp)\n"
	"	movq $0, 528(%rsp)\n"
	"	movq $0, 536(%rsp)\n"
	"	movq $0, 544(%rsp)\n"
	"	movq $0, 552(%rsp)\n"
	"	movq $0, 560(%rsp)\n"
	"	movq $0, 568(%rsp)\n"
	"	mov lkr_xsave_mask(%rip), %eax\n"
	"	xor %edx, %edx\n"
	"	xsave64 (%rsp)\n"
	"	mov %rsp, %r8\n"              /* xsave の領域 */
	"	sub $32, %rsp\n"              /* Windows ABI のシャドウ領域 */
	"	mov %rbx, %rcx\n"
	"	lea 16(%rbp), %rdx\n"
	"	call lkr_fast_syscall\n"
	"	add $32, %rsp\n"
	"	mov %rax, %rbx\n"
	"	mov lkr_xsave_mask(%rip), %eax\n"
	"	xor %edx, %edx\n"
	"	xrstor64 (%rsp)\n"
	"	mov %rbx, %rax\n"
	"	mov %rbp, %rsp\n"
	"	pop %rbp\n"
	"	pop %rbx\n"
	"	pop %rdi\n"
	"	pop %rsi\n"
	"	pop %rdx\n"
	"	pop %r10\n"
	"	pop %r8\n"
	"	pop %r9\n"
	"	add $16, %rsp\n"                  /* +80 (rflags) を指す */
	"	mov (%rsp), %r11\n"               /* r11 = rflags (Linux の syscall と同じ) */
	"	cmpq $0, 8(%rsp)\n"
	"	jne 1f\n"
	"	popfq\n"
	"	mov 8(%rsp), %rcx\n"              /* rcx = 戻り先 */
	"	mov 16(%rsp), %rsp\n"             /* Linux のスタックに戻る */
	"	jmp *%rcx\n"
	"1:	cmpq $2, 8(%rsp)\n"
	"	je 5f\n"
	"	popfq\n"
	"	lea 8(%rsp), %rsp\n"              /* [rsp] = 戻り先、[rsp + 8] = Linux のスタックの rsp */
	".globl lkr_fast_sigtrap\n"
	"lkr_fast_sigtrap:\n"
	"	int3\n"
	"	ud2\n"
	/* 印 2: CONTEXT が要る syscall。rax = 番号で、元の syscall 命令 (int3。戻り先の 2 バイト前) からやり直す */
	"5:	popfq\n"
	"	mov 8(%rsp), %rcx\n"
	"	lea -2(%rcx), %rcx\n"
	"	mov 16(%rsp), %rsp\n"
	"	jmp *%rcx\n");

/*
 * 処理用のスタックに積んだレジスタ (lkr_fast_entry) から、syscall 命令の位置の CONTEXT を組み立てる。
 * Rip は syscall 命令 (int3) の番地 (int3 の経路の CONTEXT と同じ。clone の子は Rip + 2 から始まる)。
 * ベクタレジスタは xsave の領域の先頭 512 バイト (FXSAVE と同じ形)
 */
static void build_ctx(CONTEXT *c, u64 nr, const i64 *args, const u8 *xsave)
{
	const u64 *f = (const u64 *)args - 2; /* rbp の位置 */
	memset(c, 0, sizeof *c);
	RtlCaptureContext(c); /* セグメントレジスタ */
	c->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS | CONTEXT_FLOATING_POINT;
	c->Rax = nr;
	c->Rbp = f[0];
	c->Rbx = f[1];
	c->Rdi = f[2];
	c->Rsi = f[3];
	c->Rdx = f[4];
	c->R10 = f[5];
	c->R8 = f[6];
	c->R9 = f[7];
	c->EFlags = (DWORD)f[10];
	c->Rip = f[12] - 2;
	c->Rcx = f[12];
	c->R11 = f[10];
	c->Rsp = f[13];
	c->R12 = f[-1];
	c->R13 = f[-2];
	c->R14 = f[-3];
	c->R15 = f[-4];
	memcpy(&c->FltSave, xsave, 512);
	c->MxCsr = c->FltSave.MxCsr;
}

i64 lkr_fast_syscall(u64 nr, i64 *args, const u8 *xsave)
{
	if (nr == 15) {
		/* rt_sigreturn はレジスタを全部入れ替えるので、int3 の経路でやり直す (シグナルのスタックの上) */
		args[9] = 2;
		return (i64)nr;
	}
	if (__builtin_expect(lk_ptrace_flags() & LKL_PTRACE_TRACED, 0)) {
		/* トレースされていれば int3 の経路でやり直す。トレーサーが止まっている間にレジスタを全部読み書きでき (CONTEXT)、
		 * 書き換えたものが戻るときに効く */
		args[9] = 2;
		return (i64)nr;
	}
	/* スレッドの clone と新しいスタックを指定した clone は、子のレジスタを CONTEXT から作る。int3 の経路で
	 * やり直すと、Windows が例外の記録を Linux のスタックに積む。Go の LockOSThread などはゴルーチンの
	 * スタックの上からスレッドを作り、はみ出した記録を直前に確保した新しいスレッドのスタックが上書きした */
	CONTEXT ctx;
	int built = 0;
	if (sys_needs_ctx(nr, args)) {
		build_ctx(&ctx, nr, args, xsave);
		lkr_cur->ctx = &ctx;
		built = 1;
	}
	lkr_cur->fast_nr = nr;
	lkr_cur->sys_rsp = (u64)args[11];
	mem_stack_check(lkr_cur, (u64)args[11]);
	lkr_cur->sys_ip = (u64)args[10]; /* 戻り先 = syscall 命令の次 (seccomp)。TRAP の SIGSYS は lkr_fast_sigtrap で配送する */
	/* 止まっている間のレジスタ (syscall の中のタスクに後から付けたトレーサーが読む。読むだけ) */
	lk_ptrace_publish(args, LK_REGS_FAST);
	i64 r = sys_call(nr, args);
	lk_ptrace_publish(NULL, 0);
	if (built) {
		lkr_cur->ctx = NULL;
		/* 新しいスタックを指定した fork の子: do_clone が ctx.Rsp を newsp にした。clone3 の args[0] は flags でなく
		 * struct clone_args の番地 (clone3 の CLONE_THREAD は ENOSYS)。前は番地の bit 16 を CLONE_THREAD と読み、
		 * そこが 1 だと fork で代用した posix_spawn の子 (cgroup を指定した vfork など) が親のスタックで続いて、glibc の
		 * __spawni_child が 16 バイトに揃わないスタックの movaps で落ちた (Arch の systemd 262 がユニットを起動するとき) */
		if (r == 0 && (nr == 435 /* clone3 */ || !(args[0] & 0x10000 /* CLONE_THREAD */)))
			args[11] = (i64)ctx.Rsp;
	}
	if (lkr_verbose >= 2)
		lkr_log("  = %lld (fast)", (long long)r);
	/* 配るシグナルがあるか、トレーサーが PTRACE_SINGLESTEP で続けた (syscall の中で付けられた): 戻るところで
	 * lkr_fast_sigtrap に入る (trap.c が単一ステップのトラップを報告する) */
	args[9] = sig_actionable() || (lk_ptrace_flags() & LKL_PTRACE_STEP);
	/* 待ちが入るとコンテキストスイッチで FS base が消えているので入れ直す */
	u64 fs = trap_get_fsbase();
	if (fs)
		__asm__ volatile("wrfsbase %0" : : "r"(fs) : "memory");
	return r;
}

static void xsave_init(void)
{
	unsigned a, b, c, d;
	u64 xcr0;
	__asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
	xcr0 = ((u64)d << 32) | a;
	/* x87, SSE, AVX, AVX-512 (opmask, ZMM_Hi256, Hi16_ZMM)。AMX は Windows が使用時まで
	 * 無効にしているので含めない */
	lkr_xsave_mask = (u32)(xcr0 & 0xe7);
	__cpuid_count(0xd, 0, a, b, c, d);
	lkr_xsave_size = ((u64)b + 63 + 64) & ~63ull;
}

/* i386 の速い経路 (ia32.c) も xsave の大きさを使う */
void fast_xsave_init(void)
{
	if (!lkr_xsave_size)
		xsave_init();
}

/*
 * トランポリンの置き場。共有ライブラリの [lo, hi) のどこからも rel32 で届く (置き場の端と lo、hi の差が TRAMP_NEAR
 * まで) ものを使い、空きがあれば別の領域と共有する。先頭 64 バイトに lkr_fast_entry の番地を置き、その後ろに
 * 32 バイトずつ並べる。置き場は解放しない (dlclose で外したライブラリの分は使われないまま残る)。
 * 前は ±1GB だった。Android の WebView のライブラリ (182MB) は zygote が取っておく 1GB の予約の先頭に入り、上は予約の
 * 残り、下は Scudo の予約でふさがるので置けず、その中の syscall がみな int3 の道を通った。命令ごとの確かめ
 * (fast_install、fs_install) も同じ 0x7fff0000 なので、広げても届かないトランポリンは作らない
 */
#define AREA_SIZE (64ull << 10)
#define TRAMP_NEAR 0x7fff0000ull

struct tarea {
	u8 *base;
	size_t size, used; /* used は 64 から */
};
static struct tarea areas[256];
static int nareas;

/*
 * [lo, hi) から ±1GB 以内に、size バイトの領域を確保する。使われている所は、その領域の端まで VirtualQuery で飛ばす
 * (64KB ずつ VirtualAlloc を試すと、ビューで写した静的なバイナリのコードの後ろにある brk の予約 256MB をたどって、
 * exec のたびに 1ms を超えた)
 */
static u8 *alloc_near(u64 lo, u64 hi, size_t size)
{
	MEMORY_BASIC_INFORMATION mi;
	for (u64 a = (hi + 0xffff) & ~0xffffull; a + size < lo + TRAMP_NEAR;) {
		void *p = VirtualAlloc((void *)a, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (p)
			return p;
		u64 next = a + 0x10000;
		if (VirtualQuery((void *)a, &mi, sizeof mi) && mi.State != MEM_FREE)
			next = ((u64)mi.BaseAddress + mi.RegionSize + 0xffff) & ~0xffffull;
		if (next <= a)
			break;
		a = next;
	}
	for (u64 a = (lo - size) & ~0xffffull; a > 0x10000 && a + TRAMP_NEAR > hi;) {
		void *p = VirtualAlloc((void *)a, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (p)
			return p;
		u64 next = a - 0x10000;
		if (VirtualQuery((void *)a, &mi, sizeof mi) && mi.State != MEM_FREE)
			next = (u64)mi.AllocationBase < size ? 0 : ((u64)mi.AllocationBase - size) & ~0xffffull;
		if (next >= a)
			break;
		a = next;
	}
	return NULL;
}

/*
 * syscall 命令の番地 → トランポリンの中の、コピーした命令の次 (rax = 番号でここに来れば速い経路で syscall を行う)。
 * 中断された syscall をやり直すとき (signal.c) に使う。syscall 命令 (int3) からやり直すと VEH の経路になり、
 * Windows が例外の記録を Linux のスタック (Go のゴルーチンのスタック) に積んではみ出す
 */
struct rpair {
	u64 site, target;
};
static struct rpair *rtab;
static size_t nrtab, caprtab;
static SRWLOCK rtab_lock = SRWLOCK_INIT;

static int cmp_rpair(const void *a, const void *b)
{
	u64 x = ((const struct rpair *)a)->site, y = ((const struct rpair *)b)->site;
	return x < y ? -1 : x > y;
}

static void rtab_add(u64 site, u64 target)
{
	if (nrtab == caprtab) {
		caprtab = caprtab ? caprtab * 2 : 1024;
		rtab = realloc(rtab, caprtab * sizeof *rtab);
	}
	rtab[nrtab++] = (struct rpair){site, target};
}

/* [lo, hi) のコードが外された: その中の syscall 命令の分を忘れる */
void fast_forget(u64 lo, u64 hi)
{
	AcquireSRWLockExclusive(&rtab_lock);
	size_t k = 0;
	for (size_t i = 0; i < nrtab; i++)
		if (rtab[i].site < lo || rtab[i].site >= hi)
			rtab[k++] = rtab[i];
	nrtab = k;
	ReleaseSRWLockExclusive(&rtab_lock);
}

u64 fast_restart_target(u64 site)
{
	struct rpair key = {site, 0}, *p;
	AcquireSRWLockShared(&rtab_lock);
	p = nrtab ? bsearch(&key, rtab, nrtab, sizeof *rtab, cmp_rpair) : NULL;
	u64 t = p ? p->target : 0;
	ReleaseSRWLockShared(&rtab_lock);
	return t;
}

int fast_in_tramp(u64 ip)
{
	int n = nareas;
	for (int i = 0; i < n; i++)
		if (ip >= (u64)areas[i].base && ip < (u64)areas[i].base + areas[i].size)
			return 1;
	return 0;
}

static int near_enough(const struct tarea *a, u64 lo, u64 hi)
{
	u64 s = (u64)a->base, e = s + a->size;
	return e <= lo + TRAMP_NEAR && s + TRAMP_NEAR >= hi;
}

/* n 個分の空きがある、[lo, hi) に近い置き場。書き込める状態にして返す */
static struct tarea *get_area(u64 lo, u64 hi, size_t n)
{
	DWORD old;
	/* n は 32 バイトの枠の数 */
	for (int i = 0; i < nareas; i++) {
		struct tarea *a = &areas[i];
		if (a->used + n * 32 <= a->size && near_enough(a, lo, hi)) {
			/* ほかのスレッドが実行中かもしれないので、実行可能のまま書き込めるようにする */
			VirtualProtect(a->base, a->size, PAGE_EXECUTE_READWRITE, &old);
			return a;
		}
	}
	if (nareas == (int)(sizeof areas / sizeof areas[0]))
		return NULL;
	size_t size = 64 + n * 32;
	size = size < AREA_SIZE ? AREA_SIZE : (size + 0xffff) & ~0xffffull;
	u8 *p = alloc_near(lo, hi, size);
	if (!p)
		return NULL;
	*(u64 *)p = (u64)lkr_fast_entry;
	areas[nareas] = (struct tarea){p, size, 64};
	return &areas[nareas++];
}

static void put32(u8 *p, i64 v)
{
	int32_t x = (int32_t)v;
	memcpy(p, &x, 4);
}

/*
 * 候補 c (elf.c の FC_*: syscall 命令の番地、前からコピーする長さ) を速い経路にする。
 *
 * コピーするのが mov $NR,%eax (b8 imm32) なら上の 32 バイトのトランポリン。そうでなければ (Go の
 * `mov %rbx,%rdi; syscall` など。番号は前のどこかで rax に入っている) 64 バイトの汎用のもの:
 *     コピーした命令 (1つか2つ。分岐でも RIP 相対でもないもの)
 *     cmp $15,%eax / je 1f        (rt_sigreturn。clone などは lkr_fast_syscall が CONTEXT を組み立てる)
 *     lea syscall命令の次(%rip),%rcx; jmp *lkr_fast_entry
 * 1:  jmp syscall命令          (cc 90 のまま。VEH が CONTEXT 付きで処理する)
 * cmp はフラグを変える。syscall の前後でフラグが保たれることを前提にするコードは無い (glibc も Go も
 * syscall の asm で "cc" を壊すとしている)。rcx は syscall の引数ではなく、Linux の syscall も壊す
 */
#define FC_SITE(c) ((c) & ((1ull << 48) - 1))
#define FC_DISP(c) ((int)((c) >> 56))

/* lea back(%rip),%rcx; jmp *[area] (13 バイト) */
static u8 *emit_tail(u8 *q, u8 *area, i64 back)
{
	memcpy(q, "\x48\x8d\x0d", 3);         /* lea rel32(%rip),%rcx */
	put32(q + 3, back - (i64)(q + 7));
	q += 7;
	q[0] = 0xff;                          /* jmp *[rip+rel32] */
	q[1] = 0x25;
	put32(q + 2, (i64)area - (i64)(q + 6));
	return q + 6;
}

/* mov %gs:disp32,%reg (load) / mov %reg,%gs:disp32 (store)。9 バイト */
static u8 *emit_gs(u8 *q, int reg, u32 disp, int store)
{
	*q++ = 0x65;
	*q++ = 0x48 | (u8)((reg >> 3) << 2);
	*q++ = store ? 0x89 : 0x8b;
	*q++ = 0x04 | (u8)((reg & 7) << 3);
	*q++ = 0x25;
	put32(q, disp);
	return q + 4;
}

/* wrfsbase %reg。5 バイト */
static u8 *emit_wrfsbase(u8 *q, int reg)
{
	*q++ = 0xf3;
	*q++ = 0x48 | (u8)(reg >> 3);
	*q++ = 0x0f;
	*q++ = 0xae;
	*q++ = 0xd0 | (u8)(reg & 7);
	return q;
}

/* mov disp8(%b),%r (読み) / mov %r,disp8(%b) (書き)。disp が 0 で b が rbp、r13 でなければ disp を付けない。3〜5 バイト */
static u8 *emit_mem(u8 *q, int r, int b, int disp, int store)
{
	int mod = disp || (b & 7) == 5 ? 1 : 0;
	*q++ = 0x48 | (u8)((r >> 3) << 2) | (u8)(b >> 3);
	*q++ = store ? 0x89 : 0x8b;
	*q++ = (u8)(mod << 6 | (r & 7) << 3 | (b & 7));
	if ((b & 7) == 4)
		*q++ = 0x24; /* SIB: index なし、base は rsp か r12 */
	if (mod)
		*q++ = (u8)disp;
	return q;
}

/* lea (%t,%x),%t。t は rax、rcx、rdx のどれか (SIB の base に制約が無い)。4 バイト。フラグを変えない */
static u8 *emit_lea_add(u8 *q, int t, int x)
{
	*q++ = 0x48 | (u8)((x >> 3) << 1);
	*q++ = 0x8d;
	*q++ = (u8)(0x04 | (t & 7) << 3);
	*q++ = (u8)((x & 7) << 3 | (t & 7));
	return q;
}

/*
 * Go の g の読み書き (elf.c の FS_*) を、次の形のスタブへの jmp にする。スタブの中では %fs を使わない:
 * TEB の TLS の枠にあるこのスレッドの FS base (trap_set_fsbase が入れた値) を読んで、その -8 を普通の
 * メモリとして読み書きする。
 *     形 1 (mov %fs:-8,%r):          mov %gs:FS,%r; wrfsbase %r; mov -8(%r),%r
 *     形 2 (mov $-8,%b; mov %fs:(%b),%r): mov $-8,%b; 形 1 と同じ
 *     形 3 (mov %r,%fs:-8):          t (rax、r が rax なら rcx) を作業用の枠に退避して mov %gs:FS,%t; wrfsbase %t;
 *                                     mov %r,-8(%t); t を戻す
 *     形 4 (mov $-8,%b; mov %r,%fs:(%b)): mov %gs:FS,%b; wrfsbase %b; mov %r,-8(%b); mov $-8,%b
 *     形 5 (mov %fs:(%b),%r か書き + 後ろのコピーできる命令): t (rax、rcx、rdx のうち r でも b でもないもの) を退避して
 *                                     mov %gs:FS,%t; wrfsbase %t; lea (%t,%b),%t; mov (%t),%r か mov %r,(%t);
 *                                     t を戻す; 後ろの命令
 *     jmp  元の命令の次
 * 以前はスタブの中で wrfsbase の後に元の %fs の命令を実行していたが、その間に割り込みやスレッドの切り替えが
 * 入ると Windows が FS base を 0 に戻し、スタブの中の %fs の命令がアクセス違反になった。そのとき Windows は
 * 例外の記録をゴルーチンのスタックに積み、隣のゴルーチンのスタックを壊した (dockerd の pull で GC が
 * 「traceback did not unwind completely」)。wrfsbase は、後に続く C のコード (cgo) の %fs が例外にならない
 * ように残している (無くても正しく動く)。
 * フラグもスタックも使わない。監視スレッドはトランポリンの中のスレッドに割り込まない (作業用の枠を壊さない
 * ように。signal.c)
 */
size_t fs_install(u64 lo, u64 hi, const u64 *fc, size_t n)
{
	if (lkr_nofast || n == 0 || !kstack_tls_init() || !lkr_fs_teb || !lkr_scratch_teb)
		return 0;
	struct tarea *ar = get_area(lo, hi, n * 2);
	if (!ar)
		return 0;
	u8 *area = ar->base;
	u8 *first = area + ar->used;
	size_t done = 0;
	for (size_t i = 0; i < n; i++) {
		u8 *m = (u8 *)(fc[i] & ((1ull << 48) - 1));
		int kind = (int)(fc[i] >> 56), len, r, b = -1, store, oplen = 0;
		if (kind == 1 || kind == 3) {
			len = 9;
			if (m[0] != 0x64 || m[2] != (kind == 1 ? 0x8b : 0x89))
				continue;
			r = ((m[1] >> 2) & 1) << 3 | ((m[3] >> 3) & 7);
			store = kind == 3;
		} else if (kind == 5) {
			len = (int)((fc[i] >> 48) & 0xff); /* %fs の命令 (4 か 5 バイト) と後ろのコピーできる命令 */
			oplen = fs_movbase(m, &r, &b, &store);
			if (!oplen || len < 5 || len > 20 || len < oplen)
				continue;
		} else {
			if ((m[0] & 0xfe) != 0x48 || m[1] != 0xc7) /* 速い経路が先に書き換えた */
				continue;
			int bb;
			oplen = fs_movbase(m + 7, &r, &bb, &store);
			b = (m[0] & 1) << 3 | (m[2] & 7);
			if (!oplen || bb != b || store != (kind == 4))
				continue;
			len = 7 + oplen;
		}
		int slot = kind == 3 || kind == 5 ? 64 : 32;
		u8 *t = area + ar->used;
		if ((i64)(t + slot) - (i64)m > 0x7fff0000ll || (i64)m - (i64)t > 0x7fff0000ll)
			continue;
		u8 *q = t;
		if (kind == 1 || kind == 2) {
			if (kind == 2) {
				memcpy(q, m, 7);                           /* mov $-8,%b */
				q += 7;
			}
			q = emit_gs(q, r, lkr_fs_teb, 0);
			q = emit_wrfsbase(q, r);
			q = emit_mem(q, r, r, -8, 0);
		} else if (kind == 3) {
			int tr = r == 0 ? 1 : 0;
			q = emit_gs(q, tr, lkr_scratch_teb, 1);     /* 退避 */
			q = emit_gs(q, tr, lkr_fs_teb, 0);
			q = emit_wrfsbase(q, tr);
			q = emit_mem(q, r, tr, -8, 1);
			q = emit_gs(q, tr, lkr_scratch_teb, 0);     /* 戻す */
		} else if (kind == 4) {
			q = emit_gs(q, b, lkr_fs_teb, 0);
			q = emit_wrfsbase(q, b);
			q = emit_mem(q, r, b, -8, 1);
			memcpy(q, m, 7);                               /* mov $-8,%b */
			q += 7;
		} else {
			int tr = 0;
			while (tr == r || tr == b)
				tr++;
			q = emit_gs(q, tr, lkr_scratch_teb, 1);
			q = emit_gs(q, tr, lkr_fs_teb, 0);
			q = emit_wrfsbase(q, tr);
			q = emit_lea_add(q, tr, b);
			q = emit_mem(q, r, tr, 0, store);
			q = emit_gs(q, tr, lkr_scratch_teb, 0);
			memcpy(q, m + oplen, len - oplen);             /* 後ろのコピーできる命令 */
			q += len - oplen;
		}
		*q = 0xe9;                                /* jmp 元の命令の次 */
		put32(q + 1, (i64)(m + len) - (i64)(q + 5));
		ar->used += slot;
		m[0] = 0xe9;
		put32(m + 1, (i64)t - (i64)(m + 5));
		memset(m + 5, 0xcc, len - 5);
		done++;
	}
	DWORD old;
	VirtualProtect(area, ar->size, PAGE_EXECUTE_READ, &old);
	FlushInstructionCache(GetCurrentProcess(), first, area + ar->used - first);
	return done;
}

size_t fast_install(u64 lo, u64 hi, const u64 *sc, size_t n)
{
	/* 処理用のスタックの TLS の枠が TEB の TlsSlots に無ければ速い経路は使えない */
	if (lkr_nofast || n == 0 || !kstack_tls_init())
		return 0;
	if (!lkr_xsave_size)
		xsave_init();
	struct tarea *ar = get_area(lo, hi, n * 2);
	if (!ar) {
		lkr_log("トランポリンを置く場所がありません。0x%llx-0x%llx の syscall はすべて int3 で処理します",
			(unsigned long long)lo, (unsigned long long)hi);
		return 0;
	}
	u8 *area = ar->base;
	u8 *first = area + ar->used;
	size_t done = 0;
	AcquireSRWLockExclusive(&rtab_lock);
	for (size_t i = 0; i < n; i++) {
		u8 *s = (u8 *)FC_SITE(sc[i]); /* syscall 命令 (すでに cc 90) */
		int disp = FC_DISP(sc[i]);
		u8 *m = s - disp;              /* コピーする命令 */
		u8 *t = area + ar->used;
		i64 back = (i64)(s + 2);
		if (disp < 5 || (i64)(t + 64) - (i64)m > 0x7fff0000ll || (i64)m - (i64)t > 0x7fff0000ll)
			continue;
		u8 *q = t;
		if (disp == 5 && m[0] == 0xb8) {
			/* rt_sigreturn (15) はレジスタを全部入れ替えるので、CONTEXT のある int3 の経路に残す。clone は
			 * 速い経路で CONTEXT を組み立てる (lkr_fast_syscall) */
			u32 imm;
			memcpy(&imm, m + 1, 4);
			if (imm == 15)
				continue;
			memcpy(q, m, 5);                      /* mov $NR,%eax (元の命令をそのまま) */
			q += 5;
			emit_tail(q, area, back);
			rtab_add((u64)s, (u64)t + 5);
			ar->used += 32;
		} else {
			if (disp > 41) /* 64 バイトに収まる長さ (コピーする命令 + 23) */
				continue;
			memcpy(q, m, disp);
			q += disp;
			memcpy(q, "\x83\xf8\x0f\x74\x00", 5); /* cmp $15,%eax; je */
			u8 *je = q + 4;
			q += 5;
			q = emit_tail(q, area, back);
			*je = (u8)(q - (je + 1));
			q[0] = 0xe9; /* jmp syscall 命令 (int3) */
			put32(q + 1, (i64)s - (i64)(q + 5));
			rtab_add((u64)s, (u64)t + disp);
			ar->used += 64;
		}
		/* 元の命令の先頭を jmp トランポリンに。残りのバイトは int3 にする (飛んでくるコードは無いはず) */
		m[0] = 0xe9;
		put32(m + 1, (i64)t - (i64)(m + 5));
		memset(m + 5, 0xcc, disp - 5);
		done++;
	}
	if (nrtab)
		qsort(rtab, nrtab, sizeof *rtab, cmp_rpair);
	ReleaseSRWLockExclusive(&rtab_lock);
	DWORD old;
	VirtualProtect(area, ar->size, PAGE_EXECUTE_READ, &old);
	FlushInstructionCache(GetCurrentProcess(), first, area + ar->used - first);
	return done;
}
