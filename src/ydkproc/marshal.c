/*
 * syscall の引数の詰め替え。
 *
 * ydkd の LKL は ydkproc のメモリを読めないので、ポインタ引数が指すバッファをスロットの
 * データ部にコピーし、ポインタをデータ部の中を指すように書き換えてから送る。戻ってきたら、
 * LKL が書いたバッファを元の場所に書き戻す。
 *
 * どの引数がポインタで、入力か出力か、大きさがいくつかは、LKL (asm-generic) の syscall 番号ごとの
 * 表 (mtab) に書く。表に無い syscall は LKL に渡さず -ENOSYS にする (生のポインタが LKL に
 * 届くと、ydkd の中の同じ番地を読み書きしてしまうため)。iovec、msghdr、pselect6 の
 * シグナルマスク、ioctl / fcntl / prctl のように中身や命令によって形が変わるものは個別に扱う。
 *
 * 1回の syscall で使えるのはデータ部 (約 2MB) まで。read / write とその iovec 版は、データ部に入る
 * 大きさに分けて繰り返す (big_rw)。recvfrom などの長さは切り詰めて (短い読み書きとして) 送る。
 * それ以外で入りきらないものは -ENOMEM にする。
 */
#include <windows.h>
#include <string.h>
#include <lkl.h>
#include "ydkproc.h"
#include "../tt.h"

#define E(x) (-(i64)(x))
#define LX_ENOMEM 12
#define LX_EFAULT 14
#define LX_EINVAL 22
#define LX_ENOTTY 25
#define LX_ENAMETOOLONG 36
#define LX_ENOSYS 38
/* lkl/asm/syscalls.h が「UAPI に型の無いもの」として消している。asm-generic の番号 */
#ifndef __lkl__NR_name_to_handle_at
#define __lkl__NR_name_to_handle_at 264
#endif
#ifndef __lkl__NR_init_module
#define __lkl__NR_init_module 105
#define __lkl__NR_delete_module 106
#define __lkl__NR_finit_module 273
#endif

/* --- 引数の種類 ----------------------------------------------------------- */
enum {
	K_V = 0,  /* 値 */
	K_STR,    /* 入力の文字列 */
	K_IN,     /* 入力のバッファ */
	K_OUT,    /* 出力のバッファ。成功したときだけ全体を書き戻す */
	K_IO,     /* 入出力のバッファ。常に全体を書き戻す */
	K_OUTR,   /* 出力のバッファ。戻り値 (× 単位) の分だけ書き戻す */
	K_IOQ,    /* 入出力のバッファ。書き戻せなくてもエラーにしない (ppoll / pselect6 の残り時間。Linux の
	           * poll_select_finish は、読むだけのメモリの timespec への書き戻しの失敗を無視する) */
};
/* 大きさの決め方 */
#define SZ_FIX 0x00   /* 固定 (値) */
#define SZ_ARG 0x10   /* 引数 (値) 番目の値 */
#define SZ_DEREF 0x20 /* 引数 (値) 番目が指す u32 (socklen_t など) */
#define MUL4 0x40     /* 大きさと戻り値の単位が4バイト */
#define MUL8 0x80     /* 8バイト */

#define SPEC(k, sz, v) ((u32)(k) | (u32)(sz) | ((u32)(v) << 8))
#define V 0
#define S SPEC(K_STR, 0, 0)
#define IN_F(n) SPEC(K_IN, SZ_FIX, n)
#define IN_A(k) SPEC(K_IN, SZ_ARG, k)
#define IN_A4(k) SPEC(K_IN, SZ_ARG | MUL4, k)
#define OUT_F(n) SPEC(K_OUT, SZ_FIX, n)
#define IO_F(n) SPEC(K_IO, SZ_FIX, n)
#define IOQ_F(n) SPEC(K_IOQ, SZ_FIX, n)
#define IO_A8(k) SPEC(K_IO, SZ_ARG | MUL8, k)
#define IO_D(k) SPEC(K_IO, SZ_DEREF, k)
#define OUT_D(k) SPEC(K_OUT, SZ_DEREF, k) /* 出力だけ (成功したときだけ書き戻す。前もって読まない) */
#define OUTR_A(k) SPEC(K_OUTR, SZ_ARG, k)
#define OUTR_A4(k) SPEC(K_OUTR, SZ_ARG | MUL4, k)

/* 個別に扱うもの */
enum {
	SP_NONE, SP_IOV_IN, SP_IOV_OUT, SP_SENDMSG, SP_RECVMSG, SP_IOCTL, SP_FCNTL, SP_PRCTL, SP_PSELECT,
	SP_EPOLL_WAIT, SP_SEMOP, SP_SEMCTL, SP_SHMCTL, SP_MSGCTL, SP_MSGSND, SP_MSGRCV, SP_PTRACE,
	SP_FSCONFIG, SP_BPF, SP_SETSOCKOPT, SP_MQ_NOTIFY, SP_QUOTACTL, SP_N2H,
};

struct mspec {
	u8 known;
	u8 clamp;   /* 切り詰めてよい長さの引数の番号 + 1 (0 なら無し)。その長さを使うバッファを短くする */
	u8 special; /* SP_* */
	u32 a[6];
};

/* 構造体の大きさ (asm-generic の 64 ビット。x86-64 と同じもの、または sys.c が変換するもの) */
#define SZ_STAT 128      /* struct stat (LKL の形。sys.c が x86-64 の形に直す) */
#define SZ_STATX 256
#define SZ_STATFS 120
#define SZ_UTSNAME 390
#define SZ_SYSINFO 112
#define SZ_TMS 32
#define SZ_RUSAGE 144
#define SZ_TS 16         /* timespec / timeval */
#define SZ_RLIM 16
#define SZ_TIMES 32      /* utimensat の timespec[2] */
_Static_assert(sizeof(struct lkl_stat) == SZ_STAT, "lkl_stat");

#define ENT(nr, ...) [nr] = {1, 0, SP_NONE, {__VA_ARGS__}}
#define ENTC(nr, c, ...) [nr] = {1, (c) + 1, SP_NONE, {__VA_ARGS__}}
#define ENTS(nr, sp) [nr] = {1, 0, sp, {0}}
#define VALS(nr) [nr] = {1, 0, SP_NONE, {0}}

static const struct mspec mtab[512] = {
	/* fd */
	ENTC(__lkl__NR_read, 2, V, OUTR_A(2), V),
	ENTC(__lkl__NR_write, 2, V, IN_A(2), V),
	ENTC(__lkl__NR_pread64, 2, V, OUTR_A(2), V, V),
	ENTC(__lkl__NR_pwrite64, 2, V, IN_A(2), V, V),
	ENTS(__lkl__NR_readv, SP_IOV_OUT),
	ENTS(__lkl__NR_writev, SP_IOV_IN),
	ENTS(__lkl__NR_preadv, SP_IOV_OUT),
	ENTS(__lkl__NR_pwritev, SP_IOV_IN),
	ENTS(__lkl__NR_preadv2, SP_IOV_OUT),
	ENTS(__lkl__NR_pwritev2, SP_IOV_IN),
	VALS(__lkl__NR_close),
	VALS(__lkl__NR_lseek),
	VALS(__lkl__NR_dup),
	VALS(__lkl__NR_dup3),
	VALS(__lkl__NR_flock),
	VALS(__lkl__NR_fsync),
	VALS(__lkl__NR_fdatasync),
	VALS(__lkl__NR_ftruncate),
	VALS(__lkl__NR_fchdir),
	VALS(__lkl__NR_fchmod),
	VALS(__lkl__NR_fchown),
	VALS(__lkl__NR_fallocate),
	VALS(__lkl__NR_syncfs),
	VALS(__lkl__NR_close_range),
	ENTS(__lkl__NR_ioctl, SP_IOCTL),
	ENTS(__lkl__NR_fcntl, SP_FCNTL),
	ENT(__lkl__NR_pipe2, OUT_F(8), V),
	ENT(__lkl__NR_sendfile, V, V, IO_F(8), V),
	ENTC(__lkl__NR_getdents64, 2, V, OUTR_A(2), V),
	ENT(__lkl__NR_fstatfs, V, OUT_F(SZ_STATFS)),
	ENTS(__lkl__NR_pselect6, SP_PSELECT),
	ENT(__lkl__NR_ppoll, IO_A8(1), V, IOQ_F(SZ_TS), IN_A(4), V),

	/* パス */
	ENT(__lkl__NR_openat, V, S, V, V),
	ENT(__lkl__NR_newfstatat, V, S, OUT_F(SZ_STAT), V),
	ENT(__lkl__NR_statx, V, S, V, V, OUT_F(SZ_STATX)),
	ENT(__lkl__NR_mkdirat, V, S, V),
	ENT(__lkl__NR_mknodat, V, S, V, V),
	ENT(__lkl__NR_fchownat, V, S, V, V, V),
	ENT(__lkl__NR_unlinkat, V, S, V),
	ENT(__lkl__NR_linkat, V, S, V, S, V),
	ENT(__lkl__NR_symlinkat, S, V, S),
	ENT(__lkl__NR_readlinkat, V, S, OUTR_A(3), V),
	ENT(__lkl__NR_renameat2, V, S, V, S, V),
	ENT(__lkl__NR_fchmodat, V, S, V),
	ENT(__lkl__NR_faccessat, V, S, V),
	ENT(__lkl__NR_faccessat2, V, S, V, V),
	ENT(__lkl__NR_utimensat, V, S, IN_F(SZ_TIMES), V),
	ENT(__lkl__NR_truncate, S, V),
	ENT(__lkl__NR_chdir, S),
	ENT(__lkl__NR_chroot, S),
	ENT(__lkl__NR_statfs, S, OUT_F(SZ_STATFS)),
	ENT(__lkl__NR_mount, S, S, S, V, S),
	ENT(__lkl__NR_umount2, S, V),
	ENT(__lkl__NR_getcwd, OUTR_A(1), V),
	ENT(__lkl__NR_memfd_create, S, V),
	/* カーネルモジュール。init_module のイメージはデータ部 (約 2MB) まで。insmod は finit_module を使う */
	ENT(__lkl__NR_init_module, IN_A(1), V, S),
	ENT(__lkl__NR_finit_module, V, S, V),
	ENT(__lkl__NR_delete_module, S, V),
	/* 拡張属性 (ls が lgetxattr / llistxattr で ACL や SELinux のラベルを見る) */
	ENT(__lkl__NR_setxattr, S, S, IN_A(3), V, V),
	ENT(__lkl__NR_lsetxattr, S, S, IN_A(3), V, V),
	ENT(__lkl__NR_fsetxattr, V, S, IN_A(3), V, V),
	ENT(__lkl__NR_getxattr, S, S, OUTR_A(3), V),
	ENT(__lkl__NR_lgetxattr, S, S, OUTR_A(3), V),
	ENT(__lkl__NR_fgetxattr, V, S, OUTR_A(3), V),
	ENT(__lkl__NR_listxattr, S, OUTR_A(2), V),
	ENT(__lkl__NR_llistxattr, S, OUTR_A(2), V),
	ENT(__lkl__NR_flistxattr, V, OUTR_A(2), V),
	ENT(__lkl__NR_removexattr, S, S),
	ENT(__lkl__NR_lremovexattr, S, S),
	ENT(__lkl__NR_fremovexattr, V, S),

	/* プロセス・情報 */
	VALS(__lkl__NR_getpid),
	VALS(__lkl__NR_getppid),
	VALS(__lkl__NR_gettid),
	VALS(__lkl__NR_getuid),
	VALS(__lkl__NR_geteuid),
	VALS(__lkl__NR_getgid),
	VALS(__lkl__NR_getegid),
	VALS(__lkl__NR_setuid),
	VALS(__lkl__NR_setgid),
	VALS(__lkl__NR_setreuid),
	VALS(__lkl__NR_setregid),
	VALS(__lkl__NR_setresuid),
	VALS(__lkl__NR_setresgid),
	VALS(__lkl__NR_setfsuid),
	VALS(__lkl__NR_setfsgid),
	VALS(__lkl__NR_setpgid),
	VALS(__lkl__NR_getpgid),
	VALS(__lkl__NR_getsid),
	VALS(__lkl__NR_setsid),
	VALS(__lkl__NR_umask),
	VALS(__lkl__NR_kill),
	VALS(__lkl__NR_tgkill),
	VALS(__lkl__NR_exit),
	VALS(__lkl__NR_exit_group),
	VALS(__lkl__NR_sched_yield),
	VALS(__lkl__NR_getpriority),
	VALS(__lkl__NR_setpriority),
	VALS(__lkl__NR_sync),
	ENT(__lkl__NR_getresuid, OUT_F(4), OUT_F(4), OUT_F(4)),
	ENT(__lkl__NR_getresgid, OUT_F(4), OUT_F(4), OUT_F(4)),
	ENT(__lkl__NR_getgroups, V, OUTR_A4(0)),
	ENT(__lkl__NR_setgroups, V, IN_A4(0)),
	ENT(__lkl__NR_wait4, V, IO_F(4), V, IO_F(SZ_RUSAGE)),
	ENT(__lkl__NR_waitid, V, V, IO_F(128), V, IO_F(SZ_RUSAGE)), /* siginfo は 128 バイト */
	ENT(__lkl__NR_uname, OUT_F(SZ_UTSNAME)),
	ENT(__lkl__NR_sysinfo, OUT_F(SZ_SYSINFO)),
	ENT(__lkl__NR_times, OUT_F(SZ_TMS)),
	ENT(__lkl__NR_getrusage, V, OUT_F(SZ_RUSAGE)),
	ENT(__lkl__NR_prlimit64, V, V, IN_F(SZ_RLIM), OUT_F(SZ_RLIM)),
	ENT(__lkl__NR_sethostname, IN_A(1), V),
	ENT(__lkl__NR_sched_setaffinity, V, V, IN_A(1)),
	ENT(__lkl__NR_sched_getaffinity, V, V, OUTR_A(1)),
	ENTC(__lkl__NR_getrandom, 1, OUTR_A(1), V, V),
	ENTS(__lkl__NR_prctl, SP_PRCTL),

	/* シグナル (LKL の struct sigaction は sa_restorer が無く 24 バイト) */
	ENT(__lkl__NR_rt_sigaction, V, IN_F(24), OUT_F(24), V),
	ENT(__lkl__NR_rt_sigprocmask, V, IN_F(8), OUT_F(8), V),
	ENT(__lkl__NR_rt_sigpending, OUT_F(8), V),
	ENT(__lkl__NR_rt_sigtimedwait, IN_F(8), IO_F(128), IN_F(SZ_TS), V),
	ENT(__lkl__NR_rt_sigsuspend, IN_F(8), V),
	ENT(__lkl__NR_rt_sigqueueinfo, V, V, IN_F(128)),
	ENT(__lkl__NR_rt_tgsigqueueinfo, V, V, V, IN_F(128)),
	VALS(__lkl__NR_tkill),
	VALS(__lkl__NR_restart_syscall),
	ENT(__lkl__NR_setitimer, V, IN_F(32), OUT_F(32)),
	ENT(__lkl__NR_getitimer, V, OUT_F(32)),

	/* 時刻 */
	ENT(__lkl__NR_gettimeofday, OUT_F(SZ_TS), OUT_F(8)),
	ENT(__lkl__NR_clock_gettime, V, OUT_F(SZ_TS)),
	ENT(__lkl__NR_clock_getres, V, OUT_F(SZ_TS)),
	ENT(__lkl__NR_nanosleep, IN_F(SZ_TS), IO_F(SZ_TS)),
	ENT(__lkl__NR_clock_nanosleep, V, V, IN_F(SZ_TS), IO_F(SZ_TS)),
	/* POSIX タイマー: struct sigevent は 64 バイト、itimerspec は 32 バイト、timer_t は int */
	ENT(__lkl__NR_timer_create, V, IN_F(64), OUT_F(4)),
	ENT(__lkl__NR_timer_settime, V, V, IN_F(32), OUT_F(32)),
	ENT(__lkl__NR_timer_gettime, V, OUT_F(32)),
	VALS(__lkl__NR_timer_getoverrun),
	VALS(__lkl__NR_timer_delete),

	/* ソケット */
	VALS(__lkl__NR_socket),
	VALS(__lkl__NR_listen),
	VALS(__lkl__NR_shutdown),
	ENT(__lkl__NR_bind, V, IN_A(2), V),
	ENT(__lkl__NR_connect, V, IN_A(2), V),
	ENT(__lkl__NR_accept, V, OUT_D(2), IO_F(4)),
	ENT(__lkl__NR_accept4, V, OUT_D(2), IO_F(4), V),
	ENT(__lkl__NR_getsockname, V, OUT_D(2), IO_F(4)),
	ENT(__lkl__NR_getpeername, V, OUT_D(2), IO_F(4)),
	ENT(__lkl__NR_socketpair, V, V, V, OUT_F(8)),
	ENTS(__lkl__NR_setsockopt, SP_SETSOCKOPT),
	ENT(__lkl__NR_getsockopt, V, V, V, OUT_D(4), IO_F(4)),
	ENTC(__lkl__NR_sendto, 2, V, IN_A(2), V, V, IN_A(5), V),
	ENTC(__lkl__NR_recvfrom, 2, V, OUTR_A(2), V, V, OUT_D(5), IO_F(4)),
	ENTS(__lkl__NR_sendmsg, SP_SENDMSG),
	ENTS(__lkl__NR_recvmsg, SP_RECVMSG),

	/* イベント (epoll_event は x86-64 と同じく packed の 12 バイト) */
	VALS(__lkl__NR_epoll_create1),
	ENT(__lkl__NR_epoll_ctl, V, V, V, IN_F(12)),
	ENTS(__lkl__NR_epoll_pwait, SP_EPOLL_WAIT),
	ENTS(__lkl__NR_epoll_pwait2, SP_EPOLL_WAIT),
	VALS(__lkl__NR_eventfd2),
	ENT(__lkl__NR_signalfd4, V, IN_F(8), V, V),
	VALS(__lkl__NR_timerfd_create),
	ENT(__lkl__NR_timerfd_settime, V, V, IN_F(32), OUT_F(32)),
	ENT(__lkl__NR_timerfd_gettime, V, OUT_F(32)),
	VALS(__lkl__NR_inotify_init1),
	ENT(__lkl__NR_inotify_add_watch, V, S, V),
	VALS(__lkl__NR_inotify_rm_watch),

	/* SysV IPC (shmat / shmdt は sys.c が ydkd と処理する) */
	VALS(__lkl__NR_shmget),
	ENTS(__lkl__NR_shmctl, SP_SHMCTL),
	VALS(__lkl__NR_semget),
	ENTS(__lkl__NR_semctl, SP_SEMCTL),
	ENTS(__lkl__NR_semop, SP_SEMOP),
	ENTS(__lkl__NR_semtimedop, SP_SEMOP),
	VALS(__lkl__NR_msgget),
	ENTS(__lkl__NR_msgctl, SP_MSGCTL),
	ENTS(__lkl__NR_msgsnd, SP_MSGSND),
	ENTS(__lkl__NR_msgrcv, SP_MSGRCV),

	/* そのほか */
	VALS(__lkl__NR_sync_file_range),
	VALS(__lkl__NR_personality),
	ENT(__lkl__NR_capget, IO_F(8), OUT_F(24)),
	ENT(__lkl__NR_capset, IN_F(8), IN_F(24)),
	ENT(__lkl__NR_copy_file_range, V, IO_F(8), V, IO_F(8), V, V),
	/* syslog(type, buf, len): 読む命令 (2, 3, 4) は戻り値の分だけ書き戻す。ほかの命令の buf は NULL */
	ENTC(__lkl__NR_syslog, 2, V, OUTR_A(2), V),
	ENTS(__lkl__NR_ptrace, SP_PTRACE),

	/* Phase 4 の土台: 名前空間、pidfd、POSIX のメッセージキュー (struct mq_attr は 64 バイト)、スケジューラ、時刻 */
	VALS(__lkl__NR_unshare),
	VALS(__lkl__NR_setns),
	ENT(__lkl__NR_pivot_root, S, S),
	ENT(__lkl__NR_setdomainname, IN_A(1), V),
	VALS(__lkl__NR_pidfd_open),
	ENT(__lkl__NR_pidfd_send_signal, V, V, IN_F(128), V),
	VALS(__lkl__NR_pidfd_getfd),
	ENT(__lkl__NR_mq_open, S, V, V, IN_F(64)),
	ENT(__lkl__NR_mq_unlink, S),
	ENTC(__lkl__NR_mq_timedsend, 2, V, IN_A(2), V, V, IN_F(SZ_TS)),
	ENTC(__lkl__NR_mq_timedreceive, 2, V, OUTR_A(2), V, OUT_F(4), IN_F(SZ_TS)),
	ENTS(__lkl__NR_mq_notify, SP_MQ_NOTIFY),
	ENTS(__lkl__NR_quotactl, SP_QUOTACTL),
	ENTS(__lkl__NR_quotactl_fd, SP_QUOTACTL),
	ENT(__lkl__NR_mq_getsetattr, V, IN_F(64), OUT_F(64)),
	VALS(__lkl__NR_sched_getscheduler),
	VALS(__lkl__NR_sched_get_priority_max),
	VALS(__lkl__NR_sched_get_priority_min),
	ENT(__lkl__NR_sched_rr_get_interval, V, OUT_F(SZ_TS)),
	VALS(__lkl__NR_vhangup),
	ENT(__lkl__NR_acct, S),
	ENT(__lkl__NR_settimeofday, IN_F(SZ_TS), IN_F(8)),
	ENT(__lkl__NR_adjtimex, IO_F(208)),
	ENT(__lkl__NR_clock_settime, V, IN_F(SZ_TS)),
	ENT(__lkl__NR_clock_adjtime, V, IO_F(208)),
	ENT(__lkl__NR_splice, V, IO_F(8), V, IO_F(8), V, V),
	VALS(__lkl__NR_tee),
	VALS(__lkl__NR_readahead),
	VALS(__lkl__NR3264_fadvise64),
	VALS(__lkl__NR_host_task_cputime), /* 終わるタスクの CPU 時間 (パッチ 0012) */
	VALS(__lkl__NR_ioprio_set),
	VALS(__lkl__NR_ioprio_get),
	VALS(__lkl__NR_kcmp),
	VALS(__lkl__NR_membarrier),
	VALS(__lkl__NR_reboot), /* sys.c が LKL を止めない命令だけ渡す */
	ENT(__lkl__NR_openat2, V, S, IN_A(3), V),
	ENTS(__lkl__NR_name_to_handle_at, SP_N2H),

	/* 新しい mount の API (runc、containerd)。struct mount_attr は 32 バイト (大きさは引数) */
	ENT(__lkl__NR_open_tree, V, S, V),
	ENT(__lkl__NR_move_mount, V, S, V, S, V),
	ENT(__lkl__NR_fsopen, S, V),
	ENTS(__lkl__NR_fsconfig, SP_FSCONFIG),
	VALS(__lkl__NR_fsmount),
	ENT(__lkl__NR_fspick, V, S, V),
	ENT(__lkl__NR_mount_setattr, V, S, V, IN_A(4), V),
	/* bpf: union bpf_attr の中のポインタは命令ごとに違う (do_bpf) */
	ENTS(__lkl__NR_bpf, SP_BPF),
	ENT(__lkl__NR_fchmodat2, V, S, V, V),
};

/* --- 詰め替えの作業領域 ----------------------------------------------------- */
struct copyback {
	u8 *user, *area;
	u64 size;
	u8 kind, mulshift;
	u8 lenarg; /* 長さを指す引数の番号 + 1 (SZ_DEREF の出力)。カーネルが書き換えた長さまでしか書き戻さない */
};

struct mctx {
	u8 *cur, *end;
	i64 *args; /* 詰め替えた引数 (m_copyback が lenarg の長さを読む) */
	struct copyback cb[8];
	int ncb;
	int partial; /* write の仲間: 入力のバッファの途中が読めなければ、そこまでを書く (Linux の短い書き込み) */
	int bignull; /* データ部に入らない入力のバッファを BAD_UPTR にして渡した (m_arg) */
};
/* NULL でない、読めないユーザーの番地 (NULL のページの中。16 バイトにそろえておく) */
#define BAD_UPTR 0x100

/* src から読めるところまで (ページ単位) をコピーし、コピーできたバイト数を返す */
static u64 uc_copy_prefix(void *dst, const void *src, u64 n)
{
	u64 done = 0;
	while (done < n) {
		u64 chunk = 4096 - (((u64)src + done) & 4095);
		if (chunk > n - done)
			chunk = n - done;
		if (uc_copy((u8 *)dst + done, (const u8 *)src + done, chunk) < 0)
			break;
		done += chunk;
	}
	return done;
}

static void *m_alloc(struct mctx *m, u64 size)
{
	u8 *p = (u8 *)(((u64)m->cur + 15) & ~15ull);
	if (size > (u64)(m->end - p))
		return NULL;
	m->cur = p + size;
	return p;
}

static u64 m_avail(struct mctx *m)
{
	u8 *p = (u8 *)(((u64)m->cur + 15) & ~15ull);
	return p < m->end ? (u64)(m->end - p) : 0;
}

static void unknown(const char *what, long nr, i64 v)
{
	/* syscall は番号ごとに1回、ioctl / prctl (512 以上) は合わせて 16 回まで表示する */
	static u8 seen[512];
	static int others;
	if (nr >= 0 && nr < 512) {
		if (seen[nr])
			return;
		seen[nr] = 1;
	} else if (others++ >= 16) {
		return;
	}
	lkr_log("詰め替え表に無い %s (0x%llx)。LKL に渡しません", what, (unsigned long long)v);
}

/*
 * Linux の access_ok と同じく、ユーザー空間 (x86-64 の TASK_SIZE_MAX まで) の外を指すデータのバッファ (長さが
 * 引数のもの。Linux は import_ubuf / import_iovec で待つ前に確かめる) は EFAULT にする。出力のバッファは前もって
 * 読まないので、こうしないと (void *)-1 への recv がデータを待ち続ける (LTP の recv01)。アドレスなどの出力
 * (recvfrom の from) は、Linux も書くときにだけ確かめる (TCP は書かないので (void *)-1 でもよい。recvfrom01)
 */
#define USER_END 0x7ffffffff000ull
static int user_bad(const void *p)
{
	return (u64)p >= USER_END;
}

/* 1つの引数を詰め替える。orig は元の引数 (大きさの参照用)、args は書き換える */
static i64 m_arg(struct mctx *m, int i, u32 spec, const i64 *orig, i64 *args, int clampable)
{
	int kind = spec & 0xf;
	u8 *user = (u8 *)orig[i];
	if (kind == K_V || !user)
		return 0;
	if ((spec & 0x30) == SZ_ARG && user_bad(user))
		return E(LX_EFAULT);
	if (kind == K_STR) {
		u64 avail = m_avail(m);
		i64 n = uc_strnlen((const char *)user, avail);
		/* 読めないところまで NUL が無い: その前に PATH_MAX (4096) バイト読めたなら、Linux はパスとして
		 * ENAMETOOLONG を返す (そこから先は読まない。LTP の mknod06 はガードページの手前に長い名前を置く) */
		if (n < 0 && uc_strnlen((const char *)user, 4096) == 4096)
			return E(LX_ENAMETOOLONG);
		if (n < 0)
			return E(LX_EFAULT);
		if ((u64)n >= avail)
			return E(LX_ENAMETOOLONG);
		u8 *p = m_alloc(m, n + 1);
		if (uc_copy(p, user, n + 1) < 0)
			return E(LX_EFAULT);
		args[i] = (i64)p;
		return 0;
	}
	u32 v = spec >> 8;
	int mulshift = (spec & MUL8) ? 3 : (spec & MUL4) ? 2 : 0;
	u64 size;
	switch (spec & 0x30) {
	case SZ_ARG:
		size = (u64)orig[v] << mulshift;
		if ((i64)orig[v] < 0 || orig[v] > (i64)(LKP_DATA_SIZE >> mulshift))
			size = clampable ? ~0ull : LKP_DATA_SIZE + 1;
		break;
	case SZ_DEREF: {
		u32 sz = 0;
		if (orig[v] && uc_copy(&sz, (void *)orig[v], 4) < 0)
			return E(LX_EFAULT);
		if ((int32_t)sz < 0)
			return E(LX_EINVAL); /* accept などの負の長さ */
		size = sz;
		break;
	}
	default:
		size = v;
	}
	if (size > m_avail(m)) {
		/* 入力 (と入出力) のバッファは、NULL のページの中の番地 (BAD_UPTR) にして長さはそのまま渡す。
		 * カーネルは長さを先に確かめる (sethostname の len、sendto の addrlen、ppoll の nfds。負の長さも
		 * Linux と同じく EINVAL)。NULL にしないのは、NULL を「無し」と受け取る syscall があるため (sendto の
		 * 宛先が NULL なら長さを見ずに接続先へ送る)。LKL は NULL のページへのアクセスを EFAULT にする (パッチ
		 * 0015) ので、カーネルが読もうとすれば EFAULT になる。呼んだ後で ENOMEM に直す (marshal_one) */
		if (!clampable && (kind == K_IN || kind == K_IO)) {
			args[i] = BAD_UPTR;
			m->bignull = 1;
			return 0;
		}
		if (!clampable)
			return E(LX_ENOMEM);
		/* 短い読み書きにする。長さの引数を書き換える */
		size = m_avail(m) & ~((1ull << mulshift) - 1);
		args[v] = (i64)(size >> mulshift);
	}
	u8 *p = m_alloc(m, size);
	if ((kind == K_IN || kind == K_IO || kind == K_IOQ) && uc_copy(p, user, size) < 0) {
		/* write(2) は読めないページの手前までを書いて、その長さを返す。1バイトも読めなければ EFAULT */
		u64 got = kind == K_IN && clampable && m->partial ? uc_copy_prefix(p, user, size) >> mulshift : 0;
		if (!got)
			return E(LX_EFAULT);
		size = got << mulshift;
		args[v] = (i64)got;
	}
	/* 長さを別の引数が指す出力 (アドレスなど): カーネルが書くのは前のほうだけで、全体を書き戻すので、
	 * 読めれば前もってコピーしておく (読めなくてもエラーにしない。成功して書き戻すときに EFAULT になる) */
	if (kind == K_OUT && (spec & 0x30) == SZ_DEREF)
		uc_copy(p, user, size);
	if (kind != K_IN) {
		if (m->ncb == (int)(sizeof m->cb / sizeof m->cb[0]))
			return E(LX_ENOMEM);
		u8 lenarg = kind == K_OUT && (spec & 0x30) == SZ_DEREF ? (u8)(v + 1) : 0;
		m->cb[m->ncb++] = (struct copyback){user, p, size, (u8)kind, (u8)mulshift, lenarg};
	}
	args[i] = (i64)p;
	return 0;
}

static i64 m_args(struct mctx *m, const u32 *spec, int clamp, const i64 *orig, i64 *args)
{
	/* 切り詰めてよいバッファ (長さが clamp - 1 番目の引数のもの) は最後に、残りの全部を使って詰める */
	int ci = -1;
	for (int i = 0; clamp && i < 6; i++)
		if ((spec[i] & 0xf) != K_V && (spec[i] & 0x30) == SZ_ARG && (int)(spec[i] >> 8) == clamp - 1)
			ci = i;
	for (int i = 0; i < 6; i++) {
		if (i == ci)
			continue;
		i64 r = m_arg(m, i, spec[i], orig, args, 0);
		if (r < 0)
			return r;
	}
	if (ci >= 0)
		return m_arg(m, ci, spec[ci], orig, args, 1);
	return 0;
}

/* 書き戻す。ユーザーのバッファが不正なら -EFAULT (syscall の結果より優先する。Linux も EFAULT) */
static i64 m_copyback(struct mctx *m, i64 ret)
{
	for (int i = 0; i < m->ncb; i++) {
		struct copyback *c = &m->cb[i];
		u64 n = c->size;
		if (c->kind == K_OUT && ret < 0)
			continue;
		if (c->kind == K_OUTR) {
			if (ret <= 0)
				continue;
			if ((u64)ret << c->mulshift < n)
				n = (u64)ret << c->mulshift;
		}
		/* アドレス (recvfrom の from、accept の addr) や getsockopt の optval: Linux はカーネルの長さ (書き換えた
		 * *addrlen) までしか書かない (move_addr_to_user)。TCP の recvfrom は from に書かないので (void *)-1 でも
		 * よい (LTP の recvfrom01) */
		if (c->lenarg && m->args && m->args[c->lenarg - 1]) {
			u32 kl;
			memcpy(&kl, (void *)m->args[c->lenarg - 1], 4);
			if (kl < n)
				n = kl;
		}
		if (!n)
			continue;
		if (uc_copy(c->user, c->area, n) < 0 && c->kind != K_IOQ)
			return E(LX_EFAULT);
	}
	return ret;
}

/* --- iovec ----------------------------------------------------------------- */
struct iov {
	u64 base, len;
};

/*
 * iov を詰め替える。入りきらない分は切り捨てて (短い読み書き) 個数を返す。ユーザーの iovec の配列のコピーを
 * *ucp に返す (iov_copyback が使う)
 */
/* contig: 要素のバッファを隙間なく続けて置く (do_msg が 1 つの iovec にまとめる) */
static i64 m_iov(struct mctx *m, const struct iov *uiov, u64 cnt, int in, struct iov **out, struct iov **ucp,
		 int contig)
{
	if (cnt > 1024)
		return E(LX_EINVAL);
	struct iov *u = m_alloc(m, cnt * sizeof *u);
	struct iov *a = m_alloc(m, cnt * sizeof *a);
	if (!u || !a)
		return E(LX_ENOMEM);
	if (cnt && uc_copy(u, uiov, cnt * sizeof *u) < 0)
		return E(LX_EFAULT);
	for (u64 i = 0; i < cnt; i++)
		if (u[i].len && user_bad((void *)u[i].base))
			return E(LX_EFAULT); /* Linux の import_iovec も、読み書きの前に全部の要素を確かめる */
	u64 used = 0;
	for (; used < cnt; used++) {
		u64 len = u[used].len;
		u64 avail = contig ? (u64)(m->end - m->cur) : m_avail(m);
		if (len > avail) {
			if (used > 0 || avail == 0)
				break;
			len = avail;
		}
		u8 *p = contig ? m->cur : m_alloc(m, len);
		if (contig)
			m->cur += len;
		if (in && len && uc_copy(p, (void *)u[used].base, len) < 0) {
			/* writev は読めないところの手前までを書く (前の要素と、この要素の読める部分) */
			u64 got = m->partial ? uc_copy_prefix(p, (void *)u[used].base, len) : 0;
			if (got)
				a[used++] = (struct iov){(u64)p, got};
			if (!used)
				return E(LX_EFAULT);
			break;
		}
		a[used] = (struct iov){(u64)p, len};
	}
	*out = a;
	*ucp = u;
	return used;
}

/* 読み込んだ n バイトを元の iov (u はユーザーの配列のコピー) に配る */
static i64 iov_copyback(const struct iov *u, const struct iov *a, u64 cnt, i64 n)
{
	for (u64 i = 0; i < cnt && n > 0; i++) {
		u64 k = a[i].len < (u64)n ? a[i].len : (u64)n;
		if (uc_copy((void *)u[i].base, (void *)a[i].base, k) < 0)
			return E(LX_EFAULT);
		n -= k;
	}
	return 0;
}

/* --- msghdr ---------------------------------------------------------------- */
struct msghdr {
	u64 name;
	u32 namelen, pad0;
	u64 iov, iovlen;
	u64 control, controllen;
	u32 flags, pad1;
};
_Static_assert(sizeof(struct msghdr) == 56, "msghdr");

static i64 do_msg(struct mctx *m, long nr, i64 *args, int recv)
{
	struct msghdr *umsg = (struct msghdr *)args[1];
	if (!umsg)
		return rpc_call(nr, args);
	struct msghdr um_, *um = &um_;
	if (uc_copy(um, umsg, sizeof *um) < 0)
		return E(LX_EFAULT);
	/* Linux の __copy_msghdr と同じ: name が NULL なら namelen は 0、負の namelen は EINVAL、sockaddr_storage
	 * (128) より長ければ 128 に縮める。iovlen が UIO_MAXIOV (1024) を超えれば EMSGSIZE (LTP の recvmsg01)。
	 * ユーザーの msghdr の namelen は、name があるときだけ受け取った長さに書き換える */
	u32 namelen = um->name ? um->namelen : 0;
	if ((int)namelen < 0)
		return E(LX_EINVAL);
	if (namelen > 128)
		namelen = 128;
	if (um->iovlen > 1024)
		return E(90 /* EMSGSIZE */);
	struct msghdr *km = m_alloc(m, sizeof *km);
	*km = *um;
	km->namelen = namelen;
	if (um->name) {
		km->name = (u64)m_alloc(m, namelen);
		if (!km->name)
			return E(LX_ENOMEM);
		if (uc_copy((void *)km->name, (void *)um->name, namelen) < 0)
			return E(LX_EFAULT);
	}
	if (um->control) {
		km->control = (u64)m_alloc(m, um->controllen);
		if (!km->control)
			return E(LX_ENOMEM);
		if (!recv && uc_copy((void *)km->control, (void *)um->control, um->controllen) < 0)
			return E(LX_EFAULT);
		/* 受け取り: カーネルが書かない所 (CMSG_SPACE の詰め物) はユーザーの元の中身のまま (Linux と同じ)。
		 * スロットの古い中身を書き戻さないように、先にコピーしておく (読めなければ 0) */
		if (recv && uc_copy((void *)km->control, (void *)um->control, um->controllen) < 0)
			memset((void *)km->control, 0, um->controllen);
	}
	struct iov *a = NULL, *u = NULL;
	i64 na = 0;
	if (um->iov) {
		i64 n = m_iov(m, (const struct iov *)um->iov, um->iovlen, !recv, &a, &u, recv);
		if (n < 0)
			return n;
		na = n;
		km->iov = (u64)a;
		km->iovlen = n;
		/*
		 * 受け取り: 続けて置いた要素を 1 つの iovec にして渡し、戻ってから元の要素に配る (データは前から順に
		 * 埋まるので、ストリームでもデータグラムでも同じ結果)。hostsock (パッチ 0006 の hs_recvmsg) は iovec が
		 * 1 つならユーザーのバッファに直接読むが、2 つ以上だと 16KB のカーネルのバッファを通り、MSG_PEEK は
		 * 16KB で止まる。pasta は送り済みの分を読み飛ばす iovec と新しい分の iovec の 2 つで覗くので、新しい
		 * データが見えず 16KB ずつしか送れなかった
		 */
		if (recv && n > 1) {
			struct iov *one = m_alloc(m, sizeof *one);
			if (!one)
				return E(LX_ENOMEM);
			one->base = a[0].base;
			one->len = 0;
			for (i64 i = 0; i < n; i++)
				one->len += a[i].len;
			km->iov = (u64)one;
			km->iovlen = 1;
		}
	}
	args[1] = (i64)km;
	i64 r = rpc_call(nr, args);
	if (recv && r >= 0) {
		if (um->name) {
			u32 n = km->namelen < namelen ? km->namelen : namelen;
			if (uc_copy((void *)um->name, (void *)km->name, n) < 0)
				return E(LX_EFAULT);
			um->namelen = km->namelen;
		}
		if (um->control) {
			u64 n = km->controllen < um->controllen ? km->controllen : um->controllen;
			if (uc_copy((void *)um->control, (void *)km->control, n) < 0)
				return E(LX_EFAULT);
		}
		um->controllen = km->controllen;
		um->flags = km->flags;
		if (uc_copy(umsg, um, sizeof *um) < 0)
			return E(LX_EFAULT);
		if (a && iov_copyback(u, a, na, r) < 0)
			return E(LX_EFAULT);
	}
	return r;
}

/* --- ioctl / fcntl / prctl: 命令によって引数の形が変わる ------------------------ */
/* ioctl の第3引数。0 なら値として渡す、~0 なら知らない命令 */
static u32 ioctl_spec(u32 cmd)
{
	switch (cmd) {
	case 0x5401: /* TCGETS */
		return IO_F(36);
	case 0x5402: /* TCSETS */
	case 0x5403: /* TCSETSW */
	case 0x5404: /* TCSETSF */
		return IN_F(36);
	case 0x5405: /* TCGETA */
		return IO_F(18);
	case 0x5406: /* TCSETA */
	case 0x5407:
	case 0x5408:
		return IN_F(18);
	case 0x5413: /* TIOCGWINSZ */
		return IO_F(8);
	case 0x5414: /* TIOCSWINSZ */
		return IN_F(8);
	case 0x5456: /* TIOCGLCKTRMIOS (struct termios) */
		return IO_F(36);
	case 0x5457: /* TIOCSLCKTRMIOS */
		return IN_F(36);
	case 0x540F: /* TIOCGPGRP */
	case 0x5411: /* TIOCOUTQ */
	case 0x541B: /* FIONREAD */
	case 0x5424: /* TIOCGETD */
	case 0x5429: /* TIOCGSID */
	case 0x80045438: /* TIOCGPKT */
	case 0x80045439: /* TIOCGPTLCK */
		return IO_F(4);
	case 0x5441: /* TIOCGPTPEER (引数は open のフラグの値。従側の fd を返す。sudo の use_pty が使う) */
		return V;
	case 0x4b33: /* KDGKBTYPE (仮想コンソールか。su / login が調べる。LKL には無いので ENOTTY になる) */
		return IO_F(1);
	case 0xb701: /* NS_GET_USERNS (名前空間の fd。setns_test、lsns) */
	case 0xb702: /* NS_GET_PARENT */
	case 0xb703: /* NS_GET_NSTYPE */
		return V;
	case 0xb704: /* NS_GET_OWNER_UID */
		return IO_F(4);
	case 0x8903: /* FIOGETOWN */
	case 0x8904: /* SIOCGPGRP */
		return IO_F(4);
	case 0x8901: /* FIOSETOWN */
	case 0x8902: /* SIOCSPGRP */
	case 0x5410: /* TIOCSPGRP */
	case 0x5420: /* TIOCPKT (VTE。xfce4-terminal、gnome-terminal) */
	case 0x5421: /* FIONBIO */
	case 0x5423: /* TIOCSETD */
	case 0x5452: /* FIOASYNC */
		return IN_F(4);
	case 0x8906: /* SIOCGSTAMP (timeval) */
	case 0x8907: /* SIOCGSTAMPNS (timespec) */
		return IO_F(16);
	case 0x8905: /* SIOCATMARK (int。stress-ng の sock) */
	case 0x894b: /* SIOCOUTQNSD (int) */
		return IO_F(4);
	case 0x894c: /* SIOCGSKNS (引数なし。ソケットの名前空間の fd を返す。stress-ng の sock) */
		return V;
	/* ネットワークのインターフェース (struct ifreq、40 バイト)。dockerd、ip などが使う */
	case 0x8910: /* SIOCGIFNAME */
	case 0x8913: /* SIOCGIFFLAGS */
	case 0x8914: /* SIOCSIFFLAGS */
	case 0x8915: /* SIOCGIFADDR */
	case 0x8921: /* SIOCGIFMTU */
	case 0x8922: /* SIOCSIFMTU */
	case 0x8927: /* SIOCGIFHWADDR */
	case 0x8933: /* SIOCGIFINDEX */
	case 0x8942: /* SIOCGIFTXQLEN (busybox の ip) */
	case 0x8916: /* SIOCSIFADDR (ifconfig) */
	case 0x8917: /* SIOCGIFDSTADDR */
	case 0x8918: /* SIOCSIFDSTADDR */
	case 0x8919: /* SIOCGIFBRDADDR */
	case 0x891a: /* SIOCSIFBRDADDR */
	case 0x891b: /* SIOCGIFNETMASK */
	case 0x891c: /* SIOCSIFNETMASK */
	case 0x8923: /* SIOCSIFNAME */
	case 0x8924: /* SIOCSIFHWADDR (TAP の MAC) */
	case 0x8943: /* SIOCSIFTXQLEN */
	case 0x891d: /* SIOCGIFMETRIC (busybox の ifconfig) */
	case 0x891e: /* SIOCSIFMETRIC */
	case 0x8970: /* SIOCGIFMAP (busybox の ifconfig) */
	case 0x8971: /* SIOCSIFMAP */
	case 0x8934: /* SIOCSIFPFLAGS */
	case 0x8935: /* SIOCGIFPFLAGS (stress-ng の netdev) */
	case 0x891f: /* SIOCGIFMEM (古いもの。Linux は ENOTTY。stress-ng の netdev) */
	case 0x8920: /* SIOCSIFMEM */
	case 0x8931: /* SIOCADDMULTI */
	case 0x8932: /* SIOCDELMULTI */
	case 0x8936: /* SIOCDIFADDR */
	case 0x8937: /* SIOCSIFHWBROADCAST */
	/* ブリッジにつなぐ / 外す (struct ifreq の ifr_ifindex。LXC の veth、brctl。Docker は netlink を使う) */
	case 0x89a2: /* SIOCBRADDIF */
	case 0x89a3: /* SIOCBRDELIF */
		return IO_F(40);
	case 0x89a0: /* SIOCBRADDBR (ブリッジの名前、IFNAMSIZ) */
	case 0x89a1: /* SIOCBRDELBR */
		return IN_F(16);
	/* ARP の表 (struct arpreq、68 バイト)。dnsmasq は IP の無い DHCP の相手を ARP の表に入れてから OFFER を送る */
	case 0x8953: /* SIOCDARP */
	case 0x8955: /* SIOCSARP */
		return IN_F(68);
	case 0x8954: /* SIOCGARP */
		return IO_F(68);
	/*
	 * TUN / TAP (/dev/net/tun、linux/if_tun.h)。命令に書かれた大きさ (int) と実際の引数が違うものがある:
	 * TUNSETIFF / TUNGETIFF / TUNSETQUEUE は struct ifreq (TUNSETIFF は作ったデバイスの名前を書き戻す)、
	 * TUNSETPERSIST などは _IOW でも引数は値。大きさの合うもの (TUNSETSNDBUF など) は下の _IOC の形で扱う
	 */
	case 0x400454ca: /* TUNSETIFF */
	case 0x800454d2: /* TUNGETIFF */
	case 0x400454d9: /* TUNSETQUEUE */
		return IO_F(40);
	case 0x400454c8: /* TUNSETNOCSUM */
	case 0x400454c9: /* TUNSETDEBUG */
	case 0x400454cb: /* TUNSETPERSIST */
	case 0x400454cc: /* TUNSETOWNER */
	case 0x400454cd: /* TUNSETLINK */
	case 0x400454ce: /* TUNSETGROUP */
	case 0x400454d0: /* TUNSETOFFLOAD */
	case 0x000054e3: /* TUNGETDEVNETNS (引数なし。名前空間の fd を返す) */
		return V;
	/* loop デバイス (linux/loop.h。大きさが命令に書かれていない形)。fd の引数 (LOOP_SET_FD など、
	 * struct loop_config の fd) は LKL の fd の番号そのもの。古い struct loop_info の LOOP_SET_STATUS と
	 * LOOP_GET_STATUS は、x86_64 と asm-generic で形が違うので sys.c が 64 の版に直してから来る */
	case 0x4C04: /* LOOP_SET_STATUS64 (struct loop_info64) */
		return IN_F(232);
	case 0x4C05: /* LOOP_GET_STATUS64 */
		return IO_F(232);
	case 0x4C0A: /* LOOP_CONFIGURE (struct loop_config) */
		return IN_F(304);
	case 0x4C00: /* LOOP_SET_FD (fd) */
	case 0x4C01: /* LOOP_CLR_FD */
	case 0x4C06: /* LOOP_CHANGE_FD (fd) */
	case 0x4C07: /* LOOP_SET_CAPACITY */
	case 0x4C08: /* LOOP_SET_DIRECT_IO (値) */
	case 0x4C09: /* LOOP_SET_BLOCK_SIZE (値) */
	case 0x4C80: /* LOOP_CTL_ADD (番号) */
	case 0x4C81: /* LOOP_CTL_REMOVE (番号) */
	case 0x4C82: /* LOOP_CTL_GET_FREE */
	/* CD-ROM (linux/cdrom.h)。libblkid (mount、losetup) がブロックデバイスを調べるときに試す。CD-ROM で
	 * なければカーネルがエラーを返す */
	case 0x5331: /* CDROM_GET_CAPABILITY (引数なし) */
		return V;
	case 0x5395: /* CDROM_LAST_WRITTEN (long) */
		return IO_F(8);
	/* binder (patches/lkl/0037)。ほかの binder の命令は大きさが番号に書いてある (下の _IOC の形)。BINDER_WRITE_READ と
	 * BINDER_HOST_READ_BUFFER は marshal_one が入れ子を写す */
	case 0x62f1: /* BINDER_HOST_UNMAP (引数なし) */
		return V;
	/* KVM (patches/lkl/0039)。ほかの KVM の ioctl は ydkproc (runtime/kvm.c) が答え、カーネルには来ない */
	case 0xAE01: /* KVM_CREATE_VM (型) */
	case 0xAE41: /* KVM_CREATE_VCPU (id) */
		return V;
	/* ブロックデバイス (mke2fs、e2fsck、blkid などが使う。大きさが命令に書かれていない古い形) */
	case 0x1268: /* BLKSSZGET (int) */
	case 0x125e: /* BLKROGET */
	case 0x1278: /* BLKIOMIN */
	case 0x1279: /* BLKIOOPT */
	case 0x127a: /* BLKALIGNOFF */
	case 0x127b: /* BLKPBSZGET */
	case 0x127c: /* BLKDISCARDZEROES */
		return IO_F(4);
	case 0x125d: /* BLKROSET */
		return IN_F(4);
	case 0x127e: /* BLKROTATIONAL (unsigned short) */
		return IO_F(2);
	case 0x1260: /* BLKGETSIZE (unsigned long) */
		return IO_F(8);
	case 0x1277: /* BLKDISCARD (u64 の開始と長さ) */
	case 0x127d: /* BLKSECDISCARD */
	case 0x127f: /* BLKZEROOUT */
		return IN_F(16);
	case 0x0301: /* HDIO_GETGEO (struct hd_geometry) */
		return IO_F(16);
	case 0x1263: /* BLKRAGET (unsigned long。LTP の ioctl06) */
	case 0x1265: /* BLKFRAGET */
		return IO_F(8);
	case 0x1262: /* BLKRASET (値) */
	case 0x1264: /* BLKFRASET */
	case 0x40049409: /* FICLONE (_IOW(0x94, 9, int) だが引数は元の fd の値) */
	case 0x1261: /* BLKFLSBUF */
	case 0x125f: /* BLKRRPART */
	case 0x5409: /* TCSBRK */
	case 0x540A: /* TCXONC */
	case 0x540B: /* TCFLSH */
	case 0x540C: /* TIOCEXCL */
	case 0x540D: /* TIOCNXCL */
	case 0x540E: /* TIOCSCTTY */
	case 0x5422: /* TIOCNOTTY */
	case 0x5425: /* TCSBRKP */
	case 0x5450: /* FIONCLEX */
	case 0x5451: /* FIOCLEX */
		return V;
	}
	/* _IOC で大きさと向きが書いてあるもの (asm-generic の形) */
	u32 dir = cmd >> 30, size = (cmd >> 16) & 0x3fff;
	if (dir == 1)
		return IN_F(size);
	if (dir & 2)
		return IO_F(size);
	return ~0u;
}

static u32 fcntl_spec(i64 cmd)
{
	switch (cmd) {
	case 5:  /* F_GETLK */
	case 36: /* F_OFD_GETLK */
		return IO_F(32); /* struct flock */
	case 6:  /* F_SETLK */
	case 7:  /* F_SETLKW */
	case 37: /* F_OFD_SETLK */
	case 38: /* F_OFD_SETLKW */
		/* 読むだけ。書き戻すと、読むだけのメモリの struct flock (static const) で EFAULT になる (LTP の fcntl15) */
		return IN_F(32);
	case 15: /* F_SETOWN_EX */
		return IN_F(8);
	case 16: /* F_GETOWN_EX */
		return IO_F(8);
	case 1035: /* F_GET_RW_HINT */
	case 1037: /* F_GET_FILE_RW_HINT */
		return IO_F(8);
	case 1036: /* F_SET_RW_HINT */
	case 1038: /* F_SET_FILE_RW_HINT */
		return IN_F(8);
	}
	return V;
}

/* prctl の第2引数。~0 なら知らない命令 */
static u32 prctl_spec(i64 op)
{
	switch (op) {
	case 15: /* PR_SET_NAME */
		return IN_F(16);
	case 16: /* PR_GET_NAME */
		return IO_F(16);
	case 2:  /* PR_GET_PDEATHSIG */
	case 37: /* PR_GET_CHILD_SUBREAPER */
		return IO_F(4);
	case 1:  /* PR_SET_PDEATHSIG */
	case 3:  /* PR_GET_DUMPABLE */
	case 4:  /* PR_SET_DUMPABLE */
	case 7:  /* PR_GET_KEEPCAPS */
	case 8:  /* PR_SET_KEEPCAPS */
	case 23: /* PR_CAPBSET_READ */
	case 24: /* PR_CAPBSET_DROP */
	case 27: /* PR_GET_SECUREBITS */
	case 28: /* PR_SET_SECUREBITS */
	case 29: /* PR_SET_TIMERSLACK */
	case 30: /* PR_GET_TIMERSLACK */
	case 36: /* PR_SET_CHILD_SUBREAPER */
	case 38: /* PR_SET_NO_NEW_PRIVS */
	case 39: /* PR_GET_NO_NEW_PRIVS */
	case 41: /* PR_SET_THP_DISABLE */
	case 42: /* PR_GET_THP_DISABLE */
	case 47: /* PR_CAP_AMBIENT */
		return V;
	}
	return ~0u;
}

/* --- bpf ------------------------------------------------------------------- */
/*
 * bpf(cmd, attr, size)。attr (union bpf_attr) と、その中や bpf_*_info の中のポインタが指すバッファをコピーする。
 * 位置は include/uapi/linux/bpf.h (6.12)。中身の形を知らない命令は LKL に渡さず EINVAL にする
 * (生のポインタが LKL に届くと、ydkd の中の同じ番地を読み書きしてしまう)。
 * 使うのは runc (cgroup v2 のデバイスの制限: PROG_LOAD、PROG_QUERY、PROG_ATTACH / DETACH、
 * PROG_GET_FD_BY_ID) と、それが使う cilium/ebpf の機能の確かめ (MAP_CREATE、OBJ_GET_INFO_BY_FD など)
 */
struct bsub {
	u8 *field;  /* コピーの中のポインタの場所 */
	u64 user;   /* 元のポインタ */
	u8 *k;
	u64 len;
	int out;    /* 書き戻す */
};

struct bctx {
	struct mctx *m;
	struct bsub s[16];
	int n;
};

static u32 b32(const u8 *p, u32 off)
{
	u32 v;
	memcpy(&v, p + off, 4);
	return v;
}

static u64 b64(const u8 *p, u32 off)
{
	u64 v;
	memcpy(&v, p + off, 8);
	return v;
}

/* コピー s (大きさ ssize) の off にあるポインタが len バイトを指す。out なら呼んだ後で書き戻す */
static i64 bsub_add(struct bctx *b, u8 *s, u64 ssize, u32 off, u64 len, int out)
{
	if ((u64)off + 8 > ssize)
		return 0;
	u64 user = b64(s, off);
	if (!user)
		return 0;
	if (b->n == (int)(sizeof b->s / sizeof b->s[0]) || len >= m_avail(b->m))
		return E(LX_ENOMEM);
	u8 *k = m_alloc(b->m, len ? len : 1);
	/* 出力も前もって読む (カーネルが一部しか書かなくても、残りを元のまま書き戻すため) */
	if (len && uc_copy(k, (void *)user, len) < 0)
		return E(LX_EFAULT);
	u64 kp = (u64)k;
	memcpy(s + off, &kp, 8);
	b->s[b->n++] = (struct bsub){s + off, user, k, len, out};
	return 0;
}

/* 文字列 (入力だけ) */
static i64 bsub_str(struct bctx *b, u8 *s, u64 ssize, u32 off)
{
	if ((u64)off + 8 > ssize || !b64(s, off))
		return 0;
	u64 user = b64(s, off);
	i64 n = uc_strnlen((const char *)user, m_avail(b->m));
	if (n < 0)
		return E(LX_EFAULT);
	if ((u64)n >= m_avail(b->m))
		return E(LX_ENOMEM);
	return bsub_add(b, s, ssize, off, (u64)n + 1, 0);
}

/* 呼んだ後: 出力を書き戻し、コピーの中のポインタを元に戻す */
static i64 bsub_done(struct bctx *b)
{
	i64 err = 0;
	for (int i = 0; i < b->n; i++) {
		struct bsub *s = &b->s[i];
		if (s->out && s->len && uc_copy((void *)s->user, s->k, s->len) < 0)
			err = E(LX_EFAULT);
		memcpy(s->field, &s->user, 8);
	}
	return err;
}

/* fd の種類 (readlink /proc/self/fd/N が anon_inode:bpf-prog など) */
enum { BFD_OTHER, BFD_PROG, BFD_MAP, BFD_LINK, BFD_BTF };
static int bpf_fd_kind(struct mctx *m, u32 fd)
{
	char *path = m_alloc(m, 32), *buf = m_alloc(m, 64);
	if (!path || !buf)
		return BFD_OTHER;
	char num[12];
	int n = 0;
	do
		num[n++] = (char)('0' + fd % 10);
	while ((fd /= 10) && n < 11);
	strcpy(path, "/proc/self/fd/");
	char *p = path + strlen(path);
	while (n)
		*p++ = num[--n];
	*p = 0;
	i64 a[6] = {-100 /* AT_FDCWD */, (i64)path, (i64)buf, 63, 0, 0};
	i64 r = rpc_call(__lkl__NR_readlinkat, a);
	if (r <= 0)
		return BFD_OTHER;
	buf[r] = 0;
	if (!strcmp(buf, "anon_inode:bpf-prog"))
		return BFD_PROG;
	if (!strcmp(buf, "anon_inode:bpf-map"))
		return BFD_MAP;
	if (!strcmp(buf, "anon_inode:bpf_link") || !strcmp(buf, "anon_inode:bpf-link"))
		return BFD_LINK;
	if (!strcmp(buf, "anon_inode:btf"))
		return BFD_BTF;
	return BFD_OTHER;
}

/*
 * map の key と value の大きさ (OBJ_GET_INFO_BY_FD の struct bpf_map_info: type、id、key_size、value_size)。
 * CPU ごとの map (PERCPU_HASH、PERCPU_ARRAY、LRU_PERCPU_HASH、PERCPU_CGROUP_STORAGE) の値は 8 バイトに
 * 切り上げて CPU の数だけ並ぶ。LKL の CPU は 1つ (ユーザーの側はもっと大きなバッファを渡すが、カーネルが
 * 読み書きするのは 1つ分)
 */
static i64 bpf_map_sizes(struct mctx *m, u32 fd, u32 *ksz, u32 *vsz)
{
	u8 *info = m_alloc(m, 88), *at = m_alloc(m, 16);
	if (!info || !at)
		return E(LX_ENOMEM);
	memset(info, 0, 88);
	u32 len = 88;
	u64 kp = (u64)info;
	memcpy(at, &fd, 4);
	memcpy(at + 4, &len, 4);
	memcpy(at + 8, &kp, 8);
	i64 a[6] = {15 /* OBJ_GET_INFO_BY_FD */, (i64)at, 16, 0, 0, 0};
	i64 r = rpc_call(__lkl__NR_bpf, a);
	if (r < 0)
		return r;
	u32 type = b32(info, 0);
	*ksz = b32(info, 8);
	*vsz = b32(info, 12);
	if (type == 5 || type == 6 || type == 10 || type == 21)
		*vsz = (*vsz + 7) & ~7u;
	return 0;
}

static int all_zero(const u8 *p, u64 from, u64 to)
{
	for (u64 i = from; i < to; i++)
		if (p[i])
			return 0;
	return 1;
}

static i64 do_bpf(struct mctx *m, long nr, const i64 *orig, i64 *args)
{
	u32 cmd = (u32)orig[0];
	u64 size = (u64)orig[2];
	if (size > 4096)
		return E(7); /* E2BIG (Linux も 1 ページまで) */
	struct bctx b = {m, {{0}}, 0};
	u64 asz = size < 256 ? 256 : size;
	u8 *a = m_alloc(m, asz);
	if (!a)
		return E(LX_ENOMEM);
	memset(a, 0, asz);
	if (size && (!orig[1] || uc_copy(a, (void *)orig[1], size) < 0))
		return E(LX_EFAULT);
	u8 *info = NULL;
	u64 user_info = 0, ilen = 0;
	i64 r = 0;
	u8 saved[16];
	int zeroed = 0;
	/* 検証器のログ (PROG_LOAD は log_size が 28、BTF_LOAD は 20): データ部に入る大きさに縮めて渡す
	 * (入りきらなければカーネルは ENOSPC を返す。cilium/ebpf は大きくして呼び直す)。log_size は後で戻す */
	u32 logoff = cmd == 5 ? 28 : cmd == 18 ? 20 : 0, logsz = 0;
	if (logoff && (u64)logoff + 4 <= size) {
		logsz = b32(a, logoff);
		u32 room = (u32)(m_avail(m) / 2);
		if (logsz > room)
			memcpy(a + logoff, &room, 4);
	}

	switch (cmd) {
	case 0:  /* MAP_CREATE (名前は中に持つ) */
	case 8:  /* PROG_ATTACH */
	case 9:  /* PROG_DETACH */
	case 11: /* PROG_GET_NEXT_ID */
	case 12: /* MAP_GET_NEXT_ID */
	case 13: /* PROG_GET_FD_BY_ID */
	case 14: /* MAP_GET_FD_BY_ID */
	case 19: /* BTF_GET_FD_BY_ID */
	case 22: /* MAP_FREEZE */
	case 23: /* BTF_GET_NEXT_ID */
	case 29: /* LINK_UPDATE */
	case 30: /* LINK_GET_FD_BY_ID */
	case 31: /* LINK_GET_NEXT_ID */
	case 32: /* ENABLE_STATS */
	case 34: /* LINK_DETACH */
	case 35: /* PROG_BIND_MAP */
		break;
	case 1:    /* MAP_LOOKUP_ELEM: {map_fd, key, value, flags} */
	case 2:    /* MAP_UPDATE_ELEM */
	case 3:    /* MAP_DELETE_ELEM */
	case 4:    /* MAP_GET_NEXT_KEY: {map_fd, key, next_key} */
	case 21: { /* MAP_LOOKUP_AND_DELETE_ELEM */
		if (bpf_fd_kind(m, b32(a, 0)) != BFD_MAP) {
			/* map でない (無効な fd を含む): カーネルは key と value を読む前に EBADF か EINVAL を返す。
			 * ydkproc の番地は渡さない */
			memcpy(saved, a + 8, 16); /* a は 256 バイト以上。書き戻す前に戻す */
			memset(a + 8, 0, 16);
			zeroed = 1;
			break;
		}
		u32 ksz, vsz;
		if ((r = bpf_map_sizes(m, b32(a, 0), &ksz, &vsz)) < 0 || (r = bsub_add(&b, a, size, 8, ksz, 0)) < 0)
			return r;
		if (cmd == 4)
			r = bsub_add(&b, a, size, 16, ksz, 1);
		else if (cmd != 3)
			r = bsub_add(&b, a, size, 16, vsz, cmd != 2);
		if (r < 0)
			return r;
		break;
	}
	case 5: /* PROG_LOAD */
		if (b64(a, 120)) /* fd_array (長さが分からない) */
			return E(LX_EINVAL);
		/* 命令の数が 0 か上限 (BPF_COMPLEXITY_LIMIT_INSNS) を越える: カーネルは insns を読む前に E2BIG。
		 * データ部に入らない大きさを写そうとして ENOMEM にしない */
		if (b32(a, 4) == 0 || b32(a, 4) > 1000000)
			return E(7); /* E2BIG */
		if ((r = bsub_add(&b, a, size, 8, (u64)b32(a, 4) * 8, 0)) < 0 ||  /* insns */
		    (r = bsub_str(&b, a, size, 16)) < 0 ||                       /* license */
		    (r = bsub_add(&b, a, size, 32, b32(a, 28), 1)) < 0 ||         /* log_buf */
		    (r = bsub_add(&b, a, size, 80, (u64)b32(a, 88) * b32(a, 76), 0)) < 0 ||   /* func_info */
		    (r = bsub_add(&b, a, size, 96, (u64)b32(a, 104) * b32(a, 92), 0)) < 0 ||  /* line_info */
		    (r = bsub_add(&b, a, size, 128, (u64)b32(a, 116) * b32(a, 136), 0)) < 0)  /* core_relos */
			return r;
		break;
	case 6: /* OBJ_PIN: {pathname, bpf_fd, file_flags, path_fd}。Android の bpfloader がマップとプログラムを /sys/fs/bpf に置く */
	case 7: /* OBJ_GET */
		if ((r = bsub_str(&b, a, size, 0)) < 0)
			return r;
		break;
	case 18: /* BTF_LOAD: btf, btf_log_buf, btf_size, btf_log_size */
		if ((r = bsub_add(&b, a, size, 0, b32(a, 16), 0)) < 0 ||
		    (r = bsub_add(&b, a, size, 8, b32(a, 20), 1)) < 0)
			return r;
		break;
	case 16: { /* PROG_QUERY: prog_ids、prog_attach_flags、link_ids、link_attach_flags (prog_cnt 個) */
		u64 n = (u64)b32(a, 24) * 4;
		if ((r = bsub_add(&b, a, size, 16, n, 1)) < 0 || (r = bsub_add(&b, a, size, 32, n, 1)) < 0 ||
		    (r = bsub_add(&b, a, size, 40, n, 1)) < 0 || (r = bsub_add(&b, a, size, 48, n, 1)) < 0)
			return r;
		break;
	}
	case 28: /* LINK_CREATE: cgroup などポインタを使わない形だけ */
		if (!all_zero(a, 16, size))
			return E(LX_EINVAL);
		break;
	case 15: { /* OBJ_GET_INFO_BY_FD: {bpf_fd, info_len, info} */
		ilen = b32(a, 4);
		user_info = b64(a, 8);
		if (!user_info || !ilen)
			break;
		if (ilen > 4096)
			ilen = 4096; /* カーネルの知らない後ろの部分 (0 であるべき) は渡さない */
		info = m_alloc(m, ilen);
		if (!info || uc_copy(info, (void *)user_info, ilen) < 0)
			return E(LX_EFAULT);
		u64 kp = (u64)info;
		memcpy(a + 8, &kp, 8);
		memcpy(a + 4, &(u32){(u32)ilen}, 4);
		switch (bpf_fd_kind(m, b32(a, 0))) {
		case BFD_PROG: /* struct bpf_prog_info の中の配列 */
			if ((r = bsub_add(&b, info, ilen, 24, b32(info, 16), 1)) < 0 ||          /* jited_prog_insns */
			    (r = bsub_add(&b, info, ilen, 32, b32(info, 20), 1)) < 0 ||          /* xlated_prog_insns */
			    (r = bsub_add(&b, info, ilen, 56, (u64)b32(info, 52) * 4, 1)) < 0 || /* map_ids */
			    (r = bsub_add(&b, info, ilen, 112, (u64)b32(info, 104) * 8, 1)) < 0 || /* jited_ksyms */
			    (r = bsub_add(&b, info, ilen, 120, (u64)b32(info, 108) * 4, 1)) < 0 || /* jited_func_lens */
			    (r = bsub_add(&b, info, ilen, 136, (u64)b32(info, 144) * b32(info, 132), 1)) < 0 ||
			    (r = bsub_add(&b, info, ilen, 152, (u64)b32(info, 148) * b32(info, 172), 1)) < 0 ||
			    (r = bsub_add(&b, info, ilen, 160, (u64)b32(info, 168) * b32(info, 176), 1)) < 0 ||
			    (r = bsub_add(&b, info, ilen, 184, (u64)b32(info, 180) * 8, 1)) < 0) /* prog_tags */
				return r;
			break;
		case BFD_MAP: /* struct bpf_map_info にポインタは無い */
			break;
		case BFD_BTF: /* struct bpf_btf_info: btf (btf_size)、name (name_len) */
			if ((r = bsub_add(&b, info, ilen, 0, b32(info, 8), 1)) < 0 ||
			    (r = bsub_add(&b, info, ilen, 16, b32(info, 24), 1)) < 0)
				return r;
			break;
		case BFD_LINK: /* struct bpf_link_info: 種類ごとの部分 (16 から) にポインタがあるものは扱わない */
			if (!all_zero(info, 16, ilen))
				return E(LX_EINVAL);
			break;
		default:
			return E(LX_EINVAL);
		}
		break;
	}
	default:
		unknown("bpf の命令", 512, cmd);
		return E(LX_EINVAL);
	}

	args[1] = (i64)a;
	r = rpc_call(nr, args);
	i64 e = bsub_done(&b);
	if (zeroed)
		memcpy(a + 8, saved, 16);
	/* attr を書き戻す (カーネルは prog_cnt、info_len、next_id、log_true_size などを書く) */
	if (cmd == 15 && info) {
		memcpy(a + 8, &user_info, 8);
		u32 got = b32(a, 4);
		if (uc_copy((void *)user_info, info, got < ilen ? got : ilen) < 0)
			e = E(LX_EFAULT);
	}
	if (logoff && (u64)logoff + 4 <= size)
		memcpy(a + logoff, &logsz, 4);
	if (size && uc_copy((void *)orig[1], a, size) < 0)
		e = E(LX_EFAULT);
	return e < 0 ? e : r;
}

/* --- 入口 ------------------------------------------------------------------ */
static i64 marshal_one(long nr, i64 *orig);

/*
 * データ部より大きい read / write。Linux は普通のファイルへの write を全部書き、普通のファイルからの read は
 * ファイルの終わりまで読む (localedef が 2.5MB の write の短い書き込みをエラーにした)。データ部に入る大きさに
 * 分けて繰り返す。write は全部書けたら次へ進む (パイプやソケットでも、ブロックする write は全部書くまで
 * 戻らないので同じ。非ブロックなら次で EAGAIN になり、そこまでの分を返す)。read は普通のファイルとブロック
 * デバイスだけ繰り返す (パイプなどは、あるだけ返すのが Linux と同じ。次を読むと止まってしまう)
 */
#define RW_CHUNK ((u64)LKP_DATA_SIZE - 4096)
#define RW_MAX 0x7ffff000ull /* MAX_RW_COUNT */

static int fd_is_file(i64 fd)
{
	u8 *data = lkp_data(rpc_slot);
	char *path = (char *)data;
	u8 *st = data + 64;
	path[0] = 0;
	i64 a[6] = {fd, (i64)path, (i64)st, 0x1000 /* AT_EMPTY_PATH */, 0, 0};
	if (rpc_call(__lkl__NR_newfstatat, a) < 0)
		return 0;
	u32 mode;
	memcpy(&mode, st + 16, 4); /* asm-generic の struct stat の st_mode */
	return (mode & 0170000) == 0100000 || (mode & 0170000) == 0060000;
}

static i64 big_rw(long nr, const i64 *orig)
{
	int pos = nr == __lkl__NR_pread64 || nr == __lkl__NR_pwrite64;
	if (nr == __lkl__NR_read && !fd_is_file(orig[0]))
		return marshal_one(nr, (i64 *)orig);
	u64 len = (u64)orig[2] > RW_MAX ? RW_MAX : (u64)orig[2], done = 0;
	while (done < len) {
		u64 n = len - done < RW_CHUNK ? len - done : RW_CHUNK;
		i64 a[6] = {orig[0], orig[1] + (i64)done, (i64)n, pos ? orig[3] + (i64)done : orig[3], orig[4], orig[5]};
		i64 r = marshal_one(nr, a);
		if (r < 0)
			return done ? (i64)done : r;
		done += (u64)r;
		if ((u64)r < n)
			break;
	}
	return (i64)done;
}

/* readv / writev などの iovec 版。合計がデータ部より大きければ、iovec を区切って同じように繰り返す */
static i64 big_rwv(long nr, const i64 *orig)
{
	u64 cnt = (u64)orig[2];
	if (!orig[1] || cnt == 0 || cnt > 1024)
		return marshal_one(nr, (i64 *)orig);
	struct iov u[1024], k[1024];
	if (uc_copy(u, (const void *)orig[1], cnt * sizeof u[0]) < 0)
		return E(LX_EFAULT);
	u64 total = 0;
	for (u64 i = 0; i < cnt; i++) {
		if ((i64)u[i].len < 0)
			return E(LX_EINVAL);
		total += u[i].len;
		if (total > RW_MAX)
			total = RW_MAX;
	}
	if (total <= RW_CHUNK)
		return marshal_one(nr, (i64 *)orig);
	int rd = nr == __lkl__NR_readv || nr == __lkl__NR_preadv || nr == __lkl__NR_preadv2;
	/* preadv2 / pwritev2 の位置 -1 は「今の位置から」 */
	int pos = (nr == __lkl__NR_preadv || nr == __lkl__NR_pwritev ||
		   ((nr == __lkl__NR_preadv2 || nr == __lkl__NR_pwritev2) && orig[3] != -1));
	if (rd && !pos && !fd_is_file(orig[0]))
		return marshal_one(nr, (i64 *)orig);
	u64 done = 0, idx = 0, off = 0;
	while (done < total && idx < cnt) {
		/* idx 番目の off バイト目から、RW_CHUNK バイト分の iovec を作る */
		u64 kn = 0, want = 0;
		u64 j = idx, o = off;
		while (j < cnt && want < RW_CHUNK) {
			u64 l = u[j].len - o;
			if (l > RW_CHUNK - want)
				l = RW_CHUNK - want;
			if (l)
				k[kn++] = (struct iov){u[j].base + o, l};
			want += l;
			o += l;
			if (o == u[j].len)
				j++, o = 0;
		}
		if (!want)
			break;
		i64 a[6] = {orig[0], (i64)k, (i64)kn, pos ? orig[3] + (i64)done : orig[3], orig[4], orig[5]};
		i64 r = marshal_one(nr, a);
		if (r < 0)
			return done ? (i64)done : r;
		done += (u64)r;
		if ((u64)r < want)
			break;
		idx = j, off = o;
	}
	return (i64)done;
}

/* --- binder (internal/android.md) ------------------------------------------------------ */
/*
 * BINDER_WRITE_READ の struct binder_write_read の中のポインタの先 (BC_* の命令の列、BC_TRANSACTION などのデータと
 * オフセットの表、その中の BINDER_TYPE_PTR のバッファ) を、データ部に写して指し直す。写せないもの (読めない、
 * データ部に入らない) は元のポインタのまま渡す。LKL はデータ部の外を EFAULT にする (パッチ 0015) ので、Linux で読めない
 * ポインタを渡したときと同じく、そのトランザクションが失敗する (BR_FAILED_REPLY)。受け取ったバッファを写像に写すのは
 * src/runtime/binder.c
 */
struct bwr {
	u64 write_size, write_consumed, write_buffer;
	u64 read_size, read_consumed, read_buffer;
};
#define BC_TRANSACTION 0x40406300u
#define BC_REPLY 0x40406301u
#define BC_TRANSACTION_SG 0x40486311u
#define BC_REPLY_SG 0x40486312u
#define BINDER_TYPE_PTR 0x70742a85u /* B_PACK_CHARS('p', 't', '*', B_TYPE_LARGE) */

/* user から n バイトを写した先 (写せなければ user のまま) */
static u64 m_binder_in(struct mctx *m, u64 user, u64 n)
{
	if (!n || !user || n > m_avail(m))
		return user;
	u8 *p = m_alloc(m, n);
	return p && uc_copy(p, (void *)user, n) == 0 ? (u64)p : user;
}

/* BC_TRANSACTION(_SG) / BC_REPLY(_SG) の struct binder_transaction_data (tr) のデータとオフセットの表を写す */
static void m_binder_tr(struct mctx *m, u8 *tr)
{
	u64 f[8]; /* data_size (4)、offsets_size (5)、data.ptr.buffer (6)、data.ptr.offsets (7) */
	memcpy(f, tr, sizeof f);
	u64 data = m_binder_in(m, f[6], f[4]), offs = m_binder_in(m, f[7], f[5]);
	if (data != f[6] && offs != f[7]) {
		/* scatter-gather のバッファ (struct binder_buffer_object: hdr、flags、buffer (8)、length (16)、...)。
		 * FDA の fd の配列は親の PTR のバッファの中にあるので、これで写る */
		for (u64 i = 0; i < f[5] / 8; i++) {
			u64 off;
			memcpy(&off, (u8 *)offs + i * 8, 8);
			if (off > f[4] || f[4] - off < 40 || (off & 3))
				continue;
			u8 *obj = (u8 *)data + off;
			u32 type;
			u64 buf, len;
			memcpy(&type, obj, 4);
			memcpy(&buf, obj + 8, 8);
			memcpy(&len, obj + 16, 8);
			if (type == BINDER_TYPE_PTR) {
				buf = m_binder_in(m, buf, len);
				memcpy(obj + 8, &buf, 8);
			}
		}
	}
	memcpy(tr + 48, &data, 8);
	memcpy(tr + 56, &offs, 8);
}

static i64 m_binder_write_read(struct mctx *m, long nr, i64 *args, const i64 *orig)
{
	struct bwr u, *k;
	if (!orig[2] || uc_copy(&u, (void *)orig[2], sizeof u) < 0)
		return E(LX_EFAULT);
	k = m_alloc(m, sizeof *k);
	*k = u;
	/* 読む側の場所を先に取る (書く側のデータで場所が尽きないように。足りなければ短くする: 返す命令が減るだけ) */
	u8 *kr = NULL;
	u64 rn = u.read_size > u.read_consumed ? u.read_size - u.read_consumed : 0;
	if (rn > m_avail(m) / 4)
		rn = m_avail(m) / 4 & ~7ull;
	if (rn && (kr = m_alloc(m, rn))) {
		k->read_buffer = (u64)kr - u.read_consumed; /* カーネルは read_buffer + read_consumed から書く */
		k->read_size = u.read_consumed + rn;
	}
	/* 書く側: 命令の列を写し、トランザクションの中身も写す */
	u64 wn = u.write_size > u.write_consumed ? u.write_size - u.write_consumed : 0;
	u64 kw = m_binder_in(m, u.write_buffer + u.write_consumed, wn);
	if (wn && kw != u.write_buffer + u.write_consumed) {
		k->write_buffer = kw - u.write_consumed;
		for (u64 pos = 0; pos + 4 <= wn;) {
			u32 cmd;
			memcpy(&cmd, (u8 *)kw + pos, 4);
			u64 size = (cmd >> 16) & 0x3fff;
			if (pos + 4 + size > wn)
				break;
			if (cmd == BC_TRANSACTION || cmd == BC_REPLY || cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG)
				m_binder_tr(m, (u8 *)kw + pos + 4);
			pos += 4 + size;
		}
	}
	args[2] = (i64)k;
	i64 r = rpc_call(nr, args);
	/* 失敗しても、カーネルは進んだ分 (consumed) を書き戻している (EINTR で入り直すときもそこから) */
	if (kr && k->read_consumed > u.read_consumed && k->read_consumed - u.read_consumed <= rn &&
	    uc_copy((u8 *)u.read_buffer + u.read_consumed, kr, k->read_consumed - u.read_consumed) < 0)
		return E(LX_EFAULT);
	if (k->write_consumed <= u.write_size)
		u.write_consumed = k->write_consumed;
	if (kr && k->read_consumed <= u.read_consumed + rn)
		u.read_consumed = k->read_consumed;
	if (uc_copy((void *)orig[2], &u, sizeof u) < 0)
		return E(LX_EFAULT);
	return r;
}

/* BINDER_HOST_READ_BUFFER (binder.c が呼ぶ): 写す先 (dst) をデータ部にして、写せた分を dst に書く */
/*
 * SIOCADDRT / SIOCDELRT (経路を足す / 消す。slirp4netns (Podman 4 の rootless の既定のネットワーク)、net-tools と
 * busybox の route)。引数の形はソケットの種類で違う: AF_INET は struct rtentry (120 バイト。88 バイト目の rt_dev が
 * デバイス名を指し、Linux は IFNAMSIZ - 1 バイトを読む)、AF_INET6 は struct in6_rtmsg (80 バイト。ポインタなし)。
 * 種類は SO_DOMAIN で聞く (ソケットでなければ、Linux と同じく ENOTTY)
 */
static i64 m_rtentry(struct mctx *m, long nr, i64 *args, const i64 *orig)
{
	int32_t *dom = m_alloc(m, 4), *dlen = m_alloc(m, 4);
	if (!dom || !dlen)
		return E(LX_ENOMEM);
	*dlen = 4;
	i64 g[6] = {orig[0], 1 /* SOL_SOCKET */, 39 /* SO_DOMAIN */, (i64)dom, (i64)dlen, 0};
	i64 r = rpc_call(__lkl__NR_getsockopt, g);
	if (r < 0)
		return r == -88 /* ENOTSOCK */ ? E(LX_ENOTTY) : r;
	u64 n = *dom == 10 /* AF_INET6 */ ? 80 : 120;
	u8 *k = m_alloc(m, n);
	if (!k)
		return E(LX_ENOMEM);
	if (!orig[2] || uc_copy(k, (void *)orig[2], n) < 0)
		return E(LX_EFAULT);
	if (n == 120) {
		u64 dev;
		memcpy(&dev, k + 88, 8);
		if (dev) {
			char *kd = m_alloc(m, 16);
			if (!kd)
				return E(LX_ENOMEM);
			memset(kd, 0, 16);
			if (uc_copy(kd, (void *)dev, 15) < 0)
				return E(LX_EFAULT);
			u64 kp = (u64)kd;
			memcpy(k + 88, &kp, 8);
		}
	}
	args[2] = (i64)k;
	return rpc_call(nr, args);
}

static i64 m_binder_host_read(struct mctx *m, long nr, i64 *args, const i64 *orig)
{
	struct {
		u64 buffer, offset, dst, len, size;
	} u, *k;
	if (!orig[2] || uc_copy(&u, (void *)orig[2], sizeof u) < 0)
		return E(LX_EFAULT);
	k = m_alloc(m, sizeof *k);
	*k = u;
	u64 n = u.len < m_avail(m) ? u.len : m_avail(m) & ~4095ull;
	u8 *kd = n ? m_alloc(m, n) : NULL;
	k->dst = (u64)kd;
	k->len = n;
	args[2] = (i64)k;
	i64 r = rpc_call(nr, args);
	if (r < 0)
		return r;
	if (k->len > n)
		k->len = n;
	if (k->len && uc_copy((void *)u.dst, kd, k->len) < 0)
		return E(LX_EFAULT);
	u.len = k->len;
	u.size = k->size;
	return uc_copy((void *)orig[2], &u, sizeof u) < 0 ? E(LX_EFAULT) : r;
}

/*
 * recvfrom(fd, NULL, n, MSG_TRUNC)。Linux の TCP はデータをバッファに写さずに捨てるので、バッファが NULL でも通る
 * (pasta (passt) は、コンテナが ACK した分をこれでソケットから捨てる)。LKL は NULL のページを指すバッファを EFAULT に
 * する (パッチ 0015) ので、スロットのデータ部を捨てる先にする。ストリームは n バイトになるか、読めるものが無くなるまで
 * 繰り返す (pasta は頼んだ分を全部捨てた前提で数える。2 回目からは待たない)
 */
static i64 recv_trunc(const i64 *orig)
{
	u8 *data = lkp_data(rpc_slot);
	int32_t type = 0, tl = 4;
	memcpy(data, &tl, 4);
	i64 g[6] = {orig[0], 1 /* SOL_SOCKET */, 3 /* SO_TYPE */, (i64)(data + 8), (i64)data, 0};
	i64 r = rpc_call(__lkl__NR_getsockopt, g);
	if (r < 0)
		return r;
	memcpy(&type, data + 8, 4);
	int once = type != 1 /* SOCK_STREAM */ || (orig[3] & 2 /* MSG_PEEK */);
	u64 len = (u64)orig[2], done = 0;
	do {
		u64 n = len - done < RW_CHUNK ? len - done : RW_CHUNK;
		i64 a[6] = {orig[0], (i64)data, (i64)n, done ? (orig[3] | 0x40 /* MSG_DONTWAIT */) : orig[3], 0, 0};
		r = rpc_call(__lkl__NR_recvfrom, a);
		if (r < 0)
			return done ? (i64)done : r;
		if (once)
			return r;
		done += (u64)r;
		if ((u64)r < n)
			break;
	} while (done < len);
	return (i64)done;
}

i64 marshal_call(long nr, i64 *orig)
{
	switch (nr) {
	case __lkl__NR_recvfrom:
		if (!orig[1] && orig[2] && (orig[3] & 0x20 /* MSG_TRUNC */) && !orig[4])
			return recv_trunc(orig);
		break;
	case __lkl__NR_read:
	case __lkl__NR_write:
	case __lkl__NR_pread64:
	case __lkl__NR_pwrite64:
		if ((u64)orig[2] > RW_CHUNK && orig[1])
			return big_rw(nr, orig);
		break;
	case __lkl__NR_readv:
	case __lkl__NR_writev:
	case __lkl__NR_preadv:
	case __lkl__NR_pwritev:
	case __lkl__NR_preadv2:
	case __lkl__NR_pwritev2:
		return big_rwv(nr, orig);
	}
	return marshal_one(nr, orig);
}

static i64 marshal_one(long nr, i64 *orig)
{
	TT(16);
	if (nr < 0 || nr >= 512 || !mtab[nr].known) {
		unknown("LKL の syscall", nr, nr);
		return E(LX_ENOSYS);
	}
	const struct mspec *ms = &mtab[nr];
	struct mctx m;
	u8 *data = lkp_data(rpc_slot);
	m.cur = data;
	m.end = data + LKP_DATA_SIZE;
	m.ncb = 0;
	m.partial = nr == __lkl__NR_write || nr == __lkl__NR_pwrite64 || nr == __lkl__NR_writev ||
		    nr == __lkl__NR_pwritev || nr == __lkl__NR_pwritev2;
	m.bignull = 0;
	i64 args[6];
	memcpy(args, orig, sizeof args);
	m.args = args;
	u32 spec[6];
	memcpy(spec, ms->a, sizeof spec);
	i64 r;

	switch (ms->special) {
	case SP_IOV_IN:
	case SP_IOV_OUT: {
		struct iov *a = NULL, *u = NULL;
		const struct iov *uiov = (const struct iov *)orig[1];
		if (uiov) {
			r = m_iov(&m, uiov, orig[2], ms->special == SP_IOV_IN, &a, &u, 0);
			if (r < 0)
				return r;
			args[1] = (i64)a;
			args[2] = r;
		}
		r = rpc_call(nr, args);
		if (ms->special == SP_IOV_OUT && r > 0 && a && iov_copyback(u, a, args[2], r) < 0)
			return E(LX_EFAULT);
		return r;
	}
	case SP_SENDMSG:
		return do_msg(&m, nr, args, 0);
	case SP_RECVMSG:
		return do_msg(&m, nr, args, 1);
	case SP_IOCTL:
		if ((u32)orig[1] == 0x8912) { /* SIOCGIFCONF: struct ifconf { int len; char *buf; } */
			struct {
				int32_t len, pad;
				u64 buf;
			} uc, *kc;
			if (!orig[2] || uc_copy(&uc, (void *)orig[2], sizeof uc) < 0)
				return E(LX_EFAULT);
			kc = m_alloc(&m, sizeof *kc);
			*kc = uc;
			u8 *kb = NULL;
			if (uc.buf) {
				if (uc.len < 0)
					return E(LX_EINVAL);
				if ((u64)uc.len > m_avail(&m))
					kc->len = (int32_t)(m_avail(&m) & ~63ull);
				kb = m_alloc(&m, kc->len ? kc->len : 1);
				/* 書く前に確かめる (Linux は書くときに EFAULT) */
				if (uc.len && uc_copy(kb, (void *)uc.buf, 1) < 0)
					return E(LX_EFAULT);
				kc->buf = (u64)kb;
			}
			args[2] = (i64)kc;
			r = rpc_call(nr, args);
			if (r < 0)
				return r;
			if (kb && kc->len > 0 && uc_copy((void *)uc.buf, kb, (u64)kc->len) < 0)
				return E(LX_EFAULT);
			uc.len = kc->len;
			return uc_copy((void *)orig[2], &uc, 4) < 0 ? E(LX_EFAULT) : r;
		}
		if ((u32)orig[1] == 0x8946) { /* SIOCETHTOOL: struct ifreq の ifr_data (16 バイト目) が ethtool の構造体を指す */
			u8 ifr[40];
			u32 cmd;
			if (!orig[2] || uc_copy(ifr, (void *)orig[2], sizeof ifr) < 0)
				return E(LX_EFAULT);
			u64 ud;
			memcpy(&ud, ifr + 16, 8);
			if (!ud || uc_copy(&cmd, (void *)ud, 4) < 0)
				return E(LX_EFAULT);
			/* 大きさの決まった読み出しの命令だけ (include/uapi/linux/ethtool.h) */
			u64 n;
			switch (cmd) {
			case 0x01: n = 44; break;  /* ETHTOOL_GSET (ethtool_cmd) */
			case 0x03: n = 196; break; /* ETHTOOL_GDRVINFO */
			case 0x0a: n = 8; break;   /* ETHTOOL_GLINK (ethtool_value) */
			case 0x41: n = 44; break;  /* ETHTOOL_GET_TS_INFO */
			default:
				return E(95); /* EOPNOTSUPP */
			}
			u8 *ki = m_alloc(&m, sizeof ifr), *kd = m_alloc(&m, n);
			memcpy(ki, ifr, sizeof ifr);
			if (uc_copy(kd, (void *)ud, n) < 0)
				return E(LX_EFAULT);
			u64 kp = (u64)kd;
			memcpy(ki + 16, &kp, 8);
			args[2] = (i64)ki;
			r = rpc_call(nr, args);
			if (r >= 0 && uc_copy((void *)ud, kd, n) < 0)
				return E(LX_EFAULT);
			return r;
		}
		if ((u32)orig[1] == 0x890b || (u32)orig[1] == 0x890c) /* SIOCADDRT / SIOCDELRT */
			return m_rtentry(&m, nr, args, orig);
		if ((u32)orig[1] == 0xc0306201) /* BINDER_WRITE_READ: ポインタの先にポインタがある */
			return m_binder_write_read(&m, nr, args, orig);
		if ((u32)orig[1] == 0xc02862f2) /* BINDER_HOST_READ_BUFFER (patches/lkl/0037) */
			return m_binder_host_read(&m, nr, args, orig);
		if ((u32)orig[1] == 0xc020660b) {
			/* FS_IOC_FIEMAP: struct fiemap (32 バイト) の後ろに fm_extent_count 個の struct fiemap_extent (56 バイト)。
			 * 命令に書かれた大きさは頭だけで、前は extent を写さず、filefrag や LTP の ioctl_fiemap01 がゴミを読んだ。
			 * データ部に入らない数は縮めて渡し (カーネルは入る分だけ返す)、ユーザーの fm_extent_count は元に戻す */
			u8 hd[32];
			if (!orig[2] || uc_copy(hd, (void *)orig[2], sizeof hd) < 0)
				return E(LX_EFAULT);
			u32 cnt;
			memcpy(&cnt, hd + 24, 4);
			u64 avail = m_avail(&m), room = avail > 32 ? (avail - 32) / 56 : 0;
			u32 n = cnt < room ? cnt : (u32)room;
			u8 *k = m_alloc(&m, 32 + (u64)n * 56);
			if (!k)
				return E(LX_ENOMEM);
			if (uc_copy(k, (void *)orig[2], 32 + (u64)n * 56) < 0)
				return E(LX_EFAULT);
			memcpy(k + 24, &n, 4);
			args[2] = (i64)k;
			r = rpc_call(nr, args);
			if (r < 0)
				return r;
			u32 mapped;
			memcpy(&mapped, k + 20, 4);
			memcpy(k + 24, &cnt, 4);
			u64 back = 32 + (u64)(n && mapped < n ? mapped : n) * 56;
			return uc_copy((void *)orig[2], k, back) < 0 ? E(LX_EFAULT) : r;
		}
		spec[2] = ioctl_spec((u32)orig[1]);
		if (spec[2] == ~0u) {
			/* 詰め替え表に無い命令 (外部モジュールのドライバなど。OpenZFS の /dev/zfs は zfs_cmd_t の中にさらに
			 * バッファのポインタがある)。引数の形はドライバしか知らないので写さず、番地のまま渡してカーネルに
			 * ydkproc のメモリを読み書きさせる (src/lkp.h の LKP_REQ_IOCTL_DIRECT)。知らない命令の ENOTTY や、
			 * 無効な fd と O_PATH の EBADF もカーネルが返す */
			i64 da[6] = {orig[0], orig[1], orig[2], 0, 0, 0};
			return rpc_call(LKP_REQ_IOCTL_DIRECT, da);
		}
		break;
	case SP_FCNTL:
		spec[2] = fcntl_spec(orig[1]);
		break;
	case SP_PRCTL:
		spec[1] = prctl_spec(orig[0]);
		if (spec[1] == ~0u) {
			unknown("prctl", 512, orig[0]);
			return E(LX_EINVAL);
		}
		break;
	case SP_BPF:
		return do_bpf(&m, nr, orig, args);
	case SP_SETSOCKOPT: {
		/* (fd, level, optname, optval, optlen)。optval は optlen バイト。ただし古典的な BPF のフィルタ
		 * (SOL_SOCKET の SO_ATTACH_FILTER (26)、SO_ATTACH_REUSEPORT_CBPF (51)) は struct sock_fprog
		 * { u16 len; struct sock_filter *filter; } で、filter (len 個 × 8 バイト) もコピーする (dhcp やパケットの
		 * 捕捉、docker のネットワーク。コピーしないとカーネルが ydkproc の番地を読んで落ちた) */
		spec[0] = V, spec[1] = V, spec[2] = V, spec[3] = IN_A(4), spec[4] = V;
		if (orig[1] == 1 && (orig[2] == 26 || orig[2] == 51) && orig[3] && orig[4] >= 16) {
			struct {
				u16 len;
				u16 pad[3];
				u64 filter;
			} fp, *kfp;
			if (uc_copy(&fp, (const void *)orig[3], sizeof fp) < 0)
				return E(LX_EFAULT);
			kfp = m_alloc(&m, sizeof fp);
			void *kf = m_alloc(&m, (u64)fp.len * 8);
			if (!kfp || (fp.len && !kf))
				return E(LX_ENOMEM);
			if (fp.len && uc_copy(kf, (const void *)fp.filter, (u64)fp.len * 8) < 0)
				return E(LX_EFAULT);
			*kfp = fp;
			kfp->filter = (u64)kf;
			args[3] = (i64)kfp;
			args[4] = sizeof fp;
			return rpc_call(nr, args);
		}
		break;
	}
	case SP_FSCONFIG:
		/* fsconfig(fd, cmd, key, value, aux): value は命令によって文字列 (SET_STRING、SET_PATH、
		 * SET_PATH_EMPTY)、aux バイトの塊 (SET_BINARY)、それ以外は NULL (カーネルは読まずに検査だけ) */
		spec[2] = S;
		switch ((int)orig[1]) {
		case 1: /* FSCONFIG_SET_STRING */
		case 3: /* FSCONFIG_SET_PATH */
		case 4: /* FSCONFIG_SET_PATH_EMPTY */
			spec[3] = S;
			break;
		case 2: /* FSCONFIG_SET_BINARY */
			spec[3] = IN_A(4);
			break;
		default:
			if (orig[3])
				return E(LX_EINVAL);
		}
		break;
	case SP_EPOLL_WAIT: {
		/* (epfd, events, maxevents, timeout (pwait2 は timespec), sigmask, sigsetsize)。
		 * events は戻り値の個数 × 12 バイトだけ書き戻す。入りきらなければ maxevents を減らす */
		if ((int)orig[2] <= 0 || !orig[1]) /* maxevents は int */
			return E(LX_EINVAL);
		if (nr == __lkl__NR_epoll_pwait2)
			spec[3] = IN_F(SZ_TS);
		spec[4] = IN_F(8);
		r = m_args(&m, spec, 0, orig, args);
		if (r < 0)
			return r;
		u64 room = m_avail(&m) / 12, maxev = (u64)orig[2];
		if (maxev > room)
			maxev = room;
		u8 *ev = m_alloc(&m, maxev * 12);
		args[1] = (i64)ev;
		args[2] = (i64)maxev;
		r = rpc_call(nr, args);
		if (r > 0 && uc_copy((void *)orig[1], ev, (u64)r * 12) < 0)
			return E(LX_EFAULT);
		return r;
	}
	case SP_SEMOP:
		/* struct sembuf は 6 バイト */
		if ((u64)orig[2] > 4096)
			return E(7); /* E2BIG */
		spec[1] = IN_F((u32)orig[2] * 6);
		if (nr == __lkl__NR_semtimedop)
			spec[3] = IN_F(SZ_TS);
		break;
	case SP_SEMCTL: {
		/* 4番目の引数は命令によって値か構造体。semid_ds の形の違いは sys.c が直す */
		int cmd = (int)orig[2] & ~0x100;
		switch (cmd) {
		case 1: /* IPC_SET */
			spec[3] = IN_F(88);
			break;
		case 2:  /* IPC_STAT */
		case 18: /* SEM_STAT */
		case 20: /* SEM_STAT_ANY */
			spec[3] = OUT_F(88);
			break;
		case 3:  /* IPC_INFO */
		case 19: /* SEM_INFO */
			spec[3] = OUT_F(40);
			break;
		case 13: /* GETALL: sys.c が配列の大きさを semnum (使われない) に入れてくる */
			spec[3] = OUT_F((u32)orig[1]);
			args[1] = 0;
			break;
		case 17: /* SETALL */
			spec[3] = IN_F((u32)orig[1]);
			args[1] = 0;
			break;
		}
		break;
	}
	case SP_SHMCTL:
		switch ((int)orig[1] & ~0x100) {
		case 1: /* IPC_SET */
			spec[2] = IN_F(112);
			break;
		case 2:  /* IPC_STAT */
		case 13: /* SHM_STAT */
		case 15: /* SHM_STAT_ANY */
			spec[2] = OUT_F(112);
			break;
		case 3: /* IPC_INFO (struct shminfo64) */
			spec[2] = OUT_F(72);
			break;
		case 14: /* SHM_INFO */
			spec[2] = OUT_F(48);
			break;
		}
		break;
	case SP_MSGCTL:
		switch ((int)orig[1] & ~0x100) {
		case 1:
			spec[2] = IN_F(120);
			break;
		case 2:
		case 11: /* MSG_STAT */
		case 13: /* MSG_STAT_ANY */
			spec[2] = OUT_F(120);
			break;
		case 3:
		case 12: /* MSG_INFO */
			spec[2] = OUT_F(32);
			break;
		}
		break;
	case SP_MSGSND:
		/* struct msgbuf: long mtype + 本文 */
		if ((u64)orig[2] > LKP_DATA_SIZE / 2)
			return E(LX_EINVAL);
		spec[1] = IN_F(8 + (u32)orig[2]);
		break;
	case SP_QUOTACTL: {
		/* quotactl(cmd, special, id, addr) と quotactl_fd(fd, cmd, id, addr)。addr の形は命令 (cmd >> 8) で決まる
		 * (linux/quota.h、linux/dqblk_xfs.h) */
		int fd_form = nr == __lkl__NR_quotactl_fd;
		u32 a;
		switch ((u32)orig[fd_form ? 1 : 0] >> 8) {
		case 0x800002: /* Q_QUOTAON: クォータのファイルのパス */
			/* quotactl_fd は addr を読まない。quotactl はパスを引くが、ext4 の隠れたクォータ (quota_enable) は
			 * 引けなくても構わない。どちらも読めないポインタで先に EFAULT にしない (読めなければ NULL を渡し、
			 * カーネルのパスの誤りに任せる) */
			if (fd_form || (orig[3] && uc_strnlen((const char *)orig[3], 1) < 0)) {
				a = V;
				args[3] = 0;
			} else {
				a = S;
			}
			break;
		case 0x800004: /* Q_GETFMT (u32) */
			a = OUT_F(4);
			break;
		case 0x800005: /* Q_GETINFO (struct if_dqinfo) */
			a = OUT_F(24);
			break;
		case 0x800006: /* Q_SETINFO */
			a = IN_F(24);
			break;
		case 0x800007: /* Q_GETQUOTA (struct if_dqblk) */
		case 0x800009: /* Q_GETNEXTQUOTA (struct if_nextdqblk) */
			a = OUT_F(72);
			break;
		case 0x800008: /* Q_SETQUOTA */
			a = IN_F(72);
			break;
		case 0x5801: /* Q_XQUOTAON (u32 の flags) */
		case 0x5802: /* Q_XQUOTAOFF */
		case 0x5806: /* Q_XQUOTARM */
			a = IN_F(4);
			break;
		case 0x5803: /* Q_XGETQUOTA (struct fs_disk_quota) */
		case 0x5809: /* Q_XGETNEXTQUOTA */
			a = OUT_F(112);
			break;
		case 0x5804: /* Q_XSETQLIM */
			a = IN_F(112);
			break;
		case 0x5805: /* Q_XGETQSTAT (struct fs_quota_stat) */
			a = OUT_F(80);
			break;
		case 0x5808: /* Q_XGETQSTATV (struct fs_quota_statv。カーネルは qs_version を読む) */
			a = IO_F(160);
			break;
		case 0x800001: /* Q_SYNC */
		case 0x800003: /* Q_QUOTAOFF */
		case 0x5807:   /* Q_XQUOTASYNC */
			/* addr は使わない。ydkproc の番地をそのまま LKL に渡さない */
			a = V;
			args[3] = 0;
			break;
		default:
			return E(LX_EINVAL); /* 知らない命令 (Linux も EINVAL) */
		}
		spec[0] = V, spec[1] = fd_form ? V : S, spec[2] = V, spec[3] = a;
		break;
	}
	case SP_N2H: {
		/*
		 * name_to_handle_at(dirfd, path, handle, mount_id, flags)。handle は struct file_handle {u32 handle_bytes;
		 * int handle_type; u8 f_handle[]}。カーネルは handle_bytes を読み (MAX_HANDLE_SZ 128 を超えれば EINVAL)、
		 * EOVERFLOW のときも handle_bytes と mount_id を書く。mount_id は AT_HANDLE_MNT_ID_UNIQUE (1) なら u64
		 */
		u32 hb;
		if (uc_copy(&hb, (const void *)orig[2], 4) < 0)
			return E(LX_EFAULT);
		spec[0] = V, spec[1] = S, spec[2] = IO_F(8 + (hb <= 128 ? hb : 0));
		spec[3] = IO_F((orig[4] & 1) ? 8 : 4), spec[4] = V;
		break;
	}
	case SP_MQ_NOTIFY: {
		/*
		 * mq_notify(mqdes, sevp)。SIGEV_THREAD (2) なら、カーネルは sigev_value.sival_ptr が指す 32 バイト
		 * (NOTIFY_COOKIE_LEN。netlink で返す cookie) も読む。sigevent だけをコピーすると、その生のポインタで ydkd の中を
		 * 読んで ydkd ごと落ちていた (stress-ng の mq)。cookie も一緒にデータ部にコピーし、指す先を直す
		 */
		if (!orig[1])
			break;
		u8 *p = m_alloc(&m, 64 + 32);
		if (uc_copy(p, (void *)orig[1], 64) < 0)
			return E(LX_EFAULT);
		if (*(int32_t *)(p + 12) == 2 /* SIGEV_THREAD */) {
			if (uc_copy(p + 64, (void *)*(u64 *)p, 32) < 0)
				return E(LX_EFAULT);
			*(u64 *)p = (u64)(p + 64);
		}
		args[1] = (i64)p;
		return rpc_call(nr, args);
	}
	case SP_MSGRCV: {
		if ((u64)orig[2] > LKP_DATA_SIZE / 2)
			return E(LX_EINVAL);
		if (!orig[1])
			return E(14); /* EFAULT */
		u8 *p = m_alloc(&m, 8 + (u64)orig[2]);
		args[1] = (i64)p;
		r = rpc_call(nr, args);
		if (r >= 0 && uc_copy((void *)orig[1], p, 8 + (u64)r) < 0)
			return E(LX_EFAULT);
		return r;
	}
	case SP_PTRACE: {
		/* ptrace(request, pid, addr, data): 命令によって addr / data の形が変わる (x86-64 の番号) */
		i64 req = orig[0];
		switch (req) {
		case 1:  /* PTRACE_PEEKTEXT */
		case 2:  /* PTRACE_PEEKDATA */
		case 3:  /* PTRACE_PEEKUSR */
		case 0x4201: /* PTRACE_GETEVENTMSG */
			spec[3] = OUT_F(8);
			break;
		case 12: /* PTRACE_GETREGS */
			spec[3] = OUT_F(216);
			break;
		case 13: /* PTRACE_SETREGS */
			spec[3] = IN_F(216);
			break;
		case 14: /* PTRACE_GETFPREGS */
			spec[3] = OUT_F(512);
			break;
		case 15: /* PTRACE_SETFPREGS */
			spec[3] = IN_F(512);
			break;
		case 0x4202: /* PTRACE_GETSIGINFO */
			spec[3] = OUT_F(128);
			break;
		case 0x4203: /* PTRACE_SETSIGINFO */
			spec[3] = IN_F(128);
			break;
		case 0x420a: /* PTRACE_GETSIGMASK (addr は大きさ) */
			spec[3] = OUT_F(8);
			break;
		case 0x420b: /* PTRACE_SETSIGMASK */
			spec[3] = IN_F(8);
			break;
		case 0x4209: { /* PTRACE_PEEKSIGINFO: addr は {off, flags, nr}、data は siginfo の配列 */
			u8 *ka = m_alloc(&m, 16);
			if (!orig[2] || uc_copy(ka, (void *)orig[2], 16) < 0)
				return E(LX_EFAULT);
			int32_t n = *(int32_t *)(ka + 12);
			if (n < 0 || n > 1024)
				return E(LX_EINVAL);
			u8 *buf = m_alloc(&m, (u64)n * 128);
			if (!buf)
				return E(LX_ENOMEM);
			args[2] = (i64)ka;
			args[3] = (i64)buf;
			r = rpc_call(nr, args);
			if (r > 0 && uc_copy((void *)orig[3], buf, (u64)r * 128) < 0)
				return E(LX_EFAULT);
			return r;
		}
		case 0x4204: /* PTRACE_GETREGSET: data は struct iovec */
		case 0x4205: { /* PTRACE_SETREGSET */
			struct iov u;
			if (!orig[3] || uc_copy(&u, (void *)orig[3], sizeof u) < 0)
				return E(LX_EFAULT);
			u64 len = u.len > 4096 ? 4096 : u.len;
			struct iov *k = m_alloc(&m, sizeof *k);
			u8 *buf = m_alloc(&m, len ? len : 1);
			k->base = (u64)buf;
			k->len = len;
			if (req == 0x4205 && uc_copy(buf, (void *)u.base, len) < 0)
				return E(LX_EFAULT);
			args[3] = (i64)k;
			r = rpc_call(nr, args);
			if (r >= 0) {
				if (req == 0x4204 && uc_copy((void *)u.base, buf, k->len) < 0)
					return E(LX_EFAULT);
				u.len = k->len;
				if (uc_copy((void *)orig[3], &u, sizeof u) < 0)
					return E(LX_EFAULT);
			}
			return r;
		}
		case 0: case 4: case 5: case 6: case 7: case 8: case 9: case 16: case 17: case 24:
		case 0x4200: case 0x4206: case 0x4207: case 0x4208:
			/* TRACEME、POKE*、CONT、KILL、SINGLESTEP、ATTACH、DETACH、SYSCALL、SETOPTIONS、SEIZE、
			 * INTERRUPT、LISTEN: 値だけ */
			break;
		default:
			return E(5); /* EIO (PTRACE_GET_SYSCALL_INFO なども。strace はほかの方法に切り替える) */
		}
		break;
	}
	case SP_PSELECT: {
		/* fd_set 3つ、timespec、{シグナルマスクへのポインタ, 大きさ} */
		u64 fdsz = orig[0] > 0 ? (((u64)orig[0] + 63) / 64) * 8 : 0;
		if (fdsz > 4096)
			return E(LX_EINVAL);
		spec[1] = spec[2] = spec[3] = IO_F(fdsz);
		spec[4] = IOQ_F(SZ_TS);
		if (orig[5]) {
			u64 us[2];
			if (uc_copy(us, (void *)orig[5], sizeof us) < 0)
				return E(LX_EFAULT);
			u64 *ks = m_alloc(&m, 16);
			ks[0] = 0;
			ks[1] = us[1];
			if (us[0]) {
				if (us[1] > 128)
					return E(LX_EINVAL);
				void *p = m_alloc(&m, us[1]);
				if (uc_copy(p, (void *)us[0], us[1]) < 0)
					return E(LX_EFAULT);
				ks[0] = (u64)p;
			}
			args[5] = (i64)ks;
		}
		break;
	}
	}

	if (nr == __lkl__NR_syslog) {
		/* syslog(type, buf, len): buf を使うのは READ (2)、READ_ALL (3)、READ_CLEAR (4) だけ。len は int で、負なら
		 * カーネルが EINVAL を返す (切り詰めの長さにすると正の大きな長さになり、1 バイトのバッファに書き戻して壊した。
		 * LTP の syslog12)。ほかの命令は buf を読まないので渡さない */
		int t = (int)orig[0];
		if (t < 2 || t > 4 || (int)orig[2] < 0) {
			args[1] = 0;
			return rpc_call(nr, args);
		}
	}
	r = m_args(&m, spec, ms->clamp, orig, args);
	if (r < 0)
		return r;
	r = rpc_call(nr, args);
	if (m.bignull && r == E(LX_EFAULT))
		r = E(LX_ENOMEM); /* 長さは通ったが、データ部に入らないので渡せなかった (m_arg) */
	/* capset: 知らない version なら、カーネルは使える version を header に書いて EINVAL を返す。header は
	 * 読むだけのメモリにあってもよいので、カーネルが変えたときだけ書き戻す */
	if (nr == __lkl__NR_capset && r == E(LX_EINVAL) && orig[0] && args[0]) {
		u32 was;
		if (uc_copy(&was, (void *)orig[0], 4) == 0 && memcmp(&was, (void *)args[0], 4) &&
		    uc_copy((void *)orig[0], (void *)args[0], 4) < 0)
			r = E(LX_EFAULT);
	}
	return m_copyback(&m, r);
}
