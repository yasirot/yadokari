/*
 * %gs を付けた命令の書き換え: デコードと、トランポリンに置く命令列 (gsseg.h)。Windows に依らないので、
 * tests/gsseg で Linux のホストからも試せる
 */
#include <stdlib.h>
#include <string.h>
#include "gsseg.h"

/* --- ART の oat のメソッドの範囲 ---------------------------------------------------- */

/* p[0..n) のビット列の *pos から k ビット (下位から。k は 32 まで)。はみ出せば *ok を 0 */
static uint32_t oat_bits(const u8 *p, size_t n, uint64_t *pos, int k, int *ok)
{
	uint32_t v = 0;
	for (int i = 0; i < k; i++) {
		uint64_t q = *pos + (uint64_t)i;
		if ((q >> 3) >= n) {
			*ok = 0;
			return 0;
		}
		v |= (uint32_t)((p[q >> 3] >> (q & 7)) & 1) << i;
	}
	*pos += (uint64_t)k;
	return v;
}

/*
 * CodeInfo の頭の code_size。頭は 7 つの interleaved varint (BitMemoryReader::ReadInterleavedVarints): 4 ビットの値を 7 つ
 * 並べ、12..15 のものはその後ろに (値 - 11) バイトの本当の値を順に置く。並びは flags、code_size、... なので 2 つ目
 */
static uint32_t oat_code_size(const u8 *p, size_t n)
{
	uint64_t pos = 0;
	uint32_t v[7];
	int ok = 1;
	for (int i = 0; i < 7; i++)
		v[i] = oat_bits(p, n, &pos, 4, &ok);
	for (int i = 0; i < 2 && ok; i++)
		if (v[i] > 11)
			v[i] = oat_bits(p, n, &pos, (int)(v[i] - 11) * 8, &ok);
	return ok ? v[1] : 0;
}

static int cmp_pair(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

size_t gs_oat_methods(const u8 *text, uint64_t taddr, size_t tsz, const u8 *ro, uint64_t raddr, size_t rsz,
		      uint64_t **out)
{
	*out = NULL;
	uint64_t tend = taddr + tsz, b0 = (taddr + 4 + 15) & ~15ull;
	if (b0 > tend)
		return 0;
	/*
	 * 16 バイト境界 B ごとに、その前の 4 バイトがヘッダに見えるか (kIsCodeInfoMask 0x40000000 と、B から .rodata の
	 * CodeInfo への距離) と、見えるならコードの長さ。コードの中のバイトがヘッダに見えることもある (大きい odex で数千)
	 */
	size_t nb = (size_t)((tend - b0) / 16 + 1);
	uint32_t *sz = calloc(nb, sizeof *sz);
	if (!sz)
		return 0;
	for (size_t k = 0; k < nb; k++) {
		uint64_t b = b0 + k * 16;
		uint32_t v;
		memcpy(&v, text + (b - 4 - taddr), 4);
		if ((v & 0xc0000000u) != 0x40000000u)
			continue;
		uint64_t off = v & 0x3fffffffu, ci = b - off;
		if (off > b || ci < raddr || ci >= raddr + rsz)
			continue;
		uint32_t size = oat_code_size(ro + (ci - raddr), (size_t)(raddr + rsz - ci));
		if (size && b + size <= tend)
			sz[k] = size;
	}
	/*
	 * メソッドの間はヘッダ (4) と 16 バイトに揃える詰め物 (0..15) だけなので、次のメソッドは align16(終わり + 4) に決まる。
	 * 最初のメソッドから順にたどって .text の終わりにちょうど着く鎖を使う (偽のヘッダは鎖に入らない)。最初のメソッドは、
	 * 先頭から順に試して初めて着いたもの (1 つ目の oat は前にトランポリンがある)
	 */
	size_t n = 0, cap = 1024;
	uint64_t *r = NULL;
	for (size_t k0 = 0, tries = 0; k0 < nb && tries < 256 && !n; k0++) {
		if (!sz[k0])
			continue;
		tries++;
		size_t cnt = 0;
		uint64_t b = b0 + k0 * 16;
		int ok = 0;
		for (;;) {
			size_t k = (size_t)((b - b0) / 16);
			if (k >= nb || !sz[k])
				break;
			cnt++;
			uint64_t e = b + sz[k];
			if (e == tend) {
				ok = 1;
				break;
			}
			b = (e + 4 + 15) & ~15ull;
		}
		if (!ok)
			continue;
		cap = cnt + 64;
		r = malloc(cap * 2 * sizeof *r);
		if (!r)
			break;
		for (b = b0 + k0 * 16;;) {
			uint64_t e = b + sz[(b - b0) / 16];
			r[n * 2] = b;
			r[n * 2 + 1] = e;
			n++;
			if (e == tend)
				break;
			b = (e + 4 + 15) & ~15ull;
		}
	}
	free(sz);
	if (!n) {
		free(r);
		return 0;
	}
	/* 最初のメソッドの前: 1 つ目の oat (boot.oat) は ART のトランポリン (jmp *%gs:N、16 バイトごと) を置く */
	uint64_t first = r[0];
	size_t nm = n;
	for (uint64_t p = (taddr + 15) & ~15ull; p + 8 <= first - 4; p += 16) {
		const u8 *q = text + (p - taddr);
		if (q[0] != 0x65 || q[1] != 0xff || q[2] != 0x24 || q[3] != 0x25)
			continue;
		if (n == cap) {
			cap *= 2;
			uint64_t *nr = realloc(r, cap * 2 * sizeof *r);
			if (!nr) {
				free(r);
				return 0;
			}
			r = nr;
		}
		r[n * 2] = p;
		r[n * 2 + 1] = p + 8;
		n++;
	}
	if (n > nm)
		qsort(r, n, 2 * sizeof *r, cmp_pair);
	*out = r;
	return n;
}

int gs_oat_form_ok(const struct gs_insn *g)
{
	return g->base < 0 && g->index < 0 && !g->a32;
}

/*
 * オペコードが書き換えられる形か。0F の後のバイトは op2、ModRM を持つものだけ。即値の長さを *nimm に、ModRM の reg が
 * 汎用レジスタなら *gpr に、命令の種類 (GS_K_*) を *kind に、rax を暗に使うなら *no_rax に
 */
static int gs_op_ok(int is0f, u8 op, int opsize16, int rexw, u8 reg3, int *nimm, int *byteop, int *gpr, int *kind,
		    int *no_rax)
{
	int imm32 = opsize16 ? 2 : 4; /* 即値は 64 ビットの命令でも 32 ビット (符号を広げる) */
	*nimm = 0;
	*byteop = 0;
	*gpr = 0;
	*kind = GS_K_PLAIN;
	*no_rax = 0;
	(void)rexw;
	if (!is0f) {
		/* 算術と比べの r/m の形: add or adc sbb and sub xor cmp (00..3B の下 3 ビットが 0..3) */
		if (op < 0x40 && (op & 7) < 4) {
			*byteop = !(op & 1);
			*gpr = 1;
			return 1;
		}
		switch (op) {
		case 0x88: case 0x8a:
		case 0x84: case 0x86: /* test / xchg (8 ビット) */
			*byteop = 1;
			*gpr = 1;
			return 1;
		case 0x89: case 0x8b: case 0x63:
		case 0x85: case 0x87: /* test / xchg */
			*gpr = 1;
			return 1;
		case 0x80: /* 算術 imm8 (8 ビット) */
			*byteop = 1;
			*nimm = 1;
			return 1;
		case 0x81:
			*nimm = imm32;
			return 1;
		case 0x83:
			*nimm = 1;
			return 1;
		case 0xc6:
			*byteop = 1;
			*nimm = 1;
			return reg3 == 0;
		case 0xc7:
			*nimm = imm32;
			return reg3 == 0;
		case 0xf6: /* test imm8 / not / neg (8 ビット。mul と div は rax と rdx を暗に使う) */
			*byteop = 1;
			*nimm = reg3 == 0 ? 1 : 0;
			return reg3 == 0 || reg3 == 2 || reg3 == 3;
		case 0xf7:
			*nimm = reg3 == 0 ? imm32 : 0;
			return reg3 == 0 || reg3 == 2 || reg3 == 3;
		case 0xfe: /* inc / dec (8 ビット) */
			*byteop = 1;
			return reg3 <= 1;
		case 0xff:
			if (reg3 <= 1)
				return 1; /* inc / dec */
			if (opsize16)
				return 0;
			*kind = reg3 == 2 ? GS_K_CALL : reg3 == 4 ? GS_K_JMP : reg3 == 6 ? GS_K_PUSH : GS_K_PLAIN;
			return *kind != GS_K_PLAIN; /* 3、5 (far) と 7 は扱わない */
		}
		return 0;
	}
	switch (op) {
	case 0xb6: case 0xb7: case 0xbe: case 0xbf:   /* movzx / movsx */
		*gpr = 1;
		return 1;
	case 0xb0: case 0xb1:                         /* cmpxchg (rax を暗に使う) */
		*no_rax = 1;
		/* fallthrough */
	case 0xc0: case 0xc1:                         /* xadd */
		*byteop = !(op & 1);
		*gpr = 1;
		return 1;
	case 0x10: case 0x11:                         /* movups / movss / movsd / movupd */
	case 0x6e: case 0x6f: case 0x7e: case 0x7f:   /* movd / movq / movdqa / movdqu */
	case 0xd6:                                    /* movq xmm → m64 */
		return 1;
	}
	return op >= 0x90 && op <= 0x9f; /* setcc */
}

int gs_decode(const u8 *p, size_t n, struct gs_insn *g)
{
	size_t i = 0;
	int gs = 0, bad = 0, opsize16 = 0;
	memset(g, 0, sizeof *g);
	g->base = g->index = -1;
	for (;; i++) {
		if (i >= n || i >= 14)
			return -1;
		u8 b = p[i];
		if (b == 0x65)
			gs = 1;
		else if (b == 0x66 || b == 0xf2 || b == 0xf3 || b == 0xf0) {
			if (g->npfx == sizeof g->pfx)
				bad = 1;
			else
				g->pfx[g->npfx++] = b;
			if (b == 0x66)
				opsize16 = 1;
		} else if (b == 0x67)
			g->a32 = 1;
		else if (b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x64)
			bad = 1;
		else
			break;
	}
	if (!gs)
		return -1;
	if (bad)
		return 0;
	if ((p[i] & 0xf0) == 0x40) {
		g->rex = p[i++];
		if (i >= n)
			return 0;
	}
	int is0f = 0;
	u8 op = p[i++];
	if (op == 0x0f) {
		if (i >= n)
			return 0;
		is0f = 1;
		g->op[g->nop++] = 0x0f;
		op = p[i++];
	}
	g->op[g->nop++] = op;
	if (i >= n)
		return 0;
	u8 m = p[i++];
	int mod = m >> 6, rm = m & 7, nimm, byteop, gpr, kind, no_rax;
	g->reg3 = (m >> 3) & 7;
	if (!gs_op_ok(is0f, op, opsize16, (g->rex >> 3) & 1, g->reg3, &nimm, &byteop, &gpr, &kind, &no_rax))
		return 0;
	g->byteop = (u8)byteop;
	g->kind = (u8)kind;
	g->no_rax = (u8)no_rax;
	if (mod == 3)
		return 0; /* レジスタだけ (%gs は効かない) */
	int rexb = g->rex & 1, rexx = (g->rex >> 1) & 1;
	if (rm == 4) {
		if (i >= n)
			return 0;
		u8 sib = p[i++];
		int sb = sib & 7, si = (sib >> 3) & 7;
		g->scale = sib >> 6;
		if (si != 4 || rexx)
			g->index = (int8_t)(si | rexx << 3);
		if (sb == 5 && mod == 0) {
			if (i + 4 > n)
				return 0;
			memcpy(&g->disp, p + i, 4);
			i += 4;
		} else {
			g->base = (int8_t)(sb | rexb << 3);
		}
	} else if (rm == 5 && mod == 0) {
		return 0; /* RIP 相対 */
	} else {
		g->base = (int8_t)(rm | rexb << 3);
	}
	if (mod == 1) {
		if (i >= n)
			return 0;
		g->disp = (int8_t)p[i++];
	} else if (mod == 2) {
		if (i + 4 > n)
			return 0;
		memcpy(&g->disp, p + i, 4);
		i += 4;
	}
	if (g->base == 4)
		return 0; /* rsp を土台にする (トランポリンが rsp を動かす) */
	/* 汎用レジスタの rsp (REX があれば 8 ビットでも spl) を読み書きする命令も、rsp を動かした後では値が違う。
	 * mov %rsp,%gs:m (ART が一番上の quick frame を Thread に書く) だけは、下げる前の rsp を作って書く */
	if (gpr && (g->reg3 | ((g->rex >> 2) & 1) << 3) == 4 && !(byteop && !g->rex)) {
		if (is0f || op != 0x89 || !((g->rex >> 3) & 1) || g->a32 || opsize16)
			return 0;
		g->kind = GS_K_RSP_STORE;
	}
	if (i + nimm > n || i + nimm > 15)
		return 0;
	/* call は元の場所を call トランポリン (5 バイト) にするので、5 バイトに足りない形は扱わない */
	if (g->kind == GS_K_CALL && i + nimm < 5)
		return 0;
	g->nimm = (u8)nimm;
	memcpy(g->imm, p + i, nimm);
	i += nimm;
	g->len = (u8)i;
	return (int)i;
}

static u8 *put32(u8 *q, int32_t v)
{
	memcpy(q, &v, 4);
	return q + 4;
}

/* 作業用のレジスタ: rax rcx rdx rbx rsi rdi のうち、命令が使わないもの (REX.B が要らず、SIB も RIP 相対にもならない)。
 * not は 2 つ目を選ぶときの 1 つ目 (無ければ -1) */
static int pick_scratch(const struct gs_insn *g, int not)
{
	static const int cand[] = {0, 1, 2, 3, 6, 7};
	int reg = g->reg3 | ((g->rex >> 2) & 1) << 3;
	for (unsigned k = 0; k < sizeof cand / sizeof cand[0]; k++) {
		int t = cand[k];
		if (t == reg || t == g->base || t == g->index || t == not || (t == 0 && g->no_rax))
			continue;
		if (g->byteop && !g->rex && g->reg3 >= 4 && t == g->reg3 - 4)
			continue; /* AH..BH は rax..rbx の一部 */
		return t;
	}
	return -1;
}

/* lea disp(%t,%x,1<<scale),%t (x が -1 なら index なし)。フラグを変えない */
static u8 *emit_lea(u8 *q, int t, int x, int scale, int32_t disp)
{
	if (x < 0 && disp == 0)
		return q;
	*q++ = (u8)(0x48 | (x >= 8 ? 2 : 0));
	*q++ = 0x8d;
	int mod = disp == 0 ? 0 : (disp >= -128 && disp <= 127 ? 1 : 2);
	*q++ = (u8)(mod << 6 | t << 3 | 4);
	*q++ = (u8)(scale << 6 | (x < 0 ? 4 : (x & 7)) << 3 | t);
	if (mod == 1)
		*q++ = (u8)(int8_t)disp;
	else if (mod == 2)
		q = put32(q, disp);
	return q;
}

/*
 * 0x67 の番地: lea disp(%b,%x,1<<scale),%d を 32 ビットで計算し、ゼロ拡張して d に入れる (b、x は無ければ -1)。
 * いつも SIB を使う。base が rbp / r13 で disp が 0 なら disp8 の 0 にする (mod 00 は base 無しになる)
 */
static u8 *emit_lea32(u8 *q, int d, int b, int x, int scale, int32_t disp)
{
	*q++ = 0x67;
	*q++ = (u8)(0x48 | (x >= 8 ? 2 : 0) | (b >= 8 ? 1 : 0));
	*q++ = 0x8d;
	int xi = x < 0 ? 4 : (x & 7);
	if (b < 0) {
		*q++ = (u8)(d << 3 | 4);                  /* mod 00, rm 100 (SIB) */
		*q++ = (u8)(scale << 6 | xi << 3 | 5);    /* base 無し + disp32 */
		return put32(q, disp);
	}
	int mod = disp == 0 && (b & 7) != 5 ? 0 : (disp >= -128 && disp <= 127 ? 1 : 2);
	*q++ = (u8)(mod << 6 | d << 3 | 4);
	*q++ = (u8)(scale << 6 | xi << 3 | (b & 7));
	if (mod == 1)
		*q++ = (u8)(int8_t)disp;
	else if (mod == 2)
		q = put32(q, disp);
	return q;
}

size_t gs_emit(u8 *out, const struct gs_insn *g, uint32_t slot)
{
	int t = pick_scratch(g, -1);
	if (t < 0)
		return 0;
	/* 0x67: もう 1 つ作業用のレジスタ (t2) に 32 ビットで計算した番地を置き、%gs のベースを足す。mov %rsp,%gs:m は
	 * t2 に下げる前の rsp を作る */
	int t2 = g->a32 || g->kind == GS_K_RSP_STORE ? pick_scratch(g, t) : -1;
	if ((g->a32 || g->kind == GS_K_RSP_STORE) && t2 < 0)
		return 0;
	int stk = g->kind == GS_K_CALL || g->kind == GS_K_JMP || g->kind == GS_K_PUSH;
	u8 *q = out;
	/* スタックを使う命令は rsp を下げない (call と push はもとより rsp の下に書く。jmp は関数の終わり) */
	if (!stk) {
		memcpy(q, "\x48\x8d\x64\x24\x80", 5); /* lea -128(%rsp),%rsp (red zone を飛ばす) */
		q += 5;
	}
	if (g->kind == GS_K_CALL)
		*q++ = (u8)(0x50 + t);            /* push %t (戻り番地の場所。下で ret を書く) */
	*q++ = (u8)(0x50 + t);                /* push %t */
	if (g->kind == GS_K_CALL) {
		*q++ = (u8)(0x48);                /* movabs $ret,%t */
		*q++ = (u8)(0xb8 + t);
		memcpy(q, &g->ret, 8);
		q += 8;
		memcpy(q, "\x48\x89\x44\x24\x08", 5); /* mov %t,8(%rsp) */
		q[2] = (u8)(0x44 | t << 3);
		q += 5;
	}
	if (g->a32) {
		*q++ = (u8)(0x50 + t2);           /* push %t2 */
		q = emit_lea32(q, t2, g->base, g->index, g->scale, g->disp);
	} else if (g->kind == GS_K_RSP_STORE) {
		*q++ = (u8)(0x50 + t2);           /* push %t2 */
		memcpy(q, "\x48\x8d\x84\x24", 4); /* lea 144(%rsp),%t2 (red zone の 128 と push 2 つの前の rsp) */
		q[2] = (u8)(0x84 | t2 << 3);
		q += 4;
		q = put32(q, 144);
	}
	*q++ = 0x65;                          /* mov %gs:slot,%t (Windows の %gs は TEB) */
	*q++ = 0x48;
	*q++ = 0x8b;
	*q++ = (u8)(0x04 | t << 3);
	*q++ = 0x25;
	q = put32(q, (int32_t)slot);
	if (g->a32) {
		q = emit_lea(q, t, t2, 0, 0);     /* lea (%t,%t2,1),%t */
	} else if (g->base >= 0 && g->index >= 0) {
		q = emit_lea(q, t, g->base, 0, 0);
		q = emit_lea(q, t, g->index, g->scale, g->disp);
	} else if (g->base >= 0) {
		q = emit_lea(q, t, g->base, 0, g->disp);
	} else {
		q = emit_lea(q, t, g->index, g->scale, g->disp);
	}
	if (stk) {
		/* %gs:m の値を t に読み、積んだ t と入れ替える (t は元に戻り、スタックの上に値) */
		*q++ = 0x48;
		*q++ = 0x8b;
		*q++ = (u8)(t << 3 | t);          /* mov (%t),%t */
		if (g->a32)
			*q++ = (u8)(0x58 + t2);       /* pop %t2 */
		*q++ = 0x48;
		*q++ = 0x87;
		*q++ = (u8)(0x04 | t << 3);
		*q++ = 0x24;                      /* xchg %t,(%rsp) */
		if (g->kind != GS_K_PUSH)
			*q++ = 0xc3;                  /* ret: 呼び先 / 飛び先へ (call なら、その上に積んだ戻り番地) */
		return (size_t)(q - out);
	}
	/* 元の命令を %gs なしで (%t) に */
	memcpy(q, g->pfx, g->npfx);
	q += g->npfx;
	int reg = g->reg3;
	u8 rex = g->rex & 0x0c;               /* W と R だけ (REX があることは保つ: SPL..DIL) */
	if (g->kind == GS_K_RSP_STORE) {
		reg = t2;                         /* mov %t2,(%t) */
		rex = 0x08;
	}
	if (g->rex)
		*q++ = (u8)(0x40 | rex);
	memcpy(q, g->op, g->nop);
	q += g->nop;
	*q++ = (u8)(reg << 3 | t);           /* mod 00, rm = t */
	memcpy(q, g->imm, g->nimm);
	q += g->nimm;
	if (g->a32 || g->kind == GS_K_RSP_STORE)
		*q++ = (u8)(0x58 + t2);           /* pop %t2 */
	*q++ = (u8)(0x58 + t);                /* pop %t */
	memcpy(q, "\x48\x8d\xa4\x24\x80\x00\x00\x00", 8); /* lea 128(%rsp),%rsp */
	q += 8;
	return (size_t)(q - out);
}

int gs_reloc(u8 *out, uint64_t out_addr, const u8 *p, int len, int flags, uint64_t addr, uint32_t slot)
{
	struct gs_insn g;
	int gl = gs_decode(p, (size_t)len, &g);
	if (gl == len) {
		if (g.kind == GS_K_CALL || g.kind == GS_K_JMP)
			return -1; /* ret で飛ぶ形は、ほかのトランポリンの途中には置けない */
		size_t k = gs_emit(out, &g, slot);
		return k ? (int)k : -1;
	}
	if (gl >= 0)
		return -1; /* %gs の命令で書き換えられない形 */
	if ((flags & 2 /* X86_F_MOVABLE */) || (len == 1 && (p[0] == 0xc3 || p[0] == 0xcc)) || (len == 3 && p[0] == 0xc2)) {
		memcpy(out, p, (size_t)len); /* ret と int3 も番地に依らない */
		return len;
	}
	if (!(flags & (4 | 8))) /* X86_F_REL8 | X86_F_REL32 */
		return -1;
	int i = 0;
	while (i < len && (p[i] == 0x2e || p[i] == 0x3e || p[i] == 0xf2)) /* 分岐の予測のヒント、BND */
		i++;
	int64_t rel = (flags & 4) ? (int8_t)p[len - 1] : (int64_t)(int32_t)(p[len - 4] | p[len - 3] << 8 | p[len - 2] << 16 |
										 (uint32_t)p[len - 1] << 24);
	uint64_t target = addr + (uint64_t)len + (uint64_t)rel;
	u8 *q = out;
	if (p[i] == 0xeb || p[i] == 0xe9) {
		*q++ = 0xe9;
	} else if (p[i] == 0xe8) {
		*q++ = 0xe8;
	} else if (p[i] >= 0x70 && p[i] <= 0x7f) {
		*q++ = 0x0f;
		*q++ = (u8)(0x80 + (p[i] & 0x0f));
	} else if (p[i] == 0x0f && i + 1 < len && p[i + 1] >= 0x80 && p[i + 1] <= 0x8f) {
		*q++ = 0x0f;
		*q++ = p[i + 1];
	} else {
		return -1; /* loop、jrcxz など */
	}
	int64_t nrel = (int64_t)target - (int64_t)(out_addr + (uint64_t)(q - out) + 4);
	if (nrel != (int32_t)nrel)
		return -1;
	q = put32(q, (int32_t)nrel);
	return (int)(q - out);
}
