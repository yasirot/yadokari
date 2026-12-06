/*
 * 実験2b: FS base の「遅延復元」が成り立つか。
 *
 * Windowsはコンテキストスイッチで FS base を 0 に戻す (fsbase.c で確認済み)。
 * base=0 のとき %fs:正のオフセット は NULL付近、%fs:負のオフセット はカーネル空間を指すので
 * 必ず例外になる。VEHで「base==0 なのに、このスレッドには設定すべき値がある」場合だけ
 * wrfsbase で戻して命令を再実行すれば、Linuxコードの %fs アクセスを書き換えずに済む。
 *
 * 多数のスレッドを走らせてプリエンプションを起こし、
 *   - %fs:0 (自己ポインタ) と %fs:-8 (glibc/Go 型の負オフセット) が常に正しい値を返すか
 *   - 復元が何回起きたか (= 例外のコスト)
 * を確認する。
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

#define MAGIC 0x4c4b4c5f544c5321ull

static DWORD tls_idx; /* Windows側TLS: スレッドごとの希望 FS base を入れておく */
static volatile LONG fixups, foreign_faults;

static uint64_t rdfsbase(void)
{
	uint64_t v;
	__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc0" : "=a"(v));
	return v;
}

static void wrfsbase(uint64_t v)
{
	__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xd0" : : "a"(v) : "memory");
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;
	uint64_t want = (uint64_t)TlsGetValue(tls_idx);
	const uint8_t *ip = (const uint8_t *)ep->ContextRecord->Rip;
	/* 実装では命令をデコードして FS プレフィックスを確認する。ここでは先頭バイトだけ見る */
	if (want && rdfsbase() == 0 && ip[0] == 0x64) {
		wrfsbase(want);
		InterlockedIncrement(&fixups);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	InterlockedIncrement(&foreign_faults);
	return EXCEPTION_CONTINUE_SEARCH;
}

static volatile LONG stop;

struct tdata {
	uint64_t blk[16]; /* base = &blk[8]: %fs:0 -> blk[8], %fs:-8 -> blk[7] */
	long iters, wrong;
	int sleepy;
};

static DWORD WINAPI worker(void *arg)
{
	struct tdata *t = arg;
	uint64_t base = (uint64_t)&t->blk[8];
	t->blk[8] = base;
	t->blk[7] = MAGIC;
	TlsSetValue(tls_idx, (void *)base);
	wrfsbase(base);
	while (!stop) {
		uint64_t self, neg;
		/* プレフィックス 0x64 が先頭に来るように、それぞれ単独の命令で読む */
		__asm__ volatile("movq %%fs:0, %0" : "=r"(self));
		__asm__ volatile("movq %%fs:-8, %0" : "=r"(neg));
		if (self != base || neg != MAGIC)
			t->wrong++;
		if (t->sleepy && (t->iters & 0xfff) == 0)
			Sleep(1); /* 待機状態を経由させる */
		t->iters++;
	}
	TlsSetValue(tls_idx, NULL);
	wrfsbase(0);
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	tls_idx = TlsAlloc();
	AddVectoredExceptionHandler(1, veh);

	SYSTEM_INFO si;
	GetSystemInfo(&si);
	int n = si.dwNumberOfProcessors * 2;
	if (n > 64)
		n = 64;

	static struct tdata td[64];
	HANDLE th[64];
	for (int i = 0; i < n; i++) {
		td[i].sleepy = i & 1;
		th[i] = CreateThread(NULL, 0, worker, &td[i], 0, NULL);
	}
	Sleep(3000);
	stop = 1;
	WaitForMultipleObjects(n, th, TRUE, INFINITE);

	long long iters = 0, wrong = 0;
	for (int i = 0; i < n; i++) {
		iters += td[i].iters;
		wrong += td[i].wrong;
	}
	printf("threads=%d (半分は定期的にSleep(1))、3秒\n", n);
	printf("  %%fs読み出し回数 = %lld (×2命令)\n", iters);
	printf("  値の誤り         = %lld\n", wrong);
	printf("  遅延復元(例外)   = %ld  (読み出し100万回あたり %.1f 回)\n", fixups,
	       iters ? fixups * 1e6 / (double)iters : 0.0);
	printf("  対象外の例外     = %ld\n", foreign_faults);
	printf("\n結論: 遅延復元は%s\n", wrong == 0 && foreign_faults == 0 ? "成立する" : "成立しない");
	return 0;
}
