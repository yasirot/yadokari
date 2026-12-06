// SPDX-License-Identifier: GPL-2.0
/*
 * tools/lkl/lib/jmp_buf.c の置き換え。lkl.dll に入るので、LKL と同じ GPL-2.0 にする (NOTICE.md)。
 *
 * mingw の setjmp/longjmp は、longjmp のときに SEH の巻き戻し (RtlUnwindEx) を行う。
 * カーネル (lkl.o) のコードには巻き戻し情報 (.pdata/.xdata) を残していないので、
 * カーネルのフレームをまたぐと STATUS_BAD_FUNCTION_TABLE で落ちる。
 * GCC 組み込みの __builtin_setjmp/__builtin_longjmp はレジスタとスタックを戻すだけで
 * 巻き戻しをしない。__builtin_longjmp の第2引数は 1 固定だが、カーネル側
 * (arch/lkl/kernel/threads.c) は 1 でしか呼ばない。
 */
#include <lkl_host.h>

void jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	if (!__builtin_setjmp((void **)jmpb->buf))
		f();
}

void jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	(void)val;
	__builtin_longjmp((void **)jmpb->buf, 1);
}
