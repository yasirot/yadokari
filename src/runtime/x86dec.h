#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;

/* x86_insn_decode が返す命令の性質 */
#define X86_F_SYSCALL 1   /* syscall 命令 (0F 05) */
#define X86_F_MOVABLE 2   /* 別の番地にコピーしても同じ意味になる (分岐でも RIP 相対でも VEX/EVEX/XOP でもない) */
#define X86_F_REL8 4      /* 相対分岐 (jmp/jcc/loop/call)。末尾 1 バイトが変位 */
#define X86_F_REL32 8     /* 相対分岐。末尾 4 バイトが変位 */

/*
 * p から始まる x86-64 命令の長さを返す。読める範囲は n バイト。
 * 無効な命令や範囲外にはみ出す場合は -1。*flags に X86_F_* を入れる。
 */
int x86_insn_decode(const u8 *p, size_t n, int *flags);
/* m32 が 1 なら 32 ビットのモード (互換モードの i386 のコード) の命令として読む */
int x86_insn_decode_mode(const u8 *p, size_t n, int *flags, int m32);

/* 長さだけ。syscall 命令 (0F 05) なら *is_syscall を 1 にする */
int x86_insn_len(const u8 *p, size_t n, int *is_syscall);

/*
 * p[0..n) を先頭から順にデコードし (線形スイープ)、命令ごとに cb を呼ぶ。flags は X86_F_*。
 * base は p[0] の仮想アドレス。デコードできないバイトは len=-1 で知らせて 1 バイト進む。
 * 関数間のゼロ埋め (00 が2つ以上続く所) は命令として扱わずに飛ばす。
 */
typedef void (*x86_sweep_cb)(uint64_t addr, int len, int flags, void *ctx);
void x86_sweep(const u8 *p, size_t n, uint64_t base, x86_sweep_cb cb, void *ctx);
void x86_sweep_mode(const u8 *p, size_t n, uint64_t base, x86_sweep_cb cb, void *ctx, int m32);
