/*
 * シグナルを受けても ymm の上位 128 ビットが保たれるか。Linux はシグナルの枠に xsave の全体を積み、sigreturn で
 * 戻す。保たれないと、AVX でコピーしている途中 (Go の memmove は 256 バイトを超えると AVX を使う) に
 * SIGURG などで割り込まれたとき、コピーした先が壊れる。
 * 1つのスレッドが ymm0〜ymm7 に値を入れて回り続け、別のスレッドが SIGUSR1 を送り続ける (ハンドラは何もしない)。
 * gcc -O2 -mavx2 -pthread -o avxsig avxsig.c
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static volatile long handled;

static void on_usr1(int s)
{
	(void)s;
	handled++;
}

/* ymm0〜ymm7 に in を入れ、spin 回まわってから out に書き出す (途中でシグナルが来る) */
static void hold(const unsigned char in[8][32], unsigned char out[8][32], long spin)
{
	__asm__ volatile(
		"vmovdqu 0(%0), %%ymm0\n\t"
		"vmovdqu 32(%0), %%ymm1\n\t"
		"vmovdqu 64(%0), %%ymm2\n\t"
		"vmovdqu 96(%0), %%ymm3\n\t"
		"vmovdqu 128(%0), %%ymm4\n\t"
		"vmovdqu 160(%0), %%ymm5\n\t"
		"vmovdqu 192(%0), %%ymm6\n\t"
		"vmovdqu 224(%0), %%ymm7\n\t"
		"1: pause\n\t"
		"dec %2\n\t"
		"jnz 1b\n\t"
		"vmovdqu %%ymm0, 0(%1)\n\t"
		"vmovdqu %%ymm1, 32(%1)\n\t"
		"vmovdqu %%ymm2, 64(%1)\n\t"
		"vmovdqu %%ymm3, 96(%1)\n\t"
		"vmovdqu %%ymm4, 128(%1)\n\t"
		"vmovdqu %%ymm5, 160(%1)\n\t"
		"vmovdqu %%ymm6, 192(%1)\n\t"
		"vmovdqu %%ymm7, 224(%1)\n\t"
		"vzeroupper\n\t"
		: "+r"(in), "+r"(out), "+r"(spin)
		:
		: "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
}

static pthread_t worker;
static long rounds, bad_rounds;

static void *work(void *a)
{
	(void)a;
	unsigned char in[8][32], out[8][32];
	for (long r = 0; !stop; r++) {
		for (int i = 0; i < 8; i++)
			for (int j = 0; j < 32; j++)
				in[i][j] = (unsigned char)(r * 7 + i * 31 + j + 1);
		memset(out, 0, sizeof out);
		hold(in, out, 200000);
		rounds++;
		if (memcmp(in, out, sizeof in))
			bad_rounds++;
	}
	return NULL;
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_usr1;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	pthread_create(&worker, NULL, work, NULL);
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		pthread_kill(worker, SIGUSR1);
		usleep(500);
		clock_gettime(CLOCK_MONOTONIC, &t);
	} while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 3000);
	stop = 1;
	pthread_join(worker, NULL);
	printf("%s ymm の値がシグナルの前後で保たれる (%ld 回中 %ld 回壊れた、シグナル %ld 回)\n",
	       bad_rounds ? "FAIL" : "ok  ", rounds, bad_rounds, handled);
	return bad_rounds != 0;
}
