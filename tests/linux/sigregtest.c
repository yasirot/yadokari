/*
 * 非同期のシグナルの前後でレジスタが戻るか: sigregtest [スレッド数 (16)] [秒 (8)]
 *
 * 各スレッドは 14 個の整数のレジスタと xmm0〜7 に決まった値を持って回り、メインのスレッドが tgkill で間を空けずに
 * シグナルを送り続ける。ハンドラ (sigaltstack の上) は呼び出し側保存のレジスタを壊す。ydkproc の監視スレッドが
 * rt_sigreturn の直後のスレッドを止めると、Windows の GetThreadContext が rsi と rdi に前の例外のときの値を返し、
 * それを書き戻していた (Go のプリエンプションでヒープが壊れた。runtime/signal.c の sig_async_restore)
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

void spin(uint64_t seed, uint64_t *out, long n);
__asm__(".text\n"
	".globl spin\n"
	"spin:\n"
	"	push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
	"	push %rsi\n"
	"	mov %rdx, %rbp\n"
	"	mov $1, %eax\n movq %rax, %xmm8\n punpcklqdq %xmm8, %xmm8\n"
	"	movq %rdi, %xmm0\n punpcklqdq %xmm0, %xmm0\n"
	"	movdqa %xmm0, %xmm1\n movdqa %xmm0, %xmm2\n movdqa %xmm0, %xmm3\n movdqa %xmm0, %xmm4\n"
	"	movdqa %xmm0, %xmm5\n movdqa %xmm0, %xmm6\n movdqa %xmm0, %xmm7\n"
	"	mov %rdi, %rax\n"
	"	lea 1(%rax), %rbx\n lea 2(%rax), %rcx\n lea 3(%rax), %rdx\n lea 4(%rax), %rsi\n lea 5(%rax), %rdi\n"
	"	lea 6(%rax), %r8\n lea 7(%rax), %r9\n lea 8(%rax), %r10\n lea 9(%rax), %r11\n"
	"	lea 10(%rax), %r12\n lea 11(%rax), %r13\n lea 12(%rax), %r14\n lea 13(%rax), %r15\n"
	"1:\n"
	"	inc %rax\n inc %rbx\n inc %rcx\n inc %rdx\n inc %rsi\n inc %rdi\n inc %r8\n"
	"	inc %r9\n inc %r10\n inc %r11\n inc %r12\n inc %r13\n inc %r14\n inc %r15\n"
	"	paddq %xmm8, %xmm0\n paddq %xmm8, %xmm1\n paddq %xmm8, %xmm2\n paddq %xmm8, %xmm3\n"
	"	paddq %xmm8, %xmm4\n paddq %xmm8, %xmm5\n paddq %xmm8, %xmm6\n paddq %xmm8, %xmm7\n"
	"	dec %rbp\n"
	"	jnz 1b\n"
	"	xchg %rbp, (%rsp)\n"
	"	mov %rax, 0(%rbp)\n mov %rbx, 8(%rbp)\n mov %rcx, 16(%rbp)\n mov %rdx, 24(%rbp)\n"
	"	mov %rsi, 32(%rbp)\n mov %rdi, 40(%rbp)\n mov %r8, 48(%rbp)\n mov %r9, 56(%rbp)\n"
	"	mov %r10, 64(%rbp)\n mov %r11, 72(%rbp)\n mov %r12, 80(%rbp)\n mov %r13, 88(%rbp)\n"
	"	mov %r14, 96(%rbp)\n mov %r15, 104(%rbp)\n"
	"	movdqu %xmm0, 112(%rbp)\n movdqu %xmm1, 128(%rbp)\n movdqu %xmm2, 144(%rbp)\n movdqu %xmm3, 160(%rbp)\n"
	"	movdqu %xmm4, 176(%rbp)\n movdqu %xmm5, 192(%rbp)\n movdqu %xmm6, 208(%rbp)\n movdqu %xmm7, 224(%rbp)\n"
	"	pop %rax\n"
	"	pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
	"	ret\n");

static const char *names[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
static atomic_int stop, ready;
static atomic_long bad, sigs, rounds;
static pid_t tids[64];

/*
 * ymm の上位 (AVX2 があるとき)。ymm_hold は ymm9〜12 の上位に v を持って n 回回り、上位を out[0..7] に返す。
 * zfill は上位が全部 0 (AVX が初期状態) のまま ymm0 で buf (64KB) を passes 回 0 で埋める (Go の memclr と同じ)。
 * ydkproc は AVX が初期状態のときも CONTEXT の領域 (前のゴミ) を積んで戻していて、ymm0 の上位にゴミが入った
 */
void ymm_hold(uint64_t v, long n, uint64_t *out);
void zfill(void *buf, long passes);
__asm__(".text\n"
	".globl ymm_hold\n"
	"ymm_hold:\n"
	"	vmovq %rdi, %xmm9\n vpbroadcastq %xmm9, %ymm9\n"
	"	vmovdqa %ymm9, %ymm10\n vmovdqa %ymm9, %ymm11\n vmovdqa %ymm9, %ymm12\n"
	"1:	dec %rsi\n"
	"	jnz 1b\n"
	"	vextracti128 $1, %ymm9, 0(%rdx)\n vextracti128 $1, %ymm10, 16(%rdx)\n"
	"	vextracti128 $1, %ymm11, 32(%rdx)\n vextracti128 $1, %ymm12, 48(%rdx)\n"
	"	vzeroupper\n"
	"	ret\n"
	".globl zfill\n"
	"zfill:\n"
	"	vzeroupper\n"
	"	vpxor %xmm0, %xmm0, %xmm0\n"
	"2:	mov %rdi, %rax\n"
	"	mov $2048, %ecx\n"
	"3:	vmovdqu %ymm0, (%rax)\n"
	"	add $32, %rax\n"
	"	dec %ecx\n"
	"	jnz 3b\n"
	"	dec %rsi\n"
	"	jnz 2b\n"
	"	vzeroupper\n"
	"	ret\n");
static int have_avx2;

static void handler(int s)
{
	(void)s;
	atomic_fetch_add(&sigs, 1);
	/* ymm の上位も汚す (戻すときに初期状態か割り込まれた値に戻らなければ崩れる) */
	if (have_avx2)
		__asm__ volatile("vpcmpeqd %%ymm0, %%ymm0, %%ymm0\n vpcmpeqd %%ymm9, %%ymm9, %%ymm9\n" : : : "xmm0", "xmm9");
	/* 呼び出し側保存のレジスタを壊す (rt_sigreturn で戻らなければ崩れる) */
	__asm__ volatile("mov $0x5151, %%rax\n mov $0x5252, %%rcx\n mov $0x5353, %%rdx\n mov $0x5454, %%rsi\n"
			 "mov $0x5555, %%rdi\n mov $0x5656, %%r8\n mov $0x5757, %%r9\n mov $0x5858, %%r10\n"
			 "mov $0x5959, %%r11\n pcmpeqd %%xmm0, %%xmm0\n pcmpeqd %%xmm1, %%xmm1\n pcmpeqd %%xmm2, %%xmm2\n"
			 "pcmpeqd %%xmm3, %%xmm3\n pcmpeqd %%xmm4, %%xmm4\n pcmpeqd %%xmm5, %%xmm5\n"
			 "pcmpeqd %%xmm6, %%xmm6\n pcmpeqd %%xmm7, %%xmm7\n pcmpeqd %%xmm8, %%xmm8\n"
			 :
			 :
			 : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3",
			   "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "cc");
}

static void *worker(void *arg)
{
	long id = (long)arg;
	stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536};
	sigaltstack(&ss, NULL);
	tids[id] = (pid_t)syscall(SYS_gettid);
	atomic_fetch_add(&ready, 1);
	uint64_t out[30];
	uint64_t *zbuf = aligned_alloc(64, 65536);
	const long n = 2000000;
	for (uint64_t seed = (uint64_t)id << 40; !atomic_load(&stop); seed += 1u << 20) {
		spin(seed, out, n);
		atomic_fetch_add(&rounds, 1);
		for (int i = 0; i < 14; i++)
			if (out[i] != seed + i + n && atomic_fetch_add(&bad, 1) < 10)
				printf("スレッド %ld: %s が 0x%llx (0x%llx のはず)\n", id, names[i], (unsigned long long)out[i],
				       (unsigned long long)(seed + i + n));
		for (int i = 0; i < 16; i++)
			if (out[14 + i] != seed + n && atomic_fetch_add(&bad, 1) < 10)
				printf("スレッド %ld: xmm%d の %d 番目が 0x%llx (0x%llx のはず)\n", id, i / 2, i % 2,
				       (unsigned long long)out[14 + i], (unsigned long long)(seed + n));
		if (!have_avx2)
			continue;
		uint64_t yo[8];
		ymm_hold(seed | 1, 200000, yo);
		for (int i = 0; i < 8; i++)
			if (yo[i] != (seed | 1) && atomic_fetch_add(&bad, 1) < 10)
				printf("スレッド %ld: ymm%d の上位の %d 番目が 0x%llx (0x%llx のはず)\n", id, 9 + i / 2, i % 2,
				       (unsigned long long)yo[i], (unsigned long long)(seed | 1));
		memset(zbuf, 0x5a, 65536);
		zfill(zbuf, 32);
		for (int i = 0; i < 65536 / 8; i++)
			if (zbuf[i] && atomic_fetch_add(&bad, 1) < 10) {
				printf("スレッド %ld: ymm0 (上位 0) で 0 に埋めた所の %d バイト目が 0x%llx\n", id, i * 8,
				       (unsigned long long)zbuf[i]);
				break;
			}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	/* 直す前の ydkproc は 16 スレッド 8 秒でほぼ必ず崩れた (8 スレッドでは 3 回に 1 回) */
	int nt = argc > 1 ? atoi(argv[1]) : 16, sec = argc > 2 ? atoi(argv[2]) : 8;
	if (nt < 1 || nt > 64)
		nt = 8;
	have_avx2 = __builtin_cpu_supports("avx2");
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = handler;
	sa.sa_flags = SA_RESTART | SA_ONSTACK;
	sigfillset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
	pthread_t th[64];
	for (long i = 0; i < nt; i++)
		pthread_create(&th[i], NULL, worker, (void *)i);
	while (atomic_load(&ready) < nt)
		usleep(1000);
	time_t end = time(NULL) + sec;
	pid_t pid = getpid();
	long sent = 0;
	while (time(NULL) < end)
		for (int i = 0; i < nt; i++, sent++)
			syscall(SYS_tgkill, pid, tids[i], SIGUSR1);
	atomic_store(&stop, 1);
	for (int i = 0; i < nt; i++)
		pthread_join(th[i], NULL);
	long b = atomic_load(&bad);
	printf("%s スレッド %d、送った %ld、受けた %ld、回 %ld、崩れ %ld\n", b ? "FAIL" : "ok", nt, sent, atomic_load(&sigs),
	       atomic_load(&rounds), b);
	return b != 0;
}
