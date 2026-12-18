/*
 * Linux プログラムの開始: 64MB のスタックを持つスレッドを作り、argv/envp/auxv を積んでエントリに飛ぶ。
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "runtime.h"

struct start_args {
	struct linux_image *img;
	const char *execfn;
	int argc;
	char **argv;
	char **envp;
	void *rpc;
	u8 *stk; /* 自前で取ったスタック (ASLR のとき。NULL なら Windows のスレッドのスタック) */
	u64 stk_len;
};

u64 lkr_auxv[64];
size_t lkr_auxv_len;

#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_FLAGS 8
#define AT_ENTRY 9
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_PLATFORM 15
#define AT_HWCAP 16
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31
#define AT_SYSINFO 32
#define AT_SYSINFO_EHDR 33

static char *push_str(char **sp, const char *s)
{
	size_t n = strlen(s) + 1;
	*sp -= n;
	memcpy(*sp, s, n);
	return *sp;
}

static LONG linux_main(void *arg)
{
	struct start_args *sa = arg;
	struct linux_image *img = sa->img;
	int envc = 0;
	while (sa->envp[envc])
		envc++;
	/*
	 * スタックを使い切ったとき、Windows は例外の記録 (XSAVE を含めて数 KB) をそのスタックに積む。余白が無いと
	 * 積めずにプロセスごと終わり (0x80000001)、Linux のように SIGSEGV にならなかった (Python の faulthandler が
	 * sigaltstack で受けて報告する test_stack_overflow)。例外の処理のための余白を取っておく
	 */
	ULONG guarantee = 64 << 10;
	SetThreadStackGuarantee(&guarantee);
	/* このスレッドを最初の Linux のスレッドとして登録し、シグナルの処理方法とマスクを LKL のタスクから
	 * 読む (execve をまたいで引き継がれる) */
	thread_init_main(sa->rpc);
	sig_init_from_lkl();

	/* このスレッドのスタック (全体を確保済み) の、今のフレームより 1MB 下に初期スタックを組む。
	 * 組み立て中に呼ぶ関数 (LKL の syscall など) が使うスタックと重ならないように離す */
	char *sp = (char *)__builtin_frame_address(0) - (1 << 20);
	/* AT_EXECFN は Linux と同じく execve に渡された名前で、スタックの一番上に積む (argv[0] とは違うことがある) */
	char *execfn = push_str(&sp, sa->execfn ? sa->execfn : sa->argv[0]);
	char *platform = push_str(&sp, lkr_ia32 ? "i686" : "x86_64");
	/* 積んだ文字列の場所。引数と環境変数の数に上限は無い (rm * などで何千にもなる) */
	char **argv = malloc((sa->argc + envc + 1) * sizeof *argv), **envp = argv + sa->argc;
	if (!argv) {
		lkr_log("argv を積めません (argc=%d envc=%d)", sa->argc, envc);
		ExitProcess(127);
	}
	for (int i = sa->argc - 1; i >= 0; i--)
		argv[i] = push_str(&sp, sa->argv[i]);
	for (int i = envc - 1; i >= 0; i--)
		envp[i] = push_str(&sp, sa->envp[i]);
	sp -= 16;
	u8 *random = (u8 *)sp;
	for (int i = 0; i < 16; i++)
		random[i] = (u8)(GetTickCount64() * 2654435761u >> (i % 8));
	/* LKL には乱数のエントロピー源が無く、通常の getrandom は初期化を待って止まる。
	 * GRND_INSECURE (4) で待たずに取る */
	LK3(__lkl__NR_getrandom, random, 16, 4);
	vdso_init();
	/* /proc/self/maps の [stack]、[heap]、[vdso] */
	{
		ULONG_PTR lo, hi;
		GetCurrentThreadStackLimits(&lo, &hi);
		if (sa->stk) {
			lo = (ULONG_PTR)sa->stk;
			hi = lo + sa->stk_len;
		}
		maps_note_special(lo, hi, img->brk_start, lkr_ia32 ? ia32_vdso_base() : vdso_image());
	}
	/* AT_UID などは本当の資格情報 (glibc は AT_SECURE で、ld.so は環境変数の LD_* を捨てるかを決める) */
	u32 uid[3] = {0}, gid[3] = {0};
	LK3(__lkl__NR_getresuid, &uid[0], &uid[1], &uid[2]);
	LK3(__lkl__NR_getresgid, &gid[0], &gid[1], &gid[2]);
	if (lkr_verbose)
		lkr_log("エントリ 0x%llx へ (argc=%d)", (unsigned long long)img->entry, sa->argc);

	if (lkr_ia32) {
		/* i386: スタックの語は 4 バイト。32 ビットの vDSO (AT_SYSINFO_EHDR) と __kernel_vsyscall (AT_SYSINFO) を渡す */
		if ((u64)sp >= 0x100000000ull) {
			lkr_log("i386: スタック (0x%llx) が 4GB より上です", (unsigned long long)sp);
			ExitProcess(127);
		}
		u32 aux[][2] = {
			{AT_SYSINFO, (u32)ia32_sysinfo()}, {AT_SYSINFO_EHDR, (u32)ia32_vdso_base()}, {AT_PHDR, (u32)img->phdr}, {AT_PHENT, 32}, {AT_PHNUM, (u32)img->phnum},
			{AT_PAGESZ, PAGE_SZ}, {AT_BASE, (u32)img->base}, {AT_FLAGS, 0}, {AT_ENTRY, (u32)img->at_entry},
			{AT_UID, uid[0]}, {AT_EUID, uid[1]}, {AT_GID, gid[0]}, {AT_EGID, gid[1]},
			{AT_PLATFORM, (u32)(u64)platform}, {AT_HWCAP, 0x178bfbff}, {AT_CLKTCK, 100},
			{AT_SECURE, (u32)lk_exec_secure()}, {AT_RANDOM, (u32)(u64)random}, {AT_EXECFN, (u32)(u64)execfn},
			{AT_NULL, 0},
		};
		size_t nw = 1 + sa->argc + 1 + envc + 1 + sizeof aux / sizeof(u32);
		sp = (char *)(((u64)sp - nw * 4) & ~15ull);
		u32 *w = (u32 *)sp;
		*w++ = sa->argc;
		for (int i = 0; i < sa->argc; i++)
			*w++ = (u32)(u64)argv[i];
		*w++ = 0;
		for (int i = 0; i < envc; i++)
			*w++ = (u32)(u64)envp[i];
		*w++ = 0;
		memcpy(w, aux, sizeof aux);
		for (size_t i = 0; i < sizeof aux / sizeof aux[0] && i < 32; i++)
			lkr_auxv[2 * i] = aux[i][0], lkr_auxv[2 * i + 1] = aux[i][1];
		lkr_auxv_len = sizeof aux / sizeof aux[0] * 16;
		free(argv);
		if (lkr_verbose)
			lkr_log("i386: エントリ 0x%llx、esp 0x%llx", (unsigned long long)img->entry, (unsigned long long)sp);
		u16 fcw = 0x37f;
		u32 mxcsr = 0x1f80;
		__asm__ volatile("fninit\n\tfldcw %0\n\tldmxcsr %1" : : "m"(fcw), "m"(mxcsr));
		mem_stack_lazy(lkr_cur, (u64)sp); /* スタックの下を遅延にし、syscall のたびに伸ばす (sys.c) */
		lkr_ia32_enter(img->entry, (u64)sp);
	}

	u64 auxv[][2] = {
		{AT_PHDR, img->phdr}, {AT_PHENT, 56}, {AT_PHNUM, img->phnum},
		{AT_PAGESZ, PAGE_SZ}, {AT_BASE, img->base}, {AT_FLAGS, 0}, {AT_ENTRY, img->at_entry},
		{AT_UID, uid[0]}, {AT_EUID, uid[1]}, {AT_GID, gid[0]}, {AT_EGID, gid[1]},
		{AT_PLATFORM, (u64)platform}, {AT_HWCAP, 0x178bfbff}, {AT_CLKTCK, 100},
		{AT_SECURE, (u64)lk_exec_secure()}, {AT_RANDOM, (u64)random}, {AT_EXECFN, (u64)execfn},
		{AT_SYSINFO_EHDR, vdso_image()}, {AT_NULL, 0},
	};
	size_t nwords = 1 + sa->argc + 1 + envc + 1 + sizeof auxv / sizeof(u64);
	sp = (char *)(((u64)sp - nwords * 8) & ~15ull);
	u64 *w = (u64 *)sp;
	*w++ = sa->argc;
	for (int i = 0; i < sa->argc; i++)
		*w++ = (u64)argv[i];
	*w++ = 0;
	for (int i = 0; i < envc; i++)
		*w++ = (u64)envp[i];
	*w++ = 0;
	memcpy(w, auxv, sizeof auxv);
	/* /proc/self/auxv (procmaps.c) が答える */
	memcpy(lkr_auxv, auxv, sizeof auxv);
	lkr_auxv_len = sizeof auxv;
	free(argv);
	if (lkr_verbose >= 2) {
		u64 *v = (u64 *)sp;
		for (u64 i = 0; i < v[0]; i++)
			lkr_log("argv[%llu] @%p = \"%s\"", (unsigned long long)i, (void *)v[1 + i],
				(char *)v[1 + i]);
	}

	/*
	 * 浮動小数点の初期状態を Linux の既定にする。Windows のスレッドは x87 の制御語が 0x27f (53 ビットの精度) で
	 * 始まり、Linux (0x37f、64 ビット) と違う。long double の計算 (cosl など) の結果がずれていた (stress-ng の trig)。
	 * clone のスレッドは親の状態を受け継ぐ (thread.c が CONTEXT_FLOATING_POINT ごとコピーする。Linux と同じ)
	 */
	u16 fcw = 0x37f;
	u32 mxcsr = 0x1f80;
	__asm__ volatile("fninit\n\tfldcw %0\n\tldmxcsr %1" : : "m"(fcw), "m"(mxcsr));
	mem_stack_lazy(lkr_cur, (u64)sp); /* スタックの下を遅延にし、syscall のたびに伸ばす (sys.c) */
	u64 entry = img->entry;
	if (lk_ptrace_exec_pending() || (lk_ptrace_flags() & LKL_PTRACE_SYSCALL)) {
		/*
		 * トレースされている: execve の停止 (PTRACE_EVENT_EXEC か古いトレーサーへの SIGTRAP) と、PTRACE_SYSCALL なら
		 * execve の出口 (戻り値 0) を、新しいプログラムで報告する (Linux と同じ順)。プログラムは読み込み終え、最初の
		 * スタックも積んであるので、トレーサーはレジスタとメモリ (/proc/<pid>/auxv も) を読める。書き換えたら効かせる
		 */
		static CONTEXT c;
		memset(&c, 0, sizeof c);
		RtlCaptureContext(&c);
		c.Rip = entry;
		c.Rsp = (u64)sp;
		c.Rax = c.Rbx = c.Rcx = c.Rdx = c.Rsi = c.Rdi = c.Rbp = 0;
		c.R8 = c.R9 = c.R10 = c.R11 = c.R12 = c.R13 = c.R14 = c.R15 = 0;
		c.EFlags = 0x202;
		if (lk_ptrace_exec_pending())
			lk_ptrace_exec(&c);
		if (lk_ptrace_flags() & LKL_PTRACE_SYSCALL) {
			u64 regs[27];
			i64 none[6] = {0};
			sys_ptrace_regs(regs, 59 /* execve */, none);
			regs[10] = 0; /* rax */
			regs[16] = c.Rip;
			regs[19] = c.Rsp;
			lk_ptrace_publish(&c, 0);
			lk_ptrace_report(LKL_PTRACE_REPORT_EXIT, regs);
			lk_ptrace_publish(NULL, 0);
			c.Rip = regs[16];
			c.Rsp = regs[19];
		}
		entry = c.Rip;
		sp = (char *)c.Rsp;
	}
	__asm__ volatile("mov %0, %%rsp\n\t"
			 "xor %%ebp, %%ebp\n\t"
			 "xor %%edx, %%edx\n\t"
			 "xor %%eax, %%eax\n\t"
			 "jmp *%%rcx\n\t"
			 : : "S"(sp), "c"(entry) : "memory");
	__builtin_unreachable();
}

LONG lkr_call_on_stack(void *arg, LONG (*fn)(void *), u64 sp); /* trap.c */

static DWORD WINAPI linux_thread(void *arg)
{
	struct start_args *sa = arg;
	if (sa->stk) {
		/* 自前のスタックに移る。Windows には範囲を TEB で知らせる (thread.c の set_stack_bounds と同じ。clone のスレッドが
		 * glibc の mmap したスタックに移るのと同じ形。DeallocationStack は mem_stack_lazy が最初の syscall で合わせる) */
		NT_TIB *tib;
		__asm__("mov %%gs:0x30, %0" : "=r"(tib));
		tib->StackBase = sa->stk + sa->stk_len;
		tib->StackLimit = sa->stk;
		lkr_call_on_stack(sa, linux_main, ((u64)sa->stk + sa->stk_len - 64) & ~15ull);
	}
	return (DWORD)linux_main(sa);
}

void *linux_start(struct linux_image *img, const char *execfn, int argc, char **argv, char **envp, void *rpc)
{
	static struct start_args sa;
	sa = (struct start_args){img, execfn, argc, argv, envp, rpc};
	/* YDK_VIRGL=<vtest の受け側のソケット>: /dev/dri/renderD128 を virtio-gpu (virgl) に見せる (virtgpu.c。試し) */
	for (char **e = envp; e && *e; e++)
		if (!strncmp(*e, "YDK_VIRGL=", 10))
			vgpu_env(*e + 10);
	/*
	 * スタックは最初から全部確保する (Linux のコードはガードページを1ページずつ踏む前提で書かれていない)。
	 * 大きさは RLIMIT_STACK (Ubuntu の既定は 8MB。Linux もそこで SIGSEGV になる)。無制限や大きすぎるものは
	 * 64MB まで。Windows はコミットした分だけシステムのコミットの上限を使い、fork はそれを丸ごと複製する
	 * (以前はどのプロセスも 64MB をコミットしていて、Python の multiprocessing や Go の並列の試験で上限に達した)
	 */
	u64 rl[2] = {0, 0};
	u64 size = 8 << 20;
	if (LK4(__lkl__NR_prlimit64, 0, 3 /* RLIMIT_STACK */, 0, rl) == 0)
		size = rl[0] > (64ull << 20) ? (64ull << 20) : rl[0] < (1 << 20) ? (1 << 20) : rl[0];
	sys_rlimit_cpu_refresh(); /* RLIMIT_CPU は ydkproc が見る (sys.c) */
	/* 予備のひな形の複製で動くなら (ph.c の ASLR)、Windows のスレッドのスタックは番地が毎回同じになるので、スタックは
	 * 下限より上に自前で取る。Windows のスタックは移るまでの間だけ使う */
	if (lkr_aslr_lo && !lkr_ia32) {
		/* 大きさは Windows のスタックと同じ (ydkproc.exe の予約の 2MB より小さければ 2MB) */
		u64 len = PAGE_UP(size) < (2 << 20) ? (2 << 20) : PAGE_UP(size);
		sa.stk = aslr_alloc(len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		sa.stk_len = sa.stk ? len : 0;
	}
	if (sa.stk)
		return CreateThread(NULL, 1 << 20, linux_thread, &sa, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
	return CreateThread(NULL, (SIZE_T)PAGE_UP(size), linux_thread, &sa, 0, NULL);
}
