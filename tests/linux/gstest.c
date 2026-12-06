/*
 * arch_prctl(ARCH_SET_GS) と %gs を付けた読み書き (yadokari は命令を書き換えて使う。src/runtime/gs.c、internal/gs.md)。
 * Firefox の RLBox (wasm2c の segue) が出す形を中心に試す。本物の Linux でも同じ結果になる。
 *   gcc -O2 -static -pthread -o gstest tests/linux/gstest.c
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static long set_gs(void *p)
{
	return syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)p);
}

static unsigned long get_gs(void)
{
	unsigned long v = 0;
	syscall(SYS_arch_prctl, ARCH_GET_GS, &v);
	return v;
}

static unsigned char mem[8192] __attribute__((aligned(64)));

/* 幅と番地の形 */
static void widths(void)
{
	set_gs(mem);
	memset(mem, 0, sizeof mem);
	unsigned long base = 64, idx = 3;
	unsigned int u32;
	unsigned long u64v;
	int s32;
	__asm__ volatile("movl $0x12345678, %%gs:16(%0)" : : "r"(base) : "memory");
	check(*(uint32_t *)(mem + 80) == 0x12345678, "movl $imm, %gs:disp(%base)");
	__asm__ volatile("movl %%gs:16(%1), %0" : "=r"(u32) : "r"(base) : "memory");
	check(u32 == 0x12345678, "movl %gs:disp(%base), %r32");
	__asm__ volatile("movq $-2, %%gs:8(%0,%1,8)" : : "r"(base), "r"(idx) : "memory");
	check(*(int64_t *)(mem + 64 + 8 + 24) == -2, "movq $imm, %gs:disp(%base,%index,8)");
	__asm__ volatile("movq %%gs:8(%1,%2,8), %0" : "=r"(u64v) : "r"(base), "r"(idx) : "memory");
	check(u64v == (unsigned long)-2, "movq %gs:disp(%base,%index,8), %r64");
	mem[200] = 0xf0;
	__asm__ volatile("movzbl %%gs:200, %0" : "=r"(u32) : : "memory");
	check(u32 == 0xf0, "movzbl %gs:disp32 (base も index も無い)");
	__asm__ volatile("movsbl %%gs:(,%1,4), %0" : "=r"(s32) : "r"(50ul) : "memory");
	check(s32 == -16, "movsbl %gs:(,%index,4)");
	*(uint16_t *)(mem + 300) = 0x8001;
	__asm__ volatile("movzwl %%gs:(%1), %0" : "=r"(u32) : "r"(300ul) : "memory");
	check(u32 == 0x8001, "movzwl");
	__asm__ volatile("movswl %%gs:(%1), %0" : "=r"(s32) : "r"(300ul) : "memory");
	check(s32 == (int16_t)0x8001, "movswl");
	__asm__ volatile("movw $0x1234, %%gs:(%0)" : : "r"(310ul) : "memory");
	check(*(uint16_t *)(mem + 310) == 0x1234, "movw $imm");
	__asm__ volatile("movb $0x5a, %%gs:(%0)" : : "r"(320ul) : "memory");
	check(mem[320] == 0x5a, "movb $imm");
	/* 8 ビットのレジスタ (REX 無しの ah と、REX 付きの sil) */
	unsigned long ax = 0x3400;
	__asm__ volatile("movb %%ah, %%gs:(%1)" : : "a"(ax), "d"(330ul) : "memory"); /* REX の要らない土台 */
	check(mem[330] == 0x34, "movb %ah, %gs:(%r)");
	unsigned long si = 0x77;
	__asm__ volatile("movb %%sil, %%gs:(%1)" : : "S"(si), "r"(331ul) : "memory");
	check(mem[331] == 0x77, "movb %sil, %gs:(%r)");
	*(int32_t *)(mem + 340) = -5;
	long sl;
	__asm__ volatile("movslq %%gs:(%1), %0" : "=r"(sl) : "r"(340ul) : "memory");
	check(sl == -5, "movslq");
	/* SSE */
	float f = 1.5f, fo = 0;
	__asm__ volatile("movss %1, %%gs:(%0)" : : "r"(400ul), "x"(f) : "memory");
	__asm__ volatile("movss %%gs:(%1), %0" : "=x"(fo) : "r"(400ul) : "memory");
	check(fo == 1.5f && *(float *)(mem + 400) == 1.5f, "movss");
	double d = 2.25, dd = 0;
	__asm__ volatile("movsd %1, %%gs:(%0)" : : "r"(408ul), "x"(d) : "memory");
	__asm__ volatile("movsd %%gs:(%1), %0" : "=x"(dd) : "r"(408ul) : "memory");
	check(dd == 2.25, "movsd");
	typedef int v4 __attribute__((vector_size(16)));
	v4 v = {1, 2, 3, 4}, vo = {0};
	__asm__ volatile("movups %1, %%gs:(%0)" : : "r"(416ul), "x"(v) : "memory");
	__asm__ volatile("movdqu %%gs:(%1), %0" : "=x"(vo) : "r"(416ul) : "memory");
	check(!memcmp(&vo, &v, 16), "movups / movdqu");
	unsigned long q = 0x1122334455667788ul;
	__asm__ volatile("movq %1, %%xmm1\n\tmovq %%xmm1, %%gs:(%0)" : : "r"(440ul), "r"(q) : "xmm1", "memory");
	check(*(uint64_t *)(mem + 440) == q, "movq %xmm, %gs:(%r)");
	/* setcc */
	__asm__ volatile("cmp %0, %0\n\tsete %%gs:(%1)" : : "r"(1ul), "r"(450ul) : "memory", "cc");
	check(mem[450] == 1, "sete %gs:(%r)");
	/* 0x67: 番地を 32 ビットで計算してゼロ拡張し、%gs のベースを足す (Android の ART の movq %gs:(%eax),%r14)。
	 * rax の上位 32 ビットは見ない。32 ビットで桁あふれした番地は 0 の近くに回る */
	*(uint64_t *)(mem + 0xd8) = 0x0123456789abcdeful;
	unsigned long r14v;
	__asm__ volatile("movq %%gs:(%%eax), %%r14\n\tmov %%r14, %0" : "=r"(r14v) : "a"(0xffffffff000000d8ul) : "r14", "memory");
	check(r14v == 0x0123456789abcdeful, "movq %gs:(%eax), %r14 (0x67。rax の上位 32 ビットは見ない)");
	__asm__ volatile("movl $0x55aa55aa, %%gs:8(%%eax,%%ecx,4)" : : "a"(0xffffffff00000010ul), "c"(2ul) : "memory");
	check(*(uint32_t *)(mem + 0x10 + 8 + 2 * 4) == 0x55aa55aa, "movl $imm, %gs:disp(%eax,%ecx,4) (0x67)");
	*(uint32_t *)(mem + 0x10) = 0xc0ffee;
	__asm__ volatile("movl %%gs:0x20(%%eax), %0" : "=r"(u32) : "a"(0xfffffff0ul) : "memory");
	check(u32 == 0xc0ffee, "movl %gs:0x20(%eax) (0x67。32 ビットで桁あふれして 0x10)");
}

/* 3 バイトの命令 (jmp の下に後ろの命令を隠す) と、隠した命令へ飛び込む */
static void short_insns(void)
{
	set_gs(mem);
	*(uint32_t *)(mem + 512) = 0xabcd;
	unsigned long r = 0;
	/* 65 8b 08 (mov %gs:(%rax),%ecx) の直後の命令を、ほかの所からの分岐先にする */
	__asm__ volatile(
		"	mov %1, %%rax\n"
		"	xor %%ecx, %%ecx\n"
		"	jmp 2f\n"
		"1:	.byte 0x65, 0x8b, 0x08\n" /* mov %gs:(%rax),%ecx */
		"	add $1, %%rcx\n"          /* 隠される命令 (4 バイト) */
		"	jmp 3f\n"
		"2:	jmp 1b\n"
		"3:	mov %%rcx, %0\n"
		: "=r"(r) : "r"(512ul) : "rax", "rcx", "cc", "memory");
	check(r == 0xabce, "3 バイトの %gs の命令と後ろの命令");
	r = 0;
	__asm__ volatile(
		"	mov %1, %%rax\n"
		"	mov $41, %%ecx\n"
		"	jmp 4f\n"
		"	.byte 0x65, 0x8b, 0x08\n" /* 飛ばされる */
		"4:	add $1, %%rcx\n"          /* 隠された命令へ直接飛び込む (#UD → トランポリン) */
		"	mov %%rcx, %0\n"
		: "=r"(r) : "r"(512ul) : "rax", "rcx", "cc", "memory");
	check(r == 42, "隠した命令へ別の所から飛び込む");
}

/* フラグと red zone */
static long __attribute__((noinline)) leaf_redzone(long x)
{
	long r;
	__asm__ volatile(
		"	mov %1, -8(%%rsp)\n"       /* red zone に置く */
		"	movq $7, -16(%%rsp)\n"
		"	cmp $5, %1\n"              /* フラグを作る */
		"	movl %%gs:512, %%eax\n"    /* フラグを変えない */
		"	setg %%al\n"
		"	movzbl %%al, %%eax\n"
		"	add -8(%%rsp), %%rax\n"
		"	add -16(%%rsp), %%rax\n"
		"	mov %%rax, %0\n"
		: "=r"(r) : "r"(x) : "rax", "cc", "memory");
	return r;
}

static void flags_redzone(void)
{
	set_gs(mem);
	check(leaf_redzone(10) == 1 + 10 + 7, "フラグと red zone が保たれる");
	check(leaf_redzone(1) == 0 + 1 + 7, "フラグと red zone が保たれる (cmp の結果が逆)");
}

/* ガードページ (wasm2c の範囲外の読み書きと同じ) */
static sigjmp_buf jb;
static void *fault_addr;
static void on_segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	(void)uc;
	fault_addr = si->si_addr;
	siglongjmp(jb, 1);
}

static void guard(void)
{
	unsigned char *m = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(m + 4096, 4096, PROT_NONE);
	struct sigaction sa = {0};
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	set_gs(m);
	volatile unsigned int v = 0;
	if (!sigsetjmp(jb, 1)) {
		__asm__ volatile("movl %%gs:(%1), %0" : "=r"(v) : "r"(4096ul + 16) : "memory");
		check(0, "ガードページで SIGSEGV");
	} else {
		check(fault_addr == m + 4096 + 16, "ガードページで SIGSEGV (si_addr はベースを足した番地)");
	}
	signal(SIGSEGV, SIG_DFL);
	set_gs(mem);
}

/* スレッドと fork */
static unsigned char tmem[4][256];
static void *thr(void *arg)
{
	long i = (long)arg;
	int inherited = get_gs() == (unsigned long)mem;
	set_gs(tmem[i]);
	for (int k = 0; k < 10000; k++) {
		__asm__ volatile("movl %0, %%gs:(%1)" : : "r"((int)(i * 100 + k)), "r"(0ul) : "memory");
		unsigned int r;
		__asm__ volatile("movl %%gs:(%1), %0" : "=r"(r) : "r"(0ul) : "memory");
		if (r != (unsigned)(i * 100 + k))
			return (void *)2;
	}
	return (void *)(long)(inherited ? 0 : 1);
}

static void threads_fork(void)
{
	set_gs(mem);
	check(get_gs() == (unsigned long)mem, "ARCH_GET_GS");
	pthread_t t[4];
	for (long i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, thr, (void *)i);
	int bad = 0;
	for (int i = 0; i < 4; i++) {
		void *r;
		pthread_join(t[i], &r);
		bad |= (int)(long)r;
	}
	check(!(bad & 1), "スレッドは親の %gs のベースを受け継ぐ");
	check(!(bad & 2), "スレッドごとの %gs のベース");
	check(get_gs() == (unsigned long)mem, "スレッドが決めても親の値は変わらない");
	*(uint32_t *)(mem + 600) = 99;
	pid_t pid = fork();
	if (pid == 0) {
		unsigned int r;
		__asm__ volatile("movl %%gs:(%1), %0" : "=r"(r) : "r"(600ul) : "memory");
		_exit(r == 99 && get_gs() == (unsigned long)mem ? 0 : 1);
	}
	int st = -1;
	waitpid(pid, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork の子でも使える");
}

/*
 * ARCH_SET_GS の後で写したコード (mmap(PROT_EXEC)) の %gs の命令。yadokari は写したときに書き換える (2 回目、3 回目の
 * 書き換え)。1 つ目は %gs の命令を 256 個並べ、トランポリンで置き場の塊の 1 ページ目を超えるまで埋める。同じ 64KB の
 * 次のページに 2 つ目を写すと、その置き場は 1 つ目の続き (前の回の終わりに実行だけにしたページ) になる
 */
static void late_code(void)
{
	/* mov %gs:0x1234(%rdi),%eax */
	static const unsigned char ins[] = {0x65, 0x8b, 0x87, 0x34, 0x12, 0x00, 0x00};
	static unsigned char page[2][4096];
	int nins[2] = {256, 1}, fd[2] = {-1, -1}, ok = 1;
	for (int i = 0; i < 2; i++) {
		for (int k = 0; k < nins[i]; k++)
			memcpy(page[i] + k * sizeof ins, ins, sizeof ins);
		page[i][nins[i] * sizeof ins] = 0xc3; /* ret */
		char path[] = "/tmp/gstest-code-XXXXXX";
		fd[i] = mkstemp(path);
		ok = ok && fd[i] >= 0 && write(fd[i], page[i], sizeof page[i]) == (ssize_t)sizeof page[i];
		unlink(path);
	}
	unsigned char *r = mmap(NULL, 1 << 17, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	unsigned char *base = (unsigned char *)(((uintptr_t)r + 0xffff) & ~(uintptr_t)0xffff);
	set_gs(mem);
	for (int i = 0; i < 2 && ok; i++) {
		void *p = mmap(base + i * 4096, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd[i], 0);
		uint32_t v = 0xc0de0000u + (uint32_t)i;
		memcpy(mem + 0x1234 + 16, &v, 4);
		ok = p != MAP_FAILED && ((uint32_t(*)(long))p)(16) == v;
	}
	check(ok, "ARCH_SET_GS の後で写したコードの %gs の命令 (同じ 64KB に 2 回、2 回目は前の回の置き場の続き)");
	munmap(r, 1 << 17);
	for (int i = 0; i < 2; i++)
		if (fd[i] >= 0)
			close(fd[i]);
}

/*
 * 関数の間の 0xff の詰め物 (ART のアセンブリの形)。線形スイープは最後の ff を次の関数の先頭と組んで読み
 * (ff 8b 46 04 65 8b = decl disp32(%rsi))、次の関数の %gs の命令の前置きを飲み込んでいた。libart.so の
 * art_quick_unlock_object の mov %gs:0x8 が書き換えられず、TEB を読んで lock word を壊した。yadokari は関数の範囲
 * (.eh_frame) ごとに走査し直す
 */
__asm__(".text\n"
	".p2align 4\n"
	"gs_pad_a:\n"
	".cfi_startproc\n"
	".byte 0xc3\n" /* ret */
	".cfi_endproc\n"
	".byte 0xff, 0xff, 0xff\n" /* 詰め物 (奇数個) */
	".globl gs_pad_b\n"
	".hidden gs_pad_b\n"
	"gs_pad_b:\n"
	".cfi_startproc\n"
	".byte 0x8b, 0x46, 0x04\n"       /* mov 4(%rsi),%eax */
	".byte 0x65, 0x8b, 0x47, 0x10\n" /* mov %gs:16(%rdi),%eax */
	".byte 0xc3\n"                   /* ret */
	".cfi_endproc\n");
extern char gs_pad_b[];

static void pad_fn(void)
{
	static uint32_t dummy[2];
	set_gs(mem);
	uint32_t v = 0x600df00d;
	memcpy(mem + 40 + 16, &v, 4);
	uint32_t (*f)(long, void *) = (uint32_t(*)(long, void *))(void *)gs_pad_b;
	check(f(40, dummy) == v, "関数の間の 0xff の詰め物の後の関数の %gs の命令 (art_quick_unlock_object の形)");
}

/*
 * APK の中に圧縮せずに置いたライブラリを、ARCH_SET_GS の後でファイルの途中から PROT_EXEC で写す (Android の linker が
 * webview.apk の libwebviewchromium.so を写す形。その最初の PT_LOAD は R E で .dynstr も入る)。ファイルの先頭は ELF で
 * ない (ZIP の頭) ので、写した範囲を全部命令としてたどると、実行できないセクションの文字列を %gs の命令と読んで
 * 書き換えた ("clos" の後の "e\0AS" が add %al,%gs:0x53(%rcx) に見える)。自分の実行ファイルを 4KB の後ろにつないだ
 * ファイルで試す。前の nop は線形スイープの区切りをそろえるため
 */
static const char apk_bait[] = "\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90"
			       "ASystemFontIterator_close\0ASystemFontIterator_next";

static void late_apk(void)
{
	static char buf[1 << 16];
	char path[] = "/tmp/gstest-apk-XXXXXX";
	int in = open("/proc/self/exe", O_RDONLY), fd = mkstemp(path), ok = in >= 0 && fd >= 0;
	off_t size = 0;
	if (fd >= 0)
		unlink(path);
	memset(buf, 0, 4096);
	memcpy(buf, "PK\3\4", 4);
	ok = ok && write(fd, buf, 4096) == 4096;
	for (ssize_t n; ok && (n = read(in, buf, sizeof buf)) > 0; size += n)
		ok = write(fd, buf, n) == n;
	if (ok) {
		set_gs(mem);
		unsigned char *p = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 4096);
		ok = p != MAP_FAILED && memmem(p, size, apk_bait, sizeof apk_bait) != NULL;
		if (p != MAP_FAILED)
			munmap(p, size);
	}
	check(ok, "ARCH_SET_GS の後でファイルの途中から写した ELF (APK の中のライブラリ) の実行できないセクションを書き換えない");
	if (in >= 0)
		close(in);
	if (fd >= 0)
		close(fd);
}

/*
 * gstest crowd: 画面つきの Firefox のように、コードの近く (+16MB から +1.4GB) を 1MB ずつの PROT_NONE で埋めてから
 * 始める。トランポリンは遠い窓に置くことになる (yadokari のログに書き換えの時間の内訳が出る)
 */
static int crowd(void)
{
	uintptr_t code = (uintptr_t)&check & ~0xffffful;
	int n = 0;
	for (uintptr_t a = code + (16ul << 20); a < code + (1400ul << 20); a += 1ul << 20)
		if (mmap((void *)a, 1ul << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1,
			 0) != MAP_FAILED)
			n++;
	return n;
}

static long fill(uintptr_t lo, uintptr_t hi, uintptr_t step)
{
	long n = 0;
	for (uintptr_t a = lo; a + step <= hi; a += step)
		if (mmap((void *)a, step, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1,
			 0) != MAP_FAILED)
			n += (long)step;
	return n;
}

/*
 * gstest full: コードの前後 ±2GB を PROT_NONE でみな埋めてから始める (1MB ずつ、残りを 64KB ずつ)。jmp rel32 の届く所に
 * トランポリンを置けないので、yadokari は %gs の命令を int3 にし、トランポリンを ±2GB の外に置く (Firefox の
 * libcrypto.so.3 であった形)。int3 の道は例外の記録が red zone を壊すので、flags_redzone は飛ばす
 */
static int full(void)
{
	uintptr_t code = (uintptr_t)&check & ~0xffffful, span = 2049ul << 20;
	uintptr_t lo = code > span + 0x10000 ? code - span : 0x10000, hi = code + span;
	long n = fill(lo, hi, 1ul << 20);
	n += fill(lo, hi, 1ul << 16);
	return (int)(n >> 20);
}

/*
 * gstest far: コードから ±256MB〜2GB だけを埋める。5 バイト以上の命令のトランポリンは、ふだん置く遠い窓に置けないので、
 * 近い窓 (±256MB の中) に置く
 */
static int far_only(void)
{
	uintptr_t code = (uintptr_t)&check & ~0xffffful, span = 2049ul << 20, near_end = 256ul << 20;
	uintptr_t lo = code > span + 0x10000 ? code - span : 0x10000, hi = code + span;
	long n = 0;
	if (code > near_end + 0x10000) {
		n += fill(lo, code - near_end, 1ul << 20);
		n += fill(lo, code - near_end, 1ul << 16);
	}
	n += fill(code + near_end, hi, 1ul << 20);
	n += fill(code + near_end, hi, 1ul << 16);
	return (int)(n >> 20);
}

/*
 * Android の ART が Thread (%gs のベース) に使う形: entrypoint を呼ぶ call *%gs:N、jmp / push *%gs:N、suspend の確かめの
 * cmp / test、lock cmpxchg (rax を暗に使う)、xadd、add / inc / dec、一番上の quick frame を書く mov %rsp,%gs:N
 */
static long called_with;
static void *ret_seen;
static long __attribute__((noinline)) entry_fn(long x)
{
	called_with = x;
	ret_seen = __builtin_return_address(0);
	return x * 3;
}

static void thread_forms(void)
{
	set_gs(mem);
	memset(mem, 0, sizeof mem);
	*(long (**)(long))(mem + 0x1c0) = entry_fn;
	long r;
	void *ret_want;
	__asm__ volatile("lea 2f(%%rip), %1\n\tmov $7, %%edi\n\tcall *%%gs:0x1c0\n2:\tmov %%rax, %0"
			 : "=r"(r), "=&r"(ret_want)
			 :
			 : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
	check(r == 21 && called_with == 7, "call *%gs:disp32 (entrypoint を呼んで戻る)");
	check(ret_seen == ret_want, "call *%gs:disp32 の戻り番地は元の call の次 (ART が stack map を引く)");
	unsigned long jumped;
	__asm__ volatile("lea 1f(%%rip), %%rax\n\tmov %%rax, %%gs:0x1c8\n\txor %0, %0\n\tjmp *%%gs:0x1c8\n\tud2\n"
			 "1:\tmov $1, %0"
			 : "=&r"(jumped)
			 :
			 : "rax", "memory");
	check(jumped == 1, "jmp *%gs:disp32");
	*(uint64_t *)(mem + 0x1d0) = 0x1122334455667788ul;
	uint64_t popped;
	__asm__ volatile("push %%gs:0x1d0\n\tpop %0" : "=r"(popped) : : "memory");
	check(popped == 0x1122334455667788ul, "push %gs:disp32");
	*(uint32_t *)(mem + 0x200) = 0x10;
	unsigned char f1, f2, f3, f4;
	__asm__ volatile("cmpl $0x10, %%gs:0x200\n\tsete %0" : "=r"(f1) : : "cc", "memory");
	__asm__ volatile("cmpq $0, %%gs:0x200\n\tsetne %0" : "=r"(f2) : : "cc", "memory");
	__asm__ volatile("testl $0x10, %%gs:0x200\n\tsetnz %0" : "=r"(f3) : : "cc", "memory");
	__asm__ volatile("testl $0x01, %%gs:0x200\n\tsetnz %0" : "=r"(f4) : : "cc", "memory");
	check(f1 && f2 && f3 && !f4, "cmp $imm / test $imm, %gs:disp32 のフラグ");
	*(uint64_t *)(mem + 0x208) = 5;
	uint64_t expect = 5, newv = 9;
	unsigned char ok1, ok2;
	__asm__ volatile("lock cmpxchgq %2, %%gs:0x208\n\tsete %1" : "+a"(expect), "=r"(ok1) : "r"(newv) : "cc", "memory");
	uint64_t expect2 = 5;
	__asm__ volatile("lock cmpxchgq %2, %%gs:0x208\n\tsete %1" : "+a"(expect2), "=r"(ok2) : "r"(newv) : "cc", "memory");
	check(ok1 && !ok2 && expect2 == 9 && *(uint64_t *)(mem + 0x208) == 9, "lock cmpxchg %r, %gs:disp32 (rax を暗に使う)");
	*(uint32_t *)(mem + 0x210) = 1;
	uint32_t v = 5;
	__asm__ volatile("lock xaddl %0, %%gs:0x210" : "+r"(v) : : "memory");
	__asm__ volatile("addl $3, %%gs:0x210\n\tincl %%gs:0x210\n\tincl %%gs:0x210\n\tdecl %%gs:0x210" : : : "cc", "memory");
	check(v == 1 && *(uint32_t *)(mem + 0x210) == 10, "lock xadd、add $imm、inc、dec %gs:disp32");
	uint64_t sp;
	__asm__ volatile("mov %%rsp, %0\n\tmov %%rsp, %%gs:0x218" : "=r"(sp) : : "memory");
	check(*(uint64_t *)(mem + 0x218) == sp, "mov %rsp, %gs:disp32 (書き換えでも元の rsp)");
}

int main(int argc, char **argv)
{
	int is_full = argc > 1 && !strcmp(argv[1], "full");
	if (argc > 1 && !strcmp(argv[1], "crowd"))
		printf("crowd: %d MB を PROT_NONE で埋めた\n", crowd());
	if (argc > 1 && !strcmp(argv[1], "far"))
		printf("far: %d MB を PROT_NONE で埋めた\n", far_only());
	if (is_full)
		printf("full: %d MB を PROT_NONE で埋めた\n", full());
	check(set_gs(mem) == 0, "arch_prctl(ARCH_SET_GS)");
	widths();
	thread_forms();
	short_insns();
	if (is_full)
		printf("skip フラグと red zone (int3 の道は red zone を壊す)\n");
	else
		flags_redzone();
	guard();
	threads_fork();
	late_code();
	late_apk();
	pad_fn();
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
