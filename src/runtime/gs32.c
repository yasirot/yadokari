/*
 * i386 のプログラムの %gs (internal/ia32.md)。
 *
 * Windows は互換モードの %gs のベースを黙って TEB に戻すので、ベースは変えない (ydkproc32 の TEB は 4GB より下にあり、
 * 互換モードの %gs:N で TEB を読める)。Linux の %gs のベース (set_thread_area の枠) は TEB の TLS の枠に置き、32 ビットの
 * コードの %gs の命令をトランポリンへの jmp rel32 に書き換える (64 ビットの gs.c と同じ形。互換モードの jmp rel32 は
 * 4GB のどこにでも届く):
 *
 *     push %S
 *     mov %gs:枠,%S                 (TEB の TLS の枠 = Linux の %gs のベース)
 *     lea (%S,%B,1),%S              (元の番地に土台のレジスタ B があれば)
 *     元の命令 (%gs なし、番地は disp32(%S[,%I,s]))
 *     pop %S
 *     jmp 元の次
 *
 * - S は元の命令が使わないレジスタ。push / mov / lea / pop はフラグを変えない。B が %esp なら変位に 4 を足す
 * - call / jmp / push *%gs:m は、値を S に読んでから xchg と ret で飛ぶ (戻り番地は元の call の次)
 * - 5 バイトより短い命令は先頭を int3 にし、VEH がトランポリンへ送る (gs32_redirect。遅いが数は少ない)
 * - 書き換えられない形は数えて残す (TEB を読み書きしてしまう)
 * - %gs / %fs へのセレクタの mov は #GP になるので、VEH が枠のベースを入れて飛ばす (gs32_seg_load)
 */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "runtime.h"
#include "x86dec.h"

typedef int32_t i32;

static DWORD gs_slot = TLS_OUT_OF_INDEXES;
static u32 gs_teb; /* TEB の中の枠の位置 (0x1480 + 8 * 番号) */
static SRWLOCK lock_ = SRWLOCK_INIT;

/* int3 にした短い命令 → トランポリン (開いた番地法) */
static u32 *rd_key, *rd_val;
static size_t rd_cap, rd_n;

/* トランポリンの置き場 */
static u8 *arena, *arena_end, *arena_cur;

/* 数 (ログ) */
static u64 n_jmp, n_int3, n_bad, n_guard;

int gs32_init(void)
{
	if (gs_slot != TLS_OUT_OF_INDEXES)
		return 0;
	gs_slot = TlsAlloc();
	if (gs_slot == TLS_OUT_OF_INDEXES || gs_slot >= 64) {
		lkr_log("i386: %%gs の TLS の枠を取れません (%lu)", (unsigned long)gs_slot);
		return -1;
	}
	gs_teb = 0x1480 + 8 * gs_slot;
	return 0;
}

/* fork の間、書き換えの途中で複製しないように持つ (elf_fork_lock から。子は親と同じく外す) */
void gs32_fork_lock(int lock)
{
	if (lock)
		AcquireSRWLockExclusive(&lock_);
	else
		ReleaseSRWLockExclusive(&lock_);
}

void gs32_set(u32 base)
{
	TlsSetValue(gs_slot, (void *)(uintptr_t)base);
}

u32 gs32_get(void)
{
	return (u32)(uintptr_t)TlsGetValue(gs_slot);
}

/* --- 置き場 ------------------------------------------------------------------- */
static u8 *tramp_alloc(size_t n)
{
	if (!arena_cur || arena_cur + n > arena_end) {
		u64 at = ia32_find_free(1 << 20, IA32_MMAP_TOP);
		u8 *p = at ? VirtualAlloc((void *)at, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE) : NULL;
		if (!p)
			return NULL;
		arena = arena_cur = p;
		arena_end = p + (1 << 20);
	}
	u8 *r = arena_cur;
	arena_cur += (n + 15) & ~15u;
	return r;
}

static void rd_put(u32 k, u32 v)
{
	if (rd_n * 2 >= rd_cap) {
		size_t nc = rd_cap ? rd_cap * 2 : 1024;
		u32 *nk = calloc(nc, 4), *nv = calloc(nc, 4);
		for (size_t i = 0; i < rd_cap; i++)
			if (rd_key[i]) {
				size_t h = (rd_key[i] * 2654435761u) & (nc - 1);
				while (nk[h])
					h = (h + 1) & (nc - 1);
				nk[h] = rd_key[i], nv[h] = rd_val[i];
			}
		free(rd_key);
		free(rd_val);
		rd_key = nk, rd_val = nv, rd_cap = nc;
	}
	size_t h = (k * 2654435761u) & (rd_cap - 1);
	while (rd_key[h] && rd_key[h] != k)
		h = (h + 1) & (rd_cap - 1);
	if (!rd_key[h])
		rd_n++;
	rd_key[h] = k, rd_val[h] = v;
}

/* [addr, addr+len) が外された: その中の int3 の行を消す (開いた番地法なので、消した後ろの行を入れ直す) */
void gs32_forget(u32 addr, u64 len)
{
	if (!len)
		return;
	AcquireSRWLockShared(&lock_);
	int any = 0;
	for (size_t i = 0; i < rd_cap && !any; i++)
		any = rd_key[i] && rd_key[i] >= addr && (u64)rd_key[i] < (u64)addr + len;
	ReleaseSRWLockShared(&lock_);
	if (!any)
		return;
	AcquireSRWLockExclusive(&lock_);
	size_t cap = rd_cap;
	u32 *k = rd_key, *v = rd_val;
	rd_key = rd_val = NULL;
	rd_cap = rd_n = 0;
	for (size_t i = 0; i < cap; i++)
		if (k[i] && !(k[i] >= addr && (u64)k[i] < (u64)addr + len))
			rd_put(k[i], v[i]);
	free(k);
	free(v);
	ReleaseSRWLockExclusive(&lock_);
}

u32 gs32_redirect(u32 ip)
{
	u32 r = 0;
	AcquireSRWLockShared(&lock_);
	if (rd_cap) {
		size_t h = (ip * 2654435761u) & (rd_cap - 1);
		while (rd_key[h]) {
			if (rd_key[h] == ip) {
				r = rd_val[h];
				break;
			}
			h = (h + 1) & (rd_cap - 1);
		}
	}
	ReleaseSRWLockShared(&lock_);
	return r;
}

/* --- 命令の分解 ------------------------------------------------------------------ */
struct ins {
	int len;
	u8 pfx[4];
	int npfx;
	u8 op[2];
	int nop;
	int moffs;  /* A0〜A3 */
	int mod, reg, rm;
	int base, index, scale; /* -1 なら無し */
	i32 disp;
	int imm_at, nimm;
};

/* ModRM を持つ 1 バイトのオペコードで、扱うもの */
static int op1_ok(u8 o)
{
	if (o < 0x40 && (o & 7) <= 3)
		return 1; /* add / or / adc / sbb / and / sub / xor / cmp */
	switch (o) {
	case 0x69: case 0x6b: case 0x80: case 0x81: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
	case 0x88: case 0x89: case 0x8a: case 0x8b: case 0xc0: case 0xc1: case 0xc6: case 0xc7:
	case 0xd0: case 0xd1: case 0xd2: case 0xd3: case 0xf6: case 0xf7: case 0xfe: case 0xff:
		return 1;
	}
	return 0;
}

static int op2_ok(u8 o)
{
	if ((o >= 0x40 && o <= 0x4f) || (o >= 0x90 && o <= 0x9f))
		return 1; /* cmov、setcc */
	switch (o) {
	case 0x10: case 0x11: case 0x28: case 0x29: case 0x6e: case 0x6f: case 0x7e: case 0x7f: case 0xd6:
	case 0xaf: case 0xb0: case 0xb1: case 0xb6: case 0xb7: case 0xbe: case 0xbf: case 0xc0: case 0xc1:
		return 1;
	}
	return 0;
}

static int parse(const u8 *p, int len, struct ins *g)
{
	memset(g, 0, sizeof *g);
	g->len = len;
	g->base = g->index = -1;
	int i = 0, seen65 = 0;
	for (; i < len; i++) {
		u8 b = p[i];
		if (b == 0x65)
			seen65++;
		else if (b == 0x66 || b == 0xf2 || b == 0xf3 || b == 0xf0) {
			if (g->npfx == 4)
				return -1;
			g->pfx[g->npfx++] = b;
		} else if (b == 0x67 || b == 0x64 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26)
			return -1;
		else
			break;
	}
	if (seen65 != 1 || i >= len)
		return -1;
	if (p[i] >= 0xa0 && p[i] <= 0xa3) {
		g->op[0] = p[i];
		g->nop = 1;
		g->moffs = 1;
		if (len - i - 1 != 4)
			return -1;
		memcpy(&g->disp, p + i + 1, 4);
		return 0;
	}
	if (p[i] == 0x0f) {
		if (i + 1 >= len || !op2_ok(p[i + 1]))
			return -1;
		g->op[0] = 0x0f, g->op[1] = p[i + 1];
		g->nop = 2;
		i += 2;
	} else {
		if (!op1_ok(p[i]))
			return -1;
		g->op[0] = p[i];
		g->nop = 1;
		i++;
	}
	if (i >= len)
		return -1;
	u8 m = p[i++];
	g->mod = m >> 6, g->reg = (m >> 3) & 7, g->rm = m & 7;
	if (g->mod == 3)
		return -1; /* メモリでない */
	if (g->rm == 4) {
		if (i >= len)
			return -1;
		u8 sib = p[i++];
		g->scale = sib >> 6;
		int idx = (sib >> 3) & 7, bs = sib & 7;
		if (idx != 4)
			g->index = idx;
		if (bs == 5 && g->mod == 0) {
			if (i + 4 > len)
				return -1;
			memcpy(&g->disp, p + i, 4);
			i += 4;
		} else {
			g->base = bs;
		}
	} else if (g->rm == 5 && g->mod == 0) {
		if (i + 4 > len)
			return -1;
		memcpy(&g->disp, p + i, 4);
		i += 4;
	} else {
		g->base = g->rm;
	}
	if (g->mod == 1) {
		if (i + 1 > len)
			return -1;
		g->disp = (int8_t)p[i];
		i += 1;
	} else if (g->mod == 2) {
		if (i + 4 > len)
			return -1;
		memcpy(&g->disp, p + i, 4);
		i += 4;
	}
	g->imm_at = i;
	g->nimm = len - i;
	if (g->nimm < 0 || g->nimm > 4)
		return -1;
	/* ff: /2 call、/4 jmp、/6 push、/0 inc、/1 dec。/3 /5 (遠い) は扱わない */
	if (g->op[0] == 0xff && g->nop == 1 && (g->reg == 3 || g->reg == 5 || g->reg == 7))
		return -1;
	if (g->op[0] == 0xfe && g->nop == 1 && g->reg > 1)
		return -1;
	return 0;
}

/* 使ってよい作業用のレジスタ */
static int pick_scratch(const struct ins *g)
{
	unsigned used = 1u << 4 | 1u << 5; /* esp、ebp は使わない */
	if (g->moffs)
		used |= 1;
	else {
		used |= 1u << g->reg;
		if (g->base >= 0)
			used |= 1u << g->base;
		if (g->index >= 0)
			used |= 1u << g->index;
		if (g->nop == 1 && (g->op[0] == 0xf6 || g->op[0] == 0xf7))
			used |= 1u << 0 | 1u << 2; /* mul / div は eax と edx */
		if (g->nop == 2 && (g->op[1] == 0xb0 || g->op[1] == 0xb1))
			used |= 1; /* cmpxchg は eax */
		if (g->nop == 1 && (g->op[0] == 0xd2 || g->op[0] == 0xd3))
			used |= 1u << 1; /* シフトの %cl */
	}
	static const int order[] = {1, 2, 3, 6, 7, 0};
	for (int k = 0; k < 6; k++)
		if (!(used & 1u << order[k]))
			return order[k];
	return -1;
}

/* mov %gs:gs_teb,%S (65 8b modrm(00 S 101) disp32) */
static u8 *emit_load_base(u8 *q, int s)
{
	*q++ = 0x65;
	*q++ = 0x8b;
	*q++ = (u8)(0x05 | s << 3);
	memcpy(q, &gs_teb, 4);
	return q + 4;
}

/* lea (%S,%B,1),%S。B が %esp なら (%esp,%S,1) */
static u8 *emit_add_base(u8 *q, int s, int b)
{
	*q++ = 0x8d;
	*q++ = (u8)(0x04 | s << 3);
	*q++ = b == 4 ? (u8)(s << 3 | 4) : (u8)(b << 3 | s);
	return q;
}

/* modrm (と SIB と disp32) を、土台 S、元の添字で書く。reg は modrm の reg */
static u8 *emit_mem(u8 *q, int reg, int s, int index, int scale, i32 disp)
{
	if (index >= 0) {
		*q++ = (u8)(0x80 | reg << 3 | 4);
		*q++ = (u8)(scale << 6 | index << 3 | s);
	} else {
		*q++ = (u8)(0x80 | reg << 3 | s);
	}
	memcpy(q, &disp, 4);
	return q + 4;
}

static u8 *emit_jmp(u8 *q, u32 to)
{
	*q++ = 0xe9;
	i32 rel = (i32)(to - (u32)(uintptr_t)(q + 4));
	memcpy(q, &rel, 4);
	return q + 4;
}

/*
 * %gs の命令の働きをする命令の列を buf に書き、長さを返す (作れなければ -1)。*term が 1 なら列は ret で終わる (call / jmp)。
 * 0 なら、列の後ろに次の命令 (next) へ進む jmp か、後ろに隠した命令の写しを置く。jmp の変位は buf の番地で計るので、
 * 置き場に写した後で直す (fix_jmp)
 */
static int make_body(u32 site, const u8 *p, const struct ins *g, u8 *buf, int *term)
{
	int s = pick_scratch(g);
	if (s < 0)
		return -1;
	u8 *q = buf;
	*term = 0;
	u32 next = site + (u32)g->len;
	i32 disp = g->disp;
	int is_ff = g->nop == 1 && g->op[0] == 0xff && !g->moffs;
	int ctl = is_ff && (g->reg == 2 || g->reg == 4); /* call / jmp */
	int psh = is_ff && g->reg == 6;
	if (ctl || psh) {
		if (g->npfx)
			return -1;
		int pushed = 4;
		if (g->reg == 2) {
			*q++ = 0x68; /* push $next */
			memcpy(q, &next, 4);
			q += 4;
			pushed += 4;
		}
		if (psh) {
			*q++ = (u8)(0x50 | s); /* 値の場所 */
			pushed += 4;
		}
		*q++ = (u8)(0x50 | s);
		q = emit_load_base(q, s);
		if (g->base >= 0) {
			q = emit_add_base(q, s, g->base);
			if (g->base == 4)
				disp += pushed;
		}
		if (g->index == 4)
			return -1;
		*q++ = 0x8b; /* mov m,%S */
		q = emit_mem(q, s, s, g->index, g->scale, disp);
		if (psh) {
			*q++ = 0x89; /* mov %S,4(%esp) */
			*q++ = (u8)(0x44 | s << 3);
			*q++ = 0x24;
			*q++ = 4;
			*q++ = (u8)(0x58 | s); /* pop %S */
		} else {
			*q++ = 0x87; /* xchg %S,(%esp) */
			*q++ = (u8)(0x04 | s << 3);
			*q++ = 0x24;
			*q++ = 0xc3; /* ret */
			*term = 1;
		}
	} else {
		*q++ = (u8)(0x50 | s); /* push %S */
		q = emit_load_base(q, s);
		if (g->base >= 0) {
			q = emit_add_base(q, s, g->base);
			if (g->base == 4)
				disp += 4;
		}
		for (int i = 0; i < g->npfx; i++)
			*q++ = g->pfx[i];
		if (g->moffs) {
			/* A0 mov m8,%al → 8a /0、A1 → 8b /0、A2 mov %al,m8 → 88 /0、A3 → 89 /0 */
			static const u8 mo[4] = {0x8a, 0x8b, 0x88, 0x89};
			*q++ = mo[g->op[0] - 0xa0];
			q = emit_mem(q, 0, s, -1, 0, disp);
		} else {
			for (int i = 0; i < g->nop; i++)
				*q++ = g->op[i];
			q = emit_mem(q, g->reg, s, g->index, g->scale, disp);
			memcpy(q, p + g->imm_at, g->nimm);
			q += g->nimm;
		}
		*q++ = (u8)(0x58 | s); /* pop %S */
	}
	(void)next;
	return (int)(q - buf);
}

/* 置き場の t[at] にある jmp / jcc rel32 の変位を、行き先 to に合わせて直す (at は変位の先頭) */
static void fix_rel(u8 *t, int at, u32 to)
{
	i32 rel = (i32)(to - ((u32)(uintptr_t)t + (u32)at + 4));
	memcpy(t + at, &rel, 4);
}

/* トランポリンを作る (5 バイト以上の命令。最後に次の命令へ jmp)。site は元の命令の番地。作れなければ 0 */
static u32 make_tramp(u32 site, const u8 *p, const struct ins *g)
{
	u8 buf[64];
	int term;
	int n = make_body(site, p, g, buf, &term);
	if (n < 0)
		return 0;
	if (!term) {
		buf[n] = 0xe9;
		n += 5;
	}
	u8 *t = tramp_alloc((size_t)n);
	if (!t)
		return 0;
	memcpy(t, buf, (size_t)n);
	if (!term)
		fix_rel(t, n - 4, site + (u32)g->len);
	return (u32)(uintptr_t)t;
}

/*
 * スタックの守りの値 (%gs:0x14。bionic の TLS_SLOT_STACK_GUARD、glibc の stack_guard) を読むだけの命令か。書き換えずに残す。
 * 互換モードの %gs は TEB を指すので、読むのは TEB+0x14 (64 ビットの TEB の StackLimit の上位 32 ビット。スタックは
 * 4GB より下なのでいつも 0)。関数の入口と出口で同じ値を読むので、守りの比べ方は合う (守りの値が 0 になる分は弱くなる)。
 * BoringSSL の FIPS の完全性の試験は自分の .text のハッシュを確かめ、その中の %gs の命令はみなこの形なので、書き換えると
 * 試験が落ちる。書き込み (glibc が値を入れる) は書き換える
 */
static int guard_read(const struct ins *g)
{
	if (g->disp != 0x14 || g->base >= 0 || g->index >= 0 || g->npfx)
		return 0;
	if (g->moffs)
		return g->op[0] == 0xa1;
	if (g->nop != 1)
		return 0;
	u8 o = g->op[0];
	if (o == 0x8b || o == 0x85) /* mov m,r、test */
		return 1;
	if (o < 0x40 && (o & 7) == 3) /* add / or / adc / sbb / and / sub / xor / cmp の r ← r op m */
		return 1;
	if (o == 0x39) /* cmp r,m (読むだけ) */
		return 1;
	if ((o == 0x81 || o == 0x83) && g->reg == 7) /* cmp m,imm */
		return 1;
	return 0;
}

/* --- 短い命令: 後ろの命令を隠す ------------------------------------------------------------ */
/*
 * 5 バイトより短い %gs の命令 (TLS の initial-exec の mov %gs:(%reg) など。glibc の libc で 1,789 個) は、後ろの命令を
 * 合わせて 5 バイト以上にし、jmp rel32 にする。隠した命令はトランポリンの中に写す (gs の命令の働き、写し、元の続きへの
 * jmp)。隠した命令の先頭へほかから飛んでくることがあるので、そこは int3 にして VEH がトランポリンの中の写しへ送る:
 * jmp の変位のバイトに当たる先頭 (命令の位置の 3 か 4) は、変位のそのバイトが 0xcc になるようにトランポリンの番地を
 * 選び (下の置き場)、5 バイトより後ろは 0xcc で埋める。隠すのは、コピーしてよい命令 (call は戻り番地を PIC の
 * get_pc_thunk が使うので除く)、相対の jmp / jcc (rel32 に直す)、ret だけ。%gs の命令は隠さない
 */

/* 変位のバイトの決まった置き場。[lo, hi) を予約し、bump から使う */
struct carena {
	u32 lo, hi, bump;
};
static struct carena careas[64];
static int ncareas;

/* T が tmin 以上 tmin + win 未満で、T + n が収まる番地を返す。無ければ 0 */
static u32 carena_alloc(u32 tmin, u32 win, u32 n)
{
	for (int i = 0; i < ncareas; i++) {
		struct carena *a = &careas[i];
		u32 t = a->bump > tmin ? a->bump : tmin;
		t = (t + 15) & ~15u;
		if (t >= a->lo && t - tmin < win && (u64)t + n <= a->hi) {
			a->bump = t + n;
			return t;
		}
	}
	return 0;
}

/* tmin から win の中に新しい置き場を作る (2MB)。作れたら 1 */
static int carena_new(u32 tmin, u32 win)
{
	if (ncareas == 64)
		return 0;
	u64 lo = tmin & ~0xffffu;
	u64 size = 2u << 20;
	if (lo < 0x10000 || lo + size > IA32_MMAP_TOP)
		return 0;
	void *p = VirtualAlloc((void *)lo, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
	if (!p) {
		/* ふさがっていれば窓の中で後ろへずらす (win が大きいとき) */
		for (u64 off = 0x10000; off < win && !p; off += 0x100000)
			if (lo + off + size <= IA32_MMAP_TOP)
				p = VirtualAlloc((void *)(lo + off), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
		if (!p)
			return 0;
		lo = (u64)(uintptr_t)p;
	}
	careas[ncareas++] = (struct carena){(u32)lo, (u32)(lo + size), (u32)lo};
	return 1;
}

/* 変位の決まったバイト (mask の bit k が立っていれば変位のバイト k が 0xcc) を満たすトランポリンの番地 */
static u32 tramp_alloc_cc(u32 site, unsigned mask, u32 n)
{
	u32 base = site + 5;
	u32 pat = 0, win;
	int period; /* 窓の周期 (ずらして試せる回数) */
	/* バイト 3 (mask の bit 3) が要る形は patch_short が int3 にする (置き場が 4GB の中の大きな空きを割るため) */
	if (mask == 4) { /* バイト 2 */
		pat = 0x00cc0000u, win = 0x10000, period = 256;
	} else {
		return 0;
	}
	for (int k = 0; k < period; k++) {
		u32 tmin = base + pat + (u32)k * 0x1000000u;
		if (tmin < 0x10000 || (u64)tmin + win > IA32_MMAP_TOP)
			continue;
		u32 t = carena_alloc(tmin, win, n);
		if (t)
			return t;
	}
	for (int k = 0; k < period; k++) {
		u32 tmin = base + pat + (u32)k * 0x1000000u;
		if (tmin < 0x10000 || (u64)tmin + win > IA32_MMAP_TOP)
			continue;
		if (carena_new(tmin, win)) {
			u32 t = carena_alloc(tmin, win, n);
			if (t)
				return t;
		}
	}
	return 0;
}

/* 隠す命令 1 つ。写しの形と大きさ */
struct hid {
	int off, len;   /* 元の命令の位置 (site から) と長さ */
	int kind;       /* 0 そのまま、1 jcc rel8 → rel32、2 jmp rel8 → rel32、3 jmp rel32、4 jcc rel32 */
	u32 target;     /* 相対分岐の行き先 */
	int outlen;     /* 写しの長さ */
};

static int hide_one(const u8 *q, size_t avail, u32 addr, struct hid *h)
{
	int fl;
	int len = x86_insn_decode_mode(q, avail, &fl, 1);
	if (len <= 0)
		return -1;
	for (int i = 0; i < len && i < 4; i++)
		if (q[i] == 0x65)
			return -1; /* %gs の命令は隠さない */
	h->len = len;
	if (q[0] == 0xe8)
		return -1; /* call (PIC の get_pc_thunk が戻り番地を使う) */
	if (q[0] >= 0x70 && q[0] <= 0x7f && len == 2) {
		h->kind = 1, h->target = addr + 2 + (u32)(int8_t)q[1], h->outlen = 6;
		return 0;
	}
	if (q[0] == 0xeb && len == 2) {
		h->kind = 2, h->target = addr + 2 + (u32)(int8_t)q[1], h->outlen = 5;
		return 0;
	}
	if (q[0] == 0xe9 && len == 5) {
		i32 rel;
		memcpy(&rel, q + 1, 4);
		h->kind = 3, h->target = addr + 5 + (u32)rel, h->outlen = 5;
		return 0;
	}
	if (q[0] == 0x0f && q[1] >= 0x80 && q[1] <= 0x8f && len == 6) {
		i32 rel;
		memcpy(&rel, q + 2, 4);
		h->kind = 4, h->target = addr + 6 + (u32)rel, h->outlen = 6;
		return 0;
	}
	if (q[0] == 0xc3 || q[0] == 0xc2 || (fl & X86_F_MOVABLE)) {
		h->kind = 0, h->outlen = len;
		return 0;
	}
	return -1;
}

/* 短い命令を後ろの命令ごと書き換える。できたら 1 (p は site の書ける写し、avail は p から書いてよい長さ) */
static int patch_short(u32 site, u8 *p, size_t avail, const struct ins *g)
{
	u8 body[64];
	int term;
	int bn = make_body(site, p, g, body, &term);
	if (bn < 0 || term)
		return 0;
	struct hid hs[8];
	int nh = 0, tot = g->len;
	unsigned mask = 0;
	while (tot < 5) {
		if (nh == 8 || (size_t)tot >= avail)
			return 0;
		struct hid *h = &hs[nh];
		h->off = tot;
		if (hide_one(p + tot, avail - (size_t)tot, site + (u32)tot, h) < 0)
			return 0;
		if (h->off < 5)
			mask |= 1u << (h->off - 1);
		tot += h->len;
		nh++;
	}
	/*
	 * 変位の最上位のバイト (位置 4 から始まる隠した命令) が 0xcc だと、置き場は命令の番地の約 0x34000000 下に決まり、
	 * ライブラリが上の方にあると 4GB の中の大きな空きの真ん中に置き場ができる。32 ビットの ART は 1GB の連続した
	 * ヒープの予約に失敗した (Waydroid の zygote_secondary)。その形は隠さずに int3 にする
	 */
	if (mask & 8)
		return 0;
	/* 隠した命令の行き先が、書き換える範囲の中 (隠した命令の途中) なら諦める */
	for (int i = 0; i < nh; i++)
		if (hs[i].kind && hs[i].target > site && hs[i].target < site + (u32)tot)
			return 0;
	u32 n = (u32)bn + 5;
	for (int i = 0; i < nh; i++)
		n += (u32)hs[i].outlen;
	u32 ta = tramp_alloc_cc(site, mask, n);
	if (!ta)
		return 0;
	u8 *t = (u8 *)(uintptr_t)ta;
	memcpy(t, body, (size_t)bn);
	u32 o = (u32)bn;
	u32 copy_at[8];
	for (int i = 0; i < nh; i++) {
		struct hid *h = &hs[i];
		copy_at[i] = ta + o;
		const u8 *q = p + h->off;
		switch (h->kind) {
		case 0:
			memcpy(t + o, q, (size_t)h->len);
			break;
		case 1: /* jcc rel8 → 0f 8x rel32 */
			t[o] = 0x0f, t[o + 1] = (u8)(0x80 | (q[0] & 0xf));
			fix_rel(t, (int)o + 2, h->target);
			break;
		case 2:
		case 3:
			t[o] = 0xe9;
			fix_rel(t, (int)o + 1, h->target);
			break;
		case 4:
			t[o] = 0x0f, t[o + 1] = q[1];
			fix_rel(t, (int)o + 2, h->target);
			break;
		}
		o += (u32)h->outlen;
	}
	t[o] = 0xe9;
	fix_rel(t, (int)o + 1, site + (u32)tot);
	/* 元の場所: jmp rel32 と、5 バイトより後ろは int3 */
	i32 rel = (i32)(ta - (site + 5));
	u8 jb[5] = {0xe9};
	memcpy(jb + 1, &rel, 4);
	for (int i = 0; i < nh; i++)
		if (hs[i].off < 5 && jb[hs[i].off] != 0xcc)
			return 0; /* 置き場の選び方の誤り (起きないはず) */
	memcpy(p, jb, 5);
	for (int i = 5; i < tot; i++)
		p[i] = 0xcc;
	for (int i = 0; i < nh; i++)
		rd_put(site + (u32)hs[i].off, copy_at[i]);
	return 1;
}

/* --- 走査 ------------------------------------------------------------------- */
struct site {
	u32 addr;
	int len;
};

struct scan {
	u8 *base;  /* 書き込める写し (読み込み中のセグメントなら番地そのもの) */
	u32 addr;  /* base の番地 */
	struct site *s;
	size_t n, cap;
};

static void scan_cb(uint64_t addr, int len, int flags, void *ctx)
{
	(void)flags;
	struct scan *sc = ctx;
	if (len <= 0)
		return;
	u8 *p = sc->base + (addr - sc->addr);
	int has65 = 0;
	for (int i = 0; i < len && i < 5; i++) {
		if (p[i] == 0x65)
			has65 = 1;
		else if (p[i] != 0x66 && p[i] != 0xf2 && p[i] != 0xf3 && p[i] != 0xf0 && p[i] != 0x67 && p[i] != 0x64 &&
			 p[i] != 0x2e && p[i] != 0x3e && p[i] != 0x26 && p[i] != 0x36)
			break;
	}
	if (!has65)
		return;
	if (sc->n == sc->cap) {
		size_t nc = sc->cap ? sc->cap * 2 : 256;
		struct site *ns = realloc(sc->s, nc * sizeof *ns);
		if (!ns)
			return;
		sc->s = ns, sc->cap = nc;
	}
	sc->s[sc->n++] = (struct site){(u32)addr, len};
}

static u64 n_hide;

static void patch_site(struct scan *sc, u64 total, const struct site *st)
{
	u8 *p = sc->base + (st->addr - sc->addr);
	int len = st->len;
	struct ins g;
	if (parse(p, len, &g) == 0 && guard_read(&g)) {
		n_guard++;
		return;
	}
	if (parse(p, len, &g) < 0) {
		n_bad++;
		if (lkr_verbose >= 2)
			lkr_log("i386: %%gs の命令を書き換えられません 0x%x (%02x %02x %02x %02x)", st->addr, p[0], p[1],
				len > 2 ? p[2] : 0, len > 3 ? p[3] : 0);
		return;
	}
	if (len >= 5) {
		u32 t = make_tramp(st->addr, p, &g);
		if (!t) {
			n_bad++;
			return;
		}
		p[0] = 0xe9;
		i32 rel = (i32)(t - (st->addr + 5));
		memcpy(p + 1, &rel, 4);
		for (int i = 5; i < len; i++)
			p[i] = 0xcc;
		n_jmp++;
		return;
	}
	if (patch_short(st->addr, p, (size_t)(total - (st->addr - sc->addr)), &g)) {
		n_hide++;
		return;
	}
	u32 t = make_tramp(st->addr, p, &g);
	if (!t) {
		n_bad++;
		return;
	}
	p[0] = 0xcc;
	rd_put(st->addr, t);
	n_int3++;
}

void gs32_patch(u8 *code, u32 addr, u64 len)
{
	if (gs32_init() < 0)
		return;
	struct scan sc = {code, addr, NULL, 0, 0};
	AcquireSRWLockExclusive(&lock_);
	u64 j = n_jmp, i3 = n_int3, b = n_bad, gd = n_guard, hd = n_hide;
	/* 先に全部を走査してから書き換える (隠す命令は書き換える前の中身で読む) */
	x86_sweep_mode(code, len, addr, scan_cb, &sc, 1);
	u32 done = addr;
	for (size_t i = 0; i < sc.n; i++) {
		if (sc.s[i].addr < done)
			continue; /* 前の命令に隠された (起きないはず: %gs の命令は隠さない) */
		patch_site(&sc, len, &sc.s[i]);
		done = sc.s[i].addr + (u32)sc.s[i].len;
		/* 隠した命令の後ろまでは次の %gs の命令が無い (隠せなかった) ので、done は命令の終わりでよい */
	}
	free(sc.s);
	ReleaseSRWLockExclusive(&lock_);
	if (lkr_verbose)
		lkr_log("i386: %%gs の命令 0x%x+0x%llx: jmp %llu、後ろを隠して jmp %llu、int3 %llu、守りの値の読み出し %llu、"
			"書き換えられない %llu", addr, (unsigned long long)len, (unsigned long long)(n_jmp - j),
			(unsigned long long)(n_hide - hd), (unsigned long long)(n_int3 - i3), (unsigned long long)(n_guard - gd),
			(unsigned long long)(n_bad - b));
}
/*
 * 互換モードの #GP: セレクタを %gs / %fs に入れる命令 (8E /5、8E /4。0F A9 pop %gs、0F A1 pop %fs) なら、
 * set_thread_area の枠のベースを入れて飛ばし 1
 */
int gs32_seg_load(struct _CONTEXT *c)
{
	u32 ip = (u32)c->Rip;
	u8 p[8];
	if (uc_copy(p, (void *)(uintptr_t)ip, sizeof p) < 0)
		return 0;
	int i = 0;
	if (p[i] == 0x66)
		i++;
	int seg = -1, len = 0;
	u32 sel = 0;
	if (p[i] == 0x8e) {
		u8 m = p[i + 1];
		int reg = (m >> 3) & 7;
		if ((m >> 6) != 3 || (reg != 4 && reg != 5))
			return 0;
		seg = reg;
		const u64 *regs[8] = {&c->Rax, &c->Rcx, &c->Rdx, &c->Rbx, &c->Rsp, &c->Rbp, &c->Rsi, &c->Rdi};
		sel = (u16)*regs[m & 7];
		len = i + 2;
	} else if (p[i] == 0x0f && (p[i + 1] == 0xa9 || p[i + 1] == 0xa1)) {
		seg = p[i + 1] == 0xa9 ? 5 : 4;
		u32 v;
		if (uc_copy(&v, (void *)(uintptr_t)(u32)c->Rsp, 4) < 0)
			return 0;
		sel = (u16)v;
		c->Rsp = (u32)c->Rsp + 4;
		len = i + 2;
	} else {
		return 0;
	}
	struct lthread *t = lkr_cur;
	u32 base = 0;
	int idx = (int)(sel >> 3) - 12;
	if (sel >= 4 || seg == 4) {
		if (idx < 0 || idx > 2 || (sel & 7) != 3 || !t->ia32_tls_set[idx])
			return 0;
		base = t->ia32_tls[idx];
	}
	if (seg == 5) {
		gs32_set(base);
		if (idx >= 0 && idx <= 2)
			t->ia32_gs_idx = idx;
	} else {
		trap_set_fsbase(base);
	}
	if (lkr_verbose >= 2)
		lkr_log("i386: %%%s <- 0x%x (ベース 0x%x)", seg == 5 ? "gs" : "fs", sel, base);
	c->Rip = ip + (u32)len;
	return 1;
}
