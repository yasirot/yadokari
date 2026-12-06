/*
 * %gs を付けた命令の書き換え (gsseg.c)。Windows に依らない部分 (デコード、トランポリンの命令列、移す命令のコピー)。
 * Linux のプログラムが arch_prctl(ARCH_SET_GS) で決めた %gs のベースは、Windows では使えない (%gs は TEB)。
 * そこで %gs の命令をトランポリンへの jmp にし、トランポリンの中で TEB の枠にある値を足した番地を普通の
 * メモリとして読み書きする (internal/gs.md)
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;

/* 書き換えられる %gs の命令 */
struct gs_insn {
	u8 len;           /* 元の長さ */
	u8 npfx, pfx[4];  /* 0x65 以外のレガシープレフィックス (元の順) */
	u8 rex;           /* REX (無ければ 0) */
	u8 nop, op[3];    /* オペコード (0F を含む) */
	u8 reg3;          /* ModRM.reg の 3 ビット */
	int8_t base;      /* 0..15。無ければ -1 */
	int8_t index;     /* 0..15。無ければ -1 */
	u8 scale;         /* 0..3 */
	int32_t disp;
	u8 nimm, imm[4];
	u8 byteop;        /* 8 ビットのレジスタの命令 (88、8A)。REX が無いと reg の 4..7 は AH..BH */
	u8 a32;           /* 0x67 (番地を 32 ビットで計算してゼロ拡張し、%gs のベースを足す。Android の ART の %gs:(%eax)) */
	u8 kind;          /* GS_K_*: スタックを使う命令は組み立て方が違う */
	u8 no_rax;        /* rax を暗に使う (cmpxchg)。作業用のレジスタにしない */
	uint64_t ret;     /* CALL: 積む戻り番地 (元の命令の次。gs_emit の前に呼ぶ側が入れる) */
};

/*
 * スタックを使う命令 (Android の ART の AOT のコードが Thread の entrypoint を呼ぶ call *%gs:N など)。トランポリンは
 * 作業用のレジスタを積み、%gs:m の値を読んで xchg で積んだ値と入れ替え、ret で飛ぶ。CALL はその前に、元の命令の次の番地
 * (ret) を戻り番地として積む (ART は戻り番地から stack map と ArtMethod を引くので、元の call と同じ番地でなければ
 * ならない)。JMP は積まずに飛ぶ。PUSH は値を積んだまま戻る。RSP_STORE は mov %rsp,%gs:m で、下げる前の rsp を書く
 */
enum { GS_K_PLAIN, GS_K_CALL, GS_K_JMP, GS_K_PUSH, GS_K_RSP_STORE };

/*
 * p の命令を調べる。書き換えられる %gs の命令なら長さ (g に中身)、%gs の命令だが書き換えられない形なら 0、
 * %gs の命令でなければ -1。書き換えられるのは libxul の RLBox (wasm2c の segue) が出す読み書き:
 * mov 系 (88 89 8A 8B C6 C7 63、0F B6 B7 BE BF)、SSE の読み書き (0F 10 11 6E 6F 7E 7F D6)、setcc (0F 90..9F) と、
 * Android の ART の Thread の読み書き: 算術と比べ (00..3B の r/m の形、80 81 83、84..87、F6 F7 の test / not / neg、
 * FE FF の inc / dec)、cmpxchg と xadd (0F B0 B1 C0 C1)、call / jmp / push *%gs:m (FF /2 /4 /6)、mov %rsp,%gs:m。
 * RIP 相対と rsp を土台にするもの、0x65 以外のセグメントは扱わない。0x67 (32 ビットの番地) は扱う
 */
int gs_decode(const u8 *p, size_t n, struct gs_insn *g);

/*
 * Android の ART の oat ファイル (.eh_frame が無い) の .text から、%gs の命令を探す範囲を作る。番地の [lo, hi) の組を
 * lo の順に *out (malloc) に入れ、組の数を返す。見つからないか、つじつまが合わなければ 0。
 *  - メソッド: コードは 16 バイトに揃い、すぐ前に 4 バイトのヘッダ (OatQuickMethodHeader: 0x40000000 | CodeInfo への
 *    距離) がある。CodeInfo (.rodata の中) の頭に code_size。線形スイープはヘッダを命令として読み、メソッドの最初の
 *    命令を飲み込んだり、ヘッダを %gs の命令として書き換えたりする
 *  - 1 つ目の oat の先頭の ART のトランポリン (jmp *%gs:N)。間の 0xff の詰め物で線形スイープがずれて読み落とす
 * text は .text の中身 (番地 taddr、tsz バイト)、ro は .rodata (番地 raddr、rsz バイト)
 */
size_t gs_oat_methods(const u8 *text, uint64_t taddr, size_t tsz, const u8 *ro, uint64_t raddr, size_t rsz,
		      uint64_t **out);

/* oat のコードで書き換える形か。ART のコード生成は %gs を必ず %gs:disp32 (土台も index も無い) で使うので、それ以外は
 * メソッドの終わりの定数の領域 (double や switch の表) のデータとみなす */
int gs_oat_form_ok(const struct gs_insn *g);

/* トランポリンの中の 1 命令分の長さの上限 */
#define GS_EMIT_MAX 64

/*
 * g と同じことを %gs を使わずにする命令列を out に書き、長さを返す。slot は TEB の中の %gs のベースの枠の位置
 * (Windows の %gs:slot)。red zone を飛ばして作業用のレジスタを積み、lea で番地を作る (フラグを変えない)
 */
size_t gs_emit(u8 *out, const struct gs_insn *g, uint32_t slot);

/*
 * jmp の下に隠れる命令 (p、len、x86_insn_decode の flags、元の番地 addr) を、トランポリンの out_addr に移す命令列を
 * out に書き、長さを返す。%gs の命令は gs_emit、相対分岐は rel32 に直す。移せなければ -1
 */
int gs_reloc(u8 *out, uint64_t out_addr, const u8 *p, int len, int flags, uint64_t addr, uint32_t slot);

/*
 * jmp rel32 (5 バイト) の 3 バイト目以降に重なる命令の先頭に置くバイト。64 ビットで必ず #UD になるもの
 * (pop ss と push es)。ほかから命令の先頭へ飛んできたら #UD になり、VEH がトランポリンへ送る
 */
#define GS_PUN_HI 0x17 /* jmp の 5 バイト目 (rel32 の 24..31 ビット) */
#define GS_PUN_B2 0x06 /* jmp の 4 バイト目 (rel32 の 16..23 ビット) */
