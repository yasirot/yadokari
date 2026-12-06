/*
 * 実験: Windows の例外配送は、rsp の下 128 バイト (SysV の red zone) を壊すか。
 *
 * Linux x86-64 の葉関数は rsp より下の 128 バイトに一時データを置くことがある。
 * Linux カーネルはシグナル配送時にこの領域を避けるが、Windows (MS ABI に red zone は無い) は
 * 例外配送時に rsp のすぐ下へ CONTEXT などを書き込むかもしれない。
 * int3 で syscall を受ける方式や、FS base を例外で遅延復元する方式がこれに当たる。
 *
 * rsp-128 .. rsp-8 に既知の値を書き、int3 を VEH で受けて戻ったあと値が残っているかを見る。
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT) {
		ep->ContextRecord->Rip += 1;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/* red zone に 16 個の値を書き、int3 を踏み、読み戻して out[] に入れる */
static void probe(uint64_t *out)
{
	__asm__ volatile(
		"mov $16, %%ecx\n"
		"1: lea (%%rcx,%%rcx,2), %%rax\n"      /* 値 = i*3 + 0x1000 を rsp - 8*i に */
		"add $0x1000, %%rax\n"
		"neg %%rcx\n"
		"mov %%rax, (%%rsp,%%rcx,8)\n"
		"neg %%rcx\n"
		"dec %%ecx\n"
		"jnz 1b\n"
		"int3\n"
		"mov $1, %%ecx\n"
		"2: mov %%rcx, %%rax\n"
		"neg %%rax\n"
		"mov (%%rsp,%%rax,8), %%rdx\n"           /* rsp - 8*i */
		"mov %%rdx, -8(%[o],%%rcx,8)\n"
		"inc %%ecx\n"
		"cmp $17, %%ecx\n"
		"jne 2b\n"
		: : [o] "r"(out) : "rax", "rcx", "rdx", "memory");
}

int main(void)
{
	uint64_t out[16] = {0};
	AddVectoredExceptionHandler(1, veh);
	probe(out);
	int bad = 0;
	for (int i = 1; i <= 16; i++) {
		uint64_t expect = (uint64_t)i * 3 + 0x1000;
		int ok = out[i - 1] == expect;
		bad += !ok;
		printf("  rsp-%3d: %s (0x%llx)\n", i * 8, ok ? "残っている" : "壊れた",
		       (unsigned long long)out[i - 1]);
	}
	printf("\n結論: Windows の例外配送は red zone を%s\n", bad ? "壊す" : "壊さない");
	return 0;
}
