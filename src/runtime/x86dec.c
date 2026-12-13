/*
 * x86-64 の命令長デコーダ。
 *
 * 命令の意味は解釈せず、長さと「syscall 命令かどうか」だけを求める。ロード時に実行可能
 * セクションを先頭から順にたどり (線形スイープ)、命令境界にある syscall を見つけるのに使う。
 * 対応: レガシープレフィックス、REX、1バイト/0F/0F38/0F3A マップ、VEX、EVEX、XOP、3DNow!、
 * ModRM/SIB/変位、即値 (66/REX.W/67 による大きさの変化を含む)。
 * 正しさは tests/x86dec/x86dec-check.py で objdump の命令境界と突き合わせて確かめる。
 */
#include "x86dec.h"

/* 0F マップで ModRM を持たないもの */
static int map0f_no_modrm(u8 op)
{
	switch (op) {
	case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0b: case 0x0e:
	case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x37:
	case 0x77: case 0xa0: case 0xa1: case 0xa2: case 0xa8: case 0xa9: case 0xaa:
		return 1;
	}
	if (op >= 0xc8 && op <= 0xcf) /* bswap */
		return 1;
	if (op >= 0x80 && op <= 0x8f) /* jcc rel32 */
		return 1;
	return 0;
}

/* 0F マップ (VEX/EVEX の map 1 も同じ) で imm8 を持つもの */
static int map0f_imm8(u8 op)
{
	return (op >= 0x70 && op <= 0x73) || op == 0xc2 || op == 0xc4 || op == 0xc5 || op == 0xc6;
}

int x86_insn_len(const u8 *p, size_t n, int *is_syscall)
{
	int f;
	int len = x86_insn_decode(p, n, &f);
	*is_syscall = (f & X86_F_SYSCALL) != 0;
	return len;
}

int x86_insn_decode(const u8 *p, size_t n, int *flags)
{
	return x86_insn_decode_mode(p, n, flags, 0);
}

/*
 * m32 が 1 なら 32 ビットのモード (i386 のプログラムを動かす互換モード)。64 ビットとの違い: 40〜4F は inc / dec
 * (REX でない)、06 07 0E 16 17 1E 1F 27 2F 37 3F 60 61 82 9A CE D4 D5 D6 EA は使える、C4 / C5 / 62 は次のバイトの
 * mod が 11 のときだけ VEX / EVEX (ほかは les / lds / bound)、modrm の mod=00 rm=101 は絶対番地 (RIP 相対でない)、
 * 67 は 16 ビットの番地 (SIB なし、変位は 16 ビット)、A0〜A3 の番地は 4 バイト (67 なら 2)
 */
int x86_insn_decode_mode(const u8 *p, size_t n, int *flags, int m32)
{
	size_t i = 0;
	int opsize16 = 0, adsize32 = 0, rexw = 0, modrm = 0, imm = 0;
	int f6f7 = 0; /* F6/F7: ModRM.reg が 0/1 (test) のときだけ即値がある */
	int ffgrp = 0; /* 1 は FF (ModRM.reg が 2..5 なら間接の call / jmp、7 は未定義)、2 は FE (2..7 は未定義) */
	int fl = X86_F_MOVABLE;
	*flags = 0;

	for (;; i++) {
		if (i >= n || i >= 14)
			return -1;
		u8 b = p[i];
		if (b == 0x66)
			opsize16 = 1;
		else if (b == 0x67)
			adsize32 = 1;
		else if (b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 ||
			 b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65)
			;
		else
			break;
	}
	if (!m32 && (p[i] & 0xf0) == 0x40) {
		rexw = (p[i] >> 3) & 1;
		if (++i >= n)
			return -1;
	}
	u8 op = p[i++];
	int z = rexw ? 4 : (opsize16 ? 2 : 4); /* 16/32 ビットの即値 */
	/* 32 ビット: 67 は 16 ビットの番地 */
	int ad16 = m32 && adsize32;

	if (m32) {
		/* C4 / C5 / 62 は次のバイトの mod が 11 のときだけ VEX / EVEX */
		if ((op == 0xc4 || op == 0xc5 || op == 0x62) && (i >= n || (p[i] & 0xc0) != 0xc0)) {
			modrm = 1;
			if (op == 0x62)
				fl = 0; /* bound */
			goto do_modrm;
		}
		if (op >= 0x40 && op <= 0x4f)
			goto done; /* inc / dec */
		switch (op) {
		case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f:
		case 0x27: case 0x2f: case 0x37: case 0x3f: case 0x60: case 0x61:
			goto done;
		case 0x82: modrm = 1; imm = 1; goto do_modrm;
		case 0x9a: case 0xea: imm = opsize16 ? 4 : 6; fl = 0; goto do_modrm; /* 遠い call / jmp */
		case 0xce: fl = 0; goto done; /* into */
		case 0xd4: case 0xd5: imm = 1; goto do_modrm; /* aam / aad */
		case 0xd6: goto done; /* salc */
		case 0xa0: case 0xa1: case 0xa2: case 0xa3: imm = ad16 ? 2 : 4; goto do_modrm;
		}
	}

	if (op == 0xc4 || op == 0xc5 || op == 0x62 || (op == 0x8f && i < n && ((p[i] >> 3) & 7) != 0))
		fl = 0; /* VEX / EVEX / XOP: RIP 相対かどうかを見ないのでコピーしない */
	if (op == 0xc4 || op == 0xc5) { /* VEX */
		int map = 1;
		if (op == 0xc4) {
			if (i + 2 > n)
				return -1;
			map = p[i] & 0x1f;
			i += 2;
		} else {
			i += 1;
		}
		if (i >= n)
			return -1;
		u8 vop = p[i++];
		if (map == 1 && vop == 0x77) /* vzeroupper / vzeroall */
			goto done;
		modrm = 1;
		if (map == 3 || (map == 1 && map0f_imm8(vop)))
			imm = 1;
		goto do_modrm;
	}
	if (op == 0x62) { /* EVEX */
		if (i + 4 > n)
			return -1;
		int map = p[i] & 0x07;
		u8 eop = p[i + 3];
		i += 4;
		modrm = 1;
		if (map == 3 || (map == 1 && map0f_imm8(eop)))
			imm = 1;
		goto do_modrm;
	}
	if (op == 0x8f && i < n && ((p[i] >> 3) & 7) != 0) { /* XOP (AMD) */
		if (i + 3 > n)
			return -1;
		int map = p[i] & 0x1f;
		i += 3;
		modrm = 1;
		if (map == 8)
			imm = 1;
		else if (map == 0xa)
			imm = 4;
		goto do_modrm;
	}

	if (op == 0x0f) {
		if (i >= n)
			return -1;
		u8 op2 = p[i++];
		if (op2 == 0x38) {
			if (i++ >= n)
				return -1;
			modrm = 1;
		} else if (op2 == 0x3a) {
			if (i++ >= n)
				return -1;
			modrm = 1;
			imm = 1;
		} else if (op2 == 0x0f) { /* 3DNow! */
			modrm = 1;
			imm = 1;
		} else if (op2 >= 0x80 && op2 <= 0x8f) {
			imm = 4;
			fl = opsize16 ? 0 : X86_F_REL32;
		} else if (map0f_no_modrm(op2)) {
			if (op2 == 0x05)
				fl = X86_F_SYSCALL;
			else if (op2 == 0x07 || op2 == 0x0b || op2 == 0x34 || op2 == 0x35)
				fl = 0; /* sysret, ud2, sysenter, sysexit */
		} else {
			if (op2 == 0x01)
				fl = 0; /* システム命令の群 */
			modrm = 1;
			if (map0f_imm8(op2) || op2 == 0xa4 || op2 == 0xac || op2 == 0xba)
				imm = 1;
		}
		goto do_modrm;
	}

	/* 1バイトマップ */
	if (op < 0x40) {
		u8 lo = op & 7;
		if (lo >= 6) /* 06/07/0E/16/17/1E/1F/27/2F/37/3F: 64ビットでは無効 (プレフィックスは上で処理済み) */
			return -1;
		if (lo <= 3)
			modrm = 1;
		else if (lo == 4)
			imm = 1;
		else
			imm = z;
		goto do_modrm;
	}
	if (op >= 0x50 && op <= 0x5f)
		goto done;
	if (op >= 0x70 && op <= 0x7f) {
		imm = 1;
		fl = X86_F_REL8;
		goto do_modrm;
	}
	if (op >= 0x84 && op <= 0x8f) {
		modrm = 1;
		goto do_modrm;
	}
	if ((op >= 0x90 && op <= 0x99) || (op >= 0x9b && op <= 0x9f))
		goto done;
	if (op >= 0xb0 && op <= 0xb7) {
		imm = 1;
		goto do_modrm;
	}
	if (op >= 0xb8 && op <= 0xbf) {
		imm = rexw ? 8 : (opsize16 ? 2 : 4);
		goto do_modrm;
	}
	if (op >= 0xd8 && op <= 0xdf) { /* x87 */
		modrm = 1;
		goto do_modrm;
	}
	switch (op) {
	case 0x63: modrm = 1; break;
	case 0x68: imm = z; break;
	case 0x69: modrm = 1; imm = z; break;
	case 0x6a: imm = 1; break;
	case 0x6b: modrm = 1; imm = 1; break;
	case 0x6c: case 0x6d: case 0x6e: case 0x6f: break;
	case 0x80: case 0x83: modrm = 1; imm = 1; break;
	case 0x81: modrm = 1; imm = z; break;
	case 0xa0: case 0xa1: case 0xa2: case 0xa3: imm = adsize32 ? 4 : 8; break;
	case 0xa4: case 0xa5: case 0xa6: case 0xa7: break;
	case 0xa8: imm = 1; break;
	case 0xa9: imm = z; break;
	case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf: break;
	case 0xc0: case 0xc1: modrm = 1; imm = 1; break;
	case 0xc2: imm = 2; fl = 0; break;
	case 0xc3: fl = 0; break;
	case 0xc6: modrm = 1; imm = 1; break;
	case 0xc7: modrm = 1; imm = z; break;
	case 0xc8: imm = 3; break;
	case 0xc9: break;
	case 0xca: imm = 2; fl = 0; break;
	case 0xcb: case 0xcc: fl = 0; break;
	case 0xcd: imm = 1; fl = 0; break;
	case 0xcf: fl = 0; break;
	case 0xd0: case 0xd1: case 0xd2: case 0xd3: modrm = 1; break;
	case 0xd7: break;
	case 0xe0: case 0xe1: case 0xe2: case 0xe3: imm = 1; fl = X86_F_REL8; break;
	case 0xe4: case 0xe5: case 0xe6: case 0xe7: imm = 1; break;
	case 0xe8: case 0xe9: imm = 4; fl = opsize16 ? 0 : X86_F_REL32; break;
	case 0xeb: imm = 1; fl = X86_F_REL8; break;
	case 0xec: case 0xed: case 0xee: case 0xef: break;
	case 0xf1: case 0xf4: fl = 0; break;
	case 0xf5: break;
	case 0xf6: modrm = 1; f6f7 = 1; break;
	case 0xf7: modrm = 1; f6f7 = z; break;
	case 0xf8: case 0xf9: case 0xfa: case 0xfb: case 0xfc: case 0xfd: break;
	case 0xfe: modrm = 1; ffgrp = 2; break;
	case 0xff: modrm = 1; ffgrp = 1; break;
	default:
		return -1; /* 60/61/62以外の無効命令、82、9A、CE、D4-D6、EA など */
	}

do_modrm:
	if (modrm) {
		if (i >= n)
			return -1;
		u8 m = p[i++];
		int mod = m >> 6, rm = m & 7, reg = (m >> 3) & 7;
		if (f6f7 && reg < 2)
			imm = f6f7;
		/* FF /7 と FE /2〜/7 は未定義 (#UD)。ART のアセンブリの関数の間の 0xff の詰め物を ff ff の 2 バイトの命令と読まない */
		if ((ffgrp == 1 && reg == 7) || (ffgrp == 2 && reg >= 2))
			return -1;
		if (ffgrp == 1 && reg >= 2 && reg <= 5)
			fl = 0; /* 間接の call / jmp */
		if (ad16) {
			/* 16 ビットの番地: SIB なし。mod=00 rm=110 は disp16 */
			if (mod == 0 && rm == 6)
				i += 2;
			else if (mod == 1)
				i += 1;
			else if (mod == 2)
				i += 2;
			goto modrm_done;
		}
		if (mod == 0 && rm == 5 && !m32)
			fl &= ~X86_F_MOVABLE; /* RIP 相対 (32 ビットのモードでは絶対番地) */
		if (mod != 3) {
			if (rm == 4) {
				if (i >= n)
					return -1;
				u8 sib = p[i++];
				if ((sib & 7) == 5 && mod == 0)
					i += 4;
			}
			if (mod == 0 && rm == 5)
				i += 4;
			else if (mod == 1)
				i += 1;
			else if (mod == 2)
				i += 4;
		}
	}
modrm_done:
	i += imm;
done:
	if (i > n || i > 15)
		return -1;
	*flags = fl;
	return (int)i;
}

void x86_sweep(const u8 *p, size_t n, uint64_t base, x86_sweep_cb cb, void *ctx)
{
	x86_sweep_mode(p, n, base, cb, ctx, 0);
}

void x86_sweep_mode(const u8 *p, size_t n, uint64_t base, x86_sweep_cb cb, void *ctx, int m32)
{
	size_t i = 0;
	while (i < n) {
		/* 関数の間のゼロ埋めは飛ばす。00 00 (add %al,(%rax)) をコンパイラが出すことは
		 * まず無く、ゼロ埋めの長さが奇数だと次の関数の先頭で境界がずれてしまう */
		if (p[i] == 0 && i + 1 < n && p[i + 1] == 0) {
			while (i < n && p[i] == 0)
				i++;
			continue;
		}
		int fl;
		int len = x86_insn_decode_mode(p + i, n - i, &fl, m32);
		if (len < 0) {
			cb(base + i, -1, 0, ctx);
			i++;
			continue;
		}
		cb(base + i, len, fl, ctx);
		i += len;
	}
}
