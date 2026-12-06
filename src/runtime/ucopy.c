/*
 * Linux のプログラムのメモリ (ユーザーのメモリ) を読み書きする関数。Linux のカーネルの例外表と同じく、
 * 読み書きで例外 (アクセス違反) になったら VEH (trap.c) が戻り先を uc_fault に替え、-EFAULT を返させる。
 * syscall の引数の詰め替え (marshal.c) と変換 (sys.c) が使う。これまでは不正なポインタを読みに行って
 * ydkproc が SIGSEGV で死んでいた (Linux なら EFAULT)。
 *
 * 関数はスタックを使わない葉の asm にする (例外の時点で rsp が戻り先を指していれば ret で戻れる)。
 * rep movsb が使う rsi / rdi は Windows の呼び出し規約で保存するレジスタなので、r9 / r10 に退避し、
 * 例外の後も uc_fault が戻す。
 */
#include <windows.h>
#include "runtime.h"

__asm__(".text\n"
	".globl uc_begin\n"
	"uc_begin:\n"
	/* i64 uc_copy(void *dst, const void *src, u64 n): 0 か -EFAULT */
	".globl uc_copy\n"
	"uc_copy:\n"
	"	mov %rsi, %r9\n"
	"	mov %rdi, %r10\n"
	"	mov %rcx, %rdi\n"
	"	mov %rdx, %rsi\n"
	"	mov %r8, %rcx\n"
	"	rep movsb\n"
	"	mov %r9, %rsi\n"
	"	mov %r10, %rdi\n"
	"	xor %eax, %eax\n"
	"	ret\n"
	/* i64 uc_strnlen(const char *s, u64 max): 長さ (max なら NUL が無い) か -EFAULT */
	".globl uc_strnlen\n"
	"uc_strnlen:\n"
	"	mov %rsi, %r9\n"
	"	mov %rdi, %r10\n"
	"	xor %eax, %eax\n"
	"1:	cmp %rdx, %rax\n"
	"	jae 2f\n"
	"	cmpb $0, (%rcx,%rax)\n"
	"	je 2f\n"
	"	inc %rax\n"
	"	jmp 1b\n"
	"2:	ret\n"
	".globl uc_end\n"
	"uc_end:\n"
	/* 例外のときの戻り先 (rsp は呼び出し元への戻り先を指している) */
	".globl uc_fault\n"
	"uc_fault:\n"
	"	mov %r9, %rsi\n"
	"	mov %r10, %rdi\n"
	"	mov $-14, %rax\n"
	"	ret\n");

extern char uc_begin[], uc_end[];

int uc_fixup(struct _CONTEXT *c)
{
	if (c->Rip >= (u64)uc_begin && c->Rip < (u64)uc_end) {
		c->Rip = (u64)uc_fault;
		return 1;
	}
	return 0;
}
