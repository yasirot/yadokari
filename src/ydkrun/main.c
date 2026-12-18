/*
 * ydkrun - LKL の上で静的リンクの Linux プログラムを1つ動かす (単一プロセス版、比較用)
 *
 * 使い方: ydkrun.exe [-v|-vv] [--no-fast] rootfs.img /bin/プログラム [引数...]
 *
 * LKL と Linux プログラムを同じ Windows プロセスに置く。LKL は nommu なので、Linux 側の
 * ポインタをそのまま LKL の syscall に渡せる (direct.c)。Linux プログラムは LKL の host0 の
 * スレッドとして動く。プロセスを分ける構成は ydkd / ydkproc。
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "../runtime/runtime.h"
#include "../boot/boot.h"

/* --- LKL を直接呼ぶ ---------------------------------------------------------- */
i64 lk_syscall(long nr, i64 *args)
{
	return lkl_syscall(nr, (long long *)args);
}

void lk_exit(int code)
{
	/* Linux のスレッドを終え、main が終了コードを受け取る */
	trap_exit_thread(code);
}

/* 単一プロセス版はシグナルを LKL と受け渡さない (Linux のプログラムは host0 のスレッドなので、
 * 処理方法をコピーすると host0 のものが変わってしまう)。例外によるシグナルだけを扱う */
int lk_sig_fetch(struct lk_siginfo *out)
{
	return 0;
}

int lk_sig_queued(void)
{
	return 0;
}

void lk_sig_mask_changed(u64 mask)
{
}

int lk_sig_init(u64 act[64][4], u64 *mask)
{
	for (int s = 1; s <= 64; s++) {
		u64 l[3] = {0, 0, 0};
		i64 a[6] = {s, 0, (i64)l, 8, 0, 0};
		act[s - 1][0] = (u64)lk_syscall(__lkl__NR_rt_sigaction, a);
		act[s - 1][1] = l[0];
		act[s - 1][2] = l[1];
		act[s - 1][3] = l[2];
	}
	i64 a[6] = {0 /* SIG_BLOCK */, 0, (i64)mask, 8, 0, 0};
	*mask = 0;
	i64 r = lk_syscall(__lkl__NR_rt_sigprocmask, a);
	return r < 0 ? (int)r : 0;
}

void lk_sigexit(int sig)
{
	trap_exit_thread(128 + sig);
}

int lk_sigexit_traced(int sig, int code, u64 addr)
{
	return 1; /* 単一プロセス版は ptrace を扱わない */
}

/* 単一プロセス版は ydkd に外から終わらされない */
int lk_kill_robust_requested(void)
{
	return 0;
}

void lk_kill_robust_done(const u64 (*wake)[2], int n)
{
}

/* seccomp のフィルタを入れてよいか (ydkproc は ydkd に聞く。単一プロセス版は execve が無いので覚えなくてよい) */
i64 lk_seccomp_may(int tsync)
{
	(void)tsync;
	if (LK1(__lkl__NR_prctl, 39 /* PR_GET_NO_NEW_PRIVS */) == 1)
		return 2;
	u32 hdr[2] = {0x20080522, 0}, cap[6] = {0};
	return LK2(__lkl__NR_capget, hdr, cap) == 0 && (cap[0] & (1u << 21 /* CAP_SYS_ADMIN */)) ? 1 : 0;
}

/* 単一プロセス版は fork / execve / スレッドを扱わない */
i64 lk_fork(u64 flags)
{
	return -38; /* ENOSYS */
}

i64 lk_execveat(int dirfd, const char *path, char *const *argv, char *const *envp, int flags)
{
	return -38;
}

void *lk_thread_new(long *tid)
{
	*tid = -38;
	return NULL;
}

void lk_thread_attach(void *rpc)
{
}

void lk_thread_owner(void)
{
}

void lk_native_wait(int on)
{
}

void lk_thread_poke(void *rpc)
{
}

void *lk_thread_sigevent(void *rpc)
{
	return NULL;
}

void lk_thread_exit(void *rpc, int code)
{
}

int lk_thread_exit_call(void *rpc, int code, u64 utime_ns, u64 stime_ns)
{
	return 0;
}

void lk_thread_detach(void *rpc)
{
}

void lk_thread_close(void *rpc)
{
}

void lk_thread_drop(void *rpc)
{
}

/* vfork を同じプロセスの中で動かすのは ydkproc だけ (lk_fork が ENOSYS なので、ここには来ない) */
void *lk_vfork_new(u64 flags, long *tid)
{
	(void)flags;
	*tid = -38;
	return NULL;
}

i64 lk_vfork_done(void *rpc, unsigned long wtid)
{
	(void)rpc;
	(void)wtid;
	return -38;
}

void lk_vfork_release(void *rpc, int how, int code)
{
	(void)rpc;
	(void)how;
	(void)code;
}

/* 単一プロセス版は共有メモリの区画を作らない (MAP_SHARED は私有の写像で代用、shmat は ENOSYS) */
i64 lk_shm_get(int kind, i64 a, i64 b, HANDLE *section, u64 *gid, u64 *size)
{
	return -38;
}

i64 lk_shm_sync(u64 gid, u64 off, u64 len)
{
	return -38;
}

u64 lk_shm_fsize(void)
{
	return 0;
}

u64 lk_shm_lazy(void)
{
	return 0;
}

u64 lk_shm_nowrite(void)
{
	return 0;
}

i64 lk_shm_remap(u64 gid, u64 need, HANDLE have, HANDLE *section, u64 *ngid, u64 *size)
{
	return -38;
}

i64 lk_shm_detached(void)
{
	return -38;
}

i64 lk_shm_fault(u64 gid, u64 off, u64 len)
{
	(void)gid;
	(void)off;
	(void)len;
	return -38;
}

i64 lk_dxg_event(i64 efd, void *event)
{
	return -38;
}

i64 lk_dxg_share(void *nt, u64 size)
{
	return -38;
}

i64 lk_dxg_import(i64 fd)
{
	return -38;
}

i64 lk_dxg_size(i64 fd)
{
	return -38;
}

i64 lk_futex_shared(int op, u64 gid, u64 off, u32 bitset, i64 n_or_timeout)
{
	return -38;
}

i64 lk_scan_get(int fd, u64 key, u64 **out, u64 *id)
{
	if (id)
		memset(id, 0, 5 * sizeof(u64));
	return -38;
}

i64 lk_scan_get_id(const u64 *id, u64 key, u64 **out)
{
	return -38;
}

i64 lk_scan_get_many(const u64 *q, u64 k, i64 *cnt, u64 **ents)
{
	return -38;
}

void lk_scan_put_id(const u64 *id, u64 key, const u64 *ents, u64 n)
{
}

i64 lk_debug_me(u64 teb_off, u64 trap, u64 kstack_size)
{
	return -38;
}

int lk_exec_secure(void)
{
	return 0;
}

u32 lk_ptrace_flags(void)
{
	return 0;
}

i64 lk_ptrace_report(int op, u64 *regs)
{
	return -38;
}

void lk_ptrace_publish(const void *at, int tag)
{
}

void lk_ptrace_fsbase(u64 v)
{
}

int lk_ptrace_exec_pending(void)
{
	return 0;
}

i64 lk_ptrace_exec(struct _CONTEXT *c)
{
	return -38;
}

void lk_sigfault_traced(struct _CONTEXT *c, int sig, int code, u64 addr)
{
}

i64 lk_ptrace_mem(int fd, u64 addr, void *buf, u64 len, int write)
{
	return -22;
}

void lk_scan_put(int fd, u64 key, const u64 *ents, u64 n, u64 *id)
{
	if (id)
		memset(id, 0, 5 * sizeof(u64));
}

/*
 * Linux のプログラムは ydkrun のスレッドで動くので、プロセスの CPU 時間とメモリはこのプロセスのもの
 * (lkl_host_ops.task_cputime / task_mem。patches/lkl/0034)。スレッドごとの時間は LKL に任せる
 */
static int run_task_cputime(int pid, int group, unsigned long long *utime, unsigned long long *stime)
{
	FILETIME c, e, k, u;
	if (!group || !GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
		return -3; /* ESRCH */
	*utime = (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime) * 100;
	*stime = (((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) * 100;
	return 0;
}

static int run_task_mem(int pid, struct lkl_task_mem *mem)
{
	return win_task_mem(GetCurrentProcess(), mem);
}

int main(int argc, char **argv)
{
	lkr_progname = "ydkrun";
	lkl_host_ops.task_cputime = run_task_cputime;
	lkl_host_ops.task_mem = run_task_mem;
	int ai = 1;
	if (ai < argc && !strcmp(argv[ai], "-v")) {
		lkr_verbose = 1;
		ai++;
	} else if (ai < argc && !strcmp(argv[ai], "-vv")) {
		lkr_verbose = 2; /* syscall を1つずつ表示する */
		ai++;
	}
	if (ai < argc && !strcmp(argv[ai], "--no-fast")) {
		lkr_nofast = 1; /* 速い経路を使わず、すべて int3 で受ける (比較用) */
		ai++;
	}
	if (argc - ai < 2) {
		fprintf(stderr, "使い方: ydkrun [-v|-vv] [--no-fast] rootfs.img /bin/プログラム [引数...]\n");
		return 2;
	}
	if (boot_kernel(argv[ai], lkr_verbose) < 0)
		return 1;
	win_task_mem_base(GetCurrentProcess()); /* カーネル (lkl.dll と LKL のメモリ) までは VmSize に数えない */
	if (console_setup(0) < 0) {
		lkr_log("標準入出力を用意できません");
		return 1;
	}
	if (!strcmp(argv[ai + 1], "--bench-lkl")) {
		/* LKL の syscall そのものの費用 (トラップや変換を含まない) */
		LARGE_INTEGER f, t0, t1;
		QueryPerformanceFrequency(&f);
		const int n = 200000;
		for (int round = 0; round < 2; round++) {
			QueryPerformanceCounter(&t0);
			for (int i = 0; i < n; i++)
				boot_sys(__lkl__NR_getppid, 0, 0, 0, 0);
			QueryPerformanceCounter(&t1);
			lkr_log("lkl_syscall(getppid) x%d: %.0f ns/回", n,
				(double)(t1.QuadPart - t0.QuadPart) * 1e9 / f.QuadPart / n);
		}
		TerminateProcess(GetCurrentProcess(), 0);
	}

	static struct linux_image img;
	lkr_exe = argv[ai + 1];
	/* /proc/self/exe は LKL が答える。ydkd の execve と同じく実行ファイルを LKL に開かせ、プロセスの実行ファイルにする
	 * (patches/lkl/0026。ydkrun の LKL のタスクはどれも host0 のスレッドで、メモリの写像を共有する) */
	if (boot_sys(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_OPEN, LKL_AT_FDCWD, (long long)lkr_exe, 0) == 0)
		boot_sys(__lkl__NR_host_task_exec_creds, 0, -1, LKL_EXEC_CREDS_DONE, 0);
	sys_early_init();
	if (elf_load(argv[ai + 1], &img) < 0)
		return 127;
	trap_init(&img);
	sys_init(&img);

	static char *envp[] = {
		"PATH=/bin:/sbin:/usr/bin:/usr/sbin", "HOME=/root", "TERM=dumb", "USER=root",
		"SHELL=/bin/sh", NULL,
	};
	HANDLE th = linux_start(&img, NULL, argc - ai - 1, argv + ai + 1, envp, NULL);
	WaitForSingleObject(th, INFINITE);
	DWORD code = 0;
	GetExitCodeThread(th, &code);

	/* 書き込み側を全部閉じると、中継スレッドが残りを出し切って終わる */
	console_finish();
	boot_sys(__lkl__NR_sync, 0, 0, 0, 0);
	if (lkr_verbose)
		lkr_log("終了コード %lu", code);
	/* ExitProcess は他のスレッドを止めてから DLL の後始末を走らせる。止めた LKL のスレッドが
	 * ロックを持っていると後始末が待ち続けるので、後始末なしで終わる */
	TerminateProcess(GetCurrentProcess(), code);
	return (int)code;
}
