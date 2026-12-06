/*
 * Windows のコミットの守りを確かめる (smoke には入れない。手で動かす)。Linux のプログラムがメモリを確保し続けても、
 * Windows のコミットの残りが上限の 1/16 (1GB 以上) で止まり、Windows の側 (dwm など) が落ちないこと。
 *   memhog brk    brk を 1MB ずつ広げて触る。広げられなくなったら (ENOMEM) 止まる
 *   memhog mmap   512KB の匿名の写像 (すぐコミットする大きさ) を作って触る。ENOMEM で止まる
 *   memhog lazy   64MB の匿名の写像 (遅延コミット) を作って全部のページを触る。yadokari では SIGKILL で終わる
 *                 (Linux の OOM killer と同じ)
 * 確保した量を 256MB ごとに出す。終わり方は終了コードとシグナルで分かる
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "lazy";
	unsigned long long total = 0, next = 256ull << 20;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (;;) {
		size_t n;
		char *p;
		if (!strcmp(mode, "brk")) {
			n = 1u << 20;
			p = sbrk((intptr_t)n);
			if (p == (void *)-1) {
				printf("brk: %llu MB で ENOMEM (%s)\n", total >> 20, strerror(errno));
				return 0;
			}
		} else if (!strcmp(mode, "mmap")) {
			n = 512u << 10;
			p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (p == MAP_FAILED) {
				printf("mmap: %llu MB で失敗 (%s)\n", total >> 20, strerror(errno));
				return 0;
			}
		} else {
			n = 64u << 20;
			p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (p == MAP_FAILED) {
				printf("lazy: %llu MB で mmap が失敗 (%s)\n", total >> 20, strerror(errno));
				return 0;
			}
		}
		for (size_t i = 0; i < n; i += 4096)
			p[i] = 1;
		total += n;
		if (total >= next) {
			printf("%s: %llu MB\n", mode, total >> 20);
			next += 256ull << 20;
		}
	}
}
