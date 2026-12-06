/*
 * ART の JIT の写し方をまねて、実行時に書いたコードの %gs の命令が動くかを見る (yadokari は src/runtime/jit.c で、
 * membarrier のときに書き換える。internal/gs.md の「JIT」)。WSL2 (本物の %gs) と yadokari で同じ結果になる。
 *
 * ART (JitMemoryRegion::Initialize) と同じく memfd を 4 つの写像で開く: コードを書く RW (w)、データを書く RW (dw)、
 * データとコードの全体を読むだけ (ro)、その後ろ半分に同じファイルの位置のまま MAP_FIXED で RX (x)。メソッドは
 * dlmalloc の使用中のチャンクの形 (頭に大きさと CINUSE、次のチャンクの頭に PINUSE) で w に置き、中身の先頭 16 バイトの
 * 最後の 4 バイトに OatQuickMethodHeader (0x40000000 | CodeInfo までの距離)、その後ろにコード。CodeInfo の場所はデータの
 * 部分 (中身は書かない)。書いた後に membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE) を呼んでから x のコードを呼ぶ
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <asm/prctl.h>

#define DC (64 << 10)  /* データの部分 */
#define CC (256 << 10) /* コードの部分 */

static int fails;
static uint8_t *ro, *x, *w, *dw;
static uint64_t tls[64];
static size_t data_next = 64;

static void check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "NG", what);
	fails += !ok;
}

static void commit(void)
{
	syscall(SYS_membarrier, 32 /* MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE */, 0);
}

/* CodeInfo の場所 (データの部分)。ART は中身を membarrier の後で書く (JitCodeCache::Commit の CommitData) ので、
 * membarrier の時点では 0 のまま */
static uint8_t *put_codeinfo(void)
{
	memset(dw + data_next, 0, 64);
	uint8_t *r = ro + data_next;
	data_next += 64;
	return r;
}

/* w の woff にチャンクを作ってメソッドを置き、x の中のコードの番地を返す */
static uint8_t *put_method(size_t woff, const uint8_t *code, size_t n)
{
	uint64_t size = (16 + n + 8 + 15) & ~15ull, head = size | 3, next = 0x1000 | 1;
	if (size < 32)
		size = 32;
	uint8_t *ci = put_codeinfo();
	uint8_t *c = x + woff + 32;
	uint32_t hdr = 0x40000000u | (uint32_t)(c - ci);
	memcpy(w + woff + 8, &head, 8);
	memcpy(w + woff + 28, &hdr, 4);
	memcpy(w + woff + 32, code, n);
	memcpy(w + woff + size + 8, &next, 8);
	return c;
}

static long helper(void)
{
	return 77;
}

int main(void)
{
	tls[2] = 0x1234;
	tls[3] = 1000;
	tls[5] = (uint64_t)helper;
	tls[6] = 0x5678;
	if (syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)tls)) {
		perror("ARCH_SET_GS");
		return 1;
	}
	syscall(SYS_membarrier, 64 /* MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE */, 0);
	int fd = memfd_create("jit-cache", 0);
	if (fd < 0 || ftruncate(fd, DC + CC)) {
		perror("memfd");
		return 1;
	}
	w = mmap(NULL, CC, PROT_READ | PROT_WRITE, MAP_SHARED, fd, DC);
	dw = mmap(NULL, DC, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ro = mmap(NULL, DC + CC, PROT_READ, MAP_SHARED, fd, 0);
	if (w == MAP_FAILED || dw == MAP_FAILED || ro == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	x = mmap(ro + DC, CC, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, DC);
	check(x == ro + DC, "データとコードの写像の後ろ半分に、同じファイルの位置のまま MAP_FIXED で RX を重ねる");
	if (x != ro + DC)
		return 1;
	/* dlmalloc の mspace の頭 (malloc_state) に当たるチャンク */
	uint64_t h0 = 0x400 | 3;
	memcpy(w + 8, &h0, 8);

	/* mov %gs:0x10,%rax; ret */
	static const uint8_t m1[] = {0x65, 0x48, 0x8b, 0x04, 0x25, 0x10, 0, 0, 0, 0xc3};
	uint8_t *f1 = put_method(0x400, m1, sizeof m1);
	commit();
	check(((long (*)(void))f1)() == 0x1234, "mov %gs:0x10,%rax");

	/* 同じページの次のチャンク: mov %rdi,%rax; add %gs:0x18,%rax; ret */
	static const uint8_t m2[] = {0x48, 0x89, 0xf8, 0x65, 0x48, 0x03, 0x04, 0x25, 0x18, 0, 0, 0, 0xc3};
	uint8_t *f2 = put_method(0x480, m2, sizeof m2);
	commit();
	check(((long (*)(long))f2)(5) == 1005, "同じページに後から書いたメソッド (add %gs:0x18,%rax)");
	check(((long (*)(void))f1)() == 0x1234, "前に書き換えたメソッドはそのまま動く");

	/* call *%gs:0x28 (戻り番地は元の命令の次): sub $8,%rsp; call *%gs:0x28; add $8,%rsp; ret */
	static const uint8_t m3[] = {0x48, 0x83, 0xec, 0x08, 0x65, 0xff, 0x14, 0x25, 0x28, 0, 0, 0, 0x48, 0x83, 0xc4, 0x08, 0xc3};
	uint8_t *f3 = put_method(0x500, m3, sizeof m3);
	commit();
	check(((long (*)(void))f3)() == 77, "call *%gs:0x28");

	/* ページをまたぐメソッド: nop を並べてから mov %gs:0x10,%rax (次のページ); ret */
	uint8_t m4[200];
	memset(m4, 0x90, sizeof m4);
	memcpy(m4 + 180, m1, sizeof m1);
	uint8_t *f4 = put_method(0x1000 - 0x60, m4, 180 + sizeof m1);
	commit();
	check(((long (*)(void))f4)() == 0x1234, "ページをまたぐメソッドの、次のページの %gs の命令");

	/* 解放したところに別のメソッドを置く (ART のコードの置き場の GC の後): mov %gs:0x30,%rax; ret */
	static const uint8_t m5[] = {0x65, 0x48, 0x8b, 0x04, 0x25, 0x30, 0, 0, 0, 0xc3};
	uint8_t *f5 = put_method(0x400, m5, sizeof m5);
	commit();
	check(f5 == f1 && ((long (*)(void))f5)() == 0x5678, "同じ番地に置き直したメソッド (mov %gs:0x30,%rax)");

	/* 書く写像はふつうに読み書きできる */
	w[CC - 1] = 0x5a;
	check(ro[DC + CC - 1] == 0x5a && x[CC - 1] == 0x5a, "書く写像に書いたものが、読むだけと実行する写像から見える");

	printf("%s\n", fails ? "FAIL" : "PASS");
	return fails != 0;
}
