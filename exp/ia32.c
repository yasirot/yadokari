/*
 * 実験: Windows の x64 のプロセス (WoW64 でない) の中で、ia32 (互換モード、cs=0x23) のコードを動かせるか。
 * Linux の 32 ビットのプログラム (Android の bionic と ART) を ydkproc で動かす前に、Windows の側で決まって
 * いることを測る。
 *
 *   1. 入って出る: 64 ビットから lretq で cs=0x23 へ、ljmp $0x33 で戻る。互換モードで見えるセレクタ
 *   2. 互換モードの例外 (int $0x80、int3、ud2、読み書きのアクセス違反): VEH に届くか、SegCs / Rip / Rsp、
 *      例外の記録が 32 ビットのスタックのどこまで書くか、続けたときに互換モードに戻るか
 *   3. 別のスレッドからの SuspendThread / GetThreadContext / SetThreadContext (ydkproc のシグナルの監視の形)
 *   4. セグメントのベース
 *      a. 64 ビットで wrfsbase / wrgsbase した値を互換モードの %fs: / %gs: が使うか。4GB より上のベースは
 *         下位 32 ビットに切られるか
 *      b. 互換モードで %fs / %gs に入れたセレクタ (0、0x2b、0x53、Linux の GDT の TLS の 0x63 など) と、その
 *         ベース
 *      c. LDT (ProcessLdtInformation、NtSetLdtEntries) と、instrumentation callback (ProcessInstrumentationCallback)
 *         を設定できるか
 *      d. 例外 (int3) をまたいで %fs のベースが残るか
 *   5. 互換モードで回り続けるスレッド (CPU の数の 2 倍) の %fs / %gs のベースが、割り込みとスレッドの切り替えを
 *      またいで残るか。消えるなら、次に触ったときに例外になるか、黙って別の値を読むか
 *   6. %gs のベースを TEB 以外にした互換モードで例外が起きたとき (Windows の例外の配送は %gs の TEB を使う)
 *
 * gs のベースを変える試し (5 の gs と 6) は落ちうるので、自分を子プロセスで動かす。
 * 互換モードのコードは .code32 で書き、ljmp の行き先を 32 ビットの番地にするため、イメージを 4GB より下に固定する:
 *   x86_64-w64-mingw32-gcc -O2 -Wall -static -Wl,--image-base=0x10000000 -Wl,--disable-dynamicbase \
 *     -Wl,--disable-high-entropy-va -o build/exp/ia32.exe exp/ia32.c
 */
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>

/* enter32 に渡すもの (4GB より下に置く)。互換モードのコードは %ebp でこれを指す */
struct regs {
	uint64_t fsbase, gsbase;           /* 0, 8: flags で立てたものだけ、互換モードに入る直前に wr*base する */
	uint32_t eax, ebx, ecx, esi, edi;  /* 16..32: 入るときの値 */
	uint32_t flags;                    /* 36: 1 = fsbase、2 = gsbase */
	uint32_t o_eax, o_ebx, o_ecx, o_edx, o_esi, o_edi; /* 40..60: 出たときの値 */
};

uint32_t enter32(void *entry, uint32_t esp_top, struct regs *r);
void exit64(void);
void icb_stub(void);
void resume32(void);
/* 互換モードのルーチン (下の asm) */
void r_sel(void), r_int80(void), r_int3(void), r_ud2(void), r_avr(void), r_avw(void), r_stack(void);
void r_teb(void), r_spin_teb(void), r_wait_teb(void), r_lcall(void), r_ncall(void), r_lgs(void), r_lfs(void), r_rdfs(void), r_rdgs(void), r_spin_fs(void), r_spin_gs(void), r_wait(void), r_int3_rd(void);
/* 例外の起きる命令の場所と長さ */
extern struct ftab { uint32_t addr, len; } ftab[];
extern uint32_t ftab_n;
extern uint32_t F_int80, F_int3, F_ud2, F_avr, F_avw, F_stack_int3, F_lgs, F_rgs, F_lfs, F_rfs, F_rd_fs, F_rd_gs,
	F_sfs, F_sgs, F_i3rd;

__asm__(
	".text\n"
	/* uint32_t enter32(void *entry (rcx), uint32_t esp_top (edx), struct regs *r (r8)) */
	".globl enter32\n"
	"enter32:\n"
	"  push %rbx; push %rbp; push %rsi; push %rdi; push %r12; push %r13; push %r14; push %r15\n"
	"  mov %edx, %eax\n"
	"  sub $32, %rax\n"
	"  mov %rsp, 0(%rax)\n"           /* [esp+0] 64 ビットの rsp */
	"  rdgsbase %r11; mov %r11, 8(%rax)\n"   /* [esp+8] 元の gs のベース (TEB) */
	"  rdfsbase %r11; mov %r11, 16(%rax)\n"  /* [esp+16] 元の fs のベース */
	"  mov %rcx, %r12\n"
	"  mov %r8, %rbp\n"
	"  mov %rax, %rsp\n"
	"  testl $1, 36(%rbp); jz 1f; mov 0(%rbp), %r11; wrfsbase %r11\n"
	"1: testl $2, 36(%rbp); jz 2f; mov 8(%rbp), %r11; wrgsbase %r11\n"
	"2: mov 20(%rbp), %ebx; mov 24(%rbp), %ecx; mov 28(%rbp), %esi; mov 32(%rbp), %edi; mov 16(%rbp), %eax\n"
	"  pushq $0x23\n"
	"  push %r12\n"
	"  lretq\n"
	/* 互換モードから ljmp $0x33,$exit64 で来る */
	".globl exit64\n"
	"exit64:\n"
	"  mov %esp, %esp\n"
	"  mov %ebp, %ebp\n"
	"  mov %eax, %r10d\n"
	"  mov 8(%rsp), %r11; wrgsbase %r11\n"
	"  mov 16(%rsp), %r11; wrfsbase %r11\n"
	"  mov %r10d, 40(%rbp); mov %ebx, 44(%rbp); mov %ecx, 48(%rbp); mov %edx, 52(%rbp)\n"
	"  mov %esi, 56(%rbp); mov %edi, 60(%rbp)\n"
	"  mov 0(%rsp), %rsp\n"
	"  mov %r10d, %eax\n"
	"  pop %r15; pop %r14; pop %r13; pop %r12; pop %rdi; pop %rsi; pop %rbp; pop %rbx\n"
	"  ret\n"
	/* VEH から互換モードへ戻る: Windows は続けるときに cs を 0x33 にするので、64 ビットのここへ来させて r11 の
	 * 番地へ lretq する */
	/* 互換モードの lcall から来て、lret (32 ビットの形: eip と cs を 4 バイトずつ) で戻る */
	".globl back64\n"
	"back64:\n"
	"  lretl\n"
	".globl resume32\n"
	"resume32:\n"
	"  pushq $0x23\n"
	"  push %r11\n"
	"  lretq\n"
	/* instrumentation callback: 何もせず元の行き先 (r10) へ */
	".globl icb_stub\n"
	"icb_stub:\n"
	"  jmp *%r10\n"

	".code32\n"
	/* eax = cs | ss << 16、ebx = ds | es << 16、ecx = fs | gs << 16 */
	".globl r_sel\n"
	"r_sel:\n"
	"  xor %eax, %eax; mov %ss, %ax; shl $16, %eax; mov %cs, %ax\n"
	"  xor %ebx, %ebx; mov %es, %bx; shl $16, %ebx; mov %ds, %bx\n"
	"  xor %ecx, %ecx; mov %gs, %cx; shl $16, %ecx; mov %fs, %cx\n"
	"  ljmp $0x33, $exit64\n"
	/* int $0x80 (VEH が eax += 1000)。ebx = その後の cs */
	".globl r_int80\n"
	"r_int80:\n"
	"  mov $41, %eax\n"
	"F_int80: int $0x80\nF_int80_e:\n"
	"  xor %ebx, %ebx; mov %cs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_int3\n"
	"r_int3:\n"
	"  mov $7, %eax\n"
	"F_int3: int3\nF_int3_e:\n"
	"  xor %ebx, %ebx; mov %cs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_ud2\n"
	"r_ud2:\n"
	"  mov $8, %eax\n"
	"F_ud2: ud2\nF_ud2_e:\n"
	"  xor %ebx, %ebx; mov %cs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_avr\n"
	"r_avr:\n"
	"  mov $9, %eax\n"
	"F_avr: movl 0x10, %eax\nF_avr_e:\n"
	"  xor %ebx, %ebx; mov %cs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_avw\n"
	"r_avw:\n"
	"  mov $10, %eax\n"
	"F_avw: movl $1, 0x20\nF_avw_e:\n"
	"  xor %ebx, %ebx; mov %cs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	/* esp の下 8KB を 0xab で埋めて int3。ecx = int3 の時の esp */
	".globl r_stack\n"
	"r_stack:\n"
	"  mov %esp, %edi; sub $8192, %edi; mov $2048, %ecx; mov $0xabababab, %eax; cld; rep stosl\n"
	"  mov %esp, %ecx\n"
	"F_stack_int3: int3\nF_stack_int3_e:\n"
	"  mov $11, %eax\n"
	"  ljmp $0x33, $exit64\n"
	/* ecx のセレクタを %gs に入れ、%gs:0 を読む。ebx = その後の %gs */
	".globl r_lgs\n"
	"r_lgs:\n"
	"  mov $0xfeedf00d, %eax\n"
	"F_lgs: mov %ecx, %gs\nF_lgs_e:\n"
	"F_rgs: movl %gs:0, %eax\nF_rgs_e:\n"
	"  xor %ebx, %ebx; mov %gs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_lfs\n"
	"r_lfs:\n"
	"  mov $0xfeedf00d, %eax\n"
	"F_lfs: mov %ecx, %fs\nF_lfs_e:\n"
	"F_rfs: movl %fs:0, %eax\nF_rfs_e:\n"
	"  xor %ebx, %ebx; mov %fs, %bx\n"
	"  ljmp $0x33, $exit64\n"
	/* eax = %fs:0 / %gs:0 */
	".globl r_rdfs\n"
	"r_rdfs:\n"
	"  mov $0xfeedf00d, %eax\n"
	"F_rd_fs: movl %fs:0, %eax\n"
	"F_rd_fs_e:\n"
	"  ljmp $0x33, $exit64\n"
	".globl r_rdgs\n"
	"r_rdgs:\n"
	"  mov $0xfeedf00d, %eax\n"
	"F_rd_gs: movl %gs:0, %eax\n"
	"F_rd_gs_e:\n"
	"  ljmp $0x33, $exit64\n"
	/* int3 を踏んでから %fs:0 と %gs:0 を読む */
	".globl r_int3_rd\n"
	"r_int3_rd:\n"
	"  mov $0xfeedf00d, %eax; mov $0xfeedf00d, %ebx\n"
	"F_i3rd: int3\nF_i3rd_e:\n"
	"  movl %fs:0, %eax\n"
	"  movl %gs:0, %ebx\n"
	"  ljmp $0x33, $exit64\n"
	/* %fs:0 を ecx 回読み、esi と違えば抜ける。eax = 0 なら回りきった、1 なら違った (edx = 読んだ値)。ecx = 残り */
	".globl r_spin_fs\n"
	"r_spin_fs:\n"
	"1:\n"
	"F_sfs: movl %fs:0, %eax\nF_sfs_e:\n"
	"  cmp %esi, %eax; jne 2f\n"
	"  dec %ecx; jnz 1b\n"
	"  xor %eax, %eax; ljmp $0x33, $exit64\n"
	"2: mov %eax, %edx; mov $1, %eax; ljmp $0x33, $exit64\n"
	".globl r_spin_gs\n"
	"r_spin_gs:\n"
	"1:\n"
	"F_sgs: movl %gs:0, %eax\nF_sgs_e:\n"
	"  cmp %edi, %eax; jne 2f\n"
	"  dec %ecx; jnz 1b\n"
	"  xor %eax, %eax; ljmp $0x33, $exit64\n"
	"2: mov %eax, %edx; mov $1, %eax; ljmp $0x33, $exit64\n"
	/* lcall で 64 ビットへ行って戻るのを ecx 回 (システムコールの入口の重さ) */
	".globl r_lcall\n"
	"r_lcall:\n"
	"1: lcall $0x33, $back64\n"
	"  dec %ecx; jnz 1b\n"
	"  ljmp $0x33, $exit64\n"
	/* 比べる: 同じモードの call / ret */
	".globl r_ncall\n"
	"r_ncall:\n"
	"1: call 2f\n"
	"  dec %ecx; jnz 1b\n"
	"  ljmp $0x33, $exit64\n"
	"2: ret\n"
	/* eax = %gs:0x30 (TEB の自分の番地)、ebx = %gs:(esi) (TLS の枠など)。edi が 0 でなければ先に int3 */
	".globl r_teb\n"
	"r_teb:\n"
	"  test %edi, %edi; jz 1f\n"
	"F_tebi3: int3\n"
	"F_tebi3_e:\n"
	"1: movl %gs:0x30, %eax\n"
	"  movl %gs:(%esi), %ebx\n"
	"  ljmp $0x33, $exit64\n"
	/* %gs:0x30 を ecx 回読み、esi と違えば抜ける (eax = 1、edx = 読んだ値) */
	".globl r_spin_teb\n"
	"r_spin_teb:\n"
	"1: movl %gs:0x30, %eax\n"
	"  cmp %esi, %eax; jne 2f\n"
	"  dec %ecx; jnz 1b\n"
	"  xor %eax, %eax; ljmp $0x33, $exit64\n"
	"2: mov %eax, %edx; mov $1, %eax; ljmp $0x33, $exit64\n"
	/* ebx が 0 でなくなるまで回り、%gs:0x30 を ecx に。ebx が 1 なら、また待つ (2 回目の SetThreadContext まで) */
	".globl r_wait_teb\n"
	"r_wait_teb:\n"
	"1: test %ebx, %ebx; jz 1b\n"
	"  movl %gs:0x30, %ecx\n"
	"  mov %ebx, %eax\n"
	"  ljmp $0x33, $exit64\n"
	/* ebx が 0 でなくなるまで回る。ecx = その後の cs */
	".globl r_wait\n"
	"r_wait:\n"
	"1: test %ebx, %ebx; jz 1b\n"
	"  xor %ecx, %ecx; mov %cs, %cx\n"
	"  mov %ebx, %eax\n"
	"  ljmp $0x33, $exit64\n"
	".code64\n"

	".data\n"
	".globl ftab, ftab_n\n"
	"ftab:\n"
	"  .long F_int80, F_int80_e - F_int80, F_int3, F_int3_e - F_int3, F_ud2, F_ud2_e - F_ud2\n"
	"  .long F_avr, F_avr_e - F_avr, F_avw, F_avw_e - F_avw, F_stack_int3, F_stack_int3_e - F_stack_int3\n"
	"  .long F_lgs, F_lgs_e - F_lgs, F_rgs, F_rgs_e - F_rgs, F_lfs, F_lfs_e - F_lfs, F_rfs, F_rfs_e - F_rfs\n"
	"  .long F_rd_fs, F_rd_fs_e - F_rd_fs, F_rd_gs, F_rd_gs_e - F_rd_gs, F_sfs, F_sfs_e - F_sfs\n"
	"  .long F_sgs, F_sgs_e - F_sgs, F_i3rd, F_i3rd_e - F_i3rd, F_tebi3, F_tebi3_e - F_tebi3\n"
	"ftab_end:\n"
	"ftab_n: .long (ftab_end - ftab) / 8\n"
	".text\n");

/* 互換モードのスタック (4GB より下。イメージの .bss) */
#define NSTK 160
#define STKSZ (32 * 1024)
static uint8_t stacks[NSTK][STKSZ] __attribute__((aligned(16)));
static struct regs regsv[NSTK];
static uint32_t tlsblk[NSTK][64] __attribute__((aligned(64)));

static uint32_t stack_top(int i) { return (uint32_t)(uintptr_t)(stacks[i] + STKSZ); }

/* 例外の記録 (VEH) */
static __thread struct {
	int n;
	DWORD code;
	uint64_t info0, info1;
	uint64_t rip, rsp, cs, ss, fs, gs, ds, es;
	uint64_t veh_rsp;
	int fs_restore;      /* 1 なら %fs の例外で wrfsbase して入れ直す */
	uint64_t fs_want;
	int fs_refaults;
} ex;

static int ftab_find(uint64_t rip, uint32_t *len)
{
	for (uint32_t i = 0; i < ftab_n; i++)
		if (ftab[i].addr == rip) {
			*len = ftab[i].len;
			return 1;
		}
	return 0;
}

/* 表の命令はみな互換モードのもの。IA32_DIRECT があれば SegCs = 0x23 のまま続ける (Windows は 0x33 で戻す) */
static void to_compat(CONTEXT *c)
{
	if (getenv("IA32_DIRECT")) {
		c->SegCs = 0x23;
		return;
	}
	c->R11 = (uint32_t)c->Rip;
	c->Rip = (uint64_t)(uintptr_t)resume32;
	c->SegCs = 0x33;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	CONTEXT *c = ep->ContextRecord;
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	volatile int here;
	uint32_t len;
	if (getenv("IA32_TRACE")) {
		char b[160];
		int k = snprintf(b, sizeof b, "  [veh] %08lx rip=%llx cs=%x rsp=%llx flags=%lx\n", er->ExceptionCode,
				 (unsigned long long)c->Rip, (unsigned)c->SegCs, (unsigned long long)c->Rsp, c->ContextFlags);
		DWORD w;
		WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, k, &w, NULL);
	}
	if (!ftab_find(c->Rip, &len)) {
		/* int3 は Rip が次の命令を指して届くことがある */
		if (er->ExceptionCode == EXCEPTION_BREAKPOINT && ftab_find(c->Rip - 1, &len) && len == 1) {
			len = 0;
		} else {
			char buf[200];
			int k = snprintf(buf, sizeof buf, "!! 予期しない例外 %08lx rip=%llx cs=%x\n", er->ExceptionCode,
					 (unsigned long long)c->Rip, (unsigned)c->SegCs);
			DWORD w;
			WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, k, &w, NULL);
			return EXCEPTION_CONTINUE_SEARCH;
		}
	}
	ex.n++;
	ex.code = er->ExceptionCode;
	ex.info0 = er->NumberParameters > 0 ? er->ExceptionInformation[0] : 0;
	ex.info1 = er->NumberParameters > 1 ? er->ExceptionInformation[1] : 0;
	ex.rip = c->Rip, ex.rsp = c->Rsp, ex.cs = c->SegCs, ex.ss = c->SegSs;
	ex.fs = c->SegFs, ex.gs = c->SegGs, ex.ds = c->SegDs, ex.es = c->SegEs;
	ex.veh_rsp = (uint64_t)(uintptr_t)&here;
	if (c->Rip == (uint64_t)(uintptr_t)&F_int80)
		c->Rax = (uint32_t)c->Rax + 1000;
	if (ex.fs_restore && c->Rip == (uint64_t)(uintptr_t)&F_sfs) {
		/* %fs のベースを入れ直して同じ命令からやり直す。続けて 100 回落ちたら諦めて飛ばす */
		if (++ex.fs_refaults < 100) {
			__asm__ volatile("wrfsbase %0" : : "r"(ex.fs_want) : "memory");
			to_compat(c);
			return EXCEPTION_CONTINUE_EXECUTION;
		}
		c->Rax = 0xfa17fa17;
	} else if (c->Rip == (uint64_t)(uintptr_t)&F_sfs || c->Rip == (uint64_t)(uintptr_t)&F_sgs) {
		c->Rax = 0xfa17fa17;
	}
	c->Rip += len;
	to_compat(c);
	return EXCEPTION_CONTINUE_EXECUTION;
}

static const char *codename(DWORD c)
{
	switch (c) {
	case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
	case EXCEPTION_BREAKPOINT: return "BREAKPOINT";
	case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
	case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
	case 0x4000001f /* STATUS_WX86_BREAKPOINT */: return "WX86_BREAKPOINT";
	default: return "?";
	}
}

static void show_ex(const char *what)
{
	if (!ex.n) {
		printf("  %-14s 例外なし\n", what);
		return;
	}
	printf("  %-14s %08lx %s info=%llx,%llx rip=%llx rsp=%llx cs=%llx ss=%llx ds=%llx es=%llx fs=%llx gs=%llx\n", what,
	       ex.code, codename(ex.code), (unsigned long long)ex.info0, (unsigned long long)ex.info1,
	       (unsigned long long)ex.rip, (unsigned long long)ex.rsp, (unsigned long long)ex.cs,
	       (unsigned long long)ex.ss, (unsigned long long)ex.ds, (unsigned long long)ex.es,
	       (unsigned long long)ex.fs, (unsigned long long)ex.gs);
}

static uint32_t run(int slot, void (*fn)(void), struct regs *in)
{
	struct regs *r = &regsv[slot];
	if (in)
		*r = *in;
	else
		memset(r, 0, sizeof *r);
	memset(&ex, 0, offsetof(__typeof__(ex), fs_restore));
	return enter32((void *)fn, stack_top(slot), r);
}

typedef NTSTATUS(NTAPI *NtSetInformationProcess_t)(HANDLE, ULONG, PVOID, ULONG);
typedef NTSTATUS(NTAPI *NtSetLdtEntries_t)(ULONG, ULONG, ULONG, ULONG, ULONG, ULONG);

/* ---- 5. 回り続けるスレッド ---- */
static volatile LONG stop_spin;
struct spin {
	int slot, gs;
	long long iters, revert_fault, revert_silent, restored;
	uint32_t last_silent;
	int first_ms;
};

static DWORD WINAPI spin_thread(void *arg)
{
	struct spin *s = arg;
	uint32_t *blk = tlsblk[s->slot];
	blk[0] = 0x51000000u | (uint32_t)s->slot;
	struct regs in = {0};
	ULONGLONG t0 = GetTickCount64();
	s->first_ms = -1;
	ex.fs_restore = !s->gs;
	ex.fs_want = (uint64_t)(uintptr_t)blk;
	while (!stop_spin) {
		in.flags = s->gs ? 2 : 1;
		in.fsbase = in.gsbase = (uint64_t)(uintptr_t)blk;
		in.esi = in.edi = blk[0];
		in.ecx = 50 * 1000 * 1000;
		ex.fs_refaults = 0;
		uint32_t rc = run(s->slot, s->gs ? r_spin_gs : r_spin_fs, &in);
		struct regs *o = &regsv[s->slot];
		s->iters += in.ecx - o->o_ecx;
		/* run は ex.n を 0 にしてから入る。%fs は VEH が入れ直して続けた回数 */
		if (!s->gs && rc == 0)
			s->restored += ex.n;
		if (rc == 1) {
			if (s->first_ms < 0)
				s->first_ms = (int)(GetTickCount64() - t0);
			if (o->o_edx == 0xfa17fa17)
				s->revert_fault++;
			else {
				s->revert_silent++;
				s->last_silent = o->o_edx;
			}
		}
	}
	return 0;
}

static void spin_test(int gs, int ms)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	int n = (int)si.dwNumberOfProcessors * 2;
	if (n > NSTK - 8)
		n = NSTK - 8;
	static struct spin sp[NSTK];
	HANDLE th[NSTK];
	stop_spin = 0;
	for (int i = 0; i < n; i++) {
		memset(&sp[i], 0, sizeof sp[i]);
		sp[i].slot = 8 + i;
		sp[i].gs = gs;
		th[i] = CreateThread(NULL, 0, spin_thread, &sp[i], 0, NULL);
	}
	Sleep(ms);
	stop_spin = 1;
	for (int i = 0; i < n; i += MAXIMUM_WAIT_OBJECTS) {
		int k = n - i < MAXIMUM_WAIT_OBJECTS ? n - i : MAXIMUM_WAIT_OBJECTS;
		WaitForMultipleObjects(k, th + i, TRUE, INFINITE);
	}
	long long it = 0, rf = 0, rs = 0, re = 0;
	uint32_t ls = 0;
	int fm = -1;
	for (int i = 0; i < n; i++) {
		it += sp[i].iters, rf += sp[i].revert_fault, rs += sp[i].revert_silent, re += sp[i].restored;
		if (sp[i].revert_silent)
			ls = sp[i].last_silent;
		if (sp[i].first_ms >= 0 && (fm < 0 || sp[i].first_ms < fm))
			fm = sp[i].first_ms;
		CloseHandle(th[i]);
	}
	printf("  %s: スレッド %d、%d ms、読んだ回数 %lld\n", gs ? "%gs" : "%fs", n, ms, it);
	printf("    消えて例外になった %lld 回、黙って別の値を読んだ %lld 回 (最後の値 %08x)、例外で入れ直して続けた %lld 回、最初は %d ms\n",
	       rf, rs, ls, re, fm);
}

/* ---- 6. %gs を TEB 以外にした互換モードの例外 (子プロセス) ---- */
static int child_gsexc(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);
	tlsblk[1][0] = 0x6500beef;
	tlsblk[2][0] = 0x6400beef;
	struct regs in = {0};
	in.flags = 3;
	in.gsbase = (uint64_t)(uintptr_t)tlsblk[1];
	in.fsbase = (uint64_t)(uintptr_t)tlsblk[2];
	printf("  (子) %%gs のベースを %p にして int3\n", (void *)tlsblk[1]);
	uint32_t rc = run(1, r_int3_rd, &in);
	show_ex("int3");
	printf("  (子) 戻った: eax(%%fs:0)=%08x ebx(%%gs:0)=%08x rc=%08x\n", regsv[1].o_eax, regsv[1].o_ebx, rc);
	return 0;
}

/* 4a の試しの置き場: lo (4GB より下)、0x20000000 と 0x320000000 (下位 32 ビットが同じ) */
static uint32_t *probe_bufs(void)
{
	uint32_t *lo = tlsblk[3];
	lo[0] = 0x10101010;
	uint32_t *lo2 = VirtualAlloc((void *)0x20000000, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	uint32_t *hi = VirtualAlloc((void *)0x320000000ull, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (lo2)
		lo2[0] = 0x20202020;
	if (hi)
		hi[0] = 0x32323232;
	if (!lo2 || !hi)
		printf("  (0x20000000 か 0x320000000 を確保できない: %p %p)\n", (void *)lo2, (void *)hi);
	return lo;
}

/* 4a の %gs: 例外が起きると Windows が TEB と思って %gs を読むので子で */
static int child_gsrd(const char *m)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);
	uint32_t *lo = probe_bufs();
	struct regs in = {0};
	if (!strcmp(m, "lo"))
		in.flags = 2, in.gsbase = (uint64_t)(uintptr_t)lo;
	else if (!strcmp(m, "hi"))
		in.flags = 2, in.gsbase = 0x320000000ull;
	run(0, r_rdgs, &in);
	printf("  (子 gs=%s) %%gs:0=%08x (lo は 10101010、hi は 32323232 / 20202020、none は TEB の %08x か下位 32 ビットの所)\n", m,
	       regsv[0].o_eax, *(uint32_t *)NtCurrentTeb());
	show_ex("");
	return 0;
}

/* 4b の %gs: セレクタを 1 つ入れる */
static int child_lgs(unsigned sel)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);
	struct regs in = {0};
	in.ecx = sel;
	run(0, r_lgs, &in);
	printf("  gs<-%02x: %%gs=%x %%gs:0=%08x", sel, regsv[0].o_ebx, regsv[0].o_eax);
	if (ex.n)
		printf("  例外 %d 回 最後 %08lx %s rip=%s", ex.n, ex.code, codename(ex.code),
		       ex.rip == (uintptr_t)&F_lgs ? "mov" : ex.rip == (uintptr_t)&F_rgs ? "読み" : "?");
	printf("\n");
	return 0;
}

static int child_spin_gs(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);
	spin_test(1, 3000);
	return 0;
}

static DWORD run_child(const char *arg);
static DWORD run_child(const char *arg)
{
	char exe[MAX_PATH], cmd[MAX_PATH + 32];
	GetModuleFileNameA(NULL, exe, sizeof exe);
	snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, arg);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		printf("  CreateProcess に失敗 %lu\n", GetLastError());
		return (DWORD)-1;
	}
	WaitForSingleObject(pi.hProcess, 60000);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return code;
}

/* ---- 8. %gs:0x30 ---- */
static volatile uint32_t wait_teb_self;
static DWORD WINAPI wait_teb_thread(void *arg)
{
	(void)arg;
	wait_teb_self = (uint32_t)(uintptr_t)NtCurrentTeb();
	return run(3, r_wait_teb, NULL);
}

struct spint {
	int slot;
	long long iters, bad;
	uint32_t last;
};
static DWORD WINAPI spin_teb_thread(void *arg)
{
	struct spint *s = arg;
	uint32_t teb = (uint32_t)(uintptr_t)NtCurrentTeb();
	while (!stop_spin) {
		struct regs in = {0};
		in.esi = teb;
		in.ecx = 50 * 1000 * 1000;
		uint32_t rc = run(s->slot, r_spin_teb, &in);
		s->iters += in.ecx - regsv[s->slot].o_ecx;
		if (rc == 1)
			s->bad++, s->last = regsv[s->slot].o_edx;
	}
	return 0;
}
static void spin_teb_test(int ms)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	int n = (int)si.dwNumberOfProcessors * 2;
	if (n > NSTK - 8)
		n = NSTK - 8;
	static struct spint sp[NSTK];
	HANDLE th[NSTK];
	stop_spin = 0;
	for (int i = 0; i < n; i++) {
		memset(&sp[i], 0, sizeof sp[i]);
		sp[i].slot = 8 + i;
		th[i] = CreateThread(NULL, 0, spin_teb_thread, &sp[i], 0, NULL);
	}
	Sleep(ms);
	stop_spin = 1;
	for (int i = 0; i < n; i += MAXIMUM_WAIT_OBJECTS) {
		int k = n - i < MAXIMUM_WAIT_OBJECTS ? n - i : MAXIMUM_WAIT_OBJECTS;
		WaitForMultipleObjects(k, th + i, TRUE, INFINITE);
	}
	long long it = 0, bad = 0;
	uint32_t last = 0;
	for (int i = 0; i < n; i++) {
		it += sp[i].iters, bad += sp[i].bad;
		if (sp[i].bad)
			last = sp[i].last;
		CloseHandle(th[i]);
	}
	printf("  回り続けるスレッド %d 本、%d ms: %%gs:0x30 を %lld 回読み、自分の TEB でなかったのは %lld 回 (最後 %08x)\n", n, ms,
	       it, bad, last);
}

/* ---- 3. 別のスレッドから止めて文脈を変える ---- */
static DWORD WINAPI wait_thread(void *arg)
{
	(void)arg;
	return run(2, r_wait, NULL);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "gsexc"))
		return child_gsexc();
	if (argc > 1 && !strcmp(argv[1], "spings"))
		return child_spin_gs();
	if (argc > 2 && !strcmp(argv[1], "gsrd"))
		return child_gsrd(argv[2]);
	if (argc > 2 && !strcmp(argv[1], "lgs"))
		return child_lgs((unsigned)strtoul(argv[2], NULL, 0));
	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);
	printf("enter32=%p exit64=%p stacks=%p TEB=%p\n", (void *)enter32, (void *)exit64, (void *)stacks,
	       (void *)NtCurrentTeb());

	/* 1 */
	printf("[1] 入って出る\n");
	uint32_t v = run(0, r_sel, NULL);
	struct regs *o = &regsv[0];
	printf("  cs=%x ss=%x ds=%x es=%x fs=%x gs=%x\n", v & 0xffff, v >> 16, o->o_ebx & 0xffff, o->o_ebx >> 16,
	       o->o_ecx & 0xffff, o->o_ecx >> 16);

	/* 2 */
	printf("[2] 互換モードの例外\n");
	v = run(0, r_int80, NULL);
	show_ex("int $0x80");
	printf("    続けた後: eax=%u (41+1000 なら VEH の値が届いた) cs=%x\n", v, o->o_ebx);
	v = run(0, r_int3, NULL);
	show_ex("int3");
	printf("    続けた後: eax=%u cs=%x\n", v, o->o_ebx);
	v = run(0, r_ud2, NULL);
	show_ex("ud2");
	printf("    続けた後: eax=%u cs=%x\n", v, o->o_ebx);
	v = run(0, r_avr, NULL);
	show_ex("読み 0x10");
	printf("    続けた後: eax=%u cs=%x\n", v, o->o_ebx);
	v = run(0, r_avw, NULL);
	show_ex("書き 0x20");
	printf("    続けた後: eax=%u cs=%x\n", v, o->o_ebx);
	v = run(0, r_stack, NULL);
	show_ex("スタック");
	{
		uint32_t esp = o->o_ecx;
		uint8_t *p = (uint8_t *)(uintptr_t)esp;
		int low = 0;
		for (int i = 1; i <= 8192; i++)
			if (p[-i] != 0xab)
				low = i;
		printf("    int3 の時の esp=%x、例外の記録が書いた深さ: esp-%d まで。VEH の rsp=%llx (esp との差 %lld)\n", esp,
		       low, (unsigned long long)ex.veh_rsp, (long long)ex.veh_rsp - (long long)esp);
	}

	/* 3 */
	printf("[3] 別のスレッドから SuspendThread / GetThreadContext / SetThreadContext\n");
	{
		HANDLE t = CreateThread(NULL, 0, wait_thread, NULL, 0, NULL);
		Sleep(300);
		SuspendThread(t);
		CONTEXT c = {0};
		c.ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
		BOOL g = GetThreadContext(t, &c);
		printf("  GetThreadContext=%d rip=%llx rsp=%llx cs=%x ss=%x fs=%x gs=%x rbx=%llx\n", g,
		       (unsigned long long)c.Rip, (unsigned long long)c.Rsp, c.SegCs, c.SegSs, c.SegFs, c.SegGs,
		       (unsigned long long)c.Rbx);
		/* 止めて読むだけなら、そのまま互換モードで続くか */
		ResumeThread(t);
		Sleep(100);
		SuspendThread(t);
		CONTEXT c2 = {0};
		c2.ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
		GetThreadContext(t, &c2);
		printf("  読むだけで続けた後: rip=%llx cs=%x (まだ回っていれば r_wait の中)\n", (unsigned long long)c2.Rip, c2.SegCs);
		c = c2;
		c.Rbx = 0x1234;
		if (!getenv("IA32_DIRECT")) {
			c.R11 = (uint32_t)c.Rip;
			c.Rip = (uint64_t)(uintptr_t)resume32;
			c.SegCs = 0x33;
		}
		BOOL s = SetThreadContext(t, &c);
		ResumeThread(t);
		DWORD w = WaitForSingleObject(t, 5000);
		DWORD code = 0;
		GetExitCodeThread(t, &code);
		printf("  SetThreadContext=%d 待ち=%s 戻り値=%lx (0x1234 なら届いた) その後の cs=%x\n", s,
		       w == WAIT_OBJECT_0 ? "終わった" : "終わらない", code, regsv[2].o_ecx);
		CloseHandle(t);
	}

	/* 4a */
	printf("[4a] 64 ビットで wr*base したベースを互換モードが使うか (%%gs は子プロセスで)\n");
	{
		struct regs in = {0};
		uint32_t *lo = probe_bufs();
		in.flags = 1;
		in.fsbase = (uint64_t)(uintptr_t)lo;
		run(0, r_rdfs, &in);
		printf("  fs=lo: %%fs:0=%08x (10101010 なら使う)\n", o->o_eax);
		show_ex("");
		in.fsbase = 0x320000000ull;
		run(0, r_rdfs, &in);
		printf("  fs=hi: %%fs:0=%08x (32323232 なら 64 ビットのまま、20202020 なら下位 32 ビットに切る)\n", o->o_eax);
		show_ex("");
		run(0, r_rdfs, NULL);
		printf("  何もしない: %%fs:0=%08x\n", o->o_eax);
		show_ex("");
		static const char *gsm[] = {"gsrd lo", "gsrd hi", "gsrd none"};
		for (int i = 0; i < 3; i++)
			printf("  子 (%s) の終了コード %08lx\n", gsm[i], run_child(gsm[i]));
	}

	/* 4b */
	printf("[4b] 互換モードで入れたセレクタ (%%gs は 1 つずつ子プロセスで)\n");
	{
		static const uint32_t sels[] = {0, 0x2b, 0x23, 0x53, 0x63, 0x6b, 0x73, 0x7b, 0x07, 0x0f};
		for (unsigned i = 0; i < sizeof sels / sizeof sels[0]; i++) {
			struct regs in = {0};
			in.ecx = sels[i];
			run(0, r_lfs, &in);
			printf("  fs<-%02x: %%fs=%x %%fs:0=%08x", sels[i], o->o_ebx, o->o_eax);
			if (ex.n)
				printf("  例外 %d 回 最後 %08lx %s rip=%s", ex.n, ex.code, codename(ex.code),
				       ex.rip == (uintptr_t)&F_lfs ? "mov" : ex.rip == (uintptr_t)&F_rfs ? "読み" : "?");
			printf("\n");
		}
		for (unsigned i = 0; i < sizeof sels / sizeof sels[0]; i++) {
			char a[32];
			snprintf(a, sizeof a, "lgs %u", sels[i]);
			DWORD c = run_child(a);
			if (c)
				printf("  子 (gs<-%02x) の終了コード %08lx\n", sels[i], c);
		}
		uint8_t *teb = (uint8_t *)NtCurrentTeb();
		printf("  参考: TEB=%p *(u32*)TEB=%08x *(u32*)(TEB+0x2000)=", (void *)teb, *(uint32_t *)teb);
		MEMORY_BASIC_INFORMATION mbi;
		if (VirtualQuery(teb + 0x2000, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT)
			printf("%08x\n", *(uint32_t *)(teb + 0x2000));
		else
			printf("(無い)\n");
	}
	/* 4c */
	printf("[4c] LDT と instrumentation callback\n");
	{
		HMODULE nt = GetModuleHandleA("ntdll.dll");
		NtSetInformationProcess_t sip = (NtSetInformationProcess_t)GetProcAddress(nt, "NtSetInformationProcess");
		NtSetLdtEntries_t sle = (NtSetLdtEntries_t)GetProcAddress(nt, "NtSetLdtEntries");
		struct {
			ULONG start, length;
			uint32_t ent[2];
		} ldt = {0, 8, {0x0000ffff, 0x00cff200}}; /* 読み書きのデータ、ベース 0、4GB、DPL3 */
		NTSTATUS st = sip(GetCurrentProcess(), 10 /* ProcessLdtInformation */, &ldt, sizeof ldt);
		printf("  ProcessLdtInformation: %08lx\n", (unsigned long)st);
		if (sle) {
			st = sle(0x07, 0x0000ffff, 0x00cff200, 0, 0, 0);
			printf("  NtSetLdtEntries: %08lx\n", (unsigned long)st);
		} else
			printf("  NtSetLdtEntries: ntdll に無い\n");
		struct {
			ULONG version, reserved;
			PVOID callback;
		} icb = {0, 0, (PVOID)icb_stub};
		st = sip(GetCurrentProcess(), 40 /* ProcessInstrumentationCallback */, &icb, sizeof icb);
		printf("  ProcessInstrumentationCallback: %08lx\n", (unsigned long)st);
		if (st == 0) {
			Sleep(0);
			icb.callback = NULL;
			st = sip(GetCurrentProcess(), 40, &icb, sizeof icb);
			printf("    外した: %08lx\n", (unsigned long)st);
		}
	}

	/* 4d */
	printf("[4d] 互換モードの int3 をまたいで %%fs のベースが残るか\n");
	{
		uint32_t *lo = tlsblk[4];
		lo[0] = 0x44444444;
		struct regs in = {0};
		in.flags = 1;
		in.fsbase = (uint64_t)(uintptr_t)lo;
		run(0, r_int3_rd, &in);
		show_ex("int3");
		printf("  int3 の後: %%fs:0=%08x (44444444 なら残った)\n", o->o_eax);
	}

	/* 5 */
	printf("[5] 回り続けるスレッドのベース\n");
	ex.fs_restore = 0;
	spin_test(0, 3000);
	printf("  %%gs は子プロセスで:\n");
	DWORD code = run_child("spings");
	printf("  子の終了コード %08lx\n", code);

	/* 8 */
	printf("[8] 互換モードの %%gs:N で TEB を読めるか (TEB が 4GB より下のとき)\n");
	{
		DWORD idx = TlsAlloc();
		TlsSetValue(idx, (void *)0x7155a1e5);
		uint32_t teb = (uint32_t)(uintptr_t)NtCurrentTeb();
		struct regs in = {0};
		in.esi = idx < 64 ? 0x1480 + 8 * idx : 0;
		run(0, r_teb, &in);
		printf("  TEB=%08x: %%gs:0x30=%08x、TLS の枠 %lu (%%gs:%#x)=%08x (7155a1e5 なら読める)\n", teb, o->o_eax, idx, in.esi,
		       o->o_ebx);
		in.edi = 1;
		run(0, r_teb, &in);
		printf("  int3 と VEH の後: %%gs:0x30=%08x 枠=%08x\n", o->o_eax, o->o_ebx);
		/* SetThreadContext でスタブを通した後 */
		HANDLE t = CreateThread(NULL, 0, wait_teb_thread, NULL, 0, NULL);
		Sleep(200);
		SuspendThread(t);
		CONTEXT c = {0};
		c.ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
		GetThreadContext(t, &c);
		c.Rbx = 2;
		c.R11 = (uint32_t)c.Rip;
		c.Rip = (uint64_t)(uintptr_t)resume32;
		c.SegCs = 0x33;
		SetThreadContext(t, &c);
		ResumeThread(t);
		WaitForSingleObject(t, 5000);
		printf("  SetThreadContext の後: %%gs:0x30=%08x (そのスレッドの TEB %08x)\n", regsv[3].o_ecx, wait_teb_self);
		CloseHandle(t);
		spin_teb_test(3000);
	}

	/* 7 */
	printf("[7] 互換モードから 64 ビットへ行って戻る重さ\n");
	{
		struct regs in = {0};
		LARGE_INTEGER f, a, b;
		QueryPerformanceFrequency(&f);
		in.ecx = 10 * 1000 * 1000;
		QueryPerformanceCounter(&a);
		run(0, r_lcall, &in);
		QueryPerformanceCounter(&b);
		double lc = (double)(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / in.ecx;
		QueryPerformanceCounter(&a);
		run(0, r_ncall, &in);
		QueryPerformanceCounter(&b);
		double nc = (double)(b.QuadPart - a.QuadPart) * 1e9 / f.QuadPart / in.ecx;
		printf("  lcall + lret: %.1f ns、call + ret: %.1f ns (1 回あたり)\n", lc, nc);
	}

	/* 6 */
	printf("[6] %%gs のベースを TEB 以外にした互換モードの int3 (子プロセス)\n");
	code = run_child("gsexc");
	printf("  子の終了コード %08lx\n", code);
	return 0;
}
