/*
 * ydkrun 用のテストプログラム (Linux 向け、gcc -static でビルドして rootfs に入れる)。
 *
 * 1. syscall の前後でレジスタが保たれるか。Linux の syscall は rax/rcx/r11 以外を壊さない。
 *    速い経路 (mov $NR,%eax; syscall) と int3 経路 (mov %r..,%eax; syscall) の両方で確かめる
 * 2. 1回あたりの時間。getppid を繰り返し呼ぶ
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <immintrin.h>

#define NR_getppid 110

/* 速い経路になる形: 直前が mov $imm32,%eax */
static inline long sys_fast(void)
{
	long r;
	__asm__ volatile("mov $110, %%eax\n\tsyscall" : "=a"(r) : : "rcx", "r11", "memory");
	return r;
}

/* int3 経路になる形: 番号をレジスタから入れる */
static inline long sys_slow(long nr)
{
	long r;
	__asm__ volatile("mov %k1, %%eax\n\tsyscall" : "=a"(r) : "r"(nr) : "rcx", "r11", "memory");
	return r;
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* 汎用レジスタと ymm0-15 に既知の値を入れて syscall し、戻ったあとに比べる */
static int check_regs(int fast)
{
	uint64_t in[7] = {0x1111111111111111, 0x2222222222222222, 0x3333333333333333,
			  0x4444444444444444, 0x5555555555555555, 0x6666666666666666,
			  0x7777777777777777};
	uint64_t out[7];
	int nr = NR_getppid;
	__attribute__((aligned(32))) uint64_t yin[16][4], yout[16][4];
	for (int i = 0; i < 16; i++)
		for (int j = 0; j < 4; j++)
			yin[i][j] = 0x0101010101010101ull * (i * 4 + j + 1);
	memset(yout, 0, sizeof yout);

#define LOADY(n) "vmovdqa " #n "*32(%[yi]), %%ymm" #n "\n\t"
#define SAVEY(n) "vmovdqa %%ymm" #n ", " #n "*32(%[yo])\n\t"
	__asm__ volatile(
		LOADY(0) LOADY(1) LOADY(2) LOADY(3) LOADY(4) LOADY(5) LOADY(6) LOADY(7)
		LOADY(8) LOADY(9) LOADY(10) LOADY(11) LOADY(12) LOADY(13) LOADY(14) LOADY(15)
		"mov 0(%[in]), %%rdi\n\t"
		"mov 8(%[in]), %%rsi\n\t"
		"mov 16(%[in]), %%rdx\n\t"
		"mov 24(%[in]), %%r10\n\t"
		"mov 32(%[in]), %%r8\n\t"
		"mov 40(%[in]), %%r9\n\t"
		"mov 48(%[in]), %%rbx\n\t"
		"cmpl $0, %[fast]\n\t"
		"je 1f\n\t"
		"mov $110, %%eax\n\t"
		"syscall\n\t"
		"jmp 2f\n\t"
		"1: mov %[nr], %%eax\n\t"
		"syscall\n\t"
		"2: mov %%rdi, 0(%[out])\n\t"
		"mov %%rsi, 8(%[out])\n\t"
		"mov %%rdx, 16(%[out])\n\t"
		"mov %%r10, 24(%[out])\n\t"
		"mov %%r8, 32(%[out])\n\t"
		"mov %%r9, 40(%[out])\n\t"
		"mov %%rbx, 48(%[out])\n\t"
		SAVEY(0) SAVEY(1) SAVEY(2) SAVEY(3) SAVEY(4) SAVEY(5) SAVEY(6) SAVEY(7)
		SAVEY(8) SAVEY(9) SAVEY(10) SAVEY(11) SAVEY(12) SAVEY(13) SAVEY(14) SAVEY(15)
		"vzeroupper\n\t"
		: /* 入力のレジスタは rax-r11/rbx 以外 (r12-r15) に割り当てられ、syscall では壊れない */
		: [in] "r"(in), [out] "r"(out), [yi] "r"(yin), [yo] "r"(yout), [fast] "m"(fast),
		  [nr] "m"(nr)
		: "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory",
		  "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9",
		  "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
	int bad = 0;
	const char *names[] = {"rdi", "rsi", "rdx", "r10", "r8", "r9", "rbx"};
	for (int i = 0; i < 7; i++)
		if (out[i] != in[i]) {
			printf("  %s が壊れた: %016llx\n", names[i], (unsigned long long)out[i]);
			bad++;
		}
	for (int i = 0; i < 16; i++)
		if (memcmp(yin[i], yout[i], 32)) {
			printf("  ymm%d が壊れた\n", i);
			bad++;
		}
	return bad;
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 200000;
	int bad = check_regs(1) + check_regs(0);
	printf("レジスタの保存: %s\n", bad ? "失敗" : "OK (rdi rsi rdx r10 r8 r9 rbx ymm0-15)");

	long pp = sys_fast();
	if (sys_slow(NR_getppid) != pp)
		printf("getppid の結果が経路で違う\n");

	for (int round = 0; round < 2; round++) {
		double t0 = now();
		for (int i = 0; i < n; i++)
			sys_fast();
		double t1 = now();
		for (int i = 0; i < n; i++)
			sys_slow(NR_getppid);
		double t2 = now();
		printf("getppid x%d: 速い経路 %.0f ns/回、int3 経路 %.0f ns/回\n", n,
		       (t1 - t0) * 1e9 / n, (t2 - t1) * 1e9 / n);
	}
	return bad ? 1 : 0;
}
