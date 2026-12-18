/*
 * fork の子と書き込み時コピーで共有する私有のメモリ (yadokari の src/runtime/sys.c の cow) の試験。WSL2 と同じ結果になること。
 * 1MB の読み書きの匿名の写像を N 個作って模様を書き、fork を 2 回する (yadokari は 2 回目の fork の前に置き換える)。
 * 子は模様を確かめ、書き、munmap / mprotect / madvise(DONTNEED) / mremap と、写像を sigaltstack にしたハンドラを試す。
 * 親は子の書き込みが見えないことを確かめる。
 *   cowfork [秒]   子を秒だけ眠らせる (外からコミットを測る。pid を出す)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define N 16
#define SZ (1 << 20)

static unsigned char *r[N];
static unsigned char *part; /* 1MB の PROT_NONE の前半だけを読み書きにしたもの (一部だけコミットした割り当て) */
static volatile int handled;

/* 代わりのスタックの上で 32KB を使うハンドラ */
static void on_usr1(int s)
{
	volatile unsigned char buf[32 << 10];
	for (int k = 0; k < (int)sizeof buf; k += 512)
		buf[k] = (unsigned char)k;
	handled = buf[512] == 0 && s == SIGUSR1 ? 1 : 2;
}

static int check(int i, unsigned char v, const char *who)
{
	for (int k = 0; k < SZ; k += 4096)
		if (r[i][k] != (unsigned char)(v + k / 4096)) {
			printf("%s: 領域 %d の %d が %d (期待 %d)\n", who, i, k, r[i][k], (unsigned char)(v + k / 4096));
			return 1;
		}
	return 0;
}

static int child(int secs)
{
	int bad = 0;
	for (int i = 0; i < N; i++)
		bad |= check(i, (unsigned char)i, "子 (読む)");
	/* 書く */
	for (int k = 0; k < SZ; k += 4096)
		r[0][k] = (unsigned char)(200 + k / 4096);
	bad |= check(0, 200, "子 (書いた後)");
	/* munmap (全体と一部) */
	munmap(r[1], SZ);
	munmap(r[2] + SZ / 2, SZ / 2);
	bad |= r[2][0] != 2;
	/* mprotect を読むだけにして読む */
	mprotect(r[3], SZ, PROT_READ);
	bad |= check(3, 3, "子 (mprotect)");
	/* DONTNEED で 0 に戻る */
	madvise(r[4], SZ, MADV_DONTNEED);
	for (int k = 0; k < SZ; k += 4096)
		if (r[4][k]) {
			printf("子: DONTNEED の後が 0 でない\n");
			bad = 1;
			break;
		}
	/* mremap で動かす */
	unsigned char *m = mremap(r[5], SZ, 2 * SZ, MREMAP_MAYMOVE);
	if (m == MAP_FAILED || m[0] != 5 || m[SZ - 4096] != (unsigned char)(5 + 255)) {
		printf("子: mremap の後の中身が違う\n");
		bad = 1;
	}
	/* 一部だけの所: 前半の中身、後半を読み書きにして書く */
	for (int k = 0; k < SZ / 2; k += 4096)
		if (part[k] != (unsigned char)(77 + k / 4096)) {
			printf("子: 一部だけの所の %d が違う\n", k);
			bad = 1;
			break;
		}
	if (mprotect(part + SZ / 2, SZ / 2, PROT_READ | PROT_WRITE) == 0) {
		part[SZ / 2] = 9;
		bad |= part[SZ / 2] != 9 || part[0] != 77;
	} else {
		bad = 1;
	}
	/* 親が fork の前に sigaltstack にした写像の上で、親から送られたシグナルのハンドラを動かす (yadokari は fork の前に
	 * それを書き込み時コピーの読むだけのビューにしていて、ハンドラが書くと例外の記録を積めずにプロセスごと終わった。
	 * stress-ng の子) */
	for (int i = 0; i < 300 && !handled; i++)
		usleep(10000);
	if (handled != 1) {
		printf("子: 代わりのスタックの上のハンドラ (%d)\n", handled);
		bad = 1;
	}
	/* 子が自分で sigaltstack にした、fork の前の写像の上 */
	handled = 0;
	stack_t ss = {.ss_sp = r[8], .ss_size = SZ};
	if (sigaltstack(&ss, NULL) || raise(SIGUSR1) || handled != 1) {
		printf("子: 子が付けた代わりのスタックの上のハンドラ (%d)\n", handled);
		bad = 1;
	}
	if (secs) {
		printf("子 %d (2 回目の fork)\n", getpid());
		sleep(secs);
	}
	return bad;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int secs = argc > 1 ? atoi(argv[1]) : 0;
	for (int i = 0; i < N; i++) {
		r[i] = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (int k = 0; k < SZ; k += 4096)
			r[i][k] = (unsigned char)(i + k / 4096);
	}
	part = mmap(NULL, SZ, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(part, SZ / 2, PROT_READ | PROT_WRITE);
	for (int k = 0; k < SZ / 2; k += 4096)
		part[k] = (unsigned char)(77 + k / 4096);
	stack_t ss = {.ss_sp = r[7], .ss_size = SZ};
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_ONSTACK};
	if (sigaltstack(&ss, NULL) || sigaction(SIGUSR1, &sa, NULL))
		return 1;
	int bad = 0;
	for (int f = 0; f < 2; f++) {
		pid_t c = fork();
		if (c == 0)
			_exit(child(f == 1 ? secs : 0));
		usleep(50000);
		kill(c, SIGUSR1);
		int st;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) {
			printf("fork %d: 子が %s %d\n", f + 1, WIFEXITED(st) ? "exit" : "signal",
			       WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
			bad = 1;
		}
		/* 子の書き込みが親に見えない。親が書いても次の子には見える (fork の時点の中身) */
		for (int i = 0; i < N; i++)
			bad |= check(i, (unsigned char)i, "親");
	}
	/* 親が書いてから fork 3 回目: 子は親の書いた値を見る */
	for (int k = 0; k < SZ; k += 4096)
		r[6][k] = (unsigned char)(100 + k / 4096);
	pid_t c = fork();
	if (c == 0)
		_exit(check(6, 100, "子 (親が書いた後)"));
	int st;
	waitpid(c, &st, 0);
	bad |= !WIFEXITED(st) || WEXITSTATUS(st);
	printf("%s\n", bad ? "失敗" : "ok");
	return bad;
}
