/*
 * x86-64 Linux の syscall を LKL に渡す変換層。
 *
 * LKL は asm-generic の syscall 番号と構造体を使う (arm64 などと同じ)。x86-64 とは
 * 番号が違い、open/stat/pipe などの古い syscall も無いので、*at 系に読み替える。
 * struct stat は配置が違うので変換する。メモリ管理 (mmap/brk/mprotect) と arch_prctl は
 * LKL に渡さず、ここで Windows の API を使って処理する。
 *
 * LKL への呼び出しは lk_syscall() を通す。ydkproc では引数のポインタが受け渡し領域に
 * 詰め替えられるので、ここで LKL に渡すポインタ (このファイルの中の一時変数を含む) は、
 * 詰め替え表 (src/ydkproc/marshal.c) に載っている syscall の、載っている引数でなければならない。
 *
 * fork / execve は lk_fork / lk_execveat (ydkproc の rpc.c)、シグナルは signal.c、スレッドは thread.c、
 * futex は futex.c。
 */
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "runtime.h"
#include "../lkp.h"
#include "../tt.h"

/* --- x86-64 の syscall 番号 (arch/x86/entry/syscalls/syscall_64.tbl) -------- */
enum {
	X_read = 0, X_write = 1, X_open = 2, X_close = 3, X_stat = 4, X_fstat = 5, X_lstat = 6,
	X_poll = 7, X_lseek = 8, X_mmap = 9, X_mprotect = 10, X_munmap = 11, X_brk = 12,
	X_rt_sigaction = 13, X_rt_sigprocmask = 14, X_rt_sigreturn = 15, X_ioctl = 16,
	X_pread64 = 17, X_pwrite64 = 18, X_readv = 19, X_writev = 20, X_access = 21, X_pipe = 22,
	X_select = 23, X_sched_yield = 24, X_mremap = 25, X_msync = 26, X_mincore = 27,
	X_madvise = 28, X_dup = 32, X_dup2 = 33, X_pause = 34, X_nanosleep = 35, X_getitimer = 36,
	X_alarm = 37, X_setitimer = 38, X_getpid = 39, X_sendfile = 40, X_socket = 41,
	X_connect = 42, X_accept = 43, X_sendto = 44, X_recvfrom = 45, X_sendmsg = 46,
	X_recvmsg = 47, X_shutdown = 48, X_bind = 49, X_listen = 50, X_getsockname = 51,
	X_getpeername = 52, X_socketpair = 53, X_setsockopt = 54, X_getsockopt = 55,
	X_clone = 56, X_fork = 57, X_vfork = 58, X_execve = 59, X_exit = 60, X_wait4 = 61,
	X_kill = 62, X_uname = 63, X_fcntl = 72, X_flock = 73, X_fsync = 74, X_fdatasync = 75,
	X_truncate = 76, X_ftruncate = 77, X_getdents = 78, X_getcwd = 79, X_chdir = 80,
	X_fchdir = 81, X_rename = 82, X_mkdir = 83, X_rmdir = 84, X_creat = 85, X_link = 86,
	X_unlink = 87, X_symlink = 88, X_readlink = 89, X_chmod = 90, X_fchmod = 91,
	X_chown = 92, X_fchown = 93, X_lchown = 94, X_umask = 95, X_gettimeofday = 96,
	X_getrlimit = 97, X_getrusage = 98, X_sysinfo = 99, X_times = 100, X_getuid = 102,
	X_syslog = 103, X_getgid = 104, X_setuid = 105, X_setgid = 106, X_geteuid = 107,
	X_getegid = 108, X_setpgid = 109, X_getppid = 110, X_getpgrp = 111, X_setsid = 112,
	X_setreuid = 113, X_setregid = 114, X_getgroups = 115, X_setgroups = 116,
	X_setresuid = 117, X_getresuid = 118, X_setresgid = 119, X_getresgid = 120,
	X_getpgid = 121, X_setfsuid = 122, X_setfsgid = 123, X_getsid = 124,
	X_rt_sigpending = 127, X_rt_sigtimedwait = 128, X_rt_sigqueueinfo = 129, X_rt_sigsuspend = 130,
	X_tkill = 200, X_restart_syscall = 219, X_rt_tgsigqueueinfo = 297,
	X_setxattr = 188, X_lsetxattr = 189, X_fsetxattr = 190, X_getxattr = 191, X_lgetxattr = 192,
	X_fgetxattr = 193, X_listxattr = 194, X_llistxattr = 195, X_flistxattr = 196,
	X_removexattr = 197, X_lremovexattr = 198, X_fremovexattr = 199,
	X_sigaltstack = 131, X_mknod = 133, X_statfs = 137, X_fstatfs = 138,
	X_getpriority = 140, X_setpriority = 141, X_sched_getparam = 143,
	X_sched_getscheduler = 145, X_mlock = 149, X_munlock = 150, X_prctl = 157,
	X_arch_prctl = 158, X_setrlimit = 160, X_chroot = 161, X_sync = 162, X_mount = 165,
	X_umount2 = 166, X_sethostname = 170, X_gettid = 186, X_time = 201, X_futex = 202,
	X_sched_setaffinity = 203, X_sched_getaffinity = 204, X_getdents64 = 217,
	X_set_tid_address = 218, X_fadvise64 = 221, X_clock_gettime = 228, X_clock_getres = 229,
	X_clock_nanosleep = 230, X_exit_group = 231, X_tgkill = 234, X_utimes = 235, X_waitid = 247,
	X_openat = 257, X_mkdirat = 258, X_mknodat = 259, X_fchownat = 260,
	X_newfstatat = 262, X_unlinkat = 263, X_renameat = 264, X_linkat = 265,
	X_symlinkat = 266, X_readlinkat = 267, X_fchmodat = 268, X_faccessat = 269,
	X_pselect6 = 270, X_ppoll = 271, X_set_robust_list = 273, X_get_robust_list = 274,
	X_utimensat = 280, X_fallocate = 285, X_accept4 = 288, X_dup3 = 292, X_pipe2 = 293,
	X_preadv = 295, X_pwritev = 296, X_prlimit64 = 302, X_syncfs = 306, X_getcpu = 309,
	X_renameat2 = 316, X_getrandom = 318, X_memfd_create = 319, X_statx = 332,
	X_rseq = 334, X_clone3 = 435, X_close_range = 436, X_faccessat2 = 439,
	/* Phase 3 */
	X_shmget = 29, X_shmat = 30, X_shmctl = 31, X_semget = 64, X_semop = 65, X_semctl = 66, X_shmdt = 67,
	X_msgget = 68, X_msgsnd = 69, X_msgrcv = 70, X_msgctl = 71, X_capget = 125, X_capset = 126,
	X_personality = 135, X_epoll_create = 213, X_semtimedop = 220, X_epoll_wait = 232,
	X_epoll_ctl = 233, X_inotify_init = 253, X_inotify_add_watch = 254, X_inotify_rm_watch = 255,
	X_sync_file_range = 277, X_epoll_pwait = 281, X_signalfd = 282, X_timerfd_create = 283,
	X_eventfd = 284, X_timerfd_settime = 286, X_timerfd_gettime = 287, X_signalfd4 = 289,
	X_eventfd2 = 290, X_epoll_create1 = 291, X_inotify_init1 = 294, X_recvmmsg = 299,
	X_sendmmsg = 307, X_copy_file_range = 326, X_preadv2 = 327, X_pwritev2 = 328,
	X_epoll_pwait2 = 441,
	/* POSIX タイマー (vim の検索の時間切れなど) */
	X_timer_create = 222, X_timer_settime = 223, X_timer_gettime = 224, X_timer_getoverrun = 225,
	X_timer_delete = 226,
	/* Phase 4 */
	X_ptrace = 101, X_process_vm_readv = 310, X_process_vm_writev = 311,
	/* Phase 4 の土台 (名前空間、POSIX のメッセージキュー、スケジューラなど) */
	X_unshare = 272, X_setns = 308, X_pivot_root = 155, X_setdomainname = 171, X_pidfd_open = 434,
	X_pidfd_send_signal = 424, X_pidfd_getfd = 438, X_mq_open = 240, X_mq_unlink = 241, X_mq_timedsend = 242,
	X_mq_timedreceive = 243, X_mq_notify = 244, X_mq_getsetattr = 245, X_add_key = 248, X_request_key = 249,
	X_keyctl = 250, X_sched_setparam = 142, X_sched_setscheduler = 144, X_sched_get_priority_max = 146,
	X_sched_get_priority_min = 147, X_sched_rr_get_interval = 148, X_mlockall = 151, X_munlockall = 152,
	X_vhangup = 153, X_acct = 163, X_settimeofday = 164, X_adjtimex = 159, X_splice = 275, X_tee = 276,
	X_readahead = 187, X_ioprio_set = 251, X_ioprio_get = 252, X_kcmp = 312, X_membarrier = 324,
	X_sched_setattr = 314, X_sched_getattr = 315, X_openat2 = 437, X_clock_settime = 227,
	X_clock_adjtime = 305, X_mlock2 = 325,
	X_open_tree = 428, X_move_mount = 429, X_fsopen = 430, X_fsconfig = 431, X_fsmount = 432,
	X_fspick = 433, X_mount_setattr = 442, X_bpf = 321, X_fchmodat2 = 452, X_execveat = 322,
	X_quotactl = 179, X_quotactl_fd = 443, X_vmsplice = 278, X_utime = 132, X_futimesat = 261,
	X_reboot = 169, X_name_to_handle_at = 303,
	X_init_module = 175, X_delete_module = 176, X_finit_module = 313,
};

/* lkl/asm/syscalls.h が「UAPI に型の無いもの」として消している。asm-generic の番号 */
#ifndef __lkl__NR_name_to_handle_at
#define __lkl__NR_name_to_handle_at 264
#endif
#ifndef __lkl__NR_init_module
#define __lkl__NR_init_module 105
#define __lkl__NR_delete_module 106
#define __lkl__NR_finit_module 273
#endif

/* そのまま LKL に渡せるもの (引数と構造体の配置が同じ) */
static const struct {
	int x86;
	int lkl;
} passthru[] = {
	{X_read, __lkl__NR_read}, {X_write, __lkl__NR_write}, {X_close, __lkl__NR_close},
	{X_lseek, __lkl__NR_lseek}, {X_ioctl, __lkl__NR_ioctl}, {X_pread64, __lkl__NR_pread64},
	{X_pwrite64, __lkl__NR_pwrite64}, {X_readv, __lkl__NR_readv}, {X_writev, __lkl__NR_writev},
	{X_dup, __lkl__NR_dup},
	{X_nanosleep, __lkl__NR_nanosleep}, {X_getpid, __lkl__NR_getpid},
	{X_sendfile, __lkl__NR_sendfile}, {X_wait4, __lkl__NR_wait4}, {X_kill, __lkl__NR_kill},
	{X_waitid, __lkl__NR_waitid}, {X_tkill, __lkl__NR_tkill},
	{X_rt_sigqueueinfo, __lkl__NR_rt_sigqueueinfo}, {X_rt_tgsigqueueinfo, __lkl__NR_rt_tgsigqueueinfo},
	{X_rt_sigtimedwait, __lkl__NR_rt_sigtimedwait},
	{X_setitimer, __lkl__NR_setitimer}, {X_getitimer, __lkl__NR_getitimer},
	{X_fcntl, __lkl__NR_fcntl}, {X_flock, __lkl__NR_flock}, {X_fsync, __lkl__NR_fsync},
	{X_fdatasync, __lkl__NR_fdatasync}, {X_truncate, __lkl__NR_truncate},
	{X_ftruncate, __lkl__NR_ftruncate}, {X_getcwd, __lkl__NR_getcwd},
	{X_chdir, __lkl__NR_chdir}, {X_fchdir, __lkl__NR_fchdir}, {X_fchmod, __lkl__NR_fchmod},
	{X_fchown, __lkl__NR_fchown}, {X_umask, __lkl__NR_umask},
	{X_gettimeofday, __lkl__NR_gettimeofday}, {X_getrusage, __lkl__NR_getrusage},
	{X_sysinfo, __lkl__NR_sysinfo}, {X_times, __lkl__NR_times}, {X_getuid, __lkl__NR_getuid},
	{X_getgid, __lkl__NR_getgid}, {X_setuid, __lkl__NR_setuid}, {X_setgid, __lkl__NR_setgid},
	{X_geteuid, __lkl__NR_geteuid}, {X_getegid, __lkl__NR_getegid},
	{X_setpgid, __lkl__NR_setpgid}, {X_getppid, __lkl__NR_getppid},
	{X_setsid, __lkl__NR_setsid}, {X_setreuid, __lkl__NR_setreuid},
	{X_setregid, __lkl__NR_setregid}, {X_getgroups, __lkl__NR_getgroups},
	{X_setgroups, __lkl__NR_setgroups}, {X_setresuid, __lkl__NR_setresuid},
	{X_getresuid, __lkl__NR_getresuid}, {X_setresgid, __lkl__NR_setresgid},
	{X_getresgid, __lkl__NR_getresgid}, {X_getpgid, __lkl__NR_getpgid},
	{X_getsid, __lkl__NR_getsid}, {X_statfs, __lkl__NR_statfs},
	{X_fstatfs, __lkl__NR_fstatfs}, {X_getpriority, __lkl__NR_getpriority},
	{X_setpriority, __lkl__NR_setpriority}, {X_prctl, __lkl__NR_prctl},
	{X_chroot, __lkl__NR_chroot}, {X_sync, __lkl__NR_sync}, {X_mount, __lkl__NR_mount},
	{X_umount2, __lkl__NR_umount2}, {X_sethostname, __lkl__NR_sethostname},
	{X_gettid, __lkl__NR_gettid}, {X_sched_setaffinity, __lkl__NR_sched_setaffinity},
	{X_sched_getaffinity, __lkl__NR_sched_getaffinity},
	{X_getdents64, __lkl__NR_getdents64},
	{X_clock_gettime, __lkl__NR_clock_gettime}, {X_clock_getres, __lkl__NR_clock_getres},
	{X_clock_nanosleep, __lkl__NR_clock_nanosleep}, {X_tgkill, __lkl__NR_tgkill},
	{X_openat, __lkl__NR_openat}, {X_mkdirat, __lkl__NR_mkdirat},
	{X_mknodat, __lkl__NR_mknodat}, {X_fchownat, __lkl__NR_fchownat},
	{X_unlinkat, __lkl__NR_unlinkat}, {X_linkat, __lkl__NR_linkat},
	{X_symlinkat, __lkl__NR_symlinkat}, {X_readlinkat, __lkl__NR_readlinkat},
	{X_fchmodat, __lkl__NR_fchmodat}, {X_faccessat, __lkl__NR_faccessat},
	{X_pselect6, __lkl__NR_pselect6}, {X_ppoll, __lkl__NR_ppoll},
	{X_utimensat, __lkl__NR_utimensat}, {X_fallocate, __lkl__NR_fallocate},
	{X_dup3, __lkl__NR_dup3}, {X_pipe2, __lkl__NR_pipe2}, {X_preadv, __lkl__NR_preadv},
	{X_pwritev, __lkl__NR_pwritev}, {X_prlimit64, __lkl__NR_prlimit64},
	{X_syncfs, __lkl__NR_syncfs},
	{X_renameat2, __lkl__NR_renameat2}, {X_getrandom, __lkl__NR_getrandom},
	{X_memfd_create, __lkl__NR_memfd_create}, {X_statx, __lkl__NR_statx},
	{X_close_range, __lkl__NR_close_range}, {X_faccessat2, __lkl__NR_faccessat2},
	{X_socket, __lkl__NR_socket}, {X_connect, __lkl__NR_connect},
	{X_accept, __lkl__NR_accept}, {X_sendto, __lkl__NR_sendto},
	{X_recvfrom, __lkl__NR_recvfrom}, {X_sendmsg, __lkl__NR_sendmsg},
	{X_recvmsg, __lkl__NR_recvmsg}, {X_shutdown, __lkl__NR_shutdown},
	{X_bind, __lkl__NR_bind}, {X_listen, __lkl__NR_listen},
	{X_getsockname, __lkl__NR_getsockname}, {X_getpeername, __lkl__NR_getpeername},
	{X_socketpair, __lkl__NR_socketpair}, {X_setsockopt, __lkl__NR_setsockopt},
	{X_getsockopt, __lkl__NR_getsockopt}, {X_accept4, __lkl__NR_accept4},
	{X_setxattr, __lkl__NR_setxattr}, {X_lsetxattr, __lkl__NR_lsetxattr},
	{X_fsetxattr, __lkl__NR_fsetxattr}, {X_getxattr, __lkl__NR_getxattr},
	{X_lgetxattr, __lkl__NR_lgetxattr}, {X_fgetxattr, __lkl__NR_fgetxattr},
	{X_listxattr, __lkl__NR_listxattr}, {X_llistxattr, __lkl__NR_llistxattr},
	{X_flistxattr, __lkl__NR_flistxattr}, {X_removexattr, __lkl__NR_removexattr},
	{X_lremovexattr, __lkl__NR_lremovexattr}, {X_fremovexattr, __lkl__NR_fremovexattr},
	{X_setfsuid, __lkl__NR_setfsuid}, {X_setfsgid, __lkl__NR_setfsgid},
	/* Phase 3 */
	{X_epoll_create1, __lkl__NR_epoll_create1}, {X_epoll_ctl, __lkl__NR_epoll_ctl},
	{X_eventfd2, __lkl__NR_eventfd2}, {X_signalfd4, __lkl__NR_signalfd4},
	{X_timerfd_create, __lkl__NR_timerfd_create}, {X_timerfd_settime, __lkl__NR_timerfd_settime},
	{X_timerfd_gettime, __lkl__NR_timerfd_gettime}, {X_inotify_init1, __lkl__NR_inotify_init1},
	{X_inotify_add_watch, __lkl__NR_inotify_add_watch}, {X_inotify_rm_watch, __lkl__NR_inotify_rm_watch},
	{X_shmget, __lkl__NR_shmget}, {X_shmctl, __lkl__NR_shmctl}, {X_semget, __lkl__NR_semget},
	{X_semop, __lkl__NR_semop}, {X_semtimedop, __lkl__NR_semtimedop}, {X_msgget, __lkl__NR_msgget},
	{X_msgsnd, __lkl__NR_msgsnd}, {X_msgrcv, __lkl__NR_msgrcv}, {X_msgctl, __lkl__NR_msgctl},
	{X_sync_file_range, __lkl__NR_sync_file_range}, {X_personality, __lkl__NR_personality},
	{X_capget, __lkl__NR_capget}, {X_capset, __lkl__NR_capset},
	{X_preadv2, __lkl__NR_preadv2}, {X_pwritev2, __lkl__NR_pwritev2},
	{X_copy_file_range, __lkl__NR_copy_file_range},
	/* timer_create などは sys_call の switch (CPU 時間の時計のタイマーは ydkproc。ほかは LKL) */
	/* Phase 4 */
	{X_syslog, __lkl__NR_syslog}, {X_ptrace, __lkl__NR_ptrace},
	{X_unshare, __lkl__NR_unshare}, {X_setns, __lkl__NR_setns}, {X_pivot_root, __lkl__NR_pivot_root},
	{X_setdomainname, __lkl__NR_setdomainname}, {X_pidfd_open, __lkl__NR_pidfd_open},
	{X_pidfd_send_signal, __lkl__NR_pidfd_send_signal}, {X_pidfd_getfd, __lkl__NR_pidfd_getfd},
	{X_mq_open, __lkl__NR_mq_open}, {X_mq_unlink, __lkl__NR_mq_unlink},
	{X_mq_timedsend, __lkl__NR_mq_timedsend}, {X_mq_timedreceive, __lkl__NR_mq_timedreceive},
	{X_mq_notify, __lkl__NR_mq_notify}, {X_mq_getsetattr, __lkl__NR_mq_getsetattr},
	{X_sched_getscheduler, __lkl__NR_sched_getscheduler},
	{X_sched_get_priority_max, __lkl__NR_sched_get_priority_max},
	{X_sched_get_priority_min, __lkl__NR_sched_get_priority_min},
	{X_sched_rr_get_interval, __lkl__NR_sched_rr_get_interval},
	{X_vhangup, __lkl__NR_vhangup}, {X_acct, __lkl__NR_acct}, {X_settimeofday, __lkl__NR_settimeofday},
	{X_adjtimex, __lkl__NR_adjtimex}, {X_clock_settime, __lkl__NR_clock_settime},
	{X_clock_adjtime, __lkl__NR_clock_adjtime}, {X_splice, __lkl__NR_splice}, {X_tee, __lkl__NR_tee},
	{X_readahead, __lkl__NR_readahead}, {X_ioprio_set, __lkl__NR_ioprio_set},
	{X_ioprio_get, __lkl__NR_ioprio_get}, {X_kcmp, __lkl__NR_kcmp}, {X_membarrier, __lkl__NR_membarrier},
	{X_openat2, __lkl__NR_openat2},
	{X_open_tree, __lkl__NR_open_tree}, {X_move_mount, __lkl__NR_move_mount}, {X_fsopen, __lkl__NR_fsopen},
	{X_fsconfig, __lkl__NR_fsconfig}, {X_fsmount, __lkl__NR_fsmount}, {X_fspick, __lkl__NR_fspick},
	{X_mount_setattr, __lkl__NR_mount_setattr}, {X_bpf, __lkl__NR_bpf}, {X_fchmodat2, __lkl__NR_fchmodat2},
	{X_quotactl, __lkl__NR_quotactl}, {X_quotactl_fd, __lkl__NR_quotactl_fd},
	/* open_by_handle_at (304) は通さない (ユーザーが決めた。CAP_DAC_READ_SEARCH でマウントの外のファイルを開ける) */
	{X_name_to_handle_at, __lkl__NR_name_to_handle_at},
	/* カーネルモジュール (insmod、rmmod。patches/lkl/0029) */
	{X_init_module, __lkl__NR_init_module}, {X_finit_module, __lkl__NR_finit_module},
	{X_delete_module, __lkl__NR_delete_module},
};

static short x2l[512];

#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200
#define AT_EMPTY_PATH 0x1000
/* Linux の errno 値 (mingw の errno.h と値が違うものがあるので置き換える) */
#undef ENOENT
#undef EBADF
#undef EAGAIN
#undef ENOMEM
#undef EFAULT
#undef EINVAL
#undef ENOSYS
#undef EPERM
#undef ENXIO
#define E(x) (-(i64)(x))
#define EPERM 1
#define ENOENT 2
#define ENXIO 6
#define EBADF 9
#define EAGAIN 11
#define ENOMEM 12
#define EFAULT 14
#define EINVAL 22
#define ENOSYS 38

#define L(n, a, b, c, d, e, f) LK(n, a, b, c, d, e, f)
#define L1 LK1
#define L2 LK2
#define L3 LK3
#define L4 LK4
#define L5 LK5

/* --- struct stat の変換 ---------------------------------------------------- */
struct x86_stat {
	u64 st_dev, st_ino, st_nlink;
	u32 st_mode, st_uid, st_gid, pad0;
	u64 st_rdev;
	i64 st_size, st_blksize, st_blocks;
	u64 st_atime_, st_atime_nsec, st_mtime_, st_mtime_nsec, st_ctime_, st_ctime_nsec;
	i64 unused[3];
};
_Static_assert(sizeof(struct x86_stat) == 144, "x86_64 struct stat");

static i64 do_fstatat(i64 dirfd, i64 path, i64 ustat, i64 flags)
{
	struct lkl_stat ls;
	i64 r = L4(__lkl__NR_newfstatat, dirfd, path, &ls, flags);
	if (r < 0)
		return r;
	struct x86_stat st, *s = &st;
	memset(s, 0, sizeof *s);
	s->st_dev = ls.st_dev;
	s->st_ino = ls.st_ino;
	s->st_nlink = ls.st_nlink;
	s->st_mode = ls.st_mode;
	s->st_uid = ls.st_uid;
	s->st_gid = ls.st_gid;
	s->st_rdev = ls.st_rdev;
	s->st_size = ls.st_size;
	s->st_blksize = ls.st_blksize;
	s->st_blocks = ls.st_blocks;
	s->st_atime_ = ls.lkl_st_atime;
	s->st_atime_nsec = ls.st_atime_nsec;
	s->st_mtime_ = ls.lkl_st_mtime;
	s->st_mtime_nsec = ls.st_mtime_nsec;
	s->st_ctime_ = ls.lkl_st_ctime;
	s->st_ctime_nsec = ls.st_ctime_nsec;
	return uc_copy((void *)ustat, s, sizeof *s) < 0 ? E(EFAULT) : 0;
}

/* --- 古い struct loop_info の変換 --------------------------------------------- */
/*
 * LOOP_SET_STATUS / LOOP_GET_STATUS の struct loop_info は __kernel_old_dev_t を持ち、x86_64 では unsigned long、
 * asm-generic (LKL) では unsigned int なので形が違う (168 バイトと 160 バイト)。LKL には 64 の版
 * (struct loop_info64。どちらも同じ形) で頼み、Linux の loop_info64_from_old / loop_info64_to_old と同じに直す
 */
struct x86_loop_info {
	int32_t lo_number;
	u64 lo_device, lo_inode, lo_rdevice;
	int32_t lo_offset, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
	char lo_name[64];
	u8 lo_encrypt_key[32];
	u64 lo_init[2];
	char reserved[4];
};
_Static_assert(sizeof(struct x86_loop_info) == 168, "x86_64 struct loop_info");
struct loop_info64 {
	u64 lo_device, lo_inode, lo_rdevice, lo_offset, lo_sizelimit;
	u32 lo_number, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
	u8 lo_file_name[64], lo_crypt_name[64], lo_encrypt_key[32];
	u64 lo_init[2];
};
_Static_assert(sizeof(struct loop_info64) == 232, "struct loop_info64");
#define LOOP_SET_STATUS 0x4C02
#define LOOP_GET_STATUS 0x4C03
#define LOOP_SET_STATUS64 0x4C04
#define LOOP_GET_STATUS64 0x4C05

static i64 loop_old_status(i64 fd, u64 cmd, i64 uarg)
{
	struct x86_loop_info o;
	struct loop_info64 n;
	memset(&n, 0, sizeof n);
	if (cmd == LOOP_SET_STATUS) {
		if (uc_copy(&o, (void *)uarg, sizeof o) < 0)
			return E(EFAULT);
		n.lo_number = (u32)o.lo_number;
		n.lo_device = o.lo_device;
		n.lo_inode = o.lo_inode;
		n.lo_rdevice = o.lo_rdevice;
		n.lo_offset = (u64)(i64)o.lo_offset; /* Linux と同じく符号を広げる */
		n.lo_flags = (u32)o.lo_flags;
		memcpy(n.lo_file_name, o.lo_name, sizeof o.lo_name);
		return L3(__lkl__NR_ioctl, fd, LOOP_SET_STATUS64, &n);
	}
	/* NULL は LKL の LOOP_GET_STATUS64 も EINVAL (loop でない fd なら ENOTTY) */
	i64 r = L3(__lkl__NR_ioctl, fd, LOOP_GET_STATUS64, uarg ? (i64)&n : 0);
	if (r < 0)
		return r;
	memset(&o, 0, sizeof o);
	o.lo_number = (int32_t)n.lo_number;
	o.lo_device = n.lo_device;
	o.lo_inode = n.lo_inode;
	o.lo_rdevice = n.lo_rdevice;
	o.lo_offset = (int32_t)n.lo_offset;
	o.lo_flags = (int32_t)n.lo_flags;
	memcpy(o.lo_name, n.lo_file_name, sizeof o.lo_name);
	/* 切り詰めたら EOVERFLOW (x86_64 で縮むのは lo_offset だけ) */
	if ((u64)(i64)o.lo_offset != n.lo_offset)
		return E(75 /* EOVERFLOW */);
	return uc_copy((void *)uarg, &o, sizeof o) < 0 ? E(EFAULT) : 0;
}

/* ユーザーのメモリの u64 を読む / 書く (不正なら -EFAULT) */
static inline i64 get_u64(i64 addr, u64 *v)
{
	return uc_copy(v, (void *)addr, 8) < 0 ? E(EFAULT) : 0;
}

static inline i64 put_bytes(i64 addr, const void *v, u64 n)
{
	return uc_copy((void *)addr, v, n) < 0 ? E(EFAULT) : 0;
}

/* --- メモリ管理 ------------------------------------------------------------ */
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_FIXED_NOREPLACE 0x100000

static u64 brk_start, brk_cur, brk_max;
static u64 exe_alloc; /* 実行ファイルの予約の先頭 */
static SRWLOCK brk_lock = SRWLOCK_INIT;

static DWORD win_prot(i64 prot)
{
	if (prot & PROT_EXEC)
		return (prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE :
		       (prot & PROT_READ) ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
	if (prot & PROT_WRITE)
		return PAGE_READWRITE;
	if (prot & PROT_READ)
		return PAGE_READONLY;
	return PAGE_NOACCESS;
}

static int has_hole(u64 addr, u64 len);
static u64 lazy_reserved_bytes(void);

/*
 * RLIMIT_AS。setrlimit / prlimit64 で変わったら LKL に聞き直す (as_limit_stale)。使っている量は
 * プロセスのコミット (PagefileUsage) に、遅延コミットの写像のまだコミットしていない分を足したもの。
 * PROT_NONE の予約を数えないので Linux より少なめになり、Linux でも断る写像だけを断る
 */
static int as_limit_stale = 1;
static u64 as_limit = ~0ull;

static int as_exceeds(u64 len)
{
	if (as_limit_stale) {
		u64 rl[2];
		if (L4(__lkl__NR_prlimit64, 0, 9 /* RLIMIT_AS */, 0, rl) == 0)
			as_limit = rl[0];
		as_limit_stale = 0;
	}
	if (as_limit == ~0ull)
		return 0;
	PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
	if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
		return 0;
	u64 used = pmc.PagefileUsage + lazy_reserved_bytes(); /* 遅延コミットの写像のまだ触っていない分も数える */
	return used + len > as_limit || len > as_limit;
}

/*
 * munmap で開けた穴。Windows は割り当て (VirtualAlloc 1回分) の一部だけを解放できないので、一部の munmap は
 * 確保を解くだけで、予約は残る。予約だけのページは PROT_NONE の写像 (do_mmap) と見分けがつかないので、穴は
 * ここで覚え、写像が無いものとして扱う (msync / mincore / madvise の ENOMEM、MAP_FIXED_NOREPLACE)
 */
static struct {
	u64 lo, hi;
} *holes;
static int nholes, capholes;
static SRWLOCK hole_lock = SRWLOCK_INIT;

static void holes_remove(u64 lo, u64 hi)
{
	AcquireSRWLockExclusive(&hole_lock);
	for (int i = 0; i < nholes;) {
		u64 a = holes[i].lo, b = holes[i].hi;
		if (b <= lo || a >= hi) {
			i++;
			continue;
		}
		/* 重なる部分を除く (2つに分かれることがある) */
		holes[i] = holes[--nholes];
		if (a < lo && nholes < capholes)
			holes[nholes++] = (typeof(*holes)){a, lo};
		if (b > hi && nholes < capholes)
			holes[nholes++] = (typeof(*holes)){hi, b};
	}
	ReleaseSRWLockExclusive(&hole_lock);
}

static void holes_add(u64 lo, u64 hi)
{
	holes_remove(lo, hi);
	AcquireSRWLockExclusive(&hole_lock);
	if (nholes + 2 >= capholes) {
		int nc = capholes ? capholes * 2 : 64;
		void *n = realloc(holes, nc * sizeof *holes);
		if (n) {
			holes = n;
			capholes = nc;
		}
	}
	if (nholes < capholes)
		holes[nholes++] = (typeof(*holes)){lo, hi};
	ReleaseSRWLockExclusive(&hole_lock);
}

/* [lo, hi) のうち穴でないところの最初の番地 (全部穴なら hi) を p から探す */
static u64 hole_skip(u64 p, u64 hi)
{
	AcquireSRWLockShared(&hole_lock);
	for (int moved = 1; moved && p < hi;) {
		moved = 0;
		for (int i = 0; i < nholes; i++)
			if (holes[i].lo <= p && p < holes[i].hi) {
				p = holes[i].hi;
				moved = 1;
			}
	}
	ReleaseSRWLockShared(&hole_lock);
	return p < hi ? p : hi;
}

/* [lo, hi) が穴と重なるか */
static int holes_hit(u64 lo, u64 hi)
{
	int hit = 0;
	AcquireSRWLockShared(&hole_lock);
	for (int i = 0; i < nholes && !hit; i++)
		hit = holes[i].lo < hi && lo < holes[i].hi;
	ReleaseSRWLockShared(&hole_lock);
	return hit;
}

/*
 * 予約の途中にファイルのビューを置いて (seg_view)、いくつにも分かれた割り当ての、分ける前の範囲。Windows ではビューの
 * 前と後ろが別の割り当てになるが、munmap (do_munmap) は分ける前の 1 つの割り当てとして扱い、範囲の外に残る所が全部
 * 穴か空きになったときにまとめて解放する (split_release)。分かれた割り当てを 1 つずつ解放すると、64KB 境界でない
 * 空きができ、Windows はそこに新しい予約を作れない (前のように穴にしておけば MAP_FIXED で置き直せる)。hole_lock で守る
 */
static struct {
	u64 lo, hi;
} *splits;
static int nsplits, capsplits;

static void split_note(u64 lo, u64 hi)
{
	AcquireSRWLockExclusive(&hole_lock);
	int have = 0;
	for (int i = 0; i < nsplits && !have; i++)
		have = splits[i].lo <= lo && lo < splits[i].hi;
	if (!have && nsplits == capsplits) {
		int nc = capsplits ? capsplits * 2 : 32;
		void *n = realloc(splits, nc * sizeof *splits);
		if (n) {
			splits = n;
			capsplits = nc;
		}
	}
	if (!have && nsplits < capsplits)
		splits[nsplits++] = (typeof(*splits)){lo, hi};
	ReleaseSRWLockExclusive(&hole_lock);
}

/* a を含む分ける前の範囲 */
static int split_find(u64 a, u64 *lo, u64 *hi)
{
	if (!__atomic_load_n(&nsplits, __ATOMIC_RELAXED))
		return 0;
	int r = 0;
	AcquireSRWLockShared(&hole_lock);
	for (int i = 0; i < nsplits && !r; i++)
		if (splits[i].lo <= a && a < splits[i].hi) {
			*lo = splits[i].lo;
			*hi = splits[i].hi;
			r = 1;
		}
	ReleaseSRWLockShared(&hole_lock);
	return r;
}

/* [lo, hi) が分ける前の範囲と重なるか */
static int split_hit(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&nsplits, __ATOMIC_RELAXED))
		return 0;
	int r = 0;
	AcquireSRWLockShared(&hole_lock);
	for (int i = 0; i < nsplits && !r; i++)
		r = splits[i].lo < hi && lo < splits[i].hi;
	ReleaseSRWLockShared(&hole_lock);
	return r;
}

/* [lo, hi) が全部空きか munmap の穴か */
static int split_unused(u64 lo, u64 hi)
{
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 e = (u64)mi.BaseAddress + mi.RegionSize;
		if (e > hi)
			e = hi;
		if (mi.State != MEM_FREE && hole_skip(p, e) < e)
			return 0;
		p = e;
	}
	return 1;
}

/* 分ける前の範囲 [lo, hi) の私有の割り当てを全部解放し、表から外す */
static void split_release(u64 lo, u64 hi)
{
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		if (mi.State != MEM_FREE && mi.Type == MEM_PRIVATE && (u64)mi.AllocationBase >= lo &&
		    VirtualFree(mi.AllocationBase, 0, MEM_RELEASE))
			continue; /* 同じ番地をもう一度見る (空きになった) */
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	holes_remove(lo, hi);
	AcquireSRWLockExclusive(&hole_lock);
	for (int i = 0; i < nsplits; i++)
		if (splits[i].lo == lo) {
			splits[i] = splits[--nsplits];
			break;
		}
	ReleaseSRWLockExclusive(&hole_lock);
}

/*
 * 遅延コミット (Linux の overcommit に近づける)。大きな (LAZY_MIN 以上の) 読み書きできる匿名の私有写像は予約
 * だけにして、範囲と保護をこの表に覚える。触ってアクセス違反になったら (VEH。Go のプロセスはデバッガが最初の
 * 機会で受けて VEH に回す。trap.c)、その周りの LAZY_CHUNK を覚えた保護でコミットして続ける (mem_lazy_fault)。
 * Windows はコミットした分だけシステムのコミット (RAM + ページファイル) を数え、fork (RtlCloneUserProcess) は
 * それを複製する。Go はプロセスごとにヒープのアリーナ索引 (32MB) とアリーナ (64MB) を写すので、丸ごとコミット
 * すると並列の試験 (go test std、stress-ng) で fork / mmap が ENOMEM になり、Go が "out of memory allocating heap
 * arena map" で落ちた (ページファイルの無いマシンでは上限が RAM)。
 *
 * - 表の範囲は重ならず番地の順。munmap / mmap(MAP_FIXED) で外し、mprotect で保護を変え (PROT_NONE なら外す)、
 *   madvise(MADV_DONTNEED / MADV_FREE) はコミットを解いて表に戻す (次に触ると 0 のページ。Linux と同じ)
 * - スタックに使うメモリは遅延にしない: Windows は例外の記録をその時の rsp の下に積むので、そこが予約だけだと
 *   積めずにプロセスごと終わる。MAP_STACK / MAP_GROWSDOWN の写像は今まで通りコミットし、clone の新しい
 *   スタックと sigaltstack はその時にコミットする (mem_commit_stack / mem_commit_range)。Go のプロセスは
 *   デバッガが記録を積む前に処理用のスタックに移すので要らない
 * - カーネルモードで読み書きする Windows の API は、予約だけのページで例外にならずエラーを返す。ydkproc では
 *   D3DKMT (dxg.c) だけで、/dev/dxg の D3DKMT の ioctl を使うプロセスは遅延をやめる (mem_lazy_off。native_gpu で
 *   Windows の d3d12.dll を受け取るだけのプロセスはやめない。dxg.c の dxg_kmt_used)。ydkd の ptrace_access
 *   (Read/WriteProcessMemory) は予約だけのページを 0 として読み、書くときはコミットしてから書く (server.c)
 * - fork の子は表 (ヒープ) をそのまま受け継ぐ (予約だけのページは予約のまま複製される)
 * - 表を変える処理 (mprotect、madvise、MAP_FIXED の上書き) は lazy_cs を持ったまま Windows の状態も変え、
 *   例外の処理は lazy_cs を持って調べてコミットする (古い保護でコミットしない)。lazy_cs を持ったまま
 *   elf_forget / maps_forget を呼ばない (fork は elf の patch_lock → lazy_cs、/proc/self/maps は maps の lock →
 *   lazy_cs の順に取る)
 * - clone を通らずにスタックとして使われる写像 (swapcontext のコルーチンなど) は、遅延の範囲だと push の先が
 *   予約だけのページになり、例外の記録を積めずにプロセスごと落ちる。デバッガ (ydkd/faultdbg.c) が付いていれば
 *   記録を積む前に処理用のスタックへ移すので落ちない。デバッガを頼むのは Go のプロセスだけなので (elf.c)、
 *   付いていないプロセスでは LAZY_MIN_NODBG 以上の写像だけを遅延にする (コルーチンのスタックはそれより小さいと
 *   見込む)。madvise(MADV_DONTNEED / MADV_FREE) で返したメモリは、コミットを返すためにデバッガが無くても遅延に戻す
 *   (その後でスタックに使い回すのは、clone で使うスレッドのスタックなら mem_commit_stack が守る)。
 *   デバッガは例外のたびにプロセスの全スレッドを止めて ydkd を往復するので、Go 以外には付けない (Firefox の
 *   設定の画面を開くのが 4 倍遅かった)
 */
#define MAP_GROWSDOWN 0x100
#define MAP_POPULATE 0x8000
#define MAP_STACK 0x20000
#define LAZY_MIN (1ull << 20)
#define LAZY_MIN_NODBG (64ull << 20)
#define SHARE_PRIV_MIN (1ull << 20) /* 読むだけのファイルの MAP_PRIVATE を共有の区画で写す最小の大きさ (do_mmap) */
#define ELF_SHARE_MIN (128ull << 10) /* ELF なら (コピーの手間が区画とハンドルの手間より大きい) */
#define SEG_SHARE_MIN (64ull << 10)  /* 予約の途中への MAP_FIXED を共有の区画で写す最小の大きさ (seg_view) */
#define SEG_FILE_MAX (256ull << 20)  /* これより大きなファイルは、写す長さがファイルの 1/4 以上のときだけ (seg_view) */
#define LAZY_CHUNK (256ull << 10)
#define DEMAND_CHUNK (4ull << 10)
#define DEMAND_WIN (64ull << 10) /* オンデマンド読み込みの区画を 1 回の例外で読ませて写す範囲 (mem_lazy_fault) */

static struct lazy {
	u64 lo, hi;
	DWORD prot;
	u64 gid;  /* 非 0: オンデマンド読み込みのファイル区画 (LK_SHM_FAULT) */
	u64 goff; /* lo に対応する区画内オフセット */
	HANDLE h; /* 非 NULL: placeholder 予約 + MapViewOfFile3 による原子的マッピング */
} *lazy;
static int nlazy, caplazy;
static CRITICAL_SECTION lazy_cs;
static int lazy_on; /* sys_init で 1 (YDK_NOLAZY なら 0) */

/* 大きさ len の新しい範囲を遅延にしてよいか (上の注釈の最後の項) */
static int lazy_ok(u64 len)
{
	if (!lazy_on || len < LAZY_MIN)
		return 0;
	return len >= LAZY_MIN_NODBG || trap_debugged();
}

static void lazy_lock(void)
{
	EnterCriticalSection(&lazy_cs);
}

static void lazy_unlock(void)
{
	LeaveCriticalSection(&lazy_cs);
}

/* hi が a より後ろの最初の範囲の添字 (lazy_cs を持って) */
static int lazy_index(u64 a)
{
	int l = 0, h = nlazy;
	while (l < h) {
		int m = (l + h) / 2;
		if (lazy[m].hi <= a)
			l = m + 1;
		else
			h = m;
	}
	return l;
}

/* [lo, hi) を保護 prot の遅延の範囲にする (prot が 0 なら外す)。gid != 0 はオンデマンドファイル区画。lazy_cs を持って */
static int lazy_set_ex(u64 lo, u64 hi, DWORD prot, u64 gid, u64 goff, HANDLE h)
{
	if (lo >= hi)
		return 0;
	int i = lazy_index(lo), j = i;
	while (j < nlazy && lazy[j].lo < hi)
		j++;
	if (i == j && !prot)
		return 0;
	if (nlazy + 2 > caplazy) {
		int nc = caplazy ? caplazy * 2 : 64;
		void *n = realloc(lazy, nc * sizeof *lazy);
		if (!n)
			return -1;
		lazy = n;
		caplazy = nc;
	}
	/* 重なる範囲 [i, j) を、前後のはみ出し・新しい範囲で置き換える */
	struct lazy ins[3];
	int n = 0;
	if (i < j && lazy[i].lo < lo)
		ins[n++] = (struct lazy){lazy[i].lo, lo, lazy[i].prot, lazy[i].gid, lazy[i].goff, lazy[i].h};
	if (prot)
		ins[n++] = (struct lazy){lo, hi, prot, gid, goff, h};
	if (i < j && lazy[j - 1].hi > hi) {
		u64 tail_goff = lazy[j - 1].gid ? lazy[j - 1].goff + (hi - lazy[j - 1].lo) : 0;
		ins[n++] = (struct lazy){hi, lazy[j - 1].hi, lazy[j - 1].prot, lazy[j - 1].gid, tail_goff, lazy[j - 1].h};
	}
	memmove(&lazy[i + n], &lazy[j], (nlazy - j) * sizeof *lazy);
	memcpy(&lazy[i], ins, n * sizeof *ins);
	nlazy += n - (j - i);
	/* 隣り合って同じ保護・同じ区画かつ連続ならまとめる */
	for (int k = i > 0 ? i - 1 : 0; k + 1 < nlazy && k <= i + n;) {
		int same_src = lazy[k].gid == lazy[k + 1].gid && lazy[k].h == lazy[k + 1].h &&
			       (!lazy[k].gid || lazy[k].goff + (lazy[k].hi - lazy[k].lo) == lazy[k + 1].goff);
		if (lazy[k].hi == lazy[k + 1].lo && lazy[k].prot == lazy[k + 1].prot && same_src) {
			lazy[k].hi = lazy[k + 1].hi;
			memmove(&lazy[k + 1], &lazy[k + 2], (nlazy - k - 2) * sizeof *lazy);
			nlazy--;
		} else {
			k++;
		}
	}
	return 0;
}

static int lazy_set(u64 lo, u64 hi, DWORD prot)
{
	return lazy_set_ex(lo, hi, prot, 0, 0, NULL);
}

/* [lo, hi) と重なる遅延の範囲があるか (lazy_cs を持って) */
static int lazy_overlaps(u64 lo, u64 hi)
{
	int i = lazy_index(lo);
	return i < nlazy && lazy[i].lo < hi;
}

/* 番地 a の遅延の保護 (無ければ 0)。*end に同じ扱いが続く終わり (次の境目) を入れる (lazy_cs を持って) */
static DWORD lazy_prot_at(u64 a, u64 *end)
{
	int i = lazy_index(a);
	if (i < nlazy && lazy[i].lo <= a) {
		*end = lazy[i].hi;
		return lazy[i].prot;
	}
	*end = i < nlazy ? lazy[i].lo : ~0ull;
	return 0;
}

/* VirtualQuery と同じだが、予約だけの領域は遅延の範囲の境目で切り、遅延なら *lp にその保護を入れる
 * (遅延でなければ 0)。lazy_cs を持って */
static int vq(u64 a, MEMORY_BASIC_INFORMATION *mi, DWORD *lp)
{
	*lp = 0;
	if (!VirtualQuery((void *)a, mi, sizeof *mi))
		return 0;
	if (mi->State == MEM_RESERVE && nlazy) {
		u64 s = (u64)mi->BaseAddress, e = s + mi->RegionSize, pe;
		*lp = lazy_prot_at(s, &pe);
		if (pe < e)
			mi->RegionSize = pe - s;
	}
	return 1;
}

int mem_query(u64 addr, MEMORY_BASIC_INFORMATION *mi)
{
	DWORD lp;
	lazy_lock();
	int r = vq(addr, mi, &lp);
	lazy_unlock();
	if (r && lp) {
		mi->State = MEM_COMMIT;
		mi->Protect = lp;
	}
	return r;
}

/* 保護 pr のページに kind (0 読み、1 書き、8 実行) で触れるか */
static int prot_allows(DWORD pr, u64 kind)
{
	if (pr & (PAGE_NOACCESS | PAGE_GUARD))
		return 0;
	if (kind == 1)
		return (pr & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
	if (kind == 8)
		return (pr & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
	return 1;
}

/* [lo, hi) の予約だけのページを保護 prot でコミットする。ydkd が書き込むためにコミットした触れないページ
 * (server.c の ptrace_access) も prot にする。何か変えたら 1 (lazy_cs を持って) */
static int lazy_commit(u64 lo, u64 hi, DWORD prot)
{
	int changed = 0;
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > hi)
			rend = hi;
		DWORD old;
		if (mi.State == MEM_RESERVE)
			changed |= VirtualAlloc((void *)p, rend - p, MEM_COMMIT, prot) != NULL;
		else if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE && mi.Protect == PAGE_NOACCESS)
			changed |= VirtualProtect((void *)p, rend - p, prot, &old) != 0;
		p = rend;
	}
	return changed;
}

/*
 * Windows のコミットの残りが、want を使うと上限の 1/16 (1GB 以上) を切るか (1 回 0.4µs)。ydkd が fork と clone を断る
 * commit_low と同じ見方。ページファイルの無いマシンでは上限が RAM と同じで、Linux のプログラムが使い切ると
 * Windows の dwm やサービスが確保に失敗して落ちる (stress-ng の env が 4 つで約 13GB を使い、画面が使えなくなった)。
 * Linux の OOM killer の代わりに、私有のメモリの確保はここで断る: mmap、brk、mremap、mprotect は ENOMEM、遅延
 * コミットのページを触ったときはそのプロセスを SIGKILL で終わらせる (mem_lazy_fault)
 */
int mem_commit_low(u64 want)
{
	/* 十分な空きコミットがある間は 50ms 以内の小さな要求で毎回 GlobalMemoryStatusEx を呼ばない */
	static volatile LONG64 ok_until;
	if (want < (16ull << 20)) {
		u64 now = GetTickCount64();
		if (now < (u64)__atomic_load_n(&ok_until, __ATOMIC_RELAXED))
			return 0;
	}
	MEMORYSTATUSEX ms = {sizeof ms};
	if (!GlobalMemoryStatusEx(&ms))
		return 0;
	u64 reserve = ms.ullTotalPageFile / 16;
	if (reserve < (1ull << 30))
		reserve = 1ull << 30;
	if (ms.ullAvailPageFile >= reserve && ms.ullAvailPageFile - reserve >= want) {
		if (ms.ullAvailPageFile - reserve >= (256ull << 20))
			__atomic_store_n(&ok_until, (LONG64)(GetTickCount64() + 50), __ATOMIC_RELAXED);
		return 0;
	}
	__atomic_store_n(&ok_until, 0, __ATOMIC_RELAXED);
	static volatile LONG64 logged; /* 最後に出した時刻 (GetTickCount64)。10 秒に 1 回まで */
	u64 now = GetTickCount64(), last = (u64)logged;
	if (now - last >= 10000 && InterlockedCompareExchange64(&logged, (LONG64)now, (LONG64)last) == (LONG64)last)
		lkr_log("Windows のコミットの残りが %llu MB (上限 %llu MB) なので、%llu KB のメモリを確保しません",
			(unsigned long long)(ms.ullAvailPageFile >> 20), (unsigned long long)(ms.ullTotalPageFile >> 20),
			(unsigned long long)(want >> 10));
	return 1;
}

static SRWLOCK demand_locks[64];

int mem_lazy_fault(u64 addr, u64 kind)
{
	if (!__atomic_load_n(&nlazy, __ATOMIC_RELAXED))
		return 0;
	int ok = 0, oom = 0;
	u64 clo = 0, chi = 0; /* コミットした範囲 */
	lazy_lock();
	int i = lazy_index(addr);
	if (i < nlazy && lazy[i].lo <= addr) {
		if (lazy[i].gid) {
			/* オンデマンド読み込みのファイル区画: 触ったページを含む DEMAND_WIN の範囲を ydkd に読ませてから、
			 * placeholder を MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) で原子的に公開する。前は 4 KiB ずつで、続けて触ると
			 * 1 ページごとに例外、ydkd との往復、写しを繰り返していた (29MB を全部触って 1 回目 269ms、写し直すと 56ms) */
			DWORD prot = lazy[i].prot;
			if (!prot_allows(prot, kind)) {
				lazy_unlock();
				return 0;
			}
			u64 wlo = addr & ~(DEMAND_WIN - 1);
			u64 lo = wlo, hi = lo + DEMAND_WIN, pg = PAGE_DOWN(addr);
			if (lo < lazy[i].lo)
				lo = lazy[i].lo;
			if (hi > lazy[i].hi)
				hi = lazy[i].hi;
			u64 gid = lazy[i].gid;
			u64 foff = lazy[i].goff + (lo - lazy[i].lo);
			u64 flen = hi - lo;
			HANDLE h = lazy[i].h;
			lazy_unlock();
			/* 同じ範囲を写すもの (mem_commit_range も) は同じロック */
			SRWLOCK *dl = &demand_locks[(wlo >> 16) & 63];
			AcquireSRWLockExclusive(dl);
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQuery((void *)pg, &mi, sizeof mi) && mi.State == MEM_COMMIT) {
				int allow = prot_allows(mi.Protect, kind);
				ReleaseSRWLockExclusive(dl);
				return allow;
			}
			if (mem_commit_low(flen)) {
				ReleaseSRWLockExclusive(dl);
				lkr_log("Windows のコミットが足りないので、プロセスを終わらせます (OOM。番地 0x%llx)",
					(unsigned long long)addr);
				lk_sigexit(9);
			}
			i64 r = lk_shm_fault(gid, foff, flen);
			if (r == 0) {
				if (h) {
					/* 範囲のうち placeholder のまま (まだ写していない) 続きを 1 つずつまとめて写す。ほかの範囲は、先に
					 * 写したページ (区画の先頭、mem_commit_range) */
					int ok = 0;
					DWORD e = 0;
					for (u64 p = lo; p < hi;) {
						MEMORY_BASIC_INFORMATION m2;
						if (!VirtualQuery((void *)p, &m2, sizeof m2))
							break;
						u64 re = (u64)m2.BaseAddress + m2.RegionSize;
						if (re > hi)
							re = hi;
						int here = p <= pg && pg < re;
						if (m2.State == MEM_RESERVE) {
							if (ph_demand_map(h, p, foff + (p - lo), re - p, prot))
								ok |= here;
							else if (here)
								/* まとめて写せなければ、触ったページだけでも */
								ok = ph_demand_map(h, pg, foff + (pg - lo), PAGE_SZ, prot), e = GetLastError();
						} else if (here) {
							ok = 1;
						}
						p = re;
					}
					if (!ok) {
						ReleaseSRWLockExclusive(dl);
						lkr_log("オンデマンド読み込みのページを写せません (番地 0x%llx、err %lu)。SIGSEGV になります",
							(unsigned long long)pg, e);
						return 0;
					}
				} else if (prot != PAGE_READONLY) {
					DWORD old;
					VirtualProtect((void *)lo, flen, prot, &old);
				}
				ReleaseSRWLockExclusive(dl);
				return 1;
			}
			ReleaseSRWLockExclusive(dl);
			if (r == -12 /* ENOMEM */) {
				lkr_log("Windows のコミットが足りないので、プロセスを終わらせます (OOM。番地 0x%llx)",
					(unsigned long long)addr);
				lk_sigexit(9);
			}
			return 0;
		}
		u64 lo = addr & ~(LAZY_CHUNK - 1), hi = lo + LAZY_CHUNK, pg = PAGE_DOWN(addr);
		if (lo < lazy[i].lo)
			lo = lazy[i].lo;
		if (hi > lazy[i].hi)
			hi = lazy[i].hi;
		if (mem_commit_low(hi - lo)) {
			/* ほかのスレッドが先にコミットしていれば、そのままやり直させる */
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQuery((void *)pg, &mi, sizeof mi) && mi.State == MEM_COMMIT)
				ok = prot_allows(mi.Protect, kind);
			else
				oom = 1;
			lazy_unlock();
			if (oom) {
				/* Linux の OOM killer と同じく、このプロセスを SIGKILL で終わらせる (Windows の側を落とさない) */
				lkr_log("Windows のコミットが足りないので、プロセスを終わらせます (OOM。番地 0x%llx)",
					(unsigned long long)addr);
				lk_sigexit(9);
			}
			return ok;
		}
		ok = lazy_commit(lo, hi, lazy[i].prot);
		if (!ok) { /* まとまりでコミットできない (コミットの上限): そのページだけ */
			ok = lazy_commit(pg, pg + PAGE_SZ, lazy[i].prot);
			lo = pg, hi = pg + PAGE_SZ;
		}
		if (ok)
			clo = lo, chi = hi;
		/* ほかのスレッドが先にコミットした: 触れる保護ならやり直させる (触れないなら本物の違反) */
		MEMORY_BASIC_INFORMATION mi;
		if (!ok && VirtualQuery((void *)pg, &mi, sizeof mi) && mi.State == MEM_COMMIT)
			ok = prot_allows(mi.Protect, kind);
	}
	lazy_unlock();
	/* 共有の区画のビューでコミットしたページは、同じ区画のほかのビューにも現れる (写したときの保護で)。ART の JIT の
	 * 書く側のビューの見張り (jit.c) を付け直す */
	if (chi)
		jit_lazy_committed(clo, chi);
	return ok;
}

/*
 * 予約だけで作った共有の区画 (ydkd/shm.c の new_section の lazy) のビューの [lo, hi) を、保護 prot の遅延の範囲にする
 * (shm.c の map_section)。コミット済みの所 (ほかのビューやプロセスがコミットした) の保護は今 prot にする (予約とコミットの
 * 混ざった範囲の VirtualProtect はまとめて失敗する)。遅延をやめたプロセス (mem_lazy_off) か commit なら全部コミットする
 */
void mem_lazy_view(u64 lo, u64 hi, DWORD prot, int commit)
{
	lazy_lock();
	int all = commit || !lazy_on;
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > hi)
			rend = hi;
		DWORD old;
		if (mi.State == MEM_COMMIT)
			VirtualProtect((void *)p, rend - p, prot, &old);
		else if (mi.State == MEM_RESERVE && all)
			VirtualAlloc((void *)p, rend - p, MEM_COMMIT, prot);
		p = rend;
	}
	if (!all)
		lazy_set(lo, hi, prot);
	lazy_unlock();
}

void mem_demand_view(u64 lo, u64 hi, DWORD prot, u64 gid, u64 goff, HANDLE h)
{
	lazy_lock();
	if (!h && prot != PAGE_READONLY) {
		for (u64 p = lo; p < hi;) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery((void *)p, &mi, sizeof mi))
				break;
			u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
			if (rend > hi)
				rend = hi;
			if (mi.State == MEM_COMMIT) {
				DWORD old;
				VirtualProtect((void *)p, rend - p, prot, &old);
			}
			p = rend;
		}
	}
	lazy_set_ex(lo, hi, prot, gid, goff, h);
	lazy_unlock();
}

static int lazy_has_demand(u64 lo, u64 hi)
{
	for (int i = lazy_index(lo); i < nlazy && lazy[i].lo < hi; i++)
		if (lazy[i].gid)
			return 1;
	return 0;
}

static void lazy_reprot(u64 lo, u64 hi, DWORD prot)
{
	u64 cur = lo;
	while (cur < hi) {
		int i = lazy_index(cur);
		if (i >= nlazy || lazy[i].lo >= hi)
			break;
		u64 a = lazy[i].lo > cur ? lazy[i].lo : cur;
		u64 b = lazy[i].hi < hi ? lazy[i].hi : hi;
		u64 gid = lazy[i].gid;
		u64 goff = gid ? lazy[i].goff + (a - lazy[i].lo) : 0;
		HANDLE h = lazy[i].h;
		lazy_set_ex(a, b, prot, gid, goff, h);
		cur = b;
	}
}

/* [lo, hi) の保護を prot にする: コミット済みの所は今、遅延の範囲の所は触ってコミットするとき (jit.c の見張り) */
void mem_protect_range(u64 lo, u64 hi, DWORD prot)
{
	lazy_lock();
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > hi)
			rend = hi;
		DWORD old;
		if (mi.State == MEM_COMMIT)
			VirtualProtect((void *)p, rend - p, prot, &old);
		p = rend;
	}
	if (lazy_overlaps(lo, hi))
		lazy_reprot(lo, hi, prot);
	lazy_unlock();
}

/* 予約だけのビュー [a, a + n) のうち、コミット済みの所だけを dst にコピーする (残りは 0 にする)。shm.c の mremap */
void mem_copy_committed(void *dst, u64 a, u64 n)
{
	for (u64 p = a; p < a + n;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > a + n)
			rend = a + n;
		if (mi.State == MEM_COMMIT)
			memcpy((u8 *)dst + (p - a), (void *)p, rend - p);
		p = rend;
	}
}

static void cow_writable(u64 lo, u64 hi);
static void cow_privatize(u64 lo, u64 hi);

void mem_commit_range(u64 addr, u64 len)
{
	if (addr + len >= addr)
		cow_writable(addr, addr + len); /* fork の子と共有している所 (cow) も書けるように */
	if (!__atomic_load_n(&nlazy, __ATOMIC_RELAXED) || addr + len < addr)
		return;
	u64 lo = PAGE_DOWN(addr), hi = PAGE_UP(addr + len);
	u64 cur = lo;
	lazy_lock();
	while (cur < hi) {
		int i = lazy_index(cur);
		if (i >= nlazy || lazy[i].lo >= hi)
			break;
		u64 a = lazy[i].lo > cur ? lazy[i].lo : cur;
		u64 b = lazy[i].hi < hi ? lazy[i].hi : hi;
		if (lazy[i].gid) {
			u64 gid = lazy[i].gid, foff = lazy[i].goff + (a - lazy[i].lo);
			HANDLE h = lazy[i].h;
			DWORD prot = lazy[i].prot;
			lazy_unlock();
			if (lk_shm_fault(gid, foff, b - a) == 0 && h && prot != PAGE_NOACCESS) {
				for (u64 pg = a; pg < b; pg += DEMAND_CHUNK) {
					u64 clen = b - pg < DEMAND_CHUNK ? b - pg : DEMAND_CHUNK;
					SRWLOCK *dl = &demand_locks[(pg >> 16) & 63]; /* mem_lazy_fault と同じく DEMAND_WIN ごと */
					AcquireSRWLockExclusive(dl);
					MEMORY_BASIC_INFORMATION mi;
					if (VirtualQuery((void *)pg, &mi, sizeof mi) && mi.State == MEM_RESERVE)
						ph_demand_map(h, pg, foff + (pg - a), clen, prot);
					ReleaseSRWLockExclusive(dl);
				}
			}
			lazy_lock();
		} else {
			lazy_commit(a, b, lazy[i].prot);
		}
		cur = b;
	}
	lazy_unlock();
}

/* [lo, hi) が全部コミットされているか */
static int all_committed(u64 lo, u64 hi)
{
	for (u64 p = lo; p < hi;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State != MEM_COMMIT)
			return 0;
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}

/*
 * スタックとして使い始める sp の下 (8MB まで) の遅延のページをコミットして、表から外す。sp から下へ、コミット済みか
 * 遅延のページが続く間だけたどる (ガードページや空きで止まり、隣の写像まで広げない)。sp のすぐ下がコミット済みでも
 * その下が遅延のことがある: glibc は終わったスレッドのスタックを使い回す前に、使っていた所より下を MADV_DONTNEED に
 * し (sp の近くは残す)、do_madvise がそこを遅延に戻す
 */
/*
 * MAP_STACK の匿名の私有の写像 (glibc のスレッドのスタック) の範囲。glibc はスレッドが終わるたびにスタックの使っていない
 * 所 (8MB 近く) を MADV_DONTNEED にし、使い回すときに mem_commit_stack がコミットし直していた。スレッドの多いプロセスで
 * 8MB をコミットから外すのは 60µs ほどかかり (ほかのコアの TLB を消す)、コミットし直すのも 40µs ほどで、pthread_create +
 * join の 4 分の 1 を占めていた。この範囲の MADV_DONTNEED / MADV_FREE はコミットを返さず、中身も 0 に戻さない (Linux と
 * 違う)。glibc は使い回すスタックの TLS などを自分で初期化するので困らない。jemalloc のように 0 に戻ることに頼るヒープは
 * MAP_STACK を付けないので今まで通り。munmap / MAP_FIXED / mremap で重なったら表から外す (一部だけでも全部外す)
 */
static struct stk {
	u64 lo, hi;
	/* mem_stack_lazy が整えた形 (pkeep が 0 なら無い): 確保の範囲 [sab, stop)、[plo, pkeep - PAGE_SZ) が読み書きの遅延、
	 * pkeep - PAGE_SZ がガードページ、[pkeep, stop) がコミット済み。使い回すスタックでこの形が残っていれば (stk_prepared_get)、
	 * mem_stack_lazy は問い合わせをガードページの 1 回だけにする。形を変えるもの (伸ばす、mprotect、遅延をやめる) は消す */
	u64 sab, stop, plo, pkeep;
} *stk;
static int nstk, capstk;
static SRWLOCK stk_lock = SRWLOCK_INIT;

static void stk_add(u64 lo, u64 hi)
{
	AcquireSRWLockExclusive(&stk_lock);
	if (nstk == capstk) {
		int nc = capstk ? capstk * 2 : 32;
		void *n = realloc(stk, nc * sizeof *stk);
		if (n) {
			stk = n;
			capstk = nc;
		}
	}
	if (nstk < capstk)
		stk[nstk++] = (struct stk){lo, hi, 0, 0, 0, 0};
	ReleaseSRWLockExclusive(&stk_lock);
}

static void stk_forget(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&nstk, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&stk_lock);
	for (int i = 0; i < nstk;)
		if (stk[i].lo < hi && lo < stk[i].hi)
			stk[i] = stk[--nstk];
		else
			i++;
	ReleaseSRWLockExclusive(&stk_lock);
}

/* sp を含む表の範囲の、mem_stack_lazy が整えた形。あれば 1 */
static int stk_prepared_get(u64 sp, u64 *sab, u64 *stop, u64 *plo, u64 *pkeep)
{
	if (!__atomic_load_n(&nstk, __ATOMIC_RELAXED))
		return 0;
	int r = 0;
	AcquireSRWLockShared(&stk_lock);
	for (int i = 0; i < nstk; i++)
		if (stk[i].lo < sp && sp <= stk[i].hi) {
			if (stk[i].pkeep) {
				*sab = stk[i].sab, *stop = stk[i].stop, *plo = stk[i].plo, *pkeep = stk[i].pkeep;
				r = 1;
			}
			break;
		}
	ReleaseSRWLockShared(&stk_lock);
	return r;
}

/* sp を含む表の範囲に整えた形を覚える (pkeep が 0 なら消す) */
static void stk_prepared_set(u64 sp, u64 sab, u64 stop, u64 plo, u64 pkeep)
{
	if (!__atomic_load_n(&nstk, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&stk_lock);
	for (int i = 0; i < nstk; i++)
		if (stk[i].lo < sp && sp <= stk[i].hi) {
			stk[i].sab = sab, stk[i].stop = stop, stk[i].plo = plo, stk[i].pkeep = pkeep;
			break;
		}
	ReleaseSRWLockExclusive(&stk_lock);
}

/* [lo, hi) と重なる範囲の整えた形を消す (hi が ~0 なら全部) */
static void stk_prepared_clear(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&nstk, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&stk_lock);
	for (int i = 0; i < nstk; i++)
		if (stk[i].lo < hi && lo < stk[i].hi)
			stk[i].pkeep = 0;
	ReleaseSRWLockExclusive(&stk_lock);
}

static int stk_covers(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&nstk, __ATOMIC_RELAXED))
		return 0;
	int r = 0;
	AcquireSRWLockShared(&stk_lock);
	for (int i = 0; i < nstk && !r; i++)
		r = stk[i].lo <= lo && hi <= stk[i].hi;
	ReleaseSRWLockShared(&stk_lock);
	return r;
}

static int stk_enabled(void);

void mem_commit_stack(u64 sp)
{
	if (!__atomic_load_n(&nlazy, __ATOMIC_RELAXED) || !sp || trap_debugged())
		return;
	/* スタックを syscall のたびに伸ばすなら (下の mem_stack_lazy)、子が始める前に要る sp の下だけ */
	u64 depth = stk_enabled() ? (256ull << 10) : (8ull << 20);
	u64 top = PAGE_UP(sp), lo = top > depth ? top - depth : 0;
	/*
	 * [lo, top) を、Windows の領域と遅延の表の境目で切った区切りの並びにする。VirtualQuery は問い合わせたページから「上へ」
	 * 同じ状態が続く所を返すので、下から上へたどる (前は sp から下へ 1 ページずつ問い合わせていて、256KB で 64 回、
	 * pthread の create + join の 1 周で 16µs かかり、その間 lazy_cs を持っていた)。処理は前と同じく sp から下へ: 遅延の所は
	 * コミットして表から外し、mem_stack_lazy が置いたガードページは外し、ほかのガードページ、触れない所、空き、遅延でない
	 * 予約で止まる
	 */
	struct seg {
		u64 a, b;
		DWORD state, prot, lp;
	} sg[128];
	int n = 0;
	lazy_lock();
	for (u64 q = lo; q < top;) {
		MEMORY_BASIC_INFORMATION mi;
		if (n == (int)(sizeof sg / sizeof *sg)) {
			/* 細かく割れすぎ (128 を超える区切り): 下のほうは見ず、ここから上だけにする。下に残った遅延の所は、
			 * コミットの上限のときと同じく触ったときに (mem_lazy_fault) */
			n = 0;
			lo = q;
		}
		if (!VirtualQuery((void *)q, &mi, sizeof mi)) {
			n = 0;
			lo = top;
			break;
		}
		u64 e = (u64)mi.BaseAddress + mi.RegionSize, le;
		DWORD lp = lazy_prot_at(q, &le);
		if (le < e)
			e = le;
		if (e > top)
			e = top;
		sg[n++] = (struct seg){q, e, mi.State, mi.Protect, lp};
		q = e;
	}
	for (int k = n - 1; k >= 0; k--) {
		struct seg *g = &sg[k];
		if (g->lp) {
			lazy_commit(g->a, g->b, g->lp);
			if (!all_committed(g->a, g->b))
				break; /* コミットの上限: 残りは触ったときに (mem_lazy_fault) */
			lazy_set(g->a, g->b, 0);
			continue;
		}
		if (g->state != MEM_COMMIT || (g->prot & PAGE_NOACCESS))
			break;
		if (g->prot == (PAGE_READWRITE | PAGE_GUARD)) {
			/* 前のスレッドのスタックの、syscall のたびに伸ばすためのガードページ (mem_stack_lazy) を外す */
			DWORD old;
			VirtualProtect((void *)g->a, g->b - g->a, PAGE_READWRITE, &old);
		} else if (g->prot & PAGE_GUARD) {
			break;
		}
	}
	lazy_unlock();
}
/*
 * スタックを syscall のたびに伸ばす。スレッドのスタック (Android の bionic は 1MB、glibc は 8MB) と最初のスレッドの
 * スタック (RLIMIT_STACK、既定 8MB) は、例外の記録を積めるように全部コミットしていた。実際に使うのは数十 KB で、
 * Waydroid ではスレッド 1200 本あまりと 120 プロセスの最初のスレッドで 2GB ほどの Windows のコミットになっていた。
 * そこで、Linux のコードを始める前に、sp の下の余白 (stk_grow。スタックの大きさの 1/8 で 256KB〜1MB) だけを残してコミットを
 * 解き、遅延の範囲にする。その下端の直下はガードページにし、TEB の DeallocationStack をこのスタックにする: push で 1 ページ
 * ずつ伸びるときは、Windows のカーネルがユーザーモードの例外にせずに伸ばす (Windows のスタックと同じ。遅延の範囲の
 * ページに例外で触ると、記録を積む所が予約だけでプロセスごと終わる)。カーネルが伸ばすと TEB の StackLimit が変わるので、
 * syscall の入口と VEH で 0x10000 に戻す (trap.c の kstack_enter)。syscall の入口 (mem_stack_check) では、rsp の下の
 * コミット済みの余白が stk_grow / 2 を切っていれば、rsp の下 stk_grow までコミットする。ページを順に触らないコード
 * (gcc の -fstack-clash-protection の無いもの) が、syscall の後で余白より大きなフレームを取って一番下から書くと、
 * ガードページを飛び越えてプロセスごと終わる (Linux なら伸びる。tests/linux/stack/stackgrow.c の bigframe)。
 * native_gpu で Windows の DLL が Linux のスタックで動くプロセスでは、使い始めた時点でやめる (mem_stack_stop)。
 * 使わないときは YDK_STACK_COMMIT=1 (今まで通り全部コミット)
 */
static int stk_lazy_on = -1;

static int stk_enabled(void)
{
	if (stk_lazy_on < 0) {
		char v[4];
		stk_lazy_on = !(GetEnvironmentVariableA("YDK_STACK_COMMIT", v, sizeof v) && v[0] == '1');
	}
	return stk_lazy_on && lazy_on && !trap_debugged();
}

/*
 * mem_stack_lazy が整えた形のスタックか: [lo, keep - PAGE_SZ) が読み書きの遅延の予約、keep - PAGE_SZ がガードページ、
 * [keep, sp) がコミット済みで遅延の表に無い。glibc は終わったスレッドのスタックを次の pthread_create に使い回すので、前の
 * スレッドが伸ばさずに終わればこの形のまま残っている。前は毎回 [keep, sp) のコミットの付け直し、[lo, keep) のコミットの
 * 解き直し (ほかのコアの TLB を消す)、ガードページの付け直しをしていた。MAP_STACK の写像なら stk の表に覚えた形を
 * 使うので (stk_prepared_get)、これは表に無いスタック (clone に渡した自前のスタックなど) のときだけ
 */
static int stack_prepared(u64 lo, u64 keep, u64 sp)
{
	MEMORY_BASIC_INFORMATION mi;
	DWORD lp;
	if (!vq(lo, &mi, &lp) || mi.State != MEM_RESERVE || lp != PAGE_READWRITE || lo + mi.RegionSize != keep - PAGE_SZ)
		return 0;
	if (!VirtualQuery((void *)(keep - PAGE_SZ), &mi, sizeof mi) || mi.State != MEM_COMMIT ||
	    mi.Protect != (PAGE_READWRITE | PAGE_GUARD) || mi.RegionSize != PAGE_SZ)
		return 0;
	if (!VirtualQuery((void *)keep, &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Protect != PAGE_READWRITE ||
	    keep + mi.RegionSize < PAGE_UP(sp))
		return 0;
	return !lazy_overlaps(keep - PAGE_SZ, PAGE_UP(sp));
}

/* sp の下に残す余白 (スタックの大きさの 1/8 で 256KB〜1MB) */
static u64 stk_grow_of(u64 size)
{
	u64 grow = size / 8;
	return grow < (256ull << 10) ? (256ull << 10) : grow > (1ull << 20) ? (1ull << 20) : PAGE_DOWN(grow);
}

void mem_stack_lazy(struct lthread *t, u64 sp)
{
	t->stk_lo = t->stk_top = t->stk_commit = 0;
	if (!sp || !stk_enabled())
		return;
	MEMORY_BASIC_INFORMATION mi;
	u64 ab, top, lo, keep, grow;
	/*
	 * 使い回しの MAP_STACK のスタック: 前のスレッドが整えた形 (stk の表) のまま、ガードページも残っていれば (前のスレッドが
	 * 伸ばしていない。カーネルが伸ばすとガードページは下へ動く) そのまま使う。VirtualQuery は返す領域の大きさの分だけ
	 * ページ表を見るので、8MB のスタックの確保の範囲と下端を問い合わせると、それだけで 10µs ほどかかっていた
	 */
	if (stk_prepared_get(sp, &ab, &top, &lo, &keep)) {
		grow = stk_grow_of(top - ab);
		if (keep == PAGE_DOWN(sp) - grow && VirtualQuery((void *)(keep - PAGE_SZ), &mi, sizeof mi) &&
		    mi.State == MEM_COMMIT && mi.Protect == (PAGE_READWRITE | PAGE_GUARD) && mi.RegionSize == PAGE_SZ)
			goto done;
		stk_prepared_set(sp, 0, 0, 0, 0);
	}
	if (!VirtualQuery((void *)(sp - 1), &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Type != MEM_PRIVATE)
		return;
	ab = (u64)mi.AllocationBase;
	/* 上端: 同じ確保の終わり (64MB より大きい確保はスタックとみなさない。cur_stack_alloc と同じ) */
	top = ab;
	while (top - ab <= LAZY_MIN_NODBG && VirtualQuery((void *)top, &mi, sizeof mi) && (u64)mi.AllocationBase == ab &&
	       mi.State != MEM_FREE)
		top = (u64)mi.BaseAddress + mi.RegionSize;
	if (top - ab > LAZY_MIN_NODBG)
		return;
	grow = stk_grow_of(top - ab);
	keep = PAGE_DOWN(sp) - grow;
	lazy_lock();
	/* 下端: sp から下へ、読み書きできるコミット済みのページか、読み書きの遅延のページが続く所まで (ガードページ、
	 * PROT_NONE、確保の外で止まる) */
	/* 確保の先頭から sp まで上へたどり、sp の直下まで続く読み書きの所 (コミット済み、か読み書きの遅延) の先頭を lo に
	 * (VirtualQuery の BaseAddress は問い合わせたページから始まる領域の先頭なので、下へはたどれない。下へ 1 ページずつ
	 * たどると 8MB のスタックで 2000 回、2ms かかっていた) */
	lo = ab;
	for (u64 p = ab, spd = PAGE_DOWN(sp); p < spd;) {
		DWORD lp;
		if (!vq(p, &mi, &lp) || (u64)mi.AllocationBase != ab)
			break;
		u64 e = p + mi.RegionSize;
		/* 前のスレッドが使ったスタック (glibc は使い回す) には、前に置いたガードページが残っていることがある */
		int ok = mi.State == MEM_COMMIT ? (mi.Protect & ~PAGE_GUARD) == PAGE_READWRITE
						: (mi.State == MEM_RESERVE && lp == PAGE_READWRITE);
		if (!ok)
			lo = e;
		p = e;
	}
	if (keep <= lo + grow) { /* 小さなスタック: 今まで通り */
		lazy_unlock();
		return;
	}
	if (!stack_prepared(lo, keep, sp)) {
		/* [keep, sp) は確かにコミット (使い回しのスタックなら遅延のことがある)。[lo, keep) はコミットを解いて遅延に */
		lazy_commit(keep, PAGE_UP(sp), PAGE_READWRITE);
		lazy_set(keep, PAGE_UP(sp), 0);
		if (!VirtualFree((void *)lo, keep - lo, MEM_DECOMMIT) || lazy_set(lo, keep - PAGE_SZ, PAGE_READWRITE) < 0) {
			lazy_commit(lo, keep, PAGE_READWRITE);
			lazy_unlock();
			return;
		}
		/* 下端の直下をガードページにする。TEB の DeallocationStack〜StackBase の中のガードページは、Windows のカーネルが
		 * ユーザーモードの例外にせずに 1 ページずつ伸ばす (Windows のスタックと同じ。push で伸びるときに例外の記録を積めない
		 * 問題が起きない)。最初のスレッドの DeallocationStack は Windows のスタック (このスタック) の先頭のまま */
		VirtualAlloc((void *)(keep - PAGE_SZ), PAGE_SZ, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
	}
	lazy_unlock();
	stk_prepared_set(sp, ab, top, lo, keep);
done:
	/* TEB の DeallocationStack をこのスタックにするのは、最初の syscall の入口 (mem_stack_enter。処理用のスタックの上)。
	 * clone の子はまだ Windows のスタックの上で動いていて、そこを伸ばすときにカーネルが範囲の外とみなす。最初の
	 * スレッドのスタックは Windows のスタックそのもので、DeallocationStack はもう合っている */
	{
		u64 dealloc = *(u64 *)((u8 *)NtCurrentTeb() + 0x1478);
		t->stk_dl = dealloc < ab || dealloc >= top ? lo : 0;
	}
	t->stk_lo = lo;
	t->stk_top = top;
	t->stk_grow = grow;
	t->stk_commit = keep;
}
void mem_stack_grow(struct lthread *t, u64 rsp)
{
	u64 nlo = PAGE_DOWN(rsp) > t->stk_lo + t->stk_grow ? PAGE_DOWN(rsp) - t->stk_grow : t->stk_lo;
	if (nlo >= t->stk_commit)
		return;
	if (mem_commit_low(t->stk_commit - nlo))
		return; /* 残りは触ったときに (mem_lazy_fault が OOM を扱う) */
	stk_prepared_clear(t->stk_lo, t->stk_top); /* 整えた形が変わる */
	lazy_lock();
	/* 遅延の範囲を覚えた保護でコミットし (PROT_NONE にした所はそのまま)、コミットした所を表から外す */
	for (int i = lazy_index(nlo); i < nlazy && lazy[i].lo < t->stk_commit;) {
		u64 a = lazy[i].lo > nlo ? lazy[i].lo : nlo, b = lazy[i].hi < t->stk_commit ? lazy[i].hi : t->stk_commit;
		DWORD pr = lazy[i].prot;
		if (pr == PAGE_NOACCESS) {
			i++;
			continue;
		}
		lazy_commit(a, b, pr);
		if (!all_committed(a, b)) {
			i++;
			continue;
		}
		lazy_set(a, b, 0);
		i = lazy_index(b);
	}
	/* 新しい下端の直下をガードページに (mem_stack_lazy と同じ) */
	MEMORY_BASIC_INFORMATION mi;
	if (nlo >= t->stk_lo + PAGE_SZ && VirtualQuery((void *)(nlo - PAGE_SZ), &mi, sizeof mi) && mi.State == MEM_RESERVE) {
		lazy_set(nlo - PAGE_SZ, nlo, 0);
		VirtualAlloc((void *)(nlo - PAGE_SZ), PAGE_SZ, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
	}
	lazy_unlock();
	t->stk_commit = nlo;
}

int lkr_stk_stop;

/* syscall の入口で (処理用のスタックの上): StackLimit を戻し、まだなら DeallocationStack をこのスタックにする。
 * 元の値はスレッドの終わりに戻す (Windows はスレッドが終わるとき DeallocationStack のスタックを解放する。戻さないと
 * Linux のスタックを解放される。Windows のスタックに戻って動くときも要る) */
void mem_stack_enter(struct lthread *t)
{
	mem_stack_limit();
	if (t->stk_dl) {
		u64 *d = (u64 *)((u8 *)NtCurrentTeb() + 0x1478);
		if (!t->stk_dealloc)
			t->stk_dealloc = *d;
		*d = t->stk_dl;
		t->stk_dl = 0;
	}
}

void mem_stack_teb_restore(struct lthread *t)
{
	if (t)
		t->stk_dl = 0;
	if (t && t->stk_dealloc) {
		*(u64 *)((u8 *)NtCurrentTeb() + 0x1478) = t->stk_dealloc;
		t->stk_dealloc = 0;
	}
}

/* スレッド t のスタックの遅延の所を全部コミットして、扱うのをやめる */
void mem_stack_unlazy(struct lthread *t)
{
	if (!t->stk_commit)
		return;
	stk_prepared_clear(t->stk_lo, t->stk_top);
	lazy_lock();
	/* PROT_NONE にした所 (ART のスタックの見張り) は遅延のまま残す */
	for (int i = lazy_index(t->stk_lo); i < nlazy && lazy[i].lo < t->stk_commit;) {
		u64 a = lazy[i].lo > t->stk_lo ? lazy[i].lo : t->stk_lo, b = lazy[i].hi < t->stk_commit ? lazy[i].hi : t->stk_commit;
		if (lazy[i].prot == PAGE_NOACCESS) {
			i++;
			continue;
		}
		lazy_commit(a, b, lazy[i].prot);
		if (!all_committed(a, b)) {
			i++;
			continue;
		}
		lazy_set(a, b, 0);
		i = lazy_index(b);
	}
	lazy_unlock();
	t->stk_commit = 0;
}

void mem_stack_stop(void)
{
	stk_lazy_on = 0;
	lkr_stk_stop = 1;
	if (lkr_cur)
		mem_stack_unlazy(lkr_cur);
}

void mem_lazy_off(void)
{
	cow_privatize(0, ~0ull); /* カーネルモードで書く D3DKMT: fork の子と共有している所 (cow) も私有に戻す */
	/* lazy_on は錠の中で見る: 同時に呼んだほかのスレッドは、先のスレッドがコミットし終わるまで待ってから戻る */
	lazy_lock();
	if (lazy_on) {
		lazy_on = 0;
		int keep = 0;
		for (int i = 0; i < nlazy; i++) {
			if (lazy[i].gid) {
				lazy[keep++] = lazy[i];
			} else {
				lazy_commit(lazy[i].lo, lazy[i].hi, lazy[i].prot);
			}
		}
		nlazy = keep;
	}
	lazy_unlock();
}

void mem_lazy_forget(u64 addr, u64 len)
{
	lazy_lock();
	lazy_set(addr, addr + len, 0);
	lazy_unlock();
}

void mem_fork_lock(int lock)
{
	if (lock)
		lazy_lock();
	else
		lazy_unlock();
}

/* 遅延の範囲のうちまだコミットしていない量 (RLIMIT_AS に数える) */
static u64 lazy_reserved_bytes(void)
{
	u64 sum = 0;
	lazy_lock();
	for (int i = 0; i < nlazy; i++)
		for (u64 p = lazy[i].lo; p < lazy[i].hi;) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery((void *)p, &mi, sizeof mi))
				break;
			u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
			if (rend > lazy[i].hi)
				rend = lazy[i].hi;
			if (mi.State == MEM_RESERVE)
				sum += rend - p;
			p = rend;
		}
	lazy_unlock();
	return sum;
}

/* [lo, lo + len) が全部予約だけ (munmap の穴など) か */
static int all_reserved(u64 lo, u64 len)
{
	for (u64 p = lo, end = lo + len; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State != MEM_RESERVE)
			return 0;
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}

/* [addr, addr + len) のどこかが使われているか (MAP_FIXED_NOREPLACE の EEXIST)。穴は使われていない */
static int has_used(u64 addr, u64 len)
{
	for (u64 p = addr, end = addr + len; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (mi.State != MEM_FREE) {
			u64 q = hole_skip(p, rend < end ? rend : end);
			if (q < (rend < end ? rend : end))
				return 1;
		}
		p = rend;
	}
	return 0;
}

/* MAP_32BIT: 2GB より下で len バイト空いている所 (64KB 境界)。無ければ 0 */
static u64 low_free(u64 len)
{
	for (u64 p = 0x10000000; p + len <= 0x80000000ull;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 base = ((u64)mi.BaseAddress + 0xffff) & ~0xffffull, end = (u64)mi.BaseAddress + mi.RegionSize;
		if (mi.State == MEM_FREE && base + len <= end && base + len <= 0x80000000ull)
			return base;
		p = end;
	}
	return 0;
}

static i64 do_brk(u64 addr)
{
	AcquireSRWLockExclusive(&brk_lock);
	u64 r = brk_cur;
	if (addr >= brk_start && addr <= brk_max) {
		u64 from = PAGE_UP(brk_cur), to = PAGE_UP(addr);
		if (to < from) {
			/*
			 * 縮めるときは後ろのページを手放す。Linux では外したページで、また広げると 0 のページになる。
			 * 確保したままだと前の中身が残り、glibc の calloc (広げた brk は 0 とみなして消さない) が
			 * ゴミを返していた (cc1 が free の中で落ちた)
			 */
			lazy_lock();
			lazy_set(to, from, 0); /* madvise で遅延の範囲になったページ */
			VirtualFree((void *)to, from - to, MEM_DECOMMIT);
			lazy_unlock();
			brk_cur = r = addr;
		} else if (to == from ||
			   (!mem_commit_low(to - from) && VirtualAlloc((void *)from, to - from, MEM_COMMIT, PAGE_READWRITE))) {
			brk_cur = r = addr; /* 広げられなければ前の値を返す (Linux と同じく、glibc は ENOMEM にする) */
		}
	}
	ReleaseSRWLockExclusive(&brk_lock);
	return r;
}

/*
 * ファイルの写像の確かめ (Linux の do_mmap と同じ): 書き込み専用の fd は EACCES、MAP_SHARED で書くなら
 * 読み書きで開いた fd、ディレクトリなどは ENODEV。/dev/zero は匿名の写像にする (*anon を立てる)。
 * 共有の写像で、fd が読み書きでないか書き込みを封印した memfd なら *nowrite を立てる (Linux の VM_MAYWRITE が
 * 無い写像。後から mprotect で書けるようにすると EACCES)。binder のデバイスなら *binder を立てる (binder.c が写す)
 */
static i64 mmap_check_fd(i64 prot, i64 flags, i64 fd, int *anon, u64 *size, int *regular, int *nowrite, int *binder)
{
	i64 fl = L2(__lkl__NR_fcntl, fd, 3 /* F_GETFL */);
	if (fl < 0)
		return fl;
	u8 st[128];
	i64 r = L4(__lkl__NR_newfstatat, fd, "", st, AT_EMPTY_PATH);
	if (r < 0)
		return r;
	u32 mode;
	u64 rdev;
	memcpy(&mode, st + 16, 4);
	memcpy(&rdev, st + 32, 8);
	memcpy(size, st + 48, 8);
	*regular = (mode & 0170000) == 0100000;
	if ((fl & 3) == 1 /* O_WRONLY */)
		return E(13); /* EACCES */
	if ((flags & 3) == MAP_SHARED && (prot & PROT_WRITE) && (fl & 3) != 2 /* O_RDWR */)
		return E(13);
	/* 書き込みを封印した memfd は、書ける共有の写像にできない (LKL はファイルを写さないので、ここで見る)。
	 * O_RDONLY の fd はどのみち *nowrite = 1 で PROT_WRITE も上で弾いているので F_GET_SEALS は不要 */
	if ((flags & 3) != MAP_PRIVATE) {
		if ((fl & 3) == 2 /* O_RDWR */) {
			i64 seals = L2(__lkl__NR_fcntl, fd, 1034 /* F_GET_SEALS */);
			int sealed = seals > 0 && (seals & (0x0008 /* F_SEAL_WRITE */ | 0x0010 /* F_SEAL_FUTURE_WRITE */));
			if (sealed && (prot & PROT_WRITE))
				return E(1); /* EPERM */
			*nowrite = sealed;
		} else {
			*nowrite = 1;
		}
	}
	switch (mode & 0170000) {
	case 0100000: /* 普通のファイル */
	case 0060000: /* ブロックデバイス */
		return 0;
	case 0020000: /* キャラクタデバイス: /dev/zero (1:5) は匿名の写像。ほかは写せない (/dev/null なども Linux は ENODEV) */
		if (rdev == 0x105) {
			*anon = 1;
			return 0;
		}
		/* binder (binderfs のデバイス)。カーネルは写せないので binder.c が写す */
		if (binder_is_dev(rdev)) {
			*binder = 1;
			return 0;
		}
		break;
	}
	return E(19); /* ENODEV */
}

/*
 * 読むだけのファイルの MAP_PRIVATE を共有の区画で写すか (do_mmap の注釈。YDK_NOSHAREPRIV で止める)。split_view は、
 * PROT_NONE の予約を途中を後からビューに置き換えられる形にし (ph.c の ph_reserve_split)、その途中への読むだけの
 * ファイルの MAP_FIXED もビューにするか (seg_view。YDK_NOSHARESEG でもそれだけ止められる)
 */
static int share_priv = -1, split_view = -1;

static int share_priv_on(void)
{
	if (share_priv < 0)
		share_priv = !getenv("YDK_NOSHAREPRIV");
	return share_priv;
}

static int split_on(void)
{
	if (split_view < 0)
		split_view = share_priv_on() && !getenv("YDK_NOSHARESEG");
	return split_view;
}

/* 予約 (type が MEM_RESERVE) か確保。split なら、途中を後からビューに置き換えられる予約にする (PROT_NONE の写像) */
static void *va_alloc(u64 at, u64 len, DWORD type, DWORD prot, int split)
{
	void *p = split && type == MEM_RESERVE && split_on() ? ph_reserve_split(at, len) : NULL;
	return p ? p : at ? VirtualAlloc((void *)at, len, type, prot) : aslr_alloc(len, type, prot);
}

/*
 * MAP_FIXED の行き先が空いているとき、[addr, addr + len) を予約する (commit なら読み書きで確保も)。Windows の予約は
 * 64KB の境界から始まる (VirtualAlloc は番地を切り下げて返す) ので、境界から予約して手前を穴にし、addr を返す
 */
static void *fixed_reserve(u64 addr, u64 len, int commit, int split)
{
	u64 base = addr & ~0xffffull;
	void *p = va_alloc(base, addr + len - base, MEM_RESERVE, PAGE_NOACCESS, split && !commit);
	if (!p)
		return NULL;
	if (commit && !VirtualAlloc((void *)addr, len, MEM_COMMIT, PAGE_READWRITE)) {
		VirtualFree(p, 0, MEM_RELEASE);
		return NULL;
	}
	if (base < addr)
		holes_add(base, addr);
	return (void *)addr;
}

/*
 * MAP_FIXED の上書きで、使われている範囲の確保を解く (span_decommit) / 確保する (span_commit)。Windows の VirtualFree と
 * VirtualAlloc は割り当て (VirtualAlloc 1 回分) をまたげないので、まず 1 回で試し、だめなら範囲が私有の割り当て
 * (予約か確保) だけで埋まっているときに領域ごとに行う。Go はヒープを 64MB ずつ隣り合わせに予約し、つながった予約を
 * 1 つのアリーナとして伸ばすので、2 つの予約にまたがる範囲を MAP_FIXED で写す (希望の番地を守るようにしてから
 * 隣り合うようになり、go vet が runtime の out of memory で落ちていた)
 */
static int private_span(u64 addr, u64 end)
{
	for (u64 p = addr; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State == MEM_FREE || mi.Type != MEM_PRIVATE)
			return 0;
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}

static int span_decommit(u64 addr, u64 len)
{
	if (VirtualFree((void *)addr, len, MEM_DECOMMIT))
		return 1;
	u64 end = addr + len;
	if (!private_span(addr, end))
		return 0;
	for (u64 p = addr; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > end)
			rend = end;
		if (mi.State == MEM_COMMIT && !VirtualFree((void *)p, rend - p, MEM_DECOMMIT))
			return 0;
		p = rend;
	}
	return 1;
}

static int span_commit(u64 addr, u64 len, DWORD prot)
{
	if (VirtualAlloc((void *)addr, len, MEM_COMMIT, prot))
		return 1;
	u64 end = addr + len;
	if (!private_span(addr, end))
		return 0;
	for (u64 p = addr; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > end)
			rend = end;
		if (!VirtualAlloc((void *)p, rend - p, MEM_COMMIT, prot))
			return 0;
		p = rend;
	}
	return 1;
}

/*
 * MAP_FIXED のない mmap の番地 (希望)。Linux と同じく、空いていればそこに置く。CUDA は mmap(0x8100000000, 4GB) の
 * ように番地を指定して予約し、違う番地が返ると長さを変えてやり直し、最後に CUDA_ERROR_OUT_OF_MEMORY で
 * 失敗していた。Windows の予約は 64KB 境界からなので、64KB 境界でない希望と、ydkd との受け渡し領域にかかる
 * 希望は使わない (0 を返す)。64KB 境界でない希望は hint_alloc_unaligned が別に扱う
 */
static u64 mmap_hint(u64 addr, u64 len)
{
	if (!addr || (addr & 0xffff) || addr + len < addr ||
	    (addr < LKP_SLOT_BASE_ + LKP_SLOT_SPAN_ && LKP_SLOT_BASE_ < addr + len))
		return 0;
	return addr;
}

/*
 * 64KB 境界でない希望。Android の ART は、ブートイメージを決まった番地 (0x70ef6000 など) に希望で予約し、違う番地に
 * 置かれるとイメージを使わずに動こうとする。境界から希望の終わりまでが空いていれば、境界から予約して手前を穴にする
 * (MAP_FIXED の fixed_reserve と同じ)。だめなら NULL
 */
static void *hint_alloc_unaligned(u64 addr, u64 len, DWORD type, DWORD prot, int split)
{
	u64 base = addr & ~0xffffull;
	if (!(addr & 0xffff) || addr + len < addr || !mmap_hint(base, addr + len - base))
		return NULL;
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)base, &mi, sizeof mi) || mi.State != MEM_FREE ||
	    (u64)mi.BaseAddress + mi.RegionSize < addr + len)
		return NULL;
	void *r = va_alloc(base, addr + len - base, MEM_RESERVE, PAGE_NOACCESS, split && !(type & MEM_COMMIT));
	if (!r)
		return NULL;
	if ((type & MEM_COMMIT) && !VirtualAlloc((void *)addr, len, MEM_COMMIT, prot)) {
		VirtualFree(r, 0, MEM_RELEASE);
		return NULL;
	}
	holes_add(base, addr);
	return (void *)addr;
}

/* split: 予約だけなら、途中を後からビューに置き換えられる予約にする (va_alloc) */
static void *hint_alloc(u64 addr, u64 len, DWORD type, DWORD prot, int split)
{
	u64 h = mmap_hint(addr, len);
	void *p = h ? va_alloc(h, len, type, prot, split) : NULL;
	if (!p && !h && addr)
		p = hint_alloc_unaligned(addr, len, type, prot, split);
	return p ? p : va_alloc(0, len, type, prot, split);
}

/* hint_alloc か fixed_reserve で作ったばかりの写像を捨てる (64KB 境界でなければ、境界からの予約ごと。手前の穴も) */
static void hint_release(void *p)
{
	MEMORY_BASIC_INFORMATION mi;
	if (VirtualQuery(p, &mi, sizeof mi) && mi.AllocationBase && mi.AllocationBase != p) {
		holes_remove((u64)mi.AllocationBase, (u64)p);
		p = mi.AllocationBase;
	}
	VirtualFree(p, 0, MEM_RELEASE);
}

/*
 * 読むだけのファイルのビュー (shm.c の shm_mmap_private) に写した ELF の実行できる範囲の syscall 命令を書き換える。
 * ビューは読むだけのハンドルなので、その間だけ書き込み時コピーにする (書き換えたページだけがそのプロセスの私有になる)
 */
static int view_scan(int fd, u64 addr, u64 len, u64 off, DWORD final)
{
	DWORD w = PAGE_EXECUTE_READWRITE, old;
	if (shm_priv_prot(addr, len, &w) != 1 || !VirtualProtect((void *)addr, len, w, &old)) {
		/* 書き換えられない実行可能なコードを動かすと、syscall 命令が Windows のカーネルに届く。触れないようにして
		 * 失敗を返す (書き込み時コピーはコミットを使うので、コミットの上限で失敗しうる) */
		lkr_log("ビュー 0x%llx+0x%llx の syscall 命令を書き換えられません (err %lu)", (unsigned long long)addr,
			(unsigned long long)len, GetLastError());
		VirtualProtect((void *)addr, len, PAGE_NOACCESS, &old);
		return -1;
	}
	elf_scan_mapping(fd, addr, len, off);
	if (final == PAGE_EXECUTE_READWRITE)
		final = PAGE_EXECUTE_WRITECOPY;
	VirtualProtect((void *)addr, len, final, &old);
	FlushInstructionCache(GetCurrentProcess(), (void *)addr, len);
	return 0;
}

/*
 * fd のファイルが 2 秒以内に書き換えられたか。ydkd はそういうファイル (racy。LKL のファイルの時刻は粗いので、同じ刻みの
 * 中の書き換えを見分けられない) の区画を使い回さず、頼まれるたびに作り直す (ydkd/shm.c の file_section)。セグメントを
 * 1 つずつビューにすると、ファイル全体の区画をセグメントの数だけ作ることになるので、今まで通り私有のコピーにする
 * (dex2oat が書いたばかりの oat を読み込むときなど)
 */
static int file_racy(i64 fd)
{
	u8 st[128];
	i64 mt;
	if (L4(__lkl__NR_newfstatat, fd, "", st, AT_EMPTY_PATH) < 0)
		return 1;
	memcpy(&mt, st + 88, 8); /* st_mtime */
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	i64 now = (i64)((((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000000ull) - 11644473600ll;
	return mt + 2 > now;
}

/*
 * 予約の途中への、読むだけのファイルの MAP_FIXED | MAP_PRIVATE を、ydkd のファイルの区画のビューにする (shm.c の
 * shm_mmap_private_split)。Android の linker (bionic) はライブラリの全体を PROT_NONE で予約してから各セグメントを
 * MAP_FIXED で写し、ART も oat と vdex を予約の中に写す。前はどれも私有のコピーで、fork (RtlCloneUserProcess) は
 * 私有のページを保護にかかわらず子ごとにコミットに数えるので、Waydroid の zygote の子は 1 つ 370MB ほどコミットを
 * 使っていた (zygote の読むだけ / 実行の私有のメモリが 380MB)。読むだけ / 実行のビューは子に数えられない
 * (2026-12-01、Windows 11 26300 で確かめた。書き込み時コピーのビューは写した全体を数えるので、書けるセグメントは
 * 今まで通りコピー)。syscall と %gs の命令を書き換えたページだけがプロセスの私有になる (view_scan、gs.c)。
 * 予約は PROT_NONE の写像のときに途中をビューに置き換えられる形で作っておく (va_alloc。ph.c の ph_reserve_split)。
 * 範囲が 1 つの私有の割り当ての中 (予約かコミット済み) でなければ、遅延コミットの範囲、hostfs のファイル、
 * 書き換えたばかりのファイル (file_racy)、大きなファイルの小さな一部 (ydkd は区画にファイル全体を読む)、途中を
 * 置き換えられない割り当て (ふつうの VirtualAlloc) は今まで通り。写せなければ負を返し、呼んだ側が今まで通り私有の
 * コピーを作る
 */
static i64 seg_view(u64 addr, u64 len, i64 prot, i64 fd, i64 off, u64 fsize)
{
	MEMORY_BASIC_INFORMATION mi;
	if (ph_overlaps(addr, len) || !VirtualQuery((void *)addr, &mi, sizeof mi) || mi.State == MEM_FREE ||
	    mi.Type != MEM_PRIVATE || (u64)mi.AllocationBase == exe_alloc)
		return -1;
	u64 ab = (u64)mi.AllocationBase;
	for (u64 p = (u64)mi.BaseAddress + mi.RegionSize; p < addr + len; p = (u64)mi.BaseAddress + mi.RegionSize)
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State == MEM_FREE || (u64)mi.AllocationBase != ab)
			return -1;
	lazy_lock();
	int lz = lazy_overlaps(addr, addr + len);
	lazy_unlock();
	u64 sfs[16];
	if (lz || (fsize > SEG_FILE_MAX && len * 4 < fsize) || L2(__lkl__NR_fstatfs, fd, sfs) != 0 ||
	    (u32)sfs[0] == 0x00c0ffee /* HOSTFS_SUPER_MAGIC */ || file_racy(fd))
		return -1;
	u64 aend = ab;
	while (VirtualQuery((void *)aend, &mi, sizeof mi) && (u64)mi.AllocationBase == ab && mi.State != MEM_FREE)
		aend += mi.RegionSize;
	elf_forget(addr, len); /* 前のコード (書き換えた syscall の位置) */
	/* 範囲の中身は無くなる (どのみち上書きする)。割り当てを分けたら (ビューを置けなくても分かれたまま)、分ける前の範囲を
	 * 覚える (do_munmap が 1 つの割り当てとして扱う) */
	i64 r = shm_mmap_private_split(addr, len, win_prot(prot), fd, off);
	if (r != E(ENOSYS))
		split_note(ab, aend);
	if (r < 0)
		return -1;
	if ((prot & PROT_EXEC) && view_scan((int)fd, addr, len, off, win_prot(prot)) < 0) {
		shm_munmap(addr, len); /* 私有の予約に戻る。呼んだ側が私有のコピーにする */
		return -1;
	}
	holes_remove(addr, addr + len);
	maps_note_fd(addr, len, (int)fd, off); /* /proc/self/maps に載せる */
	return (i64)addr;
}

/*
 * 予約の途中への MAP_SHARED | MAP_FIXED (匿名、memfd、ファイル): 共有の区画のビューにする (shm.c の shm_mmap_split)。
 * JIT やデータベースは大きな範囲を PROT_NONE で予約してから、その中に共有の写像を置く。前は、置く先の割り当て全体を
 * 外せないと ENOMEM になっていた。範囲が 1 つの私有の割り当ての中で、その割り当てが途中を置き換えられる形
 * (ph_reserve_split の予約) のときだけ。割り当て全体をちょうど覆い 64KB 境界から始まるなら、今まで通りの道 (割り当てを
 * 外して写す) に任せる。前に同じ所に置いた共有のビューは、置き直す前に外す (MAP_FIXED は前の写像を置き換える)。
 * 何もしなかったら -ENOSYS (呼んだ側が今まで通りの道に回す)
 */
static i64 seg_shared(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off)
{
	if (!split_on() || ph_overlaps(addr, len))
		return E(ENOSYS);
	shm_split_release(addr, len);
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)addr, &mi, sizeof mi) || mi.State == MEM_FREE || mi.Type != MEM_PRIVATE ||
	    (u64)mi.AllocationBase == exe_alloc)
		return E(ENOSYS);
	u64 ab = (u64)mi.AllocationBase;
	for (u64 p = (u64)mi.BaseAddress + mi.RegionSize; p < addr + len; p = (u64)mi.BaseAddress + mi.RegionSize)
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State == MEM_FREE || (u64)mi.AllocationBase != ab)
			return E(ENOSYS);
	u64 aend = ab;
	while (VirtualQuery((void *)aend, &mi, sizeof mi) && (u64)mi.AllocationBase == ab && mi.State != MEM_FREE)
		aend += mi.RegionSize;
	if (ab == addr && aend <= addr + len && !(addr & 0xffff))
		return E(ENOSYS);
	int lazy = 0;
	i64 r = shm_mmap_split(addr, len, win_prot(prot), flags, fd, off, &lazy);
	if (r == E(ENOSYS))
		return r;
	/* 割り当てを分けた (ビューを置けなくても分かれたまま。do_munmap が 1 つの割り当てとして扱う)。範囲の前の中身は
	 * 無くなった (遅延の範囲だった所も) */
	split_note(ab, aend);
	mem_lazy_forget(addr, len);
	elf_forget(addr, len);
	if (r < 0)
		return r;
	if (lazy)
		mem_lazy_view(addr, addr + len, win_prot(prot), 0);
	holes_remove(addr, addr + len);
	maps_forget(addr, len);
	return r;
}

static i64 do_mmap_(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off);
static i64 do_munmap(u64 addr, u64 len);
static void cow_privatize(u64 lo, u64 hi);
static void cow_unmap(u64 lo, u64 hi);
static void lin_set(u64 lo, u64 hi, int on);
/* スレッドのスタックの表 (stk) と、Linux の私有の写像の表 (lin。cow の注釈) を合わせる */
static i64 do_mmap(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off)
{
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && len && addr + PAGE_UP(len) > addr) {
		stk_forget(addr, addr + PAGE_UP(len));
		cow_privatize(addr, addr + PAGE_UP(len));
	}
	i64 r = do_mmap_(addr, len, prot, flags, fd, off);
	if (r >= 0 && (flags & MAP_STACK) && (flags & MAP_ANONYMOUS) && (flags & 3) == MAP_PRIVATE)
		stk_add((u64)r, (u64)r + PAGE_UP(len));
	if (r >= 0)
		lin_set((u64)r, (u64)r + PAGE_UP(len), (flags & 3) == MAP_PRIVATE);
	return r;
}

/*
 * ファイルよりずっと大きい MAP_SHARED (LMDB。KDE の Baloo は 8KB の索引を 256GB で写す): 全体を PROT_NONE で予約し、先頭だけを
 * 区画のビューにする。ydkd は区画を予約だけで作る (ydkd/shm.c の SPARSE_MIN) が、それでも Windows は区画とビューごとに
 * 大きさの 1/512 (256GB なら 512MB ずつ) のコミットを表に取るため。先頭は SPARSE_HEAD か今のファイルの 4 倍の大きいほうで、
 * その後に write などで延びた分も見える。写したまま先頭を超えるまで延びた所に触ると SIGSEGV になる (Linux なら読める。
 * Linux でもファイルの終わりより先は SIGBUS)。この形にしないものは -ENOSYS (呼んだ側が今まで通りに写す)
 */
#define SPARSE_HEAD (16ull << 30)
static i64 mmap_sparse(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off)
{
	int anon = 0, regular = 0, nowrite = 0, binder = 0;
	u64 fsize = 0;
	i64 r = mmap_check_fd(prot, flags, fd, &anon, &fsize, &regular, &nowrite, &binder);
	if (r < 0)
		return r;
	if (!regular || !split_on() || (u64)off >= fsize)
		return E(ENOSYS);
	u64 head = PAGE_UP(fsize) - (u64)off;
	if (head >= len / 4)
		return E(ENOSYS);
	head = head * 4 > SPARSE_HEAD ? head * 4 : SPARSE_HEAD;
	if (head >= len)
		return E(ENOSYS);
	i64 p = do_mmap_(addr, len, 0, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p < 0)
		return p;
	r = do_mmap_((u64)p, head, prot, flags | MAP_FIXED, fd, off);
	if (r < 0) {
		do_munmap((u64)p, len);
		return r;
	}
	return p;
}

static i64 do_mmap_(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off)
{
	if (!len || (off & (PAGE_SZ - 1)) || ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && (addr & (PAGE_SZ - 1))) ||
	    !(flags & 3)) {
		/* Linux は fd を先に見る (ksys_mmap_pgoff の fget。オフセットの端数だけは x86-64 の sys_mmap がもっと先)。
		 * LTP の mmap08 は長さ 0 と閉じた fd で EBADF を待つ */
		if (!(off & (PAGE_SZ - 1)) && !(flags & MAP_ANONYMOUS) && L2(__lkl__NR_fcntl, fd, 1 /* F_GETFD */) < 0)
			return E(EBADF);
		return E(EINVAL);
	}
	if (PAGE_UP(len) < len)
		return E(ENOMEM);
	len = PAGE_UP(len);
	/* MAP_FIXED のない希望はページの境界に切り下げる (x86-64 の arch_get_unmapped_area_topdown の addr &= PAGE_MASK)。
	 * 下の hint_alloc_unaligned は 64KB 境界でない希望をそのまま返すので、ページの端数があると munmap が EINVAL になる */
	if (!(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
		addr &= ~(u64)(PAGE_SZ - 1);
	if ((flags & MAP_ANONYMOUS) && (flags & 3) == 3)
		return E(EINVAL); /* 匿名の MAP_SHARED_VALIDATE (MAP_PRIVATE | MAP_SHARED) */
	if (as_exceeds(len))
		return E(ENOMEM);
	if (!(flags & MAP_ANONYMOUS) && ((u64)off >> 12) + (len >> 12) < ((u64)off >> 12))
		return E(75); /* EOVERFLOW */
	if (!(flags & MAP_ANONYMOUS) && (off < 0 || (u64)off + len > 0x7fffffffffffffffull))
		return E(75); /* MAX_LFS_FILESIZE を越える */
	if ((flags & MAP_FIXED_NOREPLACE) && !(flags & MAP_FIXED)) {
		if (has_used(addr, len))
			return E(17); /* EEXIST (範囲のどこかが使われている) */
		flags = (flags & ~MAP_FIXED_NOREPLACE) | MAP_FIXED; /* 空いている (munmap の穴を含む) */
	}
	if ((flags & 0x40 /* MAP_32BIT */) && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))) {
		/* 2GB より下の空いている所を探して、そこに置く */
		u64 a32 = low_free(len);
		if (!a32)
			return E(ENOMEM);
		addr = a32;
		flags |= MAP_FIXED_NOREPLACE;
	}
	/* binder の写像の上に置くなら、カーネルの側でも外す (Linux では古い vma が閉じる) */
	if (flags & MAP_FIXED)
		binder_unmap(addr, len);
	u64 fsize = 0;
	int regular = 0, nowrite = 0;
	if (!(flags & MAP_ANONYMOUS)) {
		/* KVM の vCPU の fd (kvm.c): kvm_run を匿名の私有の写像にして、kvm.c が書く (ほかのプロセスとは分けない) */
		int k = kvm_mmap_check(fd, off, len);
		if (k < 0)
			return k;
		if (k) {
			i64 r = do_mmap_(addr, len, prot, (flags & ~(i64)(3 | MAP_POPULATE)) | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (r >= 0) {
				kvm_mmap_done(fd, (u64)r);
				maps_note_fd((u64)r, len, (int)fd, 0); /* /proc/self/maps に載せる */
			}
			return r;
		}
	}
	if (!(flags & MAP_ANONYMOUS)) {
		/* virtio-gpu の資源 (virtgpu.c): DRM の fd の MAP の位置を、受け側と共有する写しの memfd に替える */
		i64 vfd;
		int v = vgpu_mmap_fd(fd, off, &vfd);
		if (v < 0)
			return v;
		if (v) {
			fd = vfd;
			off = 0;
		}
	}
	if (len > SPARSE_HEAD && !(flags & (MAP_ANONYMOUS | MAP_FIXED)) && (flags & 3) != MAP_PRIVATE) {
		i64 r = mmap_sparse(addr, len, prot, flags, fd, off);
		if (r != E(ENOSYS))
			return r;
	}
	/* 読むだけの通常ファイルの MAP_SHARED (MAP_FIXED 無し): ydkd の file_section が fcntl/statx/seals を調べるので
	 * 事前の mmap_check_fd (fcntl + newfstatat の 2 往復) を省く。デバイス等 (ENODEV) や末尾越え (ENOMEM) だけ通常経路へ */
	if (!(flags & MAP_ANONYMOUS) &&
	    ((flags & 3) == MAP_SHARED || (flags & 3) == 3 /* MAP_SHARED_VALIDATE */) &&
	    !(prot & PROT_WRITE) && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))) {
		i64 r = shm_mmap(addr, len, win_prot(prot), flags, fd, off);
		if (r >= 0)
			return r;
		if (r != E(19 /* ENODEV */) && r != E(ENOSYS) && r != E(ENOMEM))
			return r;
	}
	if (!(flags & MAP_ANONYMOUS)) {
		int anon = 0, binder = 0;
		i64 r = mmap_check_fd(prot, flags, fd, &anon, &fsize, &regular, &nowrite, &binder);
		if (r < 0)
			return r;
		if (binder) {
			/* binder の写像 (binder.c): 予約だけの匿名の写像にして、受け取ったバッファを写すときにコミットする。
			 * Linux の binder は書ける写像を断る (FORBIDDEN_MMAP_FLAGS)。MAP_SHARED でも私有でよい (書けない) */
			if (prot & PROT_WRITE)
				return E(EPERM);
			r = do_mmap_(addr, len, 0, (flags & ~(i64)(3 | MAP_POPULATE)) | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (r < 0)
				return r;
			i64 e = binder_map((u64)r, len, fd);
			if (e < 0) {
				do_munmap((u64)r, len);
				return e;
			}
			maps_note_fd((u64)r, len, (int)fd, 0); /* /proc/self/maps に載せる */
			return r;
		}
		if (anon) {
			flags |= MAP_ANONYMOUS;
			fd = -1;
			off = 0;
		}
	}
	/* ld.so がライブラリのビューに各セグメントと bss を重ねるもの: ビューの保護を変えるだけで済ませる (shm.c) */
	if ((flags & MAP_FIXED) && (flags & 3) == MAP_PRIVATE && !(flags & MAP_POPULATE)) {
		int anon = (flags & MAP_ANONYMOUS) != 0;
		i64 ov = shm_priv_overlay(addr, len, win_prot(prot), anon, fd, off);
		if (ov >= 0) {
			elf_forget(addr, len);
			maps_forget(addr, len);
			if (ov == 1) {
				/* 位置の対応が違う (データのセグメント): その範囲を読み込む (書き込み時コピーで、そのページだけ私有になる) */
				u64 done = 0;
				while (done < len) {
					i64 r = L4(__lkl__NR_pread64, fd, (u8 *)addr + done, len - done, off + done);
					if (r <= 0)
						break;
					done += r;
				}
				if (done < len)
					memset((u8 *)addr + done, 0, len - done);
				DWORD old, w = win_prot(prot);
				w = w == PAGE_READWRITE ? PAGE_WRITECOPY : w == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_WRITECOPY : w;
				VirtualProtect((void *)addr, len, w, &old);
			}
			if (!anon) {
				if ((prot & PROT_EXEC) && view_scan((int)fd, addr, len, off, win_prot(prot)) < 0)
					return E(ENOMEM); /* 範囲は触れないまま (Linux の失敗した MAP_FIXED も前の写像を残さない) */
				maps_note_fd(addr, len, (int)fd, off);
			}
			return (i64)addr;
		}
	}
	/* 読むだけのファイルの MAP_PRIVATE のビュー (shm.c) の上に MAP_FIXED で置くなら、先に私有のメモリに替える
	 * (ビューは途中を置き換えられない。私有のメモリなら下の今まで通りの道で上書きできる) */
	if ((flags & MAP_FIXED) && (flags & 3) == MAP_PRIVATE) {
		shm_priv_privatize(addr, addr + len, 1);
		/* 共有の写像 (shm.c) の上に私有の写像を置くなら、すっかり覆われるビューを先に外す (Linux の MAP_FIXED は前の写像を
		 * 外す。予約の途中に置いたビューは私有の予約に戻る)。前は外さずに、下の道がビューの上をコミットして 0 で埋め、
		 * 共有の区画 (memfd やファイル) の中身を 0 にしていた。JIT は書ける写像を PROT_NONE の MAP_FIXED で外す */
		int mapped = 0;
		MEMORY_BASIC_INFORMATION mi;
		for (u64 q = addr; q < addr + len && !mapped && VirtualQuery((void *)q, &mi, sizeof mi);
		     q = (u64)mi.BaseAddress + mi.RegionSize)
			mapped = mi.State != MEM_FREE && mi.Type == MEM_MAPPED;
		if (mapped && shm_munmap(addr, len)) {
			lazy_lock();
			lazy_set(addr, addr + len, 0);
			lazy_unlock();
			maps_forget(addr, len);
		}
	}
	/* placeholder の予約の途中 (ph.c)。共有の写像は shm.c が置き、ファイルの私有の写像は下で置く。私有の確保の
	 * 内側 (ld.so がライブラリに重ねる bss など) は、ふつうの確保と同じ道で重ねる */
	int in_ph = (flags & MAP_FIXED) && (flags & 3) == MAP_PRIVATE && ph_overlaps(addr, len) &&
		    !ph_partial_priv(addr, len);
	if (in_ph && (flags & MAP_ANONYMOUS)) {
		shm_munmap(addr, len);
		i64 r = ph_fixed_private(addr, len, win_prot(prot));
		if (r >= 0) {
			holes_remove(addr, addr + len);
			elf_forget(addr, len);
			maps_forget(addr, len);
		}
		return r;
	}
	if ((flags & 3) == MAP_SHARED || (flags & 3) == 3 /* MAP_SHARED_VALIDATE */) {
		/* プロセスをまたいで共有するもの (shm.c)。ydkrun では私有の写像で代用する */
		i64 r = E(ENOSYS);
		/* 予約の途中への MAP_FIXED (seg_shared) */
		if ((flags & MAP_FIXED) && (flags & MAP_ANONYMOUS || (u64)off < PAGE_UP(fsize)))
			r = seg_shared(addr, len, prot, flags, fd, off);
		if (r == E(ENOSYS))
			r = shm_mmap(addr, len, win_prot(prot), flags, fd, off);
		if (r >= 0 && nowrite)
			shm_set_nowrite((u64)r, len);
		if (r != E(ENOSYS) && !(r == E(ENOMEM) && !(flags & MAP_ANONYMOUS) && (u64)off >= PAGE_UP(fsize)))
			return r;
		if (r == E(ENOMEM)) {
			/* ファイルの終わりより後ろだけの写像で、区画を作れない (位置が off_t の上限の近くなど)。Linux では
			 * 触ると SIGBUS になる写像なので、触れない予約で代える */
			flags = (flags & ~3) | MAP_PRIVATE | MAP_ANONYMOUS;
			prot = 0;
			fd = -1;
			off = 0;
		}
	}
	/*
	 * 読むだけのファイルの MAP_PRIVATE は、ydkd のファイルの区画を読むだけのハンドルで写し、プロセスの間で共有する
	 * (shm.c の shm_mmap_private。書けるようにしたらそのプロセスの書き込み時コピー)。私有のコピーはプロセスごとに、
	 * fork の子にも丸ごとコミットを数えさせ、Firefox のタブのプロセス (Fission でサイトごとにできる) が omni.ja の
	 * 108MB をそれぞれ持っていた。ld.so はライブラリを写してから途中に MAP_FIXED で重ねる (ビューの途中は置き換え
	 * られない) ので、ELF は今まで通りコピーにする。小さいものもコピーのまま (区画とハンドルの手間のほうが大きい)。
	 * hostfs (Windows のファイル) のコピーの区画は作らない: Windows の側で書き換えても ydkd には見えず、区画が残っている
	 * 間に新しく写すと古い中身になる (コピーは写すたびに読み直す)。hostfs の ELF でないデータは、ydkd が Windows の
	 * ファイルを写す区画を渡せればそれで写す (LK_SHM_DIRECT。ファイルと一致し、全体を読み込まない。渡せなければ ydkd が
	 * 断るので私有のコピー)。LKL の中のファイルへの write、truncate、O_TRUNC、copy_file_range などは ydkd がコピーの
	 * 区画にもコピーする (ydkd/shm.c の shm_file_written)。YDK_NOSHAREPRIV で止められる。
	 * Android の linker のように予約の途中に MAP_FIXED で写すものは seg_view (下)
	 */
	u64 sfs[16];
	if (share_priv_on() && !(flags & MAP_ANONYMOUS) && (flags & 3) == MAP_PRIVATE && (prot & PROT_READ) &&
	    !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_POPULATE)) &&
	    len >= ELF_SHARE_MIN && (u64)off < fsize && regular && L2(__lkl__NR_fstatfs, fd, sfs) == 0) {
		int hostfs = (u32)sfs[0] == 0x00c0ffee; /* HOSTFS_SUPER_MAGIC */
		int w = (prot & PROT_WRITE) != 0;
		u8 magic[4] = {0};
		int elf = L4(__lkl__NR_pread64, fd, magic, 4, 0) == 4 && !memcmp(magic, "\x7f" "ELF", 4);
		/* ELF (ld.so が写すライブラリ) は小さめのものも実行できるものも。セグメントと bss は shm_priv_overlay。
		 * ydkd はファイル全体を区画に読むので、ld.so の形 (先頭からファイルのほとんどを写す) だけにする (大きなファイルの
		 * 一部を写して外すのを繰り返すと、そのたびに全体を読んでいた)。
		 * 書ける MAP_PRIVATE (書き込み時コピー。torch の UntypedStorage.from_file などがモデルをこの形で写す。書いたページは
		 * そのプロセスの私有になる) は、hostfs のデータのファイル (Windows のファイルのまま写せたときだけ) と、ほかの
		 * データのファイル (ydkd のコピーの区画) で大きすぎないもの (seg_view と同じ。区画はファイル全体を読む)。
		 * Android の ART は jar と APK の中の非圧縮の dex を PROT_READ | PROT_WRITE の MAP_PRIVATE で写してから PROT_READ に
		 * 戻す。私有のコピーだと、zygote が写した boot classpath の dex (framework.jar など約 50MB) を子ごとに commit に
		 * 数えていた。書き込み時コピーのビューは、書けるうちは全体を数え、読むだけに戻すと書いたページの分だけになる
		 * (exp/clonecommit.c の S4、S5) */
		if ((!w && elf && !hostfs && off == 0 && len * 2 >= fsize) ||
		    (!elf && !(prot & PROT_EXEC) && len >= SHARE_PRIV_MIN &&
		     (!w || hostfs || fsize <= SEG_FILE_MAX || len * 4 >= fsize))) {
			i64 r = shm_mmap_private(len, win_prot(prot), fd, off, !elf);
			if (r >= 0 && (prot & PROT_EXEC) && view_scan((int)fd, (u64)r, len, off, win_prot(prot)) < 0) {
				shm_munmap((u64)r, len); /* 下の私有のコピーにする */
				r = -1;
			}
			if (r >= 0) {
				maps_note_fd((u64)r, len, (int)fd, off); /* /proc/self/maps に載せる */
				return r;
			}
		}
	}
	/* 予約の途中への読むだけのファイルの MAP_FIXED (Android の linker と ART): 共有の区画のビューにする (seg_view) */
	if (!(flags & MAP_ANONYMOUS) && (flags & 3) == MAP_PRIVATE && (flags & MAP_FIXED) && !(flags & MAP_POPULATE) &&
	    (prot & (PROT_READ | PROT_EXEC)) && !(prot & PROT_WRITE) && !in_ph && regular && len >= SEG_SHARE_MIN &&
	    (u64)off < fsize && split_on()) {
		i64 r = seg_view(addr, len, prot, fd, off, fsize);
		if (r >= 0)
			return r;
	}
	/* hostfs の大きなデータのファイルを私有のコピーにする (全体を読み込む) のを、使う側の PC で後から見分けられるように
	 * (Windows のファイルのまま写せるのは、書き込みも実行も無く MAP_FIXED でない写像だけ。プロセスごとに 2 回まで) */
	if (!(flags & MAP_ANONYMOUS) && len >= (64ull << 20) && regular) {
		static int told;
		u64 s2[16];
		u8 m2[4] = {0};
		if (told < 2 && L2(__lkl__NR_fstatfs, fd, s2) == 0 && (u32)s2[0] == 0x00c0ffee &&
		    !(L4(__lkl__NR_pread64, fd, m2, 4, 0) == 4 && !memcmp(m2, "\x7f" "ELF", 4))) {
			told++;
			lkr_log("hostfs のファイルの %llu MB をプライベートなコピーにしてマップします (全体を読みます。prot 0x%llx、flags 0x%llx)",
				(unsigned long long)(len >> 20), (unsigned long long)prot, (unsigned long long)flags);
		}
	}
	void *p = NULL;
	/*
	 * PROT_NONE の匿名の写像は予約だけにする (コミットしない)。Linux では触れないページは物理メモリも
	 * スワップも使わないが、Windows はコミットした分だけシステムのコミット (RAM + ページファイル) を数え、
	 * fork (RtlCloneUserProcess) はそれを丸ごと複製する。Go はヒープの予約に、glibc はスレッドのアリーナ
	 * (64MB) に PROT_NONE の大きな写像を作るので、dockerd などで1プロセス 1.5GB 以上コミットし、コンテナを
	 * 続けて作ると fork が STATUS_COMMITMENT_LIMIT で失敗した。使えるようにする mprotect か MAP_FIXED の
	 * mmap でコミットする (do_mprotect)
	 */
	if ((flags & MAP_ANONYMOUS) && !(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) {
		if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQuery((void *)addr, &mi, sizeof mi) && mi.State != MEM_FREE) {
				if (flags & MAP_FIXED_NOREPLACE)
					return E(17); /* EEXIST */
				/* 前の中身を捨てて予約に戻す (同じ割り当ての中なら) */
				lazy_lock();
				int ok = mi.Type == MEM_PRIVATE && span_decommit(addr, len);
				if (ok)
					lazy_set(addr, addr + len, 0);
				lazy_unlock();
				if (ok) {
					holes_remove(addr, addr + len);
					elf_forget(addr, len);
					maps_forget(addr, len);
					return (i64)addr;
				}
			} else {
				p = fixed_reserve(addr, len, 0, 1);
			}
		} else if (!(p = ph_reserve(mmap_hint(addr, len), len))) {
			/* 途中を後からビューに置き換えられる予約 (Android の linker がライブラリを写す。seg_view) */
			p = hint_alloc(addr, len, MEM_RESERVE, PAGE_NOACCESS, 1);
		}
		if (p) {
			elf_forget((u64)p, len);
			maps_forget((u64)p, len);
			return (i64)p;
		}
		/* 予約できなければ今まで通りコミットする */
	}
	/* 大きな読み書きできる匿名の写像は予約だけにして、触ったときにコミットする (遅延コミット。lazy の注釈)。
	 * 遅延の範囲に重ねる MAP_FIXED は小さくても遅延のまま (do_mprotect と同じ)。ART の zygote は 64MB の非移動空間の
	 * 残り (約 50MB) を MAP_FIXED で写し直して PROT_NONE にする (CreateZygoteSpace の RemapAtEnd) ので、ここを全部
	 * コミットすると、触らない 50MB が zygote とその子ごとに commit に数えられていた */
	int fixed_lazy = 0;
	if ((flags & MAP_FIXED) && lazy_on) {
		lazy_lock();
		fixed_lazy = lazy_overlaps(addr, addr + len);
		lazy_unlock();
	}
	if ((flags & MAP_ANONYMOUS) && (lazy_ok(len) || fixed_lazy) && (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) &&
	    !(flags & (MAP_STACK | MAP_GROWSDOWN | MAP_POPULATE))) {
		DWORD wp = win_prot(prot);
		if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQuery((void *)addr, &mi, sizeof mi) && mi.State != MEM_FREE) {
				if (flags & MAP_FIXED_NOREPLACE)
					return E(17); /* EEXIST */
				/* 前の中身を捨てて予約に戻す (同じ割り当ての中なら。だめなら下でコミットする) */
				lazy_lock();
				if (mi.Type == MEM_PRIVATE && span_decommit(addr, len) &&
				    lazy_set(addr, addr + len, wp) == 0)
					p = (void *)addr;
				lazy_unlock();
			} else if ((p = fixed_reserve(addr, len, 0, 0))) {
				lazy_lock();
				int r = lazy_set(addr, addr + len, wp);
				lazy_unlock();
				if (r < 0)
					p = NULL; /* 予約したまま、下でコミットする */
			}
		} else if ((p = hint_alloc(addr, len, MEM_RESERVE, PAGE_NOACCESS, 0))) {
			lazy_lock();
			int r = lazy_set((u64)p, (u64)p + len, wp);
			lazy_unlock();
			if (r < 0) {
				hint_release(p);
				p = NULL;
			}
		}
		if (p) {
			holes_remove((u64)p, (u64)p + len);
			elf_forget((u64)p, len);
			maps_forget((u64)p, len);
			return (i64)p;
		}
	}
	/* ここから先はすぐにコミットする (遅延にしない小さな写像、ファイルの私有の写像)。残りが少なければ断る */
	if (mem_commit_low(len))
		return E(ENOMEM);
	if (in_ph) {
		/* placeholder の中へのファイルの写像 (ld.so が大きな予約の中にライブラリを写す): 私有の確保に置き換えて読み込む */
		shm_munmap(addr, len);
		i64 r = ph_fixed_private(addr, len, PAGE_READWRITE);
		if (r < 0)
			return r;
		p = (void *)addr;
		holes_remove(addr, addr + len);
	} else if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
		MEMORY_BASIC_INFORMATION mi;
		if (VirtualQuery((void *)addr, &mi, sizeof mi) && mi.State != MEM_FREE) {
			if (flags & MAP_FIXED_NOREPLACE)
				return E(17); /* EEXIST */
			/* 予約済み・確保済みの範囲の上書き: 前の中身を捨ててから確保し直す (遅延の範囲だったら外す)。確保し直した
			 * ページは触るまで 0 で常駐しない。前は確保してから memset で 0 を書いていて、触らないページまで全部
			 * 常駐していた (Android の Scudo がクラスごとの大きな予約へ写す 256KB と、bionic の linker が予約の中へ
			 * 写す bss など。ネイティブのデーモン 1 つで約 11MB)。捨てられない範囲 (私有でないもの) は今まで通り
			 * 確保して 0 で埋める */
			lazy_lock();
			int fresh = span_decommit(addr, len);
			p = span_commit(addr, len, PAGE_READWRITE) ? (void *)addr : NULL;
			if (p)
				lazy_set(addr, addr + len, 0);
			lazy_unlock();
			if (p && !fresh)
				memset(p, 0, len);
		} else {
			p = fixed_reserve(addr, len, 1, 0);
		}
		if (!p)
			return E(ENOMEM);
		holes_remove((u64)p, (u64)p + len);
	} else {
		p = hint_alloc(addr, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0);
		if (!p)
			return E(ENOMEM);
	}
	/* 上書きした範囲に前のコード (書き換えた syscall の位置) があれば忘れる */
	elf_forget((u64)p, len);
	if (!(flags & MAP_ANONYMOUS)) {
		/* ファイルの写像は、いまは中身を読み込んだ私有コピーで代用する (MAP_SHARED の書き戻しは無い)。
		 * ydkproc では1回の pread が受け渡し領域の大きさで切られるので、ファイルの終わりまで繰り返す */
		static int ftrace = -1; /* YDK_FILEMAP_TRACE=1: 読み込みで代用するファイルの写像をログに出す (調べるとき) */
		if (ftrace < 0) {
			char v[4];
			ftrace = GetEnvironmentVariableA("YDK_FILEMAP_TRACE", v, sizeof v) && v[0] == '1';
		}
		if (ftrace) {
			char link[32], path[256];
			snprintf(link, sizeof link, "/proc/self/fd/%d", (int)fd);
			i64 n = L4(__lkl__NR_readlinkat, AT_FDCWD, link, path, sizeof path - 1);
			path[n > 0 ? n : 0] = 0;
			lkr_log("filemap: %d %s len %llu off %llu prot %d flags 0x%x", (int)L1(__lkl__NR_gettid, 0), path, (unsigned long long)len,
				(unsigned long long)off, (int)prot, (unsigned)flags);
		}
		for (u64 done = 0; done < len;) {
			i64 r = L4(__lkl__NR_pread64, fd, (u8 *)p + done, len - done, off + done);
			if (r == E(EINVAL) || r == E(75) || r == E(27)) /* ファイルの大きさの上限を越える位置: 中身は無い (0) */
				break;
			if (r < 0) {
				if (in_ph)
					ph_munmap((u64)p, len); /* 予約は残して placeholder に戻す */
				else
					hint_release(p);
				return r;
			}
			if (r == 0)
				break;
			done += r;
		}
		/* 共有ライブラリのコード (ld.so が写す)。実行可能にする前に syscall 命令を書き換える */
		if (prot & PROT_EXEC)
			elf_scan_mapping((int)fd, (u64)p, len, off);
		maps_note_fd((u64)p, len, (int)fd, off); /* /proc/self/maps に載せる */
	} else {
		maps_forget((u64)p, len);
	}
	DWORD old;
	VirtualProtect(p, len, win_prot(prot), &old);
	if (prot & PROT_EXEC)
		FlushInstructionCache(GetCurrentProcess(), p, len);
	return (i64)p;
}

static i64 do_munmap(u64 addr, u64 len)
{
	if ((addr & (PAGE_SZ - 1)) || !len || PAGE_UP(len) < len || addr + PAGE_UP(len) < addr)
		return E(EINVAL);
	len = PAGE_UP(len);
	stk_forget(addr, addr + len);
	cow_unmap(addr, addr + len); /* fork の子と共有している所 (cow): 全体ならビューを外し、一部なら私有に戻す */
	lin_set(addr, addr + len, 0);
	binder_unmap(addr, len); /* binder の写像ならカーネルの側でも外す (binder.c) */
	/* 読むだけのファイルの MAP_PRIVATE のビュー (shm.c) の一部だけを外すなら、先に私有のメモリに替える */
	int priv = shm_priv_privatize(addr, addr + len, 0);
	/* 共有の区画のビュー (予約だけの区画は遅延の範囲。shm.c の map_section) を外す前に遅延の表から外す (下の私有の道と同じ) */
	lazy_lock();
	lazy_set(addr, addr + len, 0);
	lazy_unlock();
	if (shm_munmap(addr, len) && !priv) {
		/* placeholder の中のビューだったら、外した所を穴にする。共有の写像 (の一部) だけなら終わり。予約の途中に置いた
		 * ビュー (seg_view) は私有の予約に戻ったので、ほかの私有の写像と同じく下で穴にするか解放する */
		if (ph_munmap(addr, len) || !split_hit(addr, addr + len))
			return 0;
	}
	maps_forget(addr, len);
	if (ph_munmap(addr, len)) {
		elf_forget(addr, len);
		return 0; /* placeholder の予約の中 (予約の全部を外したら解放する) */
	}
	/* 先に遅延の範囲から外す (この後で触ったら、コミットせずに SIGSEGV) */
	lazy_lock();
	lazy_set(addr, addr + len, 0);
	lazy_unlock();
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)addr, &mi, sizeof mi) || (mi.State == MEM_FREE && !split_hit(addr, addr + len)))
		return 0;
	elf_forget(addr, len);
	/* Windows の割り当て (VirtualAlloc 1回分) ごとに: 範囲が割り当て全体を覆えば解放、一部なら確保を解くだけ。
	 * mremap のその場の拡張などで、1つの写像が2つ以上の割り当てにまたがることがある。実行ファイルの予約
	 * (brk を含む) は解放しない。ビュー (外せなかった共有の写像の一部) と DLL は飛ばす */
	u64 end = addr + len;
	for (u64 p = addr; p < end;) {
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (mi.State == MEM_FREE || mi.Type != MEM_PRIVATE) {
			p = rend;
			continue;
		}
		u64 ab = (u64)mi.AllocationBase, aend = ab;
		MEMORY_BASIC_INFORMATION m2;
		while (VirtualQuery((void *)aend, &m2, sizeof m2) && (u64)m2.AllocationBase == ab && m2.State != MEM_FREE)
			aend += m2.RegionSize;
		u64 ce = aend < end ? aend : end;
		if (ce <= p)
			ce = rend < end ? rend : end;
		u64 glo, ghi;
		if (split_find(ab, &glo, &ghi)) {
			/* 予約の途中にビューを置いて分かれた割り当て (seg_view): 分ける前の割り当て全体で決める */
			if (split_unused(glo, addr) && split_unused(end, ghi)) {
				split_release(glo, ghi);
			} else {
				VirtualFree((void *)p, ce - p, MEM_DECOMMIT);
				holes_add(p, ce);
			}
		} else if (ab != exe_alloc && (ab >= addr || hole_skip(ab, addr) >= addr) &&
			   (aend <= end || hole_skip(end, aend) >= aend)) {
			/* 範囲の外に残る部分が全部穴 (fixed_reserve の手前など) なら、割り当てごと解放する */
			VirtualFree((void *)ab, 0, MEM_RELEASE);
			holes_remove(ab, aend);
		} else {
			VirtualFree((void *)p, ce - p, MEM_DECOMMIT);
			holes_add(p, ce);
		}
		p = ce;
	}
	return 0;
}

/*
 * いまの syscall を呼んだスレッドの Linux のスタックの確保 (sys_rsp を含む私有の確保の先頭)。無ければ 0。
 * ART はスレッドの初めに、自分のスタックのいまの sp より下 (1 ページ残す) を MADV_DONTNEED にする
 * (Thread::InstallImplicitProtection)。そこを遅延に戻すと、後でスタックが伸びて触ったときに Windows が例外の記録を
 * 積めず、プロセスごと落ちた (Waydroid のアプリが描画を始めたところで。ydkdbg で second chance のアクセス違反、
 * rsp が予約だけのページ)。STACK_ALLOC_MAX より大きい確保はスタックとみなさない (Go の g0 のスタックはヒープの
 * アリーナの中にあり、アリーナを返す madvise は今まで通り遅延に戻す)
 */
#define STACK_ALLOC_MAX LAZY_MIN_NODBG
static u64 cur_stack_alloc(void)
{
	struct lthread *t = lkr_cur;
	MEMORY_BASIC_INFORMATION mi;
	if (!t || !t->sys_rsp || !VirtualQuery((void *)t->sys_rsp, &mi, sizeof mi) || mi.State != MEM_COMMIT ||
	    mi.Type != MEM_PRIVATE)
		return 0;
	u64 ab = (u64)mi.AllocationBase, e = ab;
	while (e - ab <= STACK_ALLOC_MAX && VirtualQuery((void *)e, &mi, sizeof mi) && (u64)mi.AllocationBase == ab &&
	       mi.State != MEM_FREE)
		e = (u64)mi.BaseAddress + mi.RegionSize;
	return e - ab <= STACK_ALLOC_MAX ? ab : 0;
}

/* 私有の匿名メモリ [p, end) (保護 pr) のコミットを解き、次に触ると 0 のページにする。stack なら遅延にせず
 * すぐコミットし直す (いま使っているスタック。cur_stack_alloc) */
static void madv_release(u64 p, u64 end, DWORD pr, int stack)
{
	/* syscall のたびに伸ばすスタック (mem_stack_lazy) のコミット済みの下端より下は、遅延に戻す (ART が sp より下を
	 * MADV_DONTNEED にする。伸ばすのは mem_stack_check) */
	struct lthread *t = lkr_cur;
	if (stack == 1 && t && t->stk_commit && p < t->stk_commit && end > t->stk_lo) {
		u64 m = end < t->stk_commit ? end : t->stk_commit;
		if (p < t->stk_lo)
			madv_release(p, t->stk_lo, pr, 1);
		madv_release(p > t->stk_lo ? p : t->stk_lo, m, pr, 2);
		if (m < end)
			madv_release(m, end, pr, 1);
		return;
	}
	/* デバッガの有無にかかわらず遅延に戻す (lazy_ok にしない): 返さないとコミットが溜まる (jemalloc や
	 * glibc の malloc が使わなくなったメモリを返す道)。使い回すスレッドのスタックは clone のときに
	 * コミットし直す (mem_commit_stack) */
	if (lazy_on && (stack == 2 || (!stack && !maps_in_main_stack(p) && !maps_in_main_stack(end - 1)))) {
		/* コミットを解いて遅延の範囲に戻す (触れないページは予約だけ = PROT_NONE のまま) */
		if (VirtualFree((void *)p, end - p, MEM_DECOMMIT) && pr != PAGE_NOACCESS && lazy_set(p, end, pr) < 0)
			VirtualAlloc((void *)p, end - p, MEM_COMMIT, pr);
	} else if (VirtualFree((void *)p, end - p, MEM_DECOMMIT)) {
		VirtualAlloc((void *)p, end - p, MEM_COMMIT, pr);
	}
}

/*
 * madvise。MADV_DONTNEED (4) だけ意味を持たせる: 私有の匿名メモリは Linux では次に触ると 0 のページに
 * なる (jemalloc などがそれを前提にする) ので、確保を解いて同じ保護で確保し直す。共有の写像と実行可能な
 * ページ (ファイルの中身を写したコード) はそのまま。
 * ファイルの私有の写像を私有のメモリに読み込んだもの (大きな実行ファイルのセグメント、ビューにしない mmap) も
 * そのまま: Linux では次に触るとファイルの中身に戻り、0 にはならない。Bun の単体の実行ファイル (claude) は、
 * 埋め込んだ JS の .bun の節を読んだ所から DONTNEED にし、後でまた読む (0 にすると '\0' の構文エラーになった)。
 * 書き換えたページは書いた中身が残る (Linux はファイルの中身に戻す)
 */
static i64 do_madvise(u64 addr, u64 len, i64 advice)
{
	/* Linux と同じ確かめ: 境界、知っている advice (0〜4、8〜25、HWPOISON / SOFT_OFFLINE)、写像の無いページ */
	if ((addr & (PAGE_SZ - 1)) || !((advice >= 0 && advice <= 4) || (advice >= 8 && advice <= 25) ||
					 advice == 100 || advice == 101))
		return E(EINVAL);
	if (PAGE_UP(len) < len)
		return E(EINVAL);
	/* スレッドのスタック (MAP_STACK の写像) の DONTNEED / FREE は返さない (stk の注釈)。表にある範囲は写像があるので、
	 * 写像の無いページの確かめ (8MB の範囲で 20µs ほど) も要らない */
	if ((advice == 4 || advice == 8) && len && stk_covers(addr, addr + PAGE_UP(len)))
		return 0;
	/* 一部だけ重なるものは返すので、mem_stack_lazy が整えた形を忘れる */
	if ((advice == 4 || advice == 8) && len)
		stk_prepared_clear(addr, addr + PAGE_UP(len));
	/* fork の子と共有している所 (cow) の中身を捨てる / 0 にするものは、先に私有に戻す (MADV_DONTNEED、FREE、REMOVE) */
	if ((advice == 4 || advice == 8 || advice == 9) && len)
		cow_privatize(addr, addr + PAGE_UP(len));
	if (len && has_hole(addr, PAGE_UP(len)))
		return E(ENOMEM);
	/* MADV_FREE (8) は遅延コミットのときだけ DONTNEED と同じにする (中身を捨ててよい) */
	if (advice != 4 && !(advice == 8 && lazy_on))
		return 0;
	u64 p = addr, end = addr + PAGE_UP(len);
	u64 sab = lazy_on ? cur_stack_alloc() : 0;
	lazy_lock();
	while (p < end) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > end)
			rend = end;
		DWORD pr = mi.Protect;
		if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE &&
		    !(pr & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY |
			    PAGE_GUARD))) {
			int stack = sab && (u64)mi.AllocationBase == sab;
			/* ファイルの写像の所は残し、その間だけを返す */
			u64 q = p, fs, fe;
			while (q < rend && maps_file_overlap(q, rend, &fs, &fe)) {
				if (fs > q)
					madv_release(q, fs, pr, stack);
				q = fe;
			}
			if (q < rend)
				madv_release(q, rend, pr, stack);
		}
		p = rend;
	}
	lazy_unlock();
	return 0;
}

/* [addr, addr + len) に写像の無いページがあるか (msync などの ENOMEM) */
static int has_hole(u64 addr, u64 len)
{
	for (u64 p = addr, end = addr + len; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State == MEM_FREE)
			return 1;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (holes_hit(p, rend < end ? rend : end))
			return 1;
		p = rend;
	}
	return 0;
}

/* msync: 引数の確かめ (Linux と同じ順) をしてから、共有の写像の書き戻し (shm.c) */
static i64 do_msync(u64 addr, u64 len, i64 flags)
{
	if ((addr & (PAGE_SZ - 1)) || (flags & ~7) || ((flags & 1) && (flags & 4))) /* MS_ASYNC と MS_SYNC */
		return E(EINVAL);
	u64 end = addr + PAGE_UP(len);
	if (end < addr)
		return E(ENOMEM);
	if (len && has_hole(addr, end - addr))
		return E(ENOMEM);
	return shm_msync(addr, len);
}

/* [lo, hi) に munmap の穴が重なるか */
static int holes_overlap(u64 lo, u64 hi)
{
	int r = 0;
	AcquireSRWLockShared(&hole_lock);
	for (int i = 0; i < nholes && !r; i++)
		r = holes[i].lo < hi && lo < holes[i].hi;
	ReleaseSRWLockShared(&hole_lock);
	return r;
}

/*
 * vmsplice でパイプに入れたユーザーのメモリの書き換え (vms_*)。Linux の vmsplice (SPLICE_F_GIFT なし) はページを参照の
 * まま入れるので、読み出す前にユーザーが書き換えると、読み出した側に新しい中身が見える。libfuse はこれに頼っていて、
 * READ の返事の頭を vmsplice で入れ、ファイルの中身を splice で足し、ファイルが短ければ頭の長さを書き直してから
 * パイプを /dev/fuse に splice する (古い長さのままだと /dev/fuse が EINVAL を返し、その READ に返事が返らない。
 * fuse-overlayfs のコンテナの exec が止まった)。yadokari の vmsplice はコピーなので、入れた範囲を覚えておき、同じ
 * プロセスがそのパイプから読み出す (read、readv、splice、tee、パイプからの vmsplice) 前に今の中身と比べ、変わって
 * いれば、パイプの中身を抜いて、その位置を書き直してから戻す。
 * - 覚えるのは 64KB までの vmsplice (返事の頭のような小さなもの)、合わせて VMS_MAX 個、VMS_MS の間だけ。表が空なら
 *   読み出しには何も足さない
 * - 位置は、入れたときにパイプにあったバイト数から、このプロセスが読み出した分だけ減らす。ほかのプロセスが読んだ分は
 *   分からないので、書き直す前に、パイプのその位置が入れたときの中身 (snap) と同じかを確かめ、違えば捨てる
 * - ほかのプロセスが読み出すときは書き直さない (入れたときの中身のまま)。パケットのパイプ (O_DIRECT) も書き直さない
 *   (抜いて戻すと区切りが変わる)。抜いてから戻すまでの間に、ほかから書かれたものは、戻したものより前に入る
 */
#define VMS_MAX 32
#define VMS_TRACK (64u << 10)
#define VMS_MS 2000
struct vms_seg {
	u64 dev, ino; /* パイプ */
	i64 pos;      /* パイプの先頭から何バイト目にあるか */
	u64 addr, len;
	u8 *snap;
	u64 at;
};
static struct vms_seg vms_tab[VMS_MAX];
static int vms_n; /* 0 なら読み出しに何もしない */
static SRWLOCK vms_lock = SRWLOCK_INIT;

/* vms_lock (排他) の下で */
static void vms_drop(int i)
{
	free(vms_tab[i].snap);
	vms_tab[i] = vms_tab[--vms_n];
}

/* パイプ dev、ino の分を全部捨てる。vms_lock (排他) の下で */
static void vms_drop_pipe(u64 dev, u64 ino)
{
	for (int i = 0; i < vms_n;) {
		if (vms_tab[i].dev == dev && vms_tab[i].ino == ino)
			vms_drop(i);
		else
			i++;
	}
}

/* 自分のメモリを読む (写されていない・読めない・munmap の穴なら 0。アクセス違反にしない) */
static int vms_peek(u64 addr, void *dst, u64 len)
{
	SIZE_T got = 0;
	lkp_slot_commit(dst, len); /* ReadProcessMemory は予約だけの書き先で失敗する (lkp.h) */
	return !holes_overlap(addr, addr + len) &&
	       ReadProcessMemory(GetCurrentProcess(), (void *)addr, dst, len, &got) && got == len;
}

static i64 pipe_avail(i64 fd)
{
	int n = 0;
	i64 r = L3(__lkl__NR_ioctl, fd, 0x541B /* FIONREAD */, (i64)&n);
	return r < 0 ? r : n;
}

/* fd がパイプなら 1 (dev、ino、F_GETFL を返す) */
static int pipe_ident(i64 fd, u64 *dev, u64 *ino, i64 *fl)
{
	u8 st[128];
	if (L4(__lkl__NR_newfstatat, fd, (i64) "", (i64)st, AT_EMPTY_PATH) < 0)
		return 0;
	u32 mode;
	memcpy(&mode, st + 16, 4);
	if ((mode & 0170000) != 0010000 /* S_IFIFO */)
		return 0;
	memcpy(dev, st, 8);
	memcpy(ino, st + 8, 8);
	*fl = L2(__lkl__NR_fcntl, fd, 3 /* F_GETFL */);
	return *fl >= 0;
}

/* fd のパイプを /proc/self/fd から開き直す (O_NONBLOCK。元の fd のフラグは変えない) */
static i64 pipe_reopen(i64 fd, int acc)
{
	char path[40];
	snprintf(path, sizeof path, "/proc/self/fd/%lld", (long long)fd);
	return L4(__lkl__NR_openat, AT_FDCWD, (i64)path, acc | 04000 | 02000000 /* O_CLOEXEC */, 0);
}

/* 入れる前の中身を写す (覚えないなら NULL)。ns は iov の数 */
struct vms_pending {
	int n;
	u64 addr[16], len[16];
	u8 *snap[16];
};

static void vms_prepare(struct vms_pending *p, u64 iov, u64 nr)
{
	p->n = 0;
	struct { u64 base, len; } v[16];
	if (nr > 16 || !vms_peek(iov, v, nr * sizeof v[0]))
		return;
	u64 total = 0;
	for (u64 i = 0; i < nr; i++)
		total += v[i].len;
	if (!total || total > VMS_TRACK)
		return;
	for (u64 i = 0; i < nr; i++) {
		if (!v[i].len)
			continue;
		u8 *s = malloc(v[i].len);
		if (!s || !vms_peek(v[i].base, s, v[i].len)) {
			free(s);
			continue; /* 読めないところは覚えない (位置は下で数える) */
		}
		p->addr[p->n] = v[i].base;
		p->len[p->n] = v[i].len;
		p->snap[p->n] = s;
		p->n++;
	}
	/* 覚えられなかった iov があると位置がずれるので、全部覚えたときだけ使う */
	u64 kept = 0;
	for (int i = 0; i < p->n; i++)
		kept += p->len[i];
	if (kept != total) {
		for (int i = 0; i < p->n; i++)
			free(p->snap[i]);
		p->n = 0;
	}
}

/* 書けた written バイトの分を表に入れる。q0 は書く前にパイプにあったバイト数 */
static void vms_commit(struct vms_pending *p, u64 dev, u64 ino, i64 q0, i64 written)
{
	u64 now = GetTickCount64();
	i64 pos = q0;
	AcquireSRWLockExclusive(&vms_lock);
	for (int i = 0; i < p->n; i++) {
		u64 len = p->len[i];
		if (written <= 0 || q0 < 0) {
			free(p->snap[i]);
			continue;
		}
		if ((i64)len > written)
			len = (u64)written;
		if (vms_n == VMS_MAX) {
			int old = 0;
			for (int j = 1; j < vms_n; j++)
				if (vms_tab[j].at < vms_tab[old].at)
					old = j;
			vms_drop(old);
		}
		vms_tab[vms_n++] = (struct vms_seg){dev, ino, pos, p->addr[i], len, p->snap[i], now};
		pos += (i64)len;
		written -= (i64)len;
	}
	ReleaseSRWLockExclusive(&vms_lock);
	p->n = 0;
}

/*
 * 読み出す syscall の前: fd が覚えたパイプで、入れたメモリが書き換えられていれば、パイプの中身を書き直す。読み出した分を
 * 後で vms_consumed に渡すなら 1 (dev と ino を返す)
 */
static int vms_before(u64 nr, const i64 *args, u64 *dev, u64 *ino)
{
	if (nr != X_read && nr != X_readv && nr != X_splice && nr != X_tee && nr != X_vmsplice)
		return 0;
	i64 fd = args[0];
	u64 now = GetTickCount64();
	AcquireSRWLockExclusive(&vms_lock);
	for (int i = 0; i < vms_n;)
		if (now - vms_tab[i].at > VMS_MS)
			vms_drop(i);
		else
			i++;
	int any = vms_n;
	ReleaseSRWLockExclusive(&vms_lock);
	i64 fl;
	/* 書くだけの fd は読み出さない。vmsplice は書ける fd ならパイプへ入れる側 (do_vmsplice と同じ見方) */
	if (!any || !pipe_ident(fd, dev, ino, &fl) || (fl & 3) == 1 /* O_WRONLY */ || (nr == X_vmsplice && (fl & 3)))
		return 0;
	AcquireSRWLockExclusive(&vms_lock);
	int mine = 0, changed = 0;
	u8 tmp[VMS_TRACK > 4096 ? 4096 : VMS_TRACK];
	for (int i = 0; i < vms_n; i++) {
		struct vms_seg *s = &vms_tab[i];
		if (s->dev != *dev || s->ino != *ino)
			continue;
		mine = 1;
		for (u64 o = 0; o < s->len && !changed; o += sizeof tmp) {
			u64 c = s->len - o < sizeof tmp ? s->len - o : sizeof tmp;
			/* 読めなくなった (munmap した) ものは、入れたときの中身のまま (Linux もページを参照で持つ) */
			changed = vms_peek(s->addr + o, tmp, c) && memcmp(tmp, s->snap + o, c);
		}
	}
	i64 q = mine ? pipe_avail(fd) : 0;
	if (mine && q <= 0) {
		vms_drop_pipe(*dev, *ino); /* 空: 入れたものはもう誰かが読んだ */
		mine = 0;
	}
	if (!mine || !changed || (fl & 040000 /* O_DIRECT */)) {
		ReleaseSRWLockExclusive(&vms_lock);
		return mine;
	}
	/* 抜いて書き直して戻す。戻す口を先に開く (開けなければ抜かない) */
	i64 wfd = pipe_reopen(fd, 1 /* O_WRONLY */);
	i64 rfd = wfd >= 0 ? pipe_reopen(fd, 0 /* O_RDONLY */) : -1;
	u64 cap = (u64)q + 65536, n = 0;
	u8 *buf = rfd >= 0 ? malloc(cap) : NULL;
	if (buf) {
		for (;;) {
			if (n == cap) {
				u8 *nb = realloc(buf, cap * 2);
				if (!nb)
					break;
				buf = nb;
				cap *= 2;
			}
			i64 k = L3(__lkl__NR_read, rfd, (i64)(buf + n), (i64)(cap - n));
			if (k <= 0)
				break; /* EAGAIN (空になった)、0 (書く側が無い)、そのほかの誤り */
			n += (u64)k;
		}
		for (int i = 0; i < vms_n;) {
			struct vms_seg *s = &vms_tab[i];
			if (s->dev != *dev || s->ino != *ino) {
				i++;
				continue;
			}
			u8 *cur = malloc(s->len);
			if (s->pos < 0 || (u64)s->pos + s->len > n || memcmp(buf + s->pos, s->snap, s->len) || !cur ||
			    !vms_peek(s->addr, cur, s->len)) {
				free(cur);
				vms_drop(i); /* 位置がずれたか、読めなくなった */
				continue;
			}
			memcpy(buf + s->pos, cur, s->len);
			free(s->snap);
			s->snap = cur;
			i++;
		}
		/* 戻す (抜いた分は必ず戻す。いっぱいなら空くのを待つ) */
		for (u64 done = 0; done < n;) {
			i64 k = L3(__lkl__NR_write, wfd, (i64)(buf + done), (i64)(n - done));
			if (k > 0) {
				done += (u64)k;
				continue;
			}
			if (k != E(EAGAIN) && k != E(EINTR))
				break; /* 書けない (戻せない分は失う。読む側しか残っていないパイプでは起きない) */
			struct { int fd; short events, revents; } pf = {(int)wfd, 4 /* POLLOUT */, 0};
			L5(__lkl__NR_ppoll, (i64)&pf, 1, 0, 0, 8);
		}
		free(buf);
	}
	if (rfd >= 0)
		L1(__lkl__NR_close, rfd);
	if (wfd >= 0)
		L1(__lkl__NR_close, wfd);
	if (!buf)
		vms_drop_pipe(*dev, *ino); /* 開き直せない・置き場が無い: 書き直せない */
	ReleaseSRWLockExclusive(&vms_lock);
	return 1;
}

/* このプロセスがパイプから n バイト読み出した: 位置を前に詰め、読み出された範囲を捨てる */
static void vms_consumed(u64 dev, u64 ino, i64 n)
{
	AcquireSRWLockExclusive(&vms_lock);
	for (int i = 0; i < vms_n;) {
		struct vms_seg *s = &vms_tab[i];
		if (s->dev != dev || s->ino != ino) {
			i++;
			continue;
		}
		s->pos -= n;
		if (s->pos + (i64)s->len <= 0) {
			vms_drop(i);
			continue;
		}
		if (s->pos < 0) {
			u64 k = (u64)-s->pos;
			memmove(s->snap, s->snap + k, s->len - k);
			s->addr += k;
			s->len -= k;
			s->pos = 0;
		}
		i++;
	}
	ReleaseSRWLockExclusive(&vms_lock);
}

/*
 * vmsplice(fd, iov, nr_segs, flags): LKL はユーザーのページを固定できない (プロセスのメモリは ydkproc にある) ので、
 * 書ける fd ならパイプへの writev、読むだけの fd ならパイプからの readv にする (Linux の vmsplice も、パイプから
 * ユーザーへは写すだけ。ユーザーからパイプへのページの受け渡しは見かけでは区別できない)。Linux と同じく、
 * パイプでなければ EBADF、知らない flags と UIO_MAXIOV を超える数は EINVAL。O_NONBLOCK で書いたり
 * SPLICE_F_NONBLOCK で読んだりするときは、同じパイプを /proc/self/fd から O_NONBLOCK で開き直して使う
 * (元の fd のフラグは変えない)。
 * パイプへは、Linux と同じく空きを1度だけ待って入る分だけ書く (O_NONBLOCK でない writev は、パイプより大きいと
 * 全部書くまで返らない。LTP の vmsplice01 は 128K を 64K のパイプに書いて、書けた分ずつ splice で抜く)。
 * パイプからの readv は、読めた分で返るので Linux と同じ
 */
static i64 do_vmsplice(i64 fd, u64 iov, u64 nr, u64 flags)
{
	if (flags & ~0xfull /* SPLICE_F_ALL */)
		return E(EINVAL);
	u8 st[128];
	i64 r = L4(__lkl__NR_newfstatat, fd, (i64) "", (i64)st, AT_EMPTY_PATH);
	if (r < 0)
		return r;
	u32 mode;
	memcpy(&mode, st + 16, 4);
	i64 fl = L2(__lkl__NR_fcntl, fd, 3 /* F_GETFL */);
	if (fl < 0)
		return fl;
	if ((mode & 0170000) != 0010000 /* S_IFIFO */ || (fl & 010000000 /* O_PATH */))
		return E(EBADF);
	if (nr > 1024)
		return E(EINVAL);
	if (!nr)
		return 0;
	int to_pipe = (fl & 3) != 0; /* Linux は FMODE_WRITE を先に見る */
	int nonblock = (flags & 2 /* SPLICE_F_NONBLOCK */) != 0;
	i64 use = fd;
	if ((nonblock || to_pipe) && !(fl & 04000 /* O_NONBLOCK */)) {
		char path[40];
		snprintf(path, sizeof path, "/proc/self/fd/%lld", (long long)fd);
		use = L4(__lkl__NR_openat, AT_FDCWD, (i64)path, (to_pipe ? 1 : 0) | 04000 | 02000000 /* O_CLOEXEC */, 0);
		/* 読む側が無いと O_WRONLY | O_NONBLOCK では開けない (ENXIO)。元の fd の writev で EPIPE と SIGPIPE にする。
		 * ほかの理由で開き直せない (chroot の中に /proc が無いなど) ときは、待ってよければ元の fd の writev */
		if (use < 0) {
			if (nonblock && use != E(ENXIO))
				return use;
			use = fd;
		}
	}
	/* パイプに入れる中身を覚える (後の書き換えを読み出しの前に映す。vms_*)。パケットのパイプは除く */
	struct vms_pending vp = {0};
	if (to_pipe && !(fl & 040000 /* O_DIRECT */))
		vms_prepare(&vp, iov, nr);
	i64 q0 = -1;
	for (;;) {
		if (vp.n)
			q0 = pipe_avail(use);
		r = L3(to_pipe ? __lkl__NR_writev : __lkl__NR_readv, use, iov, nr);
		/* Linux の vmsplice は fd の O_NONBLOCK を見ず、SPLICE_F_NONBLOCK が無ければ待つ */
		if (r != E(EAGAIN) || nonblock)
			break;
		struct { int fd; short events, revents; } p = { (int)fd, to_pipe ? 4 /* POLLOUT */ : 1 /* POLLIN */, 0 };
		r = L5(__lkl__NR_ppoll, (i64)&p, 1, 0, 0, 8);
		if (r < 0)
			break;
	}
	if (vp.n) {
		u64 dev, ino;
		memcpy(&dev, st, 8);
		memcpy(&ino, st + 8, 8);
		vms_commit(&vp, dev, ino, q0, r);
	}
	if (use != fd)
		L1(__lkl__NR_close, use);
	return r;
}

/*
 * utime(path, utimbuf)、utimes(path, timeval[2])、futimesat(dirfd, path, timeval[2]): asm-generic に無い (LKL にも
 * 無い) ので utimensat にする。timeval の usec が 0〜999999 でなければ EINVAL (Linux と同じ)。path が NULL の
 * futimesat は dirfd そのものの時刻 (utimensat も同じ)
 */
static i64 do_utimes(i64 dirfd, u64 path, u64 times, int timeval)
{
	i64 ts[4], *tp = NULL;
	if (times) {
		i64 t[4];
		if (uc_copy(t, (const void *)times, timeval ? 32 : 16) < 0)
			return E(EFAULT);
		if (timeval) {
			for (int i = 0; i < 2; i++) {
				if (t[2 * i + 1] < 0 || t[2 * i + 1] >= 1000000)
					return E(EINVAL);
				ts[2 * i] = t[2 * i];
				ts[2 * i + 1] = t[2 * i + 1] * 1000;
			}
		} else {
			ts[0] = t[0], ts[1] = 0, ts[2] = t[1], ts[3] = 0; /* struct utimbuf { actime, modtime } */
		}
		tp = ts;
	}
	return L4(__lkl__NR_utimensat, dirfd, path, (i64)tp, 0);
}

/* mincore: 確保済みのページは常駐 (1) とする。確保されていないページがあれば ENOMEM (Linux と同じ)。vec に書けなければ
 * EFAULT (直接書いていたので、stress-ng の mincore が vec に NULL を渡す試しで SIGSEGV になっていた) */
static i64 do_mincore(u64 addr, u64 len, u8 *vec)
{
	u8 buf[512];
	if (addr & (PAGE_SZ - 1))
		return E(EINVAL);
	if (PAGE_UP(len) < len || addr + PAGE_UP(len) < addr)
		return E(ENOMEM);
	u64 end = addr + PAGE_UP(len);
	for (u64 p = addr; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		DWORD lp;
		lazy_lock();
		int ok = vq(p, &mi, &lp);
		lazy_unlock();
		/* 遅延コミットのまだ触っていないページは常駐していない (0) */
		if (!ok || (mi.State != MEM_COMMIT && !lp))
			return E(ENOMEM);
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > end)
			rend = end;
		for (u64 q = p; q < rend;) {
			u64 n = (rend - q) / PAGE_SZ;
			if (n > sizeof buf)
				n = sizeof buf;
			memset(buf, mi.State == MEM_COMMIT, n);
			if (put_bytes((u64)vec + (q - addr) / PAGE_SZ, buf, n) < 0)
				return E(EFAULT);
			q += n * PAGE_SZ;
		}
		p = rend;
	}
	return 0;
}

static i64 do_mprotect(u64 addr, u64 len, i64 prot)
{
	DWORD old;
	if (addr & (PAGE_SZ - 1))
		return E(EINVAL);
	if (prot & ~(i64)(PROT_READ | PROT_WRITE | PROT_EXEC | 0x01000000 /* GROWSDOWN */ | 0x02000000 /* GROWSUP */))
		return E(EINVAL);
	if (!len)
		return 0;
	if (PAGE_UP(len) < len || addr + PAGE_UP(len) < addr || has_hole(addr, PAGE_UP(len)))
		return E(ENOMEM);
	u64 end = addr + PAGE_UP(len);
	cow_privatize(addr, end); /* fork の子と共有している所 (cow) の保護を変えるなら、先に私有に戻す */
	stk_prepared_clear(addr, end); /* mem_stack_lazy が整えた形 (遅延とガードページ) が変わる */
	/* 読むだけの fd か書き込みを封印した memfd の共有の写像は、書けるようにできない (Linux の VM_MAYWRITE。
	 * LTP の mprotect01、memfd_create01) */
	if ((prot & PROT_WRITE) && shm_nowrite(addr, end - addr))
		return E(13); /* EACCES */
	/* binder の写像も (Linux の binder_mmap は VM_MAYWRITE を外す) */
	if ((prot & PROT_WRITE) && binder_overlaps(addr, end - addr))
		return E(13);
	DWORD wp = win_prot(prot);
	int any = (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) != 0;
	i64 r = 0;
	if (ph_overlaps(addr, end - addr) && (r = ph_mprotect(addr, end - addr, wp)) <= 0)
		return r;
	/* 読むだけのファイルの MAP_PRIVATE を共有の区画で写した範囲 (shm.c の shm_mmap_private) を書けるようにするときは
	 * 書き込み時コピーにする。一部だけかかるなら、下の領域ごとの VirtualProtect で付ける */
	int priv = shm_priv_prot(addr, end - addr, &wp);
	r = 0;
	/* 例外の処理が古い保護でコミットしないよう、Windows の保護と表を一緒に変える */
	lazy_lock();
	int has_dem = lazy_has_demand(addr, end);
	/* 予約だけのページを使えるようにするとき、大きな範囲か遅延の範囲にかかるなら遅延にする (コミットしない) */
	int mk_lazy = (any && lazy_on && !priv && (lazy_ok(end - addr) || lazy_overlaps(addr, end))) || has_dem;
	if (!has_dem && (!any || !mk_lazy))
		lazy_set(addr, end, 0); /* PROT_NONE か、全部コミットする */
	if (!VirtualProtect((void *)addr, end - addr, wp, &old)) {
		/* 予約だけのページ (PROT_NONE の写像。do_mmap、遅延コミット) があるか、範囲が割り当てをまたぐ:
		 * 領域ごとに、コミット済みなら保護を変え、予約だけなら使えるようにするときだけコミットする */
		for (u64 p = addr; p < end;) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State == MEM_FREE) {
				r = E(ENOMEM);
				break;
			}
			u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
			if (rend > end)
				rend = end;
			DWORD w2 = wp;
			if (priv < 0 && mi.Type == MEM_MAPPED)
				shm_priv_prot(p, rend - p, &w2);
			if (mi.State == MEM_COMMIT ? !VirtualProtect((void *)p, rend - p, w2, &old)
						   : any && !mk_lazy &&
							     (mem_commit_low(rend - p) || !VirtualAlloc((void *)p, rend - p, MEM_COMMIT, wp))) {
				r = E(ENOMEM);
				break;
			}
			p = rend;
		}
	}
	if (has_dem)
		lazy_reprot(addr, end, wp);
	else if (mk_lazy && lazy_set(addr, end, wp) < 0)
		lazy_commit(addr, end, wp);
	lazy_unlock();
	if (r < 0)
		return r;
	shm_mprotect(addr, PAGE_UP(len), wp);
	jit_mprotect(addr, PAGE_UP(len), wp);
	return 0;
}

/* elf.c が ld.so を写すのに使う (Linux のプログラムの mmap / mprotect / munmap と同じ道。sys_early_init の後なら
 * sys_init の前でも呼べる) */
i64 sys_mmap_raw(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off)
{
	return do_mmap(addr, len, prot, flags, fd, off);
}

i64 sys_mprotect_raw(u64 addr, u64 len, i64 prot)
{
	return do_mprotect(addr, len, prot);
}

i64 sys_munmap_raw(u64 addr, u64 len)
{
	return do_munmap(addr, len);
}

/*
 * ET_EXEC の実行ファイル (elf.c の load_mmap): 空いている addr (64KB 境界) に、読むだけのファイルの区画のビュー (do_mmap の
 * 共有の道と同じもの。MAP_FIXED 版) を置く。書ける写像と、範囲が空いていないときは断る (負。呼ぶ側は今まで通り読み込む)
 */
i64 sys_mmap_view_at(u64 addr, u64 len, i64 prot, i64 fd, i64 off)
{
	if ((prot & PROT_WRITE) || !len || (addr & 0xffff))
		return E(EINVAL);
	for (u64 p = addr; p < addr + len;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State != MEM_FREE)
			return E(ENOMEM);
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	i64 r = shm_mmap_private_at(addr, len, win_prot(prot), fd, off);
	if (r < 0)
		return r;
	if ((prot & PROT_EXEC) && view_scan((int)fd, (u64)r, len, off, win_prot(prot)) < 0) {
		shm_munmap((u64)r, len);
		return E(ENOMEM);
	}
	maps_note_fd((u64)r, len, (int)fd, off);
	return r;
}

#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2
#define MREMAP_DONTUNMAP 4

/*
 * [from, from + len) の中身と保護を to にコピーする (確保済みで触れるページだけ)。lz なら to は遅延の範囲 (予約だけ。
 * コピーするページだけコミットする)、でなければ全部コミット済み。遅延の範囲のまだ触っていないページは、行き先も
 * 同じ保護の遅延 (lz) か 0 のページにする。lazy_cs を持って
 */
static void copy_pages(u8 *to, u64 from, u64 len, int lz)
{
	MEMORY_BASIC_INFORMATION mi;
	DWORD lp, old;
	for (u64 q = from, end = from + len; q < end;) {
		if (!vq(q, &mi, &lp))
			break;
		u64 rend = (u64)mi.BaseAddress + mi.RegionSize;
		if (rend > end)
			rend = end;
		u8 *t = to + (q - from);
		u64 n = rend - q;
		if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
			if (lz)
				VirtualAlloc(t, n, MEM_COMMIT, PAGE_READWRITE);
			memcpy(t, (void *)q, n);
			if (mi.Protect != PAGE_READWRITE)
				VirtualProtect(t, n, mi.Protect, &old);
		} else if (lp) {
			if (lz)
				lazy_set((u64)t, (u64)t + n, lp);
			else if (lp != PAGE_READWRITE)
				VirtualProtect(t, n, lp, &old);
		} else if (mi.State != MEM_COMMIT || (mi.Protect & PAGE_NOACCESS)) {
			if (lz)
				lazy_set((u64)t, (u64)t + n, 0); /* 予約だけ (PROT_NONE) のまま */
			else
				VirtualProtect(t, n, PAGE_NOACCESS, &old);
		}
		q = rend;
	}
}

/* [addr, addr + len) が1つの VMA (Linux) に当たるか: Windows の領域の状態と保護 (遅延の範囲は覚えた保護) が全部同じ */
static int one_vma(u64 addr, u64 len)
{
	MEMORY_BASIC_INFORMATION first, mi;
	if (!mem_query(addr, &first))
		return 0;
	for (u64 p = (u64)first.BaseAddress + first.RegionSize; p < addr + len; p = (u64)mi.BaseAddress + mi.RegionSize)
		if (!mem_query(p, &mi) || mi.State != first.State || mi.Protect != first.Protect)
			return 0;
	return 1;
}

/* mremap のその場の拡張: [tail, tail + add) を読み書きできるようにする (新しく予約するか、munmap の穴を使う)。
 * 大きければ遅延コミット */
static int grow_tail(u64 tail, u64 add)
{
	if (lazy_ok(add)) {
		if (!VirtualAlloc((void *)tail, add, MEM_RESERVE, PAGE_NOACCESS) && !all_reserved(tail, add))
			return 0;
		lazy_lock();
		int r = lazy_set(tail, tail + add, PAGE_READWRITE);
		lazy_unlock();
		return r == 0 || VirtualAlloc((void *)tail, add, MEM_COMMIT, PAGE_READWRITE) != NULL;
	}
	if (mem_commit_low(add))
		return 0;
	return VirtualAlloc((void *)tail, add, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ||
	       VirtualAlloc((void *)tail, add, MEM_COMMIT, PAGE_READWRITE) /* munmap の穴 (予約は残っている) */;
}

/*
 * mremap。私有のメモリは、縮めるときは後ろを外し、広げるときは後ろが空いていればその場で (同じ予約の中か、
 * 新しく確保できれば)、だめなら MREMAP_MAYMOVE のときだけ新しく確保して中身と保護をコピーする。MREMAP_FIXED は
 * 行き先を外してからコピーする。MREMAP_DONTUNMAP は元の範囲を残して中身を 0 にする。共有の写像は shm.c
 * (MREMAP_FIXED は ENOMEM)。引数の確かめは Linux と同じ順
 */
static i64 do_mremap_(u64 addr, u64 old_len, u64 new_len, i64 flags, u64 new_addr);
static int lin_covers(u64 lo, u64 hi);

/* Linux の私有の写像の表 (lin) と、fork の子と共有している所 (cow) を合わせる */
static i64 do_mremap(u64 addr, u64 old_len, u64 new_len, i64 flags, u64 new_addr)
{
	u64 ol = PAGE_UP(old_len);
	int was = ol && addr + ol > addr && lin_covers(addr, addr + ol);
	if (ol && addr + ol > addr)
		cow_privatize(addr, addr + ol);
	i64 r = do_mremap_(addr, old_len, new_len, flags, new_addr);
	if (r >= 0 && ol && addr + ol > addr) {
		if (!(flags & MREMAP_DONTUNMAP))
			lin_set(addr, addr + ol, 0);
		lin_set((u64)r, (u64)r + PAGE_UP(new_len), was);
	}
	return r;
}

static i64 do_mremap_(u64 addr, u64 old_len, u64 new_len, i64 flags, u64 new_addr)
{
	if (old_len && addr + PAGE_UP(old_len) > addr)
		stk_forget(addr, addr + PAGE_UP(old_len));
	if ((addr & (PAGE_SZ - 1)) || (flags & ~(i64)(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP)) ||
	    ((flags & (MREMAP_FIXED | MREMAP_DONTUNMAP)) && !(flags & MREMAP_MAYMOVE)))
		return E(EINVAL);
	if (PAGE_UP(old_len) < old_len || PAGE_UP(new_len) < new_len)
		return E(EINVAL);
	old_len = PAGE_UP(old_len);
	new_len = PAGE_UP(new_len);
	if (!new_len)
		return E(EINVAL);
	/* binder の写像は動かせない (カーネルはバッファの番地を写像の始まりから決めている。binder.c) */
	if (binder_overlaps(addr, old_len ? old_len : new_len))
		return E(EINVAL);
	if (flags & MREMAP_FIXED) {
		if (new_addr & (PAGE_SZ - 1))
			return E(EINVAL);
		if (new_addr < addr + (old_len ? old_len : new_len) && addr < new_addr + new_len)
			return E(EINVAL); /* 元と行き先が重なる */
	}
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)addr, &mi, sizeof mi) || mi.State == MEM_FREE)
		return E(EFAULT);
	if (!old_len) /* 共有の写像の複製 (old_len 0) は扱わない */
		return (flags & MREMAP_MAYMOVE) ? E(EINVAL) : E(ENOMEM);
	if (has_hole(addr, old_len))
		return E(EFAULT);
	if (mi.Type == MEM_MAPPED) {
		if (flags & (MREMAP_FIXED | MREMAP_DONTUNMAP))
			return E(ENOMEM);
		return shm_mremap(addr, old_len, new_len, flags & MREMAP_MAYMOVE); /* 共有の写像 (shm.c) */
	}
	if (!(flags & MREMAP_FIXED)) {
		if (new_len <= old_len && !(flags & MREMAP_DONTUNMAP)) {
			if (new_len < old_len)
				do_munmap(addr + new_len, old_len - new_len);
			return (i64)addr;
		}
		/* その場で広げる: 後ろが空いていて (ほかの写像が無く)、Windows がそこに確保できれば (64KB の境界) */
		u64 tail = addr + old_len, add = new_len - old_len;
		if (!(flags & MREMAP_DONTUNMAP) && !has_used(tail, add) && grow_tail(tail, add)) {
			maps_forget(tail, add);
			holes_remove(tail, tail + add);
			return (i64)addr;
		}
		if (!(flags & MREMAP_MAYMOVE))
			return E(ENOMEM);
	}
	u8 *p;
	if ((flags & MREMAP_FIXED) && !one_vma(addr, old_len < new_len ? old_len : new_len)) {
		/* Linux (6.16 まで) と同じく、行き先と後ろの余る部分を外してから、元が1つの VMA に収まらないので EFAULT */
		do_munmap(new_addr, new_len);
		if (old_len > new_len)
			do_munmap(addr + new_len, old_len - new_len);
		return E(EFAULT);
	}
	/* 大きければ行き先は予約だけにして、コピーするページだけコミットする (遅延コミット) */
	int lz = lazy_ok(new_len);
	if (!lz && mem_commit_low(new_len))
		return E(ENOMEM);
	if (flags & MREMAP_FIXED) {
		if (has_used(new_addr, new_len))
			do_munmap(new_addr, new_len);
		/* 空いていれば予約する (64KB の境界でなくてもよいように fixed_reserve) */
		p = fixed_reserve(new_addr, new_len, !lz, 0);
		if (!p && lz && all_reserved(new_addr, new_len)) {
			p = (u8 *)new_addr; /* 予約の途中 (munmap の穴): コミットは外れている */
		} else if (!p && !lz) {
			/* 予約の途中: 予約を残したまま確保し直す。前の中身を捨ててから確保すれば 0 で、触るまで常駐しない
			 * (do_mmap_ の MAP_FIXED と同じ。memset で 0 を書くと、コピーしない後ろの分まで全部常駐していた) */
			int fresh = span_decommit(new_addr, new_len);
			p = span_commit(new_addr, new_len, PAGE_READWRITE) ? (u8 *)new_addr : NULL;
			if (p && !fresh)
				memset(p, 0, new_len);
		}
	} else {
		p = aslr_alloc(new_len, lz ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT, lz ? PAGE_NOACCESS : PAGE_READWRITE);
	}
	if (!p)
		return E(ENOMEM);
	elf_forget((u64)p, new_len);
	maps_forget((u64)p, new_len);
	holes_remove((u64)p, (u64)p + new_len);
	lazy_lock();
	if (lz && lazy_set((u64)p, (u64)p + new_len, PAGE_READWRITE) < 0) {
		lz = 0;
		lazy_set((u64)p, (u64)p + new_len, 0);
		if (!VirtualAlloc(p, new_len, MEM_COMMIT, PAGE_READWRITE)) {
			lazy_unlock();
			return E(ENOMEM);
		}
	} else if (!lz) {
		lazy_set((u64)p, (u64)p + new_len, 0);
	}
	copy_pages(p, addr, old_len < new_len ? old_len : new_len, lz);
	lazy_unlock();
	if (flags & MREMAP_DONTUNMAP) {
		/* 元の範囲は残し、中身は 0 にする (私有の匿名の写像の次に触ったときと同じ) */
		do_madvise(addr, old_len, 4 /* MADV_DONTNEED */);
	} else {
		do_munmap(addr, old_len);
	}
	return (i64)p;
}

/*
 * 古い getdents (asm-generic には getdents64 しか無い)。struct linux_dirent は d_name が 1 バイト前で、d_type が
 * 最後のバイトにある。1件の大きさ (d_reclen) は getdents64 と同じなので、getdents64 で読んで1件ずつ並べ替える
 */
static i64 do_getdents(i64 fd, i64 ubuf, u64 count)
{
	if (count > 0x7fffffff)
		return E(EINVAL);
	u64 n = count > (1 << 20) ? (1 << 20) : count;
	u8 *in = malloc(n ? n : 1), *out = malloc(n ? n : 1);
	if (!in || !out) {
		free(in);
		free(out);
		return E(ENOMEM);
	}
	i64 r = L3(__lkl__NR_getdents64, fd, in, n);
	for (i64 pos = 0; r > 0 && pos < r;) {
		u16 reclen;
		memcpy(&reclen, in + pos + 16, 2);
		u8 type = in[pos + 18];
		u8 *o = out + pos;
		memcpy(o, in + pos, 18);                 /* d_ino、d_off、d_reclen */
		memset(o + 18, 0, reclen - 18);
		strcpy((char *)o + 18, (char *)in + pos + 19); /* d_name */
		o[reclen - 1] = type;
		pos += reclen;
	}
	if (r > 0 && put_bytes(ubuf, out, r) < 0)
		r = E(EFAULT);
	free(in);
	free(out);
	return r;
}

/* --- CPU 時間 ---------------------------------------------------------------- */
/*
 * LKL が数える CPU 時間は syscall の中 (ydkd) の分だけで、Linux のプログラムのコードの時間は入らない
 * (gVisor の getrusage_test、bash の time)。自分とスレッドの分は Windows の値 (GetProcessTimes /
 * GetThreadTimes。ユーザーとカーネル) にし、ru_maxrss は作業セットの最大にする。子の分 (RUSAGE_CHILDREN、
 * tms_cutime) は ydkd が回収のときに足す (server.c)
 */
static u64 ft100(FILETIME f)
{
	return ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

static void tv_from100(u8 *tv, u64 t)
{
	i64 v[2] = {(i64)(t / 10000000), (i64)(t % 10000000 / 10)};
	memcpy(tv, v, 16);
}

/*
 * 終わるタスクの CPU 時間を LKL に知らせる (host_task_cputime。パッチ 0012)。親の wait4 の rusage、
 * getrusage(RUSAGE_CHILDREN)、times の cutime に入る。スレッドの終わりはそのスレッドの分、プロセスの終わりは
 * 全体からスレッドで知らせ済みの分を引いた残り
 */
static volatile LONG64 cpu_reported[2]; /* 知らせ済みのユーザー、カーネル (100ns) */
static i64 cpu_pid;                     /* cpu_reported のプロセス (fork の子は受け継いだ値を捨てる) */

/*
 * getpid (このプロセスの pid 名前空間での tgid)。プロセスが続く間は変わらない (unshare / setns で pid 名前空間を
 * 変えても、変わるのは子の pid) ので、最初に LKL に聞いて覚える。fork の子は sys_after_fork で忘れる (execve は新しい
 * ydkproc)。前はスレッドが終わるたびに CPU 時間を知らせる前にも聞いていた
 */
static volatile i64 pid_cache;

i64 sys_getpid(void)
{
	/* 親のプロセスの中で動かしている vfork の子は別のプロセス (1 スレッドなので pid は tid) */
	if (lkr_cur && lkr_cur->vfork)
		return lkr_cur->tid;
	i64 p = pid_cache;
	if (!p) {
		p = L1(__lkl__NR_getpid, 0);
		if (p > 0)
			pid_cache = p;
	}
	return p;
}

/*
 * process_vm_readv / process_vm_writev。LKL (MMU なし) には無いので、自分のプロセス (pid がこのプロセスの tgid か自分の
 * tid) だけを ydkproc で行う。Android の ART は暗黙の null チェックの SIGSEGV のハンドラで、ArtMethod を読むのに
 * SafeCopy (process_vm_readv(getpid(), ...)) を使い、読めないと生成コードではないとみなして debuggerd に渡していた
 * (system_server が NullPointerException ではなく SIGSEGV で落ちた)。読み書きできない所で止め、それまでの長さを返す
 * (1 バイトも無ければ EFAULT)。ほかのプロセス (debuggerd の crash_dump が落ちたプロセスを読むなど) は ENOSYS のまま。
 * 親の中で動かしている CLONE_VM / vfork の子と、その親どうしは同じメモリなので、自分と同じに扱う
 */
struct uiovec {
	u64 base, len;
};

/*
 * [a, a+n) を uc_copy で触ってよいか。Windows のスタックの見張りのページ (PAGE_GUARD) と、このスレッドの Windows の
 * スタックのまだコミットしていない所は、触ると見張りが外れたりスタックが伸びたり、底では STATUS_STACK_OVERFLOW で
 * ydkproc ごと終わる。Linux なら [stack] の伸びていない所は写像の外なので EFAULT。bionic の debuggerd の代わりの
 * ハンドラ (プロセスの中で unwindstack がほかのスレッドのスタックまで process_vm_readv で読む) が当たった
 */
static int pvm_touchable(u64 a, u64 n)
{
	ULONG_PTR lo, hi;
	GetCurrentThreadStackLimits(&lo, &hi);
	for (u64 p = a & ~0xfffull; p < a + n;) {
		MEMORY_BASIC_INFORMATION mbi;
		if (!VirtualQuery((void *)p, &mbi, sizeof mbi))
			return 0;
		if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD))
			return 0;
		if (mbi.State == MEM_RESERVE && p >= lo && p < hi)
			return 0;
		u64 next = (u64)mbi.BaseAddress + mbi.RegionSize;
		if (next <= p)
			return 0;
		p = next;
	}
	return 1;
}

static i64 do_process_vm(int write, i64 pid, u64 liov, u64 nl, u64 riov, u64 nr, u64 flags)
{
	if (flags)
		return E(EINVAL);
	if (nl > 1024 || nr > 1024)
		return E(EINVAL);
	/* 同じ Windows のプロセスの中のもの (自分、親の中で動かしている CLONE_VM / vfork の子、自分がその子なら親) は
	 * メモリが同じなので、自分と同じくコピーする (stress-ng の vm-rw は CLONE_VM の子と親で読み書きし合う) */
	if ((int)pid != sys_getpid() && (int)pid != lkr_cur->tid && !(pid_cache && (int)pid == (int)pid_cache) &&
	    !thread_vkid_pid((long)pid))
		return E(ENOSYS);
	if (!nl || !nr)
		return 0;
	struct uiovec *l = malloc((nl + nr) * sizeof *l), *r = l + nl;
	if (!l)
		return E(ENOMEM);
	if (uc_copy(l, (void *)liov, nl * sizeof *l) < 0 || uc_copy(r, (void *)riov, nr * sizeof *r) < 0) {
		free(l);
		return E(EFAULT);
	}
	i64 done = 0;
	u64 i = 0, j = 0, lo = 0, ro = 0;
	while (i < nl && j < nr) {
		u64 n = l[i].len - lo < r[j].len - ro ? l[i].len - lo : r[j].len - ro;
		if (n) {
			void *lp = (void *)(l[i].base + lo), *rp = (void *)(r[j].base + ro);
			if (!pvm_touchable((u64)lp, n) || !pvm_touchable((u64)rp, n))
				break;
			if ((write ? uc_copy(rp, lp, n) : uc_copy(lp, rp, n)) < 0)
				break;
			done += (i64)n;
		}
		lo += n;
		ro += n;
		if (lo == l[i].len)
			i++, lo = 0;
		if (j < nr && ro == r[j].len)
			j++, ro = 0;
	}
	free(l);
	return done ? done : (i < nl && j < nr ? E(EFAULT) : 0);
}

void sys_thread_exit_cputime(u64 *ut, u64 *st)
{
	*ut = *st = 0;
	i64 me = sys_getpid();
	if (me != cpu_pid) {
		cpu_reported[0] = cpu_reported[1] = 0;
		cpu_pid = me;
	}
	if (!thread_times(lkr_cur, GetCurrentThread(), st, ut))
		return;
	InterlockedAdd64(&cpu_reported[0], (LONG64)*ut);
	InterlockedAdd64(&cpu_reported[1], (LONG64)*st);
}

void sys_report_cputime(int whole)
{
	FILETIME c, e, k, u;
	u64 ut, st;
	if (lkr_cur && lkr_cur->vfork) {
		/* 親の中で動かしている vfork の子: 自分のスレッドの分だけを子のタスクに知らせる (プロセスの CPU 時間は親のもの。
		 * 親の知らせ済みの値も変えない) */
		if (!thread_times(lkr_cur, GetCurrentThread(), &st, &ut))
			return;
		L3(__lkl__NR_host_task_cputime, ut * 100, st * 100, 0);
		return;
	}
	i64 me = sys_getpid();
	if (me != cpu_pid) {
		cpu_reported[0] = cpu_reported[1] = 0;
		cpu_pid = me;
	}
	if (whole == 1) {
		if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
			return;
		ut = ft100(u), st = ft100(k);
		u64 ru = (u64)cpu_reported[0], rs = (u64)cpu_reported[1];
		ut = ut > ru ? ut - ru : 0;
		st = st > rs ? st - rs : 0;
	} else {
		if (!thread_times(lkr_cur, GetCurrentThread(), &st, &ut))
			return;
		if (whole == 0) { /* スレッドの終わり (2 は動いている途中の知らせで、数えない) */
			InterlockedAdd64(&cpu_reported[0], (LONG64)ut);
			InterlockedAdd64(&cpu_reported[1], (LONG64)st);
		}
	}
	/* 最大の常駐量 (KB)。親の ru_maxrss (wait4、getrusage(RUSAGE_CHILDREN)) に入る */
	PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
	u64 maxrss = K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc) ? pmc.PeakWorkingSetSize / 1024 : 0;
	L3(__lkl__NR_host_task_cputime, ut * 100, st * 100, maxrss);
}

/*
 * clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID)。プロセスの CPU 時間は ydkproc (Windows) の側で進み、LKL のタスクの
 * 時計は進まないので、LKL に渡すと終わらない。Windows のプロセスの CPU 時間を見ながら、LKL の CLOCK_MONOTONIC で
 * 10ms ずつ眠る (シグナルで中断できる)。CPU 時間は clock_gettime と同じ源 (proc_cpu_ns)
 */
static u64 proc_cpu_ns(void);

static i64 do_cpu_nanosleep(i64 flags, i64 ureq, i64 urem)
{
	i64 ts[2];
	if (uc_copy(ts, (void *)ureq, 16) < 0)
		return E(EFAULT);
	if (ts[0] < 0 || (u64)ts[1] >= 1000000000ull)
		return E(EINVAL);
	/* ns にすると u64 を越える長さは、越えない最大にする (あふれると短い待ちになっていた) */
	u64 want = (u64)ts[0] > UINT64_MAX / 1000000000ull - 1 ? UINT64_MAX / 2 : (u64)ts[0] * 1000000000ull + (u64)ts[1],
	    now;
#define PROC_CPU_NS() proc_cpu_ns() /* clock_gettime(CLOCK_PROCESS_CPUTIME_ID) と同じ源 */
	u64 target = (flags & 1 /* TIMER_ABSTIME */) ? want : PROC_CPU_NS() + want;
	while ((now = PROC_CPU_NS()) < target) {
		u64 left = target - now;
		i64 slp[2] = {0, (i64)(left < 10000000 ? left : 10000000)};
		i64 r = L4(__lkl__NR_clock_nanosleep, 1 /* CLOCK_MONOTONIC */, 0, slp, 0);
		if (r < 0) {
			if (!(flags & 1) && urem) {
				now = PROC_CPU_NS();
				left = now < target ? target - now : 0;
				i64 rem[2] = {(i64)(left / 1000000000ull), (i64)(left % 1000000000ull)};
				put_bytes(urem, rem, 16);
			}
			return r;
		}
	}
#undef PROC_CPU_NS
	return 0;
}

static i64 do_getrusage(i64 who, i64 uru)
{
	u8 ru[144];
	i64 r = L2(__lkl__NR_getrusage, who, ru);
	if (r < 0)
		return r;
	FILETIME c, e, k, u;
	if (who == 0 /* RUSAGE_SELF */ && GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
		tv_from100(ru, ft100(u));
		tv_from100(ru + 16, ft100(k));
	} else if (who == 1 /* RUSAGE_THREAD */) {
		u64 tk, tu;
		if (thread_times(lkr_cur, GetCurrentThread(), &tk, &tu)) {
			tv_from100(ru, tu);
			tv_from100(ru + 16, tk);
		}
	}
	if (who == 0 || who == 1) {
		PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
		if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) {
			i64 kb = (i64)(pmc.PeakWorkingSetSize >> 10);
			memcpy(ru + 32, &kb, 8); /* ru_maxrss (KB) */
		}
	}
	return put_bytes(uru, ru, sizeof ru) < 0 ? E(EFAULT) : 0;
}

static i64 do_times(i64 utms)
{
	i64 t[4] = {0};
	i64 r = L1(__lkl__NR_times, t);
	if (r < 0)
		return r;
	FILETIME c, e, k, u;
	if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
		t[0] = (i64)(ft100(u) / 100000); /* USER_HZ (100) の刻み */
		t[1] = (i64)(ft100(k) / 100000);
	}
	if (utms && put_bytes(utms, t, sizeof t) < 0)
		return E(EFAULT);
	return r;
}

/* --- ITIMER_VIRTUAL / ITIMER_PROF ------------------------------------------------- */
/*
 * CPU 時間で動くタイマー。LKL は Linux のコードの CPU 時間を知らないので鳴らない (Python の test_signal、
 * プロファイラ)。ydkproc の中で Windows のプロセスの CPU 時間 (VIRTUAL はユーザー、PROF はユーザー + カーネル)
 * を 5ms ごとに見て、期限を過ぎたら SIGVTALRM / SIGPROF をプロセスに送る (thread_post_local。CPU を使った
 * スレッドが受ける)。fork の子には引き継がない (Linux と同じ)。execve の後には残らない (Linux では残る。
 * 新しい ydkproc になるため)。ITIMER_REAL は LKL のまま
 */
static struct {
	u64 interval, next; /* 100ns。next はその CPU 時間に達したら鳴らす (0 なら止まっている) */
} cpu_timer[3];
static SRWLOCK cpu_timer_lock = SRWLOCK_INIT;
static HANDLE cpu_timer_thread;
/*
 * RLIMIT_CPU。LKL はプロセスの CPU 時間を知らないので、ここで見る (100ns。~0 なら無制限): ソフトの上限を越えたら
 * SIGXCPU、その後 1 秒ごとにまた SIGXCPU、ハードの上限で SIGKILL (Linux の check_process_timers と同じ)。
 * 上限は LKL の rlimit (fork で引き継ぐ) を、起動したとき (sys_rlimit_cpu_refresh) と変えたときに読む
 */
static u64 rlim_cpu_xcpu = ~0ull, rlim_cpu_kill = ~0ull;
static DWORD WINAPI cpu_timer_main(void *arg);
/*
 * CPU 時間の時計の POSIX タイマー (timer_create(CLOCK_PROCESS_CPUTIME_ID / CLOCK_THREAD_CPUTIME_ID))。LKL に渡すと
 * 時計が進まないので鳴らない。Go の CPU プロファイラはスレッドごとに CLOCK_THREAD_CPUTIME_ID のタイマーを作り、
 * そのスレッドでは setitimer の SIGPROF を捨てるので、サンプルが 1 つも取れなかった (runtime の TestCgoPprof)。
 * ここで ITIMER_PROF と同じくタイマーのスレッドが見て、SI_TIMER の siginfo を付けて送る。番号は LKL のタイマーと
 * 重ならないよう CPUTMR_BASE から。fork の子には引き継がない (Linux と同じ)
 */
#define CPUTMR_BASE 0x40000000
#define CPUTMR_MAX 1024 /* Go はスレッド (M) ごとに1つ作る。M は syscall で止まるたびに増える */
static struct cputmr {
	int used;
	long clock_tid;     /* スレッドの時計ならそのスレッド、プロセスの時計なら 0 */
	int notify;         /* SIGEV_SIGNAL 0、SIGEV_NONE 1、SIGEV_THREAD_ID 4 */
	int signo;
	long target_tid;    /* SIGEV_THREAD_ID の送り先 */
	u64 value;          /* sigev_value */
	u64 interval, next; /* 100ns。next はその CPU 時間に達したら鳴らす (0 なら止まっている) */
	int overrun;        /* 前に送ったときに数えた、送れなかった回数 (timer_getoverrun) */
} cputmr[CPUTMR_MAX];

/*
 * タイマーのスレッドは優先度を上げる。Linux のスレッドが全部のコアで回っていると、ふつうの優先度では 5ms ごとに
 * 起きられず (Windows は飢えたスレッドを数秒に1回しか動かさない)、Go の CPU プロファイルのサンプルが長く回すほど
 * 減っていた (25 秒で 1%。runtime/pprof の試験が終わらない)。Linux ではタイマーの割り込みで送るのと同じ扱い
 */
static HANDLE cpu_timer_create(void)
{
	HANDLE h = CreateThread(NULL, 64 << 10, cpu_timer_main, NULL, 0, NULL);
	if (h)
		SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL);
	return h;
}

static void cpu_timer_start(void)
{
	if (!cpu_timer_thread)
		cpu_timer_thread = cpu_timer_create();
}

void sys_rlimit_cpu_refresh(void)
{
	u64 rl[2];
	if (L4(__lkl__NR_prlimit64, 0, 0 /* RLIMIT_CPU */, 0, rl) < 0)
		return;
	AcquireSRWLockExclusive(&cpu_timer_lock);
	rlim_cpu_xcpu = rl[0] >= ~0ull / 10000000 ? ~0ull : rl[0] * 10000000;
	rlim_cpu_kill = rl[1] >= ~0ull / 10000000 ? ~0ull : rl[1] * 10000000;
	if (rlim_cpu_xcpu != ~0ull || rlim_cpu_kill != ~0ull)
		cpu_timer_start();
	ReleaseSRWLockExclusive(&cpu_timer_lock);
}

void sys_after_fork(void)
{
	pid_cache = 0; /* 子は別の pid */
	/* タイマーのスレッドは子に無い。ロックは、そのスレッドが持っていたときの形のまま複製されている。
	 * RLIMIT_CPU は引き継ぐ (子の CPU 時間は 0 から) */
	InitializeSRWLock(&cpu_timer_lock);
	/* 遅延コミットの表のロックは、fork を呼んだスレッドが持ったまま複製された (mem_fork_lock)。
	 * 親のスレッドの持ち主の情報が残っているので作り直す */
	InitializeCriticalSectionAndSpinCount(&lazy_cs, 1000);
	kvm_after_fork(); /* KVM の fd の表のロック (kvm.c) */
	memset(cpu_timer, 0, sizeof cpu_timer);
	memset(cputmr, 0, sizeof cputmr);
	cpu_timer_thread = NULL;
	/* vmsplice で入れたものの表は引き継がない (子のメモリは親の書き換えを映さない)。写しは解放しない (ほかのスレッドが
	 * ヒープのロックを持ったまま複製されたかもしれない。合わせて VMS_MAX 個、64KB ずつまで) */
	InitializeSRWLock(&vms_lock);
	vms_n = 0;
	binder_after_fork(); /* binder の写像は引き継がない (Linux の VM_DONTCOPY) */
	if (rlim_cpu_xcpu != ~0ull || rlim_cpu_kill != ~0ull)
		cpu_timer_start();
}

static u64 cpu_now(int which)
{
	FILETIME c, e, k, u;
	if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
		return 0;
	return which == 1 ? ft100(u) : ft100(u) + ft100(k);
}

/* CLOCK_PROCESS_CPUTIME_ID (vdso.c の cpu_ns) と同じ源のプロセスの CPU 時間 (ns)。TSC の速さが分からなければ
 * Windows の時間 */
static u64 proc_cpu_ns(void)
{
	ULONG64 cyc = 0;
	u64 ns;
	if (QueryProcessCycleTime(GetCurrentProcess(), &cyc) && cpu_cyc_ns(cyc, &ns))
		return ns;
	return cpu_now(2) * 100;
}

/* POSIX の CPU 時間のタイマーの時計 (100ns。clock_gettime の時計と同じ源)。スレッドが無くなっていれば ~0 */
static u64 cputmr_now(const struct cputmr *m)
{
	return m->clock_tid ? thread_cpu_time(m->clock_tid) : proc_cpu_ns() / 100;
}

static DWORD WINAPI cpu_timer_main(void *arg)
{
	(void)arg;
	for (;;) {
		Sleep(5);
		int fire[3] = {0}, xcpu = 0, kill = 0;
		AcquireSRWLockExclusive(&cpu_timer_lock);
		if (rlim_cpu_xcpu != ~0ull || rlim_cpu_kill != ~0ull) {
			/* Windows の CPU 時間は 15.6ms 刻みで、/proc や clock_gettime は 10ms 刻みに切り捨てて見せるので、
			 * 上限ちょうどで止めると上限に届かずに見える。20ms 越えてから送る */
			u64 now = cpu_now(2);
			now = now > 200000 ? now - 200000 : 0;
			if (now >= rlim_cpu_kill) {
				kill = 1;
			} else if (now >= rlim_cpu_xcpu) {
				xcpu = 1;
				rlim_cpu_xcpu = now - now % 10000000 + 10000000; /* 次は 1 秒後 */
			}
		}
		for (int w = 1; w <= 2; w++) {
			if (!cpu_timer[w].next)
				continue;
			u64 now = cpu_now(w);
			if (now < cpu_timer[w].next)
				continue;
			fire[w] = 1;
			if (cpu_timer[w].interval) {
				while (cpu_timer[w].next <= now)
					cpu_timer[w].next += cpu_timer[w].interval;
			} else {
				cpu_timer[w].next = 0;
			}
		}
		/* POSIX の CPU 時間のタイマー。送るのはロックを放してから */
		/* 140KB ほどになるのでスタック (64KB) に置かない。タイマーのスレッドはプロセスに1つ */
		static struct { long tid; int s; u8 info[128]; } post[CPUTMR_MAX];
		int npost = 0;
		for (int i = 0; i < CPUTMR_MAX; i++) {
			struct cputmr *m = &cputmr[i];
			if (!m->used || !m->next)
				continue;
			u64 now = cputmr_now(m);
			if (now == ~0ull || now < m->next)
				continue;
			u64 missed = m->interval ? (now - m->next) / m->interval : 0;
			m->overrun = missed > 0x7fffffff ? 0x7fffffff : (int)missed;
			m->next = m->interval ? m->next + (missed + 1) * m->interval : 0;
			if (m->notify == 1 /* SIGEV_NONE */)
				continue;
			post[npost].tid = m->notify == 4 ? m->target_tid : 0;
			post[npost].s = m->signo;
			u8 *p = post[npost].info;
			memset(p, 0, 128);
			*(int32_t *)(p + 0) = m->signo;
			*(int32_t *)(p + 8) = -2; /* SI_TIMER */
			*(int32_t *)(p + 16) = CPUTMR_BASE + i; /* si_timerid */
			*(int32_t *)(p + 20) = m->overrun;
			*(u64 *)(p + 24) = m->value;
			npost++;
		}
		ReleaseSRWLockExclusive(&cpu_timer_lock);
		for (int i = 0; i < npost; i++)
			thread_post_info(post[i].tid, post[i].s, post[i].info);
		if (fire[1])
			thread_post_local(26, 1); /* SIGVTALRM */
		if (fire[2])
			thread_post_local(27, 2); /* SIGPROF */
		if (xcpu)
			thread_post_local(24, 2); /* SIGXCPU */
		if (kill)
			thread_post_local(9, 2); /* SIGKILL */
	}
	return 0;
}

/* itimerval (interval、value の timeval) と 100ns */
static u64 tv_to100(const i64 *tv)
{
	return (u64)tv[0] * 10000000 + (u64)tv[1] * 10;
}

static void cpu_timer_get(int which, i64 *out)
{
	u64 now = cpu_now(which);
	u64 left = cpu_timer[which].next > now ? cpu_timer[which].next - now : (cpu_timer[which].next ? 1 : 0);
	u64 iv = cpu_timer[which].interval;
	out[0] = (i64)(iv / 10000000), out[1] = (i64)(iv % 10000000 / 10);
	out[2] = (i64)(left / 10000000), out[3] = (i64)((left % 10000000 + 9) / 10);
	if (left && !out[2] && !out[3])
		out[3] = 1;
}

static i64 do_itimer(int set, i64 which, i64 unew, i64 uold)
{
	if (which == 0) /* ITIMER_REAL は LKL */
		return set ? L3(__lkl__NR_setitimer, which, unew, uold) : L2(__lkl__NR_getitimer, which, unew);
	if (which != 1 && which != 2)
		return E(EINVAL);
	AcquireSRWLockExclusive(&cpu_timer_lock);
	i64 old[4], nv[4] = {0};
	cpu_timer_get((int)which, old);
	i64 r = 0;
	if (set && unew) {
		if (uc_copy(nv, (void *)unew, sizeof nv) < 0) {
			r = E(EFAULT);
		} else if (nv[0] < 0 || nv[1] < 0 || nv[1] >= 1000000 || nv[2] < 0 || nv[3] < 0 || nv[3] >= 1000000) {
			r = E(EINVAL);
		} else {
			u64 v = tv_to100(nv + 2);
			cpu_timer[which].interval = tv_to100(nv);
			cpu_timer[which].next = v ? cpu_now((int)which) + v : 0;
			if (v && !cpu_timer_thread)
				cpu_timer_thread = cpu_timer_create();
		}
	}
	ReleaseSRWLockExclusive(&cpu_timer_lock);
	if (r < 0)
		return r;
	i64 dst = set ? uold : unew;
	if (dst && put_bytes(dst, old, sizeof old) < 0)
		return E(EFAULT);
	return 0;
}

/* clockid が CPU 時間の時計 (このプロセスかそのスレッドのもの) なら、時計のスレッド (プロセスなら 0) を *tid に入れる */
static int cpu_clock(i64 clk64, long *tid)
{
	/* clockid_t は int。glibc の timer_create は CLOCK_THREAD_CPUTIME_ID を -2 (MAKE_THREAD_CPUCLOCK(0, SCHED)) にして
	 * 32 ビットのレジスタで渡すので、上位は 0 のまま来る (64 ビットで比べると負にならず、LKL に渡っていた) */
	i64 clk = (int32_t)clk64;
	if (clk == 2) { /* CLOCK_PROCESS_CPUTIME_ID */
		*tid = 0;
		return 1;
	}
	if (clk == 3) { /* CLOCK_THREAD_CPUTIME_ID: 呼んだスレッド */
		*tid = lkr_cur->tid;
		return 1;
	}
	/* pthread_getcpuclockid などの時計: (~pid << 3) | 種類、スレッドなら | 4。種類 3 は CLOCKFD */
	if (clk < 0 && (clk & 3) != 3) {
		long pid = (long)~(clk >> 3);
		if (clk & 4) {
			long t = pid ? pid : lkr_cur->tid;
			if (t != lkr_cur->tid && !thread_find(t))
				return 0;
			*tid = t;
			return 1;
		}
		if (pid == 0) {
			*tid = 0;
			return 1;
		}
	}
	return 0;
}

static struct cputmr *cputmr_find(i64 id)
{
	if (id < CPUTMR_BASE || id >= CPUTMR_BASE + CPUTMR_MAX)
		return NULL;
	struct cputmr *m = &cputmr[id - CPUTMR_BASE];
	return m->used ? m : NULL;
}

/* timespec (秒、ナノ秒) と 100ns。ナノ秒は切り上げる (早く鳴らさない) */
static u64 ts_to100(const i64 *ts)
{
	if ((u64)ts[0] >= ~0ull / 20000000)
		return ~0ull / 2;
	return (u64)ts[0] * 10000000 + ((u64)ts[1] + 99) / 100;
}

static void ts_from100(u64 v, i64 *ts)
{
	ts[0] = (i64)(v / 10000000);
	ts[1] = (i64)(v % 10000000 * 100);
}

/* itimerspec (interval、value)。value は残り (止まっていれば 0) */
static void cputmr_spec(const struct cputmr *m, i64 *out)
{
	u64 now = cputmr_now(m), left = 0;
	if (m->next && now != ~0ull)
		left = m->next > now ? m->next - now : 1;
	ts_from100(m->interval, out);
	ts_from100(left, out + 2);
}

static i64 do_timer_create(i64 clk, i64 sevp, i64 idp)
{
	long ctid;
	if (!cpu_clock(clk, &ctid))
		return L3(__lkl__NR_timer_create, clk, sevp, idp);
	int notify = 0, signo = 14 /* SIGALRM */;
	long target = 0;
	u64 value = 0;
	if (sevp) {
		u8 ev[64];
		if (uc_copy(ev, (void *)sevp, sizeof ev) < 0)
			return E(EFAULT);
		value = *(u64 *)ev;
		signo = *(int32_t *)(ev + 8);
		notify = *(int32_t *)(ev + 12);
		target = *(int32_t *)(ev + 16);
		if (notify != 0 && notify != 1 && notify != 4)
			return E(EINVAL);
		if (notify != 1 && (signo < 1 || signo > 64))
			return E(EINVAL);
		if (notify == 4 && target != lkr_cur->tid && !thread_find(target))
			return E(EINVAL);
	}
	AcquireSRWLockExclusive(&cpu_timer_lock);
	int i = 0;
	while (i < CPUTMR_MAX && cputmr[i].used)
		i++;
	if (i < CPUTMR_MAX) {
		struct cputmr *m = &cputmr[i];
		memset(m, 0, sizeof *m);
		m->used = 1;
		m->clock_tid = ctid;
		m->notify = notify;
		m->signo = signo;
		m->target_tid = target;
		m->value = sevp ? value : (u64)(CPUTMR_BASE + i); /* sigevent が無ければ sigev_value はタイマーの番号 */
	}
	ReleaseSRWLockExclusive(&cpu_timer_lock);
	if (i == CPUTMR_MAX) {
		static int warned;
		if (!warned++)
			lkr_log("CPU 時間のタイマーが足りません (%d 個)", CPUTMR_MAX);
		return E(EAGAIN);
	}
	int32_t id = CPUTMR_BASE + i;
	if (put_bytes(idp, &id, 4) < 0) {
		AcquireSRWLockExclusive(&cpu_timer_lock);
		cputmr[i].used = 0;
		ReleaseSRWLockExclusive(&cpu_timer_lock);
		return E(EFAULT);
	}
	return 0;
}

static i64 do_timer_settime(i64 id, i64 flags, i64 unew, i64 uold)
{
	if (id < CPUTMR_BASE)
		return L4(__lkl__NR_timer_settime, id, flags, unew, uold);
	i64 nv[4], old[4];
	if (!unew || uc_copy(nv, (void *)unew, sizeof nv) < 0)
		return E(EFAULT);
	if (nv[0] < 0 || nv[1] < 0 || nv[1] >= 1000000000 || nv[2] < 0 || nv[3] < 0 || nv[3] >= 1000000000)
		return E(EINVAL);
	AcquireSRWLockExclusive(&cpu_timer_lock);
	struct cputmr *m = cputmr_find(id);
	if (m) {
		cputmr_spec(m, old);
		u64 v = ts_to100(nv + 2);
		m->interval = ts_to100(nv);
		m->overrun = 0;
		if (!v) {
			m->next = 0;
		} else if (flags & 1 /* TIMER_ABSTIME */) {
			m->next = v; /* 過ぎていれば次に見たときに鳴る */
		} else {
			u64 now = cputmr_now(m);
			m->next = (now == ~0ull ? 0 : now) + v;
		}
		if (m->next && !cpu_timer_thread)
			cpu_timer_thread = cpu_timer_create();
	}
	ReleaseSRWLockExclusive(&cpu_timer_lock);
	if (!m)
		return E(EINVAL);
	if (uold && put_bytes(uold, old, sizeof old) < 0)
		return E(EFAULT);
	return 0;
}

static i64 do_timer_gettime(i64 id, i64 ucur)
{
	if (id < CPUTMR_BASE)
		return L2(__lkl__NR_timer_gettime, id, ucur);
	i64 cur[4];
	AcquireSRWLockShared(&cpu_timer_lock);
	struct cputmr *m = cputmr_find(id);
	if (m)
		cputmr_spec(m, cur);
	ReleaseSRWLockShared(&cpu_timer_lock);
	if (!m)
		return E(EINVAL);
	return put_bytes(ucur, cur, sizeof cur) < 0 ? E(EFAULT) : 0;
}

static i64 do_timer_getoverrun(i64 id)
{
	if (id < CPUTMR_BASE)
		return L1(__lkl__NR_timer_getoverrun, id);
	AcquireSRWLockShared(&cpu_timer_lock);
	struct cputmr *m = cputmr_find(id);
	i64 r = m ? m->overrun : E(EINVAL);
	ReleaseSRWLockShared(&cpu_timer_lock);
	return r;
}

static i64 do_timer_delete(i64 id)
{
	if (id < CPUTMR_BASE)
		return L1(__lkl__NR_timer_delete, id);
	AcquireSRWLockExclusive(&cpu_timer_lock);
	struct cputmr *m = cputmr_find(id);
	if (m)
		m->used = 0;
	ReleaseSRWLockExclusive(&cpu_timer_lock);
	return m ? 0 : E(EINVAL);
}

/* --- スケジューラ --------------------------------------------------------------- */
/*
 * LKL に無いスケジューラの syscall (sched_setscheduler、sched_getparam、sched_setattr など)。Linux のスレッドは
 * Windows のスレッドとして動き、LKL のスケジューラは関わらないので、SCHED_OTHER / BATCH / IDLE (優先度 0) を
 * 受け付けて覚えておく (このプロセスから設定したものだけ。nice は setpriority)。実時間の方針 (SCHED_FIFO / RR) も、
 * Linux と同じ権限 (CAP_SYS_NICE か RLIMIT_RTPRIO の範囲) なら受け付けて方針と優先度を覚える (WSL2 の root は
 * 設定できる。stress-ng の prio-inv)。Windows のスレッドの優先度は変えない (実時間で回り続けるスレッドが Windows
 * ごと止めないように。ほかのスレッドより先に動く保証は無い)。覚えた方針は execve の後には残らない (新しい ydkproc に
 * なるため。Linux では残る)。タスクの有無は LKL の sched_getscheduler で確かめる。
 * SCHED_DEADLINE (sched_setattr だけ) も同じく、CAP_SYS_NICE があり、値が Linux の __checkparam_dl の確かめを通れば
 * 受け付けて runtime、deadline、period を覚える (帯域の受け入れの確かめはしない。Linux は CPU の 95% を越えると EBUSY)
 */
static struct {
	long pid;
	int policy, prio;
	u64 dl[3]; /* SCHED_DEADLINE の runtime、deadline、period (ns) */
} sched_tab[32];

static int sched_find(long pid)
{
	for (int i = 0; i < 32; i++)
		if (sched_tab[i].pid == pid)
			return i;
	return -1;
}

static int sched_policy_of(long pid, int lkl_policy)
{
	int i = sched_find(pid);
	return i < 0 ? lkl_policy : sched_tab[i].policy;
}

static int sched_prio_of(long pid)
{
	int i = sched_find(pid);
	return i < 0 ? 0 : sched_tab[i].prio;
}

static void sched_remember(long pid, int policy, int prio, const u64 *dl)
{
	int k = -1;
	for (int i = 0; i < 32 && k < 0; i++)
		if (sched_tab[i].pid == pid || !sched_tab[i].pid)
			k = i;
	if (k < 0)
		k = (int)(pid % 32);
	sched_tab[k].pid = pid;
	sched_tab[k].policy = policy;
	sched_tab[k].prio = prio;
	for (int j = 0; j < 3; j++)
		sched_tab[k].dl[j] = dl ? dl[j] : 0;
}

#define SCHED_ATTR_SIZE 56

static i64 do_sched(u64 nr, i64 pid, i64 b, i64 d3, i64 d4)
{
	if (pid < 0)
		return E(EINVAL);
	if ((nr == X_sched_getparam || nr == X_sched_setparam) && !b)
		return E(EINVAL);
	if (nr == X_sched_setscheduler && !d3)
		return E(EINVAL);
	if (nr == X_sched_setattr && !b)
		return E(EINVAL);
	i64 r = L1(__lkl__NR_sched_getscheduler, pid);
	if (r < 0)
		return r;
	long key = pid ? (long)pid : (long)sys_getpid();
	int cur = sched_policy_of(key, (int)r);
	switch (nr) {
	case X_sched_getscheduler:
		return cur;
	case X_sched_getparam: {
		int prio = sched_prio_of(key);
		return put_bytes(b, &prio, 4) < 0 ? E(EFAULT) : 0;
	}
	case X_sched_getattr: {
		if (!b || d3 < 48 || d3 > 4096 || d4)
			return E(EINVAL);
		u8 at[SCHED_ATTR_SIZE] = {0};
		u32 size = (u64)d3 < sizeof at ? (u32)d3 : (u32)sizeof at, pol = (u32)cur, rtprio = (u32)sched_prio_of(key);
		int nice = 0;
		i64 pr = L2(__lkl__NR_getpriority, 0 /* PRIO_PROCESS */, pid);
		if (pr >= 0)
			nice = 20 - (int)pr;
		memcpy(at, &size, 4);
		memcpy(at + 4, &pol, 4);
		memcpy(at + 16, &nice, 4);
		memcpy(at + 20, &rtprio, 4); /* sched_priority */
		int k = sched_find(key);
		if (cur == 6 /* SCHED_DEADLINE */ && k >= 0)
			memcpy(at + 24, sched_tab[k].dl, 24); /* sched_runtime、sched_deadline、sched_period */
		return put_bytes(b, at, size) < 0 ? E(EFAULT) : 0;
	}
	}
	int policy = cur, prio = 0, nice = 0, set_nice = 0;
	u64 dl[3] = {0, 0, 0};
	if (nr == X_sched_setattr) {
		if (d3)
			return E(EINVAL); /* flags は 0 */
		u32 size = 0;
		if (uc_copy(&size, (void *)b, 4) < 0)
			return E(EFAULT);
		if (size == 0)
			size = 48;
		int big = size < 48 || size > 4096;
		for (u32 off = SCHED_ATTR_SIZE; !big && off < size; off++) {
			u8 c;
			if (uc_copy(&c, (u8 *)b + off, 1) < 0)
				return E(EFAULT);
			big = c != 0;
		}
		if (big) { /* Linux は分かる大きさを書き戻して E2BIG */
			u32 want = SCHED_ATTR_SIZE;
			put_bytes(b, &want, 4);
			return E(7);
		}
		u8 at[48];
		u64 fl;
		if (uc_copy(at, (void *)b, 48) < 0)
			return E(EFAULT);
		memcpy(&policy, at + 4, 4);
		memcpy(&fl, at + 8, 8);
		memcpy(&nice, at + 16, 4);
		memcpy(&prio, at + 20, 4);
		memcpy(dl, at + 24, 24);
		if (fl & ~0x7full)
			return E(EINVAL);
		set_nice = 1;
	} else {
		u64 up = nr == X_sched_setscheduler ? (u64)d3 : (u64)b;
		if (uc_copy(&prio, (void *)up, 4) < 0)
			return E(EFAULT);
		if (nr == X_sched_setscheduler)
			policy = (int)b;
	}
	policy &= ~0x40000000; /* SCHED_RESET_ON_FORK */
	switch (policy) {
	case 0: /* SCHED_OTHER */
	case 3: /* SCHED_BATCH */
	case 5: /* SCHED_IDLE */
		if (prio != 0)
			return E(EINVAL);
		/* 権限 (ほかのユーザーのプロセスには CAP_SYS_NICE が要る。LTP の sched_setparam05): LKL に sched_setparam は
		 * 無いので、同じ確かめ (check_same_owner と set_one_prio_perm) をする setpriority を今の nice で呼ぶ
		 * (何も変わらない) */
		r = L2(__lkl__NR_getpriority, 0 /* PRIO_PROCESS */, pid);
		if (r >= 0 && (r = L3(__lkl__NR_setpriority, 0, pid, 20 - r)) == E(EPERM))
			return r;
		if (set_nice && policy != 5) {
			if (nice < -20)
				nice = -20;
			if (nice > 19)
				nice = 19;
			r = L3(__lkl__NR_setpriority, 0, pid, nice);
			if (r < 0)
				return r;
		}
		sched_remember(key, policy, 0, NULL);
		return 0;
	case 1: /* SCHED_FIFO */
	case 2: /* SCHED_RR */ {
		if (prio < 1 || prio > 99)
			return E(EINVAL);
		/* 権限: CAP_SYS_NICE が無ければ RLIMIT_RTPRIO まで (Linux の __sched_setscheduler の user_check) */
		u32 hdr[2] = {0x20080522 /* _LINUX_CAPABILITY_VERSION_3 */, 0}, cap[6];
		if (!(L2(__lkl__NR_capget, hdr, cap) == 0 && (cap[0] & (1u << 23 /* CAP_SYS_NICE */)))) {
			u64 rl[2] = {0, 0};
			if (L4(__lkl__NR_prlimit64, 0, 14 /* RLIMIT_RTPRIO */, 0, rl) < 0 || (u64)prio > rl[0])
				return E(1); /* EPERM */
		}
		/* ほかのユーザーのプロセス (上と同じく setpriority で確かめる) */
		r = L2(__lkl__NR_getpriority, 0 /* PRIO_PROCESS */, pid);
		if (r >= 0 && (r = L3(__lkl__NR_setpriority, 0, pid, 20 - r)) == E(EPERM))
			return r;
		sched_remember(key, policy, prio, NULL);
		return 0;
	}
	case 6: { /* SCHED_DEADLINE: sched_setattr だけ (sched_setscheduler では EINVAL。Linux と同じ) */
		if (nr != X_sched_setattr || prio != 0)
			return E(EINVAL);
		/* Linux の __checkparam_dl: period が 0 なら deadline。deadline は 0 でなく、runtime は 2^10 ns 以上、
		 * runtime <= deadline <= period、どれも 2^63 未満。period は sched_rt の既定の範囲 (100µs〜約 4.2 秒) */
		u64 rt = dl[0], dd = dl[1], per = dl[2] ? dl[2] : dl[1];
		if (!dd || rt < 1024 || rt > dd || dd > per || ((dd | per) >> 63) || per < 100000ull ||
		    per > 4194304000ull)
			return E(EINVAL);
		/* 権限: CAP_SYS_NICE が要る (RLIMIT_RTPRIO では足りない。Linux の user_check) */
		u32 hdr[2] = {0x20080522 /* _LINUX_CAPABILITY_VERSION_3 */, 0}, cap[6];
		if (!(L2(__lkl__NR_capget, hdr, cap) == 0 && (cap[0] & (1u << 23 /* CAP_SYS_NICE */))))
			return E(1); /* EPERM */
		r = L2(__lkl__NR_getpriority, 0 /* PRIO_PROCESS */, pid);
		if (r >= 0 && (r = L3(__lkl__NR_setpriority, 0, pid, 20 - r)) == E(EPERM))
			return r;
		u64 v[3] = {rt, dd, per};
		sched_remember(key, policy, 0, v);
		return 0;
	}
	}
	return E(EINVAL);
}

/* --- CPU の数 ---------------------------------------------------------------- */
/*
 * LKL は CPU 1つで動くが、Linux のスレッドは Windows のスレッドとして全部の CPU で並んで動く。LKL の
 * sched_getaffinity は CPU 1つの集合を返すので、Go の GOMAXPROCS、nproc、make -j などが 1 になっていた。
 * Windows の論理プロセッサの数 (ncpu_count) の集合を見せる。sched_setaffinity で決めた集合はプロセスで1つ
 * 覚えて返す (Windows のスレッドの割り当ては変えない)。LKL にはタスクの有無と権限を確かめるためだけに渡す
 */
#define AFF_WORDS 16 /* 1024 CPU */
static u64 aff_mask[AFF_WORDS];
static int aff_set;

int ncpu_count(void)
{
	static int n;
	if (!n) {
		DWORD c = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
		n = c < 1 ? 1 : c > AFF_WORDS * 64 ? AFF_WORDS * 64 : (int)c;
	}
	return n;
}

static i64 do_getaffinity(i64 pid, u64 len, i64 umask)
{
	int n = ncpu_count();
	u64 bytes = (u64)(n + 63) / 64 * 8;
	u64 one = 1;
	if (len < bytes || (len & 7))
		return E(EINVAL);
	i64 r = L3(__lkl__NR_sched_getaffinity, pid, 8, &one); /* タスクがあるか (ESRCH) */
	if (r < 0)
		return r;
	u64 m[AFF_WORDS] = {0};
	for (int i = 0; i < n; i++)
		m[i / 64] |= 1ull << (i % 64);
	if (aff_set && (pid == 0 || pid == sys_getpid() || pid == lkr_cur->tid))
		for (int i = 0; i < AFF_WORDS; i++)
			m[i] &= aff_mask[i];
	return put_bytes(umask, m, bytes) < 0 ? E(EFAULT) : (i64)bytes;
}

static i64 do_setaffinity(i64 pid, u64 len, i64 umask)
{
	int n = ncpu_count();
	u64 m[AFF_WORDS] = {0}, any = 0;
	u64 take = len < sizeof m ? len : sizeof m;
	if (take && uc_copy(m, (void *)umask, take) < 0)
		return E(EFAULT);
	for (int i = 0; i < AFF_WORDS; i++) {
		if (i * 64 + 64 > n)
			m[i] &= i * 64 >= n ? 0 : (1ull << (n - i * 64)) - 1;
		any |= m[i];
	}
	if (!any)
		return E(EINVAL);
	u64 one = 1;
	i64 r = L3(__lkl__NR_sched_setaffinity, pid, 8, &one); /* タスクの有無と権限 */
	if (r < 0)
		return r;
	if (pid == 0 || pid == sys_getpid() || pid == lkr_cur->tid) {
		memcpy(aff_mask, m, sizeof m);
		aff_set = 1;
		/* 呼んだスレッドなら Windows のスレッドも固定する (taskset、sched_getcpu が集合の中を返す)。
		 * プロセッサグループ 0 (64 個まで) だけ */
		if ((pid == 0 || pid == lkr_cur->tid) && m[0])
			SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m[0]);
	}
	return 0;
}

/* --- プロセス -------------------------------------------------------------- */
#define CLONE_VM 0x100
#define CLONE_VFORK 0x4000
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

/*
 * 速い経路 (CONTEXT が無い) では処理できず、int3 の経路でやり直させる syscall か。rt_sigreturn はレジスタを
 * 全部入れ替え、スレッドの clone と新しいスタックを指定した clone は子のレジスタを CONTEXT から作る。
 * Go の os/exec の vfork (CLONE_VM | CLONE_VFORK、スタック 0) はゴルーチンのスタックの上から呼ばれるので、
 * 速い経路で処理する (int3 だと Windows が例外の記録をそのスタックに積んではみ出す)
 */
int sys_needs_ctx(u64 nr, const i64 *args)
{
	if (nr == 15)
		return 1;
	/* vfork: 子を同じプロセスのスレッドで動かすとき (thread_vfork)、子のレジスタを親の CONTEXT から作る */
	if (nr == 58)
		return 1;
	if (nr == 56)
		return (args[0] & CLONE_THREAD) || args[1] || (args[0] & CLONE_VM);
	if (nr == 435) { /* clone3: 新しいスタック (struct clone_args の stack) があるか、CLONE_VM (vfork など) なら */
		u64 st = 0, fl = 0;
		if (!args[0] || (u64)args[1] < 48)
			return 0;
		if (uc_copy(&fl, (void *)args[0], 8) == 0 && (fl & CLONE_VM))
			return 1;
		return uc_copy(&st, (u8 *)args[0] + 40, 8) == 0 && st;
	}
	return 0;
}

/*
 * clone(flags, newsp, parent_tid, child_tid, tls)。
 * - CLONE_THREAD: スレッド (thread.c)
 * - CLONE_VM なし: fork
 * - CLONE_VM | CLONE_VFORK (posix_spawn、Go の os/exec): 子をこのプロセスの中のスレッドで動かす (thread.c の
 *   thread_vfork)。使えないとき (ほかの flags、トレース中、YDK_NOVFORK) は fork で代用し、子は新しいスタック
 *   (newsp が 0 なら親と同じ番地のスタック。メモリはコピーなので壊さない) で続ける。そのときは親のメモリを共有
 *   しないので、子が execve に失敗したときのエラーは親に伝わらない (子が 127 で終わる)
 * - CLONE_VM だけ (CLONE_VFORK なし): vfork と同じく子をこのプロセスの中のスレッドで動かし、親は待たない。使えない
 *   ときは ENOSYS (fork ではメモリを共有できない)
 * CLONE_PARENT、終了シグナル、CLONE_NEW* (名前空間)、CLONE_FILES、CLONE_FS は ydkd が host_task_clone に渡す
 * (fd の表と root、作業ディレクトリは LKL の中にあるので、プロセスの間でも共有できる。server.c の do_fork)。
 * xflags は clone3 の 32 ビットより上の flags を 32 ビット下げたもの (XF_*)
 */
#define XF_CLEAR_SIGHAND 1ull /* CLONE_CLEAR_SIGHAND >> 32 */
#define XF_INTO_CGROUP 2ull   /* CLONE_INTO_CGROUP >> 32 */
/*
 * fork の子と書き込み時コピーで共有する私有のメモリ (cow)。
 *
 * fork (RtlCloneUserProcess) は、私有のページを子ごとに Windows のコミットに数える (書き込み時コピーで、子が触らなくても)。
 * Waydroid の zygote の子 (アプリ) は zygote の私有のメモリ (約 120MB) をほとんど触らないのに、子 1 つごとに丸ごと数え、
 * 45 個ほどで 5GB 近くになっていた。そこで、fork する前 (2 回目から) に、Linux の私有の写像の割り当てを、ページファイルの
 * 区画の書き込み時コピーのビュー (FILE_MAP_COPY) に置き換える。区画は 1 度だけ数えられ、子は区画を共有する。
 * 書き込み時コピーのビューは、書けるうちは全体を数え、読むだけにすると書いた (コピーした) ページの分だけになるので、
 * 読み書きの所も Windows の保護は読むだけにしておき、書いたときの例外 (cow_fault。VEH) でそのページだけを
 * 書き込み時コピーにする。
 *
 * - 置き換えるのは、Linux が mmap で作った私有の写像 (表 lin) の中に割り当て全体があり、全部がコミット済みで、保護が
 *   読み書きか読むだけにそろっていて、16KB 以上のもの。遅延の範囲、穴、分けた予約、placeholder、スタック、binder、
 *   実行できるものは除く (どれも ydkproc が後で割り当ての一部をコミットし直したり保護を変えたりする)
 * - munmap は全体ならビューを外し、一部なら私有に戻す。mprotect、MAP_FIXED、mremap、madvise (DONTNEED、FREE、
 *   REMOVE) は先に私有に戻す (cow_privatize)。カーネルモードで書く Windows の API に渡す前 (mem_commit_range) は
 *   その範囲を書き込み時コピーにする。D3DKMT を使うプロセス (mem_lazy_off) は全部私有に戻す
 * - 0 のページは区画に写さない (触らないページを常駐させない)
 * - 既定は使わない。ydk.conf の fork-share = true (環境変数 YDK_FORK_SHARE=1。ydkd/serve.c) のときだけ。読むだけに
 *   した所に rsp があると、書いたときの例外の記録を Windows がスタックに積めず、VEH を通らずにプロセスごと終わる。
 *   ydkproc が知っているスタック (スレッドのスタック、sigaltstack) は除き、シグナルのハンドラのスタックは書ける形に
 *   する (mem_cow_stack) が、プログラムが自分で作ったスタック (makecontext / swapcontext のコルーチンなど) は
 *   分からない
 */
struct iv {
	u64 lo, hi;
};
static struct iv *lin;
static int nlin, caplin;
static SRWLOCK lin_lock = SRWLOCK_INIT;

static int lin_index(u64 a)
{
	int l = 0, h = nlin;
	while (l < h) {
		int m = (l + h) / 2;
		if (lin[m].hi <= a)
			l = m + 1;
		else
			h = m;
	}
	return l;
}

static void lin_set(u64 lo, u64 hi, int on)
{
	if (lo >= hi)
		return;
	AcquireSRWLockExclusive(&lin_lock);
	int i = lin_index(lo), j = i;
	while (j < nlin && lin[j].lo < hi)
		j++;
	if (i == j && !on) {
		ReleaseSRWLockExclusive(&lin_lock);
		return;
	}
	if (nlin + 2 > caplin) {
		int nc = caplin ? caplin * 2 : 256;
		void *n = realloc(lin, nc * sizeof *lin);
		if (!n) {
			ReleaseSRWLockExclusive(&lin_lock);
			return;
		}
		lin = n;
		caplin = nc;
	}
	struct iv ins[3];
	int n = 0;
	if (i < j && lin[i].lo < lo)
		ins[n++] = (struct iv){lin[i].lo, lo};
	if (on)
		ins[n++] = (struct iv){lo, hi};
	if (i < j && lin[j - 1].hi > hi)
		ins[n++] = (struct iv){hi, lin[j - 1].hi};
	memmove(&lin[i + n], &lin[j], (nlin - j) * sizeof *lin);
	memcpy(&lin[i], ins, n * sizeof *ins);
	nlin += n - (j - i);
	for (int k = i > 0 ? i - 1 : 0; k + 1 < nlin && k <= i + n;) {
		if (lin[k].hi == lin[k + 1].lo) {
			lin[k].hi = lin[k + 1].hi;
			memmove(&lin[k + 1], &lin[k + 2], (nlin - k - 2) * sizeof *lin);
			nlin--;
		} else {
			k++;
		}
	}
	ReleaseSRWLockExclusive(&lin_lock);
}

static int lin_covers(u64 lo, u64 hi)
{
	AcquireSRWLockShared(&lin_lock);
	int i = lin_index(lo);
	int r = i < nlin && lin[i].lo <= lo && lin[i].hi >= hi;
	ReleaseSRWLockShared(&lin_lock);
	return r;
}

/* 置き換えた割り当て。lprot は Linux の保護 (PAGE_READWRITE か PAGE_READONLY) */
struct cowr {
	u64 lo, hi;
	DWORD lprot;
};
static struct cowr *cows;
static int ncow, capcow;
static SRWLOCK cow_lock = SRWLOCK_INIT;
static int cow_forks;

static int cow_index(u64 a)
{
	int l = 0, h = ncow;
	while (l < h) {
		int m = (l + h) / 2;
		if (cows[m].hi <= a)
			l = m + 1;
		else
			h = m;
	}
	return l;
}

/* a を含む置き換えた割り当ての Linux の保護 (無ければ 0)。/proc/self/maps (procmaps.c) が見る */
DWORD mem_cow_prot(u64 a)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED))
		return 0;
	AcquireSRWLockShared(&cow_lock);
	int i = cow_index(a);
	DWORD r = i < ncow && cows[i].lo <= a ? cows[i].lprot : 0;
	ReleaseSRWLockShared(&cow_lock);
	return r;
}

/* VEH から: 置き換えた読み書きの割り当てへの書き込みなら、そのページを書き込み時コピーにして 1 */
int mem_cow_fault(u64 addr, u64 kind)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED))
		return 0;
	AcquireSRWLockShared(&cow_lock); /* 私有に戻している途中なら、終わるまで待つ */
	int i = cow_index(addr), ok = 0;
	if (i < ncow && cows[i].lo <= addr && kind == 1 && cows[i].lprot == PAGE_READWRITE) {
		DWORD old;
		ok = VirtualProtect((void *)PAGE_DOWN(addr), PAGE_SZ, PAGE_WRITECOPY, &old) != 0;
	}
	ReleaseSRWLockShared(&cow_lock);
	if (!ok) {
		/* 私有に戻した後 (ほかのスレッドが): 触れるならやり直させる */
		MEMORY_BASIC_INFORMATION mi;
		if (VirtualQuery((void *)addr, &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE &&
		    prot_allows(mi.Protect, kind) && lin_covers(PAGE_DOWN(addr), PAGE_DOWN(addr) + PAGE_SZ))
			ok = 1;
	}
	return ok;
}

/* [b, b + n) の次のコミット済みの所 [*a, *e) を p から探す (無ければ 0) */
static int cow_next_run(u64 b, u64 n, u64 p, u64 *a, u64 *e)
{
	while (p < b + n) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			return 0;
		u64 re = (u64)mi.BaseAddress + mi.RegionSize;
		if (re > b + n)
			re = b + n;
		if (mi.State == MEM_COMMIT) {
			*a = p;
			*e = re;
			return 1;
		}
		p = re;
	}
	return 0;
}
/* 0 でないページだけを写す (触らないページを常駐させない) */
static void copy_nonzero(u8 *dst, const u8 *src, u64 n)
{
	for (u64 o = 0; o < n; o += PAGE_SZ) {
		const u64 *s = (const u64 *)(src + o);
		u64 z = 0;
		for (int k = 0; k < (int)(PAGE_SZ / 8) && !z; k++)
			z |= s[k];
		if (z)
			memcpy(dst + o, s, PAGE_SZ);
	}
}

/* 置き換えた割り当て cows[i] を私有のメモリに戻す (予約だけの所は予約のまま。cow_lock を排他で持って) */
static int cow_back(int i)
{
	struct cowr c = cows[i];
	u64 n = c.hi - c.lo;
	u8 *tmp = VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_READWRITE);
	if (!tmp) {
		lkr_log("cow: 0x%llx+0x%llx をプライベートに戻せません (一時の確保。err %lu)", (unsigned long long)c.lo,
			(unsigned long long)n, GetLastError());
		return -1;
	}
	/* コミット済みの所を一時の所へ (同じ位置に) */
	for (u64 a, e, q = c.lo; cow_next_run(c.lo, n, q, &a, &e); q = e) {
		if (!VirtualAlloc(tmp + (a - c.lo), e - a, MEM_COMMIT, PAGE_READWRITE)) {
			VirtualFree(tmp, 0, MEM_RELEASE);
			lkr_log("cow: 0x%llx+0x%llx をプライベートに戻せません (コミット。err %lu)", (unsigned long long)c.lo,
				(unsigned long long)n, GetLastError());
			return -1;
		}
		copy_nonzero(tmp + (a - c.lo), (const u8 *)a, e - a);
	}
	UnmapViewOfFile((void *)c.lo);
	void *p = VirtualAlloc((void *)c.lo, n, MEM_RESERVE, PAGE_NOACCESS);
	if (p != (void *)c.lo) {
		lkr_log("cow: 0x%llx+0x%llx をプライベートに戻せません (err %lu)", (unsigned long long)c.lo, (unsigned long long)n,
			GetLastError());
		VirtualFree(tmp, 0, MEM_RELEASE);
		return -1;
	}
	for (u64 a, e, q = (u64)tmp; cow_next_run((u64)tmp, n, q, &a, &e); q = e) {
		u8 *d = (u8 *)c.lo + (a - (u64)tmp);
		VirtualAlloc(d, e - a, MEM_COMMIT, PAGE_READWRITE);
		copy_nonzero(d, (const u8 *)a, e - a);
		DWORD old;
		if (c.lprot != PAGE_READWRITE)
			VirtualProtect(d, e - a, c.lprot, &old);
	}
	VirtualFree(tmp, 0, MEM_RELEASE);
	memmove(&cows[i], &cows[i + 1], (ncow - i - 1) * sizeof *cows);
	ncow--;
	return 0;
}
static void cow_privatize(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED) || lo >= hi)
		return;
	AcquireSRWLockExclusive(&cow_lock);
	for (int i = cow_index(lo); i < ncow && cows[i].lo < hi;)
		if (cow_back(i) < 0)
			i++;
	ReleaseSRWLockExclusive(&cow_lock);
}

static void cow_unmap(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED) || lo >= hi)
		return;
	AcquireSRWLockExclusive(&cow_lock);
	for (int i = cow_index(lo); i < ncow && cows[i].lo < hi;) {
		if (cows[i].lo >= lo && cows[i].hi <= hi) {
			/* 全体を外す: ビューを外すだけ (後の道は空きとして扱う) */
			UnmapViewOfFile((void *)cows[i].lo);
			memmove(&cows[i], &cows[i + 1], (ncow - i - 1) * sizeof *cows);
			ncow--;
		} else if (cow_back(i) < 0) {
			i++;
		}
	}
	ReleaseSRWLockExclusive(&cow_lock);
}

/* 範囲の置き換えた読み書きのページを書き込み時コピーにする (cow_lock を持って) */
static void cow_writable_locked(u64 lo, u64 hi)
{
	for (int i = cow_index(lo); i < ncow && cows[i].lo < hi; i++)
		if (cows[i].lprot == PAGE_READWRITE) {
			u64 a0 = cows[i].lo > lo ? cows[i].lo : PAGE_DOWN(lo), b0 = cows[i].hi < hi ? cows[i].hi : PAGE_UP(hi);
			for (u64 a, e, q = a0; cow_next_run(a0, b0 - a0, q, &a, &e); q = e) {
				DWORD old;
				VirtualProtect((void *)a, e - a, PAGE_WRITECOPY, &old);
			}
		}
}

/* カーネルモードで書く Windows の API に渡す前: 範囲の置き換えた読み書きのページを書き込み時コピーにする */
static void cow_writable(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED) || lo >= hi)
		return;
	AcquireSRWLockShared(&cow_lock);
	cow_writable_locked(lo, hi);
	ReleaseSRWLockShared(&cow_lock);
}

/*
 * シグナルのハンドラを、スタックの [lo, hi) の上で動かす前 (signal.c): 置き換えた読み書きのページを書き込み時コピーにする。
 * 読むだけのページに rsp があると、書いたときの例外の記録を Windows がそのスタックに積めず、VEH を通らずにプロセスごと
 * 終わる (0xc0000005)。stress-ng はどの stressor でも mmap したメモリを sigaltstack にしていて、fork の後の子が
 * 終わりのシグナルのハンドラで消えていた。VEH の中から呼ぶので、ロックが取れなければ何もしない
 */
void mem_cow_stack(u64 lo, u64 hi)
{
	if (!__atomic_load_n(&ncow, __ATOMIC_RELAXED) || lo >= hi || !TryAcquireSRWLockShared(&cow_lock))
		return;
	cow_writable_locked(lo, hi);
	ReleaseSRWLockShared(&cow_lock);
}

/* 割り当て [b, b + n) (コミット済みの所の保護は prot、ほかは予約だけ) を区画の書き込み時コピーのビューに置き換える。
 * 区画は予約だけ (SEC_RESERVE) で作り、コミット済みの所だけをコミットして写す。cow_lock を排他で持って */
static int cow_convert(u64 b, u64 n, DWORD prot)
{
	HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, (DWORD)(n >> 32), (DWORD)n, NULL);
	if (!h)
		return -1;
	u8 *tmp = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, n);
	if (!tmp) {
		CloseHandle(h);
		return -1;
	}
	for (u64 a, e, q = b; cow_next_run(b, n, q, &a, &e); q = e) {
		if (!VirtualAlloc(tmp + (a - b), e - a, MEM_COMMIT, PAGE_READWRITE)) {
			UnmapViewOfFile(tmp);
			CloseHandle(h);
			return -1;
		}
		copy_nonzero(tmp + (a - b), (const u8 *)a, e - a);
	}
	if (!VirtualFree((void *)b, 0, MEM_RELEASE)) {
		UnmapViewOfFile(tmp);
		CloseHandle(h);
		return -1;
	}
	void *v = MapViewOfFileEx(h, FILE_MAP_COPY, 0, 0, n, (void *)b);
	if (v != (void *)b) {
		/* ほかのスレッドがその番地を取った: 私有に戻す (区画から写す) */
		if (v)
			UnmapViewOfFile(v);
		void *p = VirtualAlloc((void *)b, n, MEM_RESERVE, PAGE_NOACCESS);
		if (p == (void *)b)
			for (u64 a, e, q = (u64)tmp; cow_next_run((u64)tmp, n, q, &a, &e); q = e) {
				u8 *d = (u8 *)b + (a - (u64)tmp);
				VirtualAlloc(d, e - a, MEM_COMMIT, PAGE_READWRITE);
				memcpy(d, (void *)a, e - a);
				DWORD old;
				if (prot != PAGE_READWRITE)
					VirtualProtect(d, e - a, prot, &old);
			}
		UnmapViewOfFile(tmp);
		CloseHandle(h);
		lkr_log("cow: 0x%llx+0x%llx をビューにできません%s", (unsigned long long)b, (unsigned long long)n,
			p == (void *)b ? "" : " (プライベートにも戻せません)");
		return -1;
	}
	UnmapViewOfFile(tmp);
	CloseHandle(h); /* ビューが区画を持つ */
	/* 書いたページだけを数えるように、コミット済みの所は読むだけに (読み書きは書いたときに cow_fault) */
	for (u64 a, e, q = b; cow_next_run(b, n, q, &a, &e); q = e) {
		DWORD old;
		VirtualProtect((void *)a, e - a, PAGE_READONLY, &old);
	}
	if (ncow == capcow) {
		int nc = capcow ? capcow * 2 : 256;
		void *nn = realloc(cows, nc * sizeof *cows);
		if (!nn)
			return 0; /* 表に載らない: 書くと SIGSEGV になるが、ここに来ることはまず無い */
		cows = nn;
		capcow = nc;
	}
	int i = cow_index(b);
	memmove(&cows[i + 1], &cows[i], (ncow - i) * sizeof *cows);
	cows[i] = (struct cowr){b, b + n, prot};
	ncow++;
	return 0;
}
/* fork する前 (do_clone): 置き換えられる割り当てを置き換える */
static void cow_prepare_fork(void)
{
	static int off = -1;
	if (off < 0)
		off = !(getenv("YDK_FORK_SHARE") && getenv("YDK_FORK_SHARE")[0] == '1');
	if (off || !lazy_on || ++cow_forks < 2 || trap_debugged())
		return;
	u64 sab = cur_stack_alloc();
	u64 done = 0, nb = 0;
	AcquireSRWLockShared(&lin_lock);
	int nl = nlin;
	struct iv *ls = malloc((nl ? nl : 1) * sizeof *ls);
	if (ls)
		memcpy(ls, lin, nl * sizeof *ls);
	ReleaseSRWLockShared(&lin_lock);
	if (!ls)
		return;
	AcquireSRWLockExclusive(&cow_lock);
	for (int k = 0; k < nl; k++) {
		for (u64 p = ls[k].lo; p < ls[k].hi;) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery((void *)p, &mi, sizeof mi))
				break;
			u64 rend = (u64)mi.BaseAddress + mi.RegionSize, ab = (u64)mi.AllocationBase;
			if (mi.State == MEM_FREE || mi.Type != MEM_PRIVATE || ab < ls[k].lo) {
				p = rend;
				continue;
			}
			/* 割り当ての全体: 全部コミット済みで、保護がそろっているか */
			u64 aend = ab;
			DWORD pr = 0;
			int ok = 1;
			MEMORY_BASIC_INFORMATION m2;
			while (VirtualQuery((void *)aend, &m2, sizeof m2) && (u64)m2.AllocationBase == ab && m2.State != MEM_FREE) {
				/* 全部コミット済みのものだけ: 書き込み時コピーのビューは写した全体をコミットに数え、読むだけにした所の
				 * 分だけが減る。予約だけの所は読むだけにできないので、その分をプロセスごとに数えてしまう (一部だけ
				 * コミットした 9〜64MB の割り当てで試すと、Waydroid の fork がコミットの上限で失敗した) */
				if (m2.State != MEM_COMMIT || (m2.Protect != PAGE_READWRITE && m2.Protect != PAGE_READONLY) ||
				    (pr && m2.Protect != pr))
					ok = 0;
				pr = m2.Protect;
				aend = (u64)m2.BaseAddress + m2.RegionSize;
			}
			u64 n = aend - ab;
			if (ok && (!pr || aend > ls[k].hi || n < (16ull << 10) || ab == sab || ab == exe_alloc))
				ok = 0;
			if (ok) {
				u64 bl, bh, gl, gh;
				lazy_lock();
				ok = !lazy_overlaps(ab, aend);
				lazy_unlock();
				ok = ok && !holes_overlap(ab, aend) && !split_find(ab, &gl, &gh) && !ph_overlaps(ab, n) &&
				     !binder_span(ab, &bl, &bh) && !stk_covers(ab, aend) && !thread_stack_hit(ab, aend);
			}
			if (ok && mem_commit_low(n))
				ok = 0;
			if (ok && cow_convert(ab, n, pr) == 0) {
				done += n;
				nb++;
			}
			p = aend > rend ? aend : rend;
		}
	}
	ReleaseSRWLockExclusive(&cow_lock);
	free(ls);
	if (nb && lkr_verbose)
		lkr_log("cow: fork の前に %llu 個 %llu KB を子と共有にしました (合わせて %d 個)", (unsigned long long)nb,
			(unsigned long long)(done >> 10), ncow);
}

static i64 do_clone(u64 flags, u64 newsp, u64 ptid, u64 ctid, u64 tls, u64 xflags)
{
	/* Linux の copy_process と同じ組み合わせの確かめ (CLONE_FS と CLONE_NEWNS / CLONE_NEWUSER、
	 * CLONE_SIGHAND の無い CLONE_THREAD、CLONE_VM の無い CLONE_SIGHAND) */
	if (((flags & 0x200 /* CLONE_FS */) && (flags & (0x20000 /* CLONE_NEWNS */ | 0x10000000 /* CLONE_NEWUSER */))) ||
	    ((flags & CLONE_THREAD) && !(flags & 0x800 /* CLONE_SIGHAND */)) ||
	    ((flags & 0x800) && !(flags & CLONE_VM)))
		return E(EINVAL);
	if (flags & CLONE_THREAD) {
		if (!(flags & CLONE_VM))
			return E(EINVAL);
		/* 親の中で動かしている CLONE_VM / vfork の子のスレッドは、ydkproc では親のスレッドの組に入ってしまう (getpid が
		 * 親の pid になり、exit_group で親ごと終わる)。子のスレッドの組を別に持つ作りは無いので断る */
		if (lkr_cur->vfork) {
			lkr_log("親の中で動かしている子 (pid %ld) のスレッドの作成には対応していません", lkr_cur->tid);
			return E(ENOSYS);
		}
		return thread_clone(flags, newsp, ptid, ctid, tls);
	}
	if ((xflags & XF_CLEAR_SIGHAND) && (flags & 0x800 /* CLONE_SIGHAND */))
		return E(EINVAL); /* 共有する処理方法は戻せない (Linux の clone3 と同じ) */
	if (newsp && !lkr_cur->ctx)
		return E(EINVAL); /* 速い経路から来ない (sys_needs_ctx) */
	if ((flags & CLONE_SETTLS) && tls >= (1ull << 47))
		return E(1); /* EPERM: 非正規の番地の TLS (Linux の do_arch_prctl_64 と同じ) */
	if ((flags & CLONE_VM) && !(flags & CLONE_VFORK)) {
		/* CLONE_VM だけ (メモリを共有する別のプロセス): vfork の子と同じく、このプロセスの中のスレッドで動かす。
		 * 親は待たない (thread.c の thread_vfork)。fork では代わりにならない (メモリを共有しない) */
		if (!(xflags & XF_INTO_CGROUP) && thread_vfork_ok(flags, newsp))
			return thread_vfork(flags, newsp, ptid, ctid, tls, (xflags & XF_CLEAR_SIGHAND) != 0);
		lkr_log("未対応の clone (flags 0x%llx, newsp 0x%llx)", (unsigned long long)flags,
			(unsigned long long)newsp);
		return E(ENOSYS);
	}
	/* CLONE_INTO_CGROUP は親が子を作った後で cgroup に入れるので、子が先に execve を済ませる形にはしない */
	if ((flags & (CLONE_VM | CLONE_VFORK)) == (CLONE_VM | CLONE_VFORK) && !(xflags & XF_INTO_CGROUP) &&
	    thread_vfork_ok(flags, newsp))
		return thread_vfork(flags, newsp, ptid, ctid, tls, (xflags & XF_CLEAR_SIGHAND) != 0);
	cow_prepare_fork(); /* 子と書き込み時コピーで共有する (上の cow) */
	i64 r = lk_fork(flags);
	if (r == 0) {
		if (newsp) {
			mem_commit_stack(newsp);   /* 遅延コミットの範囲なら今コミットする */
			lkr_cur->ctx->Rsp = newsp; /* VEH から戻るときに新しいスタックになる */
		}
		if (flags & CLONE_SETTLS)
			trap_set_fsbase(tls);
		if (flags & CLONE_CHILD_SETTID) {
			u32 t = (u32)lkr_cur->tid;
			put_bytes(ctid, &t, 4);
		}
		if (flags & CLONE_CHILD_CLEARTID)
			lkr_cur->clear_child_tid = ctid;
	} else if (r > 0 && (flags & CLONE_PARENT_SETTID)) {
		u32 t = (u32)r;
		put_bytes(ptid, &t, 4);
	}
	return r;
}

/*
 * clone3。struct clone_args を clone の引数に直して do_clone に渡す。ホストタスクの複製
 * (host_task_clone) は CLONE_PIDFD と CLONE_INTO_CGROUP を知らないので、親の側で後から行う
 * (pidfd_open と cgroup.procs への書き込み。子が少しの間だけ元の cgroup で動くことがある)。
 * CLONE_THREAD は ENOSYS にする (glibc の pthread_create は clone に切り替える。スレッドは thread.c の
 * clone の経路だけにしておく)。set_tid は扱わない (EINVAL)
 */
#define CLONE_PIDFD 0x1000ull
#define CLONE_CLEAR_SIGHAND 0x100000000ull
#define CLONE_INTO_CGROUP 0x200000000ull
struct clone_args {
	u64 flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

static i64 clone3_read(i64 uargs, u64 size, struct clone_args *ca)
{
	memset(ca, 0, sizeof *ca);
	if (size < 64)
		return E(EINVAL);
	if (size > PAGE_SZ)
		return E(7); /* E2BIG */
	u64 n = size < sizeof *ca ? size : sizeof *ca;
	if (uc_copy(ca, (void *)uargs, n) < 0)
		return E(EFAULT);
	for (u64 off = sizeof *ca; off < size; off++) { /* 知らない後ろの部分は 0 でなければ E2BIG */
		u8 c;
		if (uc_copy(&c, (u8 *)uargs + off, 1) < 0)
			return E(EFAULT);
		if (c)
			return E(7);
	}
	return 0;
}

static i64 do_clone3(i64 uargs, u64 size)
{
	struct clone_args ca;
	i64 r = clone3_read(uargs, size, &ca);
	if (r < 0)
		return r;
	u64 f = ca.flags;
	if ((f & ~(0xffffffffull | CLONE_CLEAR_SIGHAND | CLONE_INTO_CGROUP)) || (f & 0xff /* CSIGNAL */) ||
	    ((f & CLONE_CLEAR_SIGHAND) && (f & 0x800 /* CLONE_SIGHAND */)) || (ca.exit_signal & ~0xffull) ||
	    ca.exit_signal > 64 || ((f & (CLONE_THREAD | 0x8000 /* CLONE_PARENT */)) && ca.exit_signal) ||
	    (!ca.stack != !ca.stack_size) || ca.set_tid || ca.set_tid_size)
		return E(EINVAL);
	if (f & CLONE_THREAD)
		return E(ENOSYS);
	i64 procs = -1;
	if (f & CLONE_INTO_CGROUP) {
		/* 先に確かめる: cgroup2 のディレクトリで、cgroup.procs に書けること (権限、消された cgroup) */
		u8 sf[120];
		if (ca.cgroup > 0x7fffffff)
			return E(EINVAL);
		r = L2(__lkl__NR_fstatfs, ca.cgroup, sf);
		if (r < 0)
			return r;
		u64 ft;
		memcpy(&ft, sf, 8);
		if (ft != 0x63677270 /* CGROUP2_SUPER_MAGIC */)
			return E(EINVAL);
		procs = L4(__lkl__NR_openat, ca.cgroup, "cgroup.procs", 01 /* O_WRONLY */ | 02000000, 0);
		if (procs < 0)
			return procs;
	}
	if (f & CLONE_PIDFD) {
		/* pidfd を書く場所は子を作る前に確かめる (Linux は EFAULT で子を作らない) */
		int cur;
		if (uc_copy(&cur, (void *)ca.pidfd, 4) < 0 || put_bytes(ca.pidfd, &cur, 4) < 0) {
			if (procs >= 0)
				L1(__lkl__NR_close, procs);
			return E(EFAULT);
		}
	}
	u64 cflags = (f & 0xffffffffull & ~CLONE_PIDFD) | ca.exit_signal;
	r = do_clone(cflags, ca.stack ? ca.stack + ca.stack_size : 0, ca.parent_tid, ca.child_tid, ca.tls, f >> 32);
	if (r == 0) {
		if (procs >= 0)
			L1(__lkl__NR_close, procs);
		if (f & CLONE_CLEAR_SIGHAND)
			sig_clear_handlers();
		return 0;
	}
	if (r < 0) {
		if (procs >= 0)
			L1(__lkl__NR_close, procs);
		return r;
	}
	if (procs >= 0) {
		/* 子を cgroup に入れる。入れられなければ (コントローラのある cgroup の EBUSY など) 子を殺して失敗にする */
		char num[24];
		int n = snprintf(num, sizeof num, "%lld", (long long)r);
		i64 w = L3(__lkl__NR_write, procs, num, n);
		L1(__lkl__NR_close, procs);
		if (w < 0) {
			L2(__lkl__NR_kill, r, 9);
			L4(__lkl__NR_wait4, r, 0, 0x40000000 /* __WALL */, 0);
			return w;
		}
	}
	if (f & CLONE_PIDFD) {
		i64 pfd = L2(__lkl__NR_pidfd_open, r, 0);
		int v = (int)pfd;
		if (pfd >= 0)
			put_bytes(ca.pidfd, &v, 4);
	}
	return r;
}

/*
 * execveat(dirfd, path, argv, envp, flags)。dirfd と flags はそのまま ydkd に渡し、ydkd が LKL に execveat と同じく
 * 実行ファイルを開かせる (patches/lkl/0026。AT_EMPTY_PATH と O_PATH の fd、AT_SYMLINK_NOFOLLOW の ELOOP、悪い fd の
 * EBADF も LKL が決める。/proc はたどらない)
 */
static i64 do_execveat(i64 dirfd, i64 upath, i64 argv, i64 envp, i64 flags)
{
	dirfd = (int)dirfd; /* int。上の 32 ビットが 0 の AT_FDCWD (-100) もある (LTP の execveat01) */
	if (flags & ~(0x100 /* AT_SYMLINK_NOFOLLOW */ | 0x1000 /* AT_EMPTY_PATH */))
		return E(EINVAL);
	char path[4097];
	i64 n = upath ? uc_strnlen((const char *)upath, 4096) : -1;
	if (n < 0)
		return E(EFAULT);
	if (n >= 4096)
		return E(36); /* ENAMETOOLONG */
	if (uc_copy(path, (void *)upath, n + 1) < 0)
		return E(EFAULT);
	return lk_execveat((int)dirfd, path, (char *const *)argv, (char *const *)envp, (int)flags);
}

/* --- Phase 3 の変換 ---------------------------------------------------------- */
/*
 * semctl: x86-64 の struct semid_ds (104 バイト) は sem_otime / sem_ctime の後に予備がある。LKL
 * (asm-generic の 64 ビット、88 バイト) との間で直す。GETALL / SETALL は配列の大きさ (semnum は
 * 使われない) を詰め替え用に semnum で渡す
 */
static i64 do_semctl(i64 id, i64 num, i64 cmd, i64 arg)
{
	u8 g[88];
	u8 x[104];
	i64 r;
	switch ((int)cmd & ~0x100) {
	case 2:  /* IPC_STAT */
	case 18: /* SEM_STAT */
	case 20: /* SEM_STAT_ANY */
		r = L4(__lkl__NR_semctl, id, num, cmd, g);
		if (r >= 0) {
			memset(x, 0, 104);
			memcpy(x, g, 48);           /* ipc64_perm */
			memcpy(x + 48, g + 48, 8);  /* sem_otime */
			memcpy(x + 64, g + 56, 8);  /* sem_ctime */
			memcpy(x + 80, g + 64, 8);  /* sem_nsems */
			if (put_bytes(arg, x, 104) < 0)
				return E(EFAULT);
		}
		return r;
	case 1: /* IPC_SET */
		if (uc_copy(x, (void *)arg, 104) < 0)
			return E(EFAULT);
		memset(g, 0, sizeof g);
		memcpy(g, x, 48);
		memcpy(g + 48, x + 48, 8);
		memcpy(g + 56, x + 64, 8);
		memcpy(g + 64, x + 80, 8);
		return L4(__lkl__NR_semctl, id, num, cmd, g);
	case 13: /* GETALL */
	case 17: /* SETALL */
		r = L4(__lkl__NR_semctl, id, 0, 2 | (cmd & 0x100), g);
		if (r < 0)
			return r;
		return L4(__lkl__NR_semctl, id, *(u64 *)(g + 64) * 2, cmd, arg);
	}
	return L4(__lkl__NR_semctl, id, num, cmd, arg);
}

/* sendmmsg / recvmmsg: struct mmsghdr (msghdr + msg_len、64 バイト) を1つずつ送る */
/*
 * sendmmsg / recvmmsg。recvmmsg の timeout は Linux と同じく、1通受け取るたびに見て、過ぎていたらそこで返す
 * (1通目を待つ間は効かない)。残りの時間を書き戻す
 */
static i64 do_mmsg(int send, i64 fd, u8 *vec, u64 vlen, i64 flags, i64 utmo)
{
	struct {
		i64 sec, nsec;
	} ts;
	LARGE_INTEGER f, t0, t1;
	i64 limit_ns = -1;
	if (!send && utmo) {
		if (uc_copy(&ts, (void *)utmo, sizeof ts) < 0)
			return E(EFAULT);
		if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000)
			return E(EINVAL);
		limit_ns = ts.sec > 9000000000ll ? (i64)9e18 : ts.sec * 1000000000 + ts.nsec;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&t0);
	}
	if (vlen > 1024)
		vlen = 1024;
	i64 n = 0;
	int waitforone = (flags & 0x10000) != 0; /* MSG_WAITFORONE */
	flags &= ~0x10000ll;
	for (u64 i = 0; i < vlen; i++) {
		u8 *mh = vec + i * 64;
		i64 r = L3(send ? __lkl__NR_sendmsg : __lkl__NR_recvmsg, fd, mh, flags);
		if (r < 0)
			return n ? n : r;
		u32 len = (u32)r;
		if (put_bytes((i64)(mh + 56), &len, 4) < 0)
			return n ? n : E(EFAULT);
		n++;
		if (waitforone)
			flags |= 0x40; /* 2つ目からは待たない (MSG_DONTWAIT) */
		if (limit_ns >= 0) {
			QueryPerformanceCounter(&t1);
			i64 used = (i64)((double)(t1.QuadPart - t0.QuadPart) * 1e9 / (double)f.QuadPart);
			i64 left = limit_ns - used;
			if (left < 0)
				left = 0;
			ts.sec = left / 1000000000;
			ts.nsec = left % 1000000000;
			put_bytes(utmo, &ts, sizeof ts);
			if (!left)
				break;
		}
	}
	return n;
}

/* epoll_pwait / epoll_pwait2: 一時的なマスクは ppoll と同じく扱う */
/* maxevents (int) の上限 (Linux の EP_MAX_EVENTS: INT_MAX / sizeof (struct epoll_event))。Linux は fd より先に
 * 確かめる。詰め替えは大きすぎる maxevents をデータ部に入る数に縮めてしまうので、ここで EINVAL にする */
#define EP_MAX_EVENTS (0x7fffffff / 12)
static i64 do_epoll_wait(long lnr, i64 epfd, i64 ev, i64 max, i64 to, i64 mask, i64 sz)
{
	if ((int)max <= 0 || (int)max > EP_MAX_EVENTS)
		return E(EINVAL);
	if (!mask)
		return L(lnr, epfd, ev, max, to, 0, sz);
	u64 mv;
	if (get_u64(mask, &mv) < 0)
		return E(EFAULT);
	sig_tempmask_begin(mv);
	i64 r = L(lnr, epfd, ev, max, to, mask, sz);
	sig_tempmask_end(r);
	return r;
}

/* --- その他 ---------------------------------------------------------------- */
static void unimpl(u64 nr, const i64 *args)
{
	/* 番号ごとに 1 回。512 以上 (x32 の番号や無い番号) は合わせて 8 回まで (前は毎回書き、1 回 1.5µs かかってログがあふれた) */
	static u8 seen[512];
	static volatile LONG big;
	if (nr < 512 && seen[nr])
		return;
	if (nr >= 512 && InterlockedIncrement(&big) > 8)
		return;
	if (nr < 512)
		seen[nr] = 1;
	lkr_log("未対応の syscall %llu (0x%llx, 0x%llx, 0x%llx)", (unsigned long long)nr,
		(unsigned long long)args[0], (unsigned long long)args[1], (unsigned long long)args[2]);
}

/* elf_load (ld.so を sys_mmap_raw で写す) より前に呼ぶ。何度呼んでもよい */
void sys_early_init(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	InitializeCriticalSectionAndSpinCount(&lazy_cs, 1000);
}

void sys_init(const struct linux_image *img)
{
	brk_start = brk_cur = img->brk_start;
	brk_max = img->brk_max;
	sys_early_init();
	lazy_on = !getenv("YDK_NOLAZY");
	lkr_novfork = getenv("YDK_NOVFORK") != NULL; /* thread.c の thread_vfork を使わず fork にする */
	lkr_noseccomp = getenv("YDK_NOSECCOMP") != NULL; /* seccomp.c: seccomp の無い Linux に見せる */
	const char *fs = getenv("YDK_FUTEX_SPIN"); /* futex.c: FUTEX_WAIT で眠る前に回る長さ (0 で回らない) */
	if (fs)
		lkr_futex_spin = strtoull(fs, NULL, 0);
	MEMORY_BASIC_INFORMATION mi;
	if (VirtualQuery((void *)img->lo, &mi, sizeof mi))
		exe_alloc = (u64)mi.AllocationBase;
	memset(x2l, -1, sizeof x2l);
	for (size_t i = 0; i < sizeof passthru / sizeof passthru[0]; i++)
		x2l[passthru[i].x86] = passthru[i].lkl;
}

static i64 sys_call1(u64 nr, const i64 *args);
static i64 sys_call_plain(u64 nr, const i64 *args);

/* seccomp のフィルタ (seccomp.c) を通してから syscall を行う。Linux と同じく ptrace の入口の報告 (トレーサーは番号や引数を
 * 変えられる) の後で、syscall の入口ごとに 1 回 (sys_call_plain の中のやり直しでは見ない) */
static inline i64 sys_call_sc(u64 nr, const i64 *args)
{
	i64 r;
	/* i386 のプログラムは ia32.c が i386 の番号と arch で 1 回確かめる (中で直した x86-64 の syscall は通さない) */
	if (__builtin_expect(__atomic_load_n(&lkr_cur->sc_mode, __ATOMIC_RELAXED) != 0, 0) && !lkr_ia32 &&
	    sc_check(nr, args, &r))
		return r;
	return sys_call_plain(nr, args);
}

/*
 * ptrace されていて PTRACE_SYSCALL で続けられたとき: syscall の入口と出口を ydkd に報告する
 * (host_task_ptrace。トレーサーが続けるまで止まる)。レジスタは x86-64 の user_regs_struct で、
 * トレーサーが書き換えた番号・引数・戻り値を使う (番号が -1 なら syscall を飛ばす)。
 * execve の出口は新しい ydkproc が報告する (ydkproc の main)
 */
enum { R_R15 = 0, R_R14 = 1, R_R13 = 2, R_R12 = 3, R_RBP = 4, R_RBX = 5, R_R11 = 6, R_R10 = 7, R_R9 = 8, R_R8 = 9,
       R_RAX = 10, R_RCX = 11, R_RDX = 12, R_RSI = 13, R_RDI = 14, R_ORIG_RAX = 15, R_RIP = 16, R_CS = 17, R_EFLAGS = 18,
       R_RSP = 19, R_SS = 20, R_FS_BASE = 21 };

void sys_ptrace_regs(u64 *regs, u64 nr, const i64 *args)
{
	memset(regs, 0, 27 * 8);
	regs[R_RDI] = args[0];
	regs[R_RSI] = args[1];
	regs[R_RDX] = args[2];
	regs[R_R10] = args[3];
	regs[R_R8] = args[4];
	regs[R_R9] = args[5];
	regs[R_ORIG_RAX] = nr;
	regs[R_RAX] = (u64)-ENOSYS;
	regs[R_CS] = 0x33;
	regs[R_SS] = 0x2b;
	regs[R_EFLAGS] = 0x246;
	regs[R_FS_BASE] = trap_get_fsbase();
	const CONTEXT *c = lkr_cur ? lkr_cur->ctx : NULL;
	if (c) {
		/* 引数でないレジスタも見せる (gdb の bt は rbp や rsp から、呼び出し元のフレームは rbx や r12〜r15 から) */
		regs[R_R15] = c->R15, regs[R_R14] = c->R14, regs[R_R13] = c->R13, regs[R_R12] = c->R12;
		regs[R_RBP] = c->Rbp, regs[R_RBX] = c->Rbx;
		regs[R_RIP] = c->Rip + 2;
		regs[R_RCX] = regs[R_RIP]; /* syscall 命令は rcx に戻り先、r11 に rflags を入れる */
		regs[R_R11] = c->EFlags;
		regs[R_RSP] = c->Rsp;
		regs[R_EFLAGS] = c->EFlags;
	}
}

/* トレーサーが書き換えたレジスタのうち、引数と戻り値と番号でないもの (rip も) を戻るときの CONTEXT に入れる。
 * Rip は syscall 命令の番地で持つ (trap.c が syscall の後で 2 を足す) */
static void ptrace_regs_back(const u64 *regs)
{
	CONTEXT *c = lkr_cur ? lkr_cur->ctx : NULL;
	if (!c)
		return;
	c->R15 = regs[R_R15], c->R14 = regs[R_R14], c->R13 = regs[R_R13], c->R12 = regs[R_R12];
	c->Rbp = regs[R_RBP], c->Rbx = regs[R_RBX];
	c->Rip = regs[R_RIP] - 2;
	c->Rsp = regs[R_RSP];
	c->EFlags = (c->EFlags & ~0xcd5u) | ((DWORD)regs[R_EFLAGS] & 0xcd5u);
}

static i64 traced_call(u64 nr, const i64 *args0)
{
	u64 regs[27];
	sys_ptrace_regs(regs, nr, args0);
	lk_ptrace_report(LKL_PTRACE_REPORT_ENTRY, regs);
	ptrace_regs_back(regs);
	nr = regs[R_ORIG_RAX];
	i64 args[6] = {(i64)regs[R_RDI], (i64)regs[R_RSI], (i64)regs[R_RDX], (i64)regs[R_R10], (i64)regs[R_R8],
		       (i64)regs[R_R9]};
	long tid = lkr_cur ? lkr_cur->tid : 0;
	i64 r = (i64)nr == -1 ? (i64)regs[R_RAX] : sys_call_sc(nr, args);
	/* fork の子 (tid が変わった) は clone の出口を報告しない (Linux の子は SIGSTOP の停止から始まる) */
	if (lkr_cur && lkr_cur->tid != tid)
		return r;
	if (lk_ptrace_flags() & LKL_PTRACE_SYSCALL) {
		regs[R_RAX] = (u64)r;
		lk_ptrace_report(LKL_PTRACE_REPORT_EXIT, regs);
		ptrace_regs_back(regs);
		r = (i64)regs[R_RAX];
	}
	return r;
}

/*
 * syscall を1つ処理する。LKL の syscall がシグナルで中断された (-ERESTART*) とき、配送するシグナルが
 * あればそのまま返し (呼び出し元の VEH / 速い経路が配送し、再実行するか EINTR にするかを決める)、
 * 無ければ Linux と同じくその場でやり直す
 */
i64 sys_call(u64 nr, const i64 *args)
{
	/* 処理中の印 (監視スレッドが見る)。下ろしてから呼び出し元が local_sig を受け取る */
	TT(10);
	struct lthread *t = lkr_cur;
	__atomic_store_n(&t->in_sys, 1, __ATOMIC_SEQ_CST);
	i64 r;
	if (__builtin_expect(lk_ptrace_flags() & LKL_PTRACE_SYSCALL, 0))
		r = traced_call(nr, args); /* exit / exit_group は入口だけ (戻らない) */
	else
		r = sys_call_sc(nr, args);
	/* 粗い時計の控えを捨てる印 (vdso.c)。syscall の結果が見えた後の time() は LKL に聞き直す */
	__atomic_fetch_add(&vdso_gen.v, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&t->in_sys, 0, __ATOMIC_SEQ_CST);
	TT(13);
	return r;
}

/*
 * /proc/<pid>/mem の pread / pwrite。LKL (MMU なし) はプロセスのメモリを持たず、mem のファイルはいつも EIO を返すので、EIO の
 * ときだけ ydkd に頼み直す (LKL_PTRACE_MEM。ydkd が ydkproc のメモリを読み書きする。gdb はプログラムのメモリをこのファイルで
 * 読み書きする)。mem のファイルでなければ -EINVAL が返るので、元の EIO のまま
 */
static i64 procmem_rw(i64 fd, i64 ubuf, i64 len, i64 off, int write)
{
	if (len <= 0)
		return -EIO;
	enum { CHUNK = 64 << 10 };
	u8 *tmp = malloc(CHUNK);
	if (!tmp)
		return -ENOMEM;
	i64 done = 0, err = 0;
	while (done < len) {
		u64 n = (u64)(len - done) < CHUNK ? (u64)(len - done) : CHUNK;
		if (write && uc_copy(tmp, (const void *)(ubuf + done), n) < 0) {
			err = -EFAULT;
			break;
		}
		i64 r = lk_ptrace_mem((int)fd, (u64)(off + done), tmp, n, write);
		if (r <= 0) {
			err = r == -EINVAL ? -EIO : r < 0 ? r : 0;
			break;
		}
		if (!write && uc_copy((void *)(ubuf + done), tmp, (u64)r) < 0) {
			err = -EFAULT;
			break;
		}
		done += r;
		if ((u64)r < n)
			break;
	}
	free(tmp);
	return done ? done : err;
}

static i64 sys_call_plain(u64 nr, const i64 *args)
{
	for (;;) {
		/* vmsplice で入れたメモリの書き換えを、パイプから読み出す前に映す (vms_*)。表が空なら何もしない */
		u64 vdev, vino;
		int vt = __builtin_expect(__atomic_load_n(&vms_n, __ATOMIC_RELAXED) != 0, 0) && vms_before(nr, args, &vdev, &vino);
		i64 r = sys_call1(nr, args);
		if (vt && r > 0 && nr != X_tee)
			vms_consumed(vdev, vino, r);
		/* /dev/dxg の fd を追う (dxg.c): close、dup、dup2、dup3、fcntl。表はプロセスのもので、親の中で動かしている
		 * vfork の子の fd (コピーした fd の表。Python の close_fds は全部閉じる) では変えない。CLONE_FILES の子は
		 * 親と同じ fd の表なので変える */
		if ((nr == X_close || nr == X_dup || nr == X_dup2 || nr == 292 || nr == 72 || nr == X_close_range) &&
		    (!lkr_cur->vfork || lkr_cur->vfork_files)) {
			if (nr != X_close_range) {
				dxg_fd_op(nr, args, r);
				vgpu_fd_op(nr, args, r); /* virtio-gpu の DRM の fd (virtgpu.c) */
			}
			kvm_fd_op(nr, args, r); /* KVM の VM と vCPU の fd (kvm.c) */
		}
		if (!sig_is_restart(r) || sig_actionable())
			return r;
		if (r == -516) { /* ERESTART_RESTARTBLOCK: LKL のタスクに残った続きから */
			nr = X_restart_syscall;
			/* Linux はこれを restart_syscall の syscall として入り直すので、seccomp のフィルタも通す */
			i64 sr;
			if (__atomic_load_n(&lkr_cur->sc_mode, __ATOMIC_RELAXED) && !lkr_ia32 && sc_check(nr, args, &sr))
				return sr;
		}
	}
}

#define CPU_REPORT_MS 1000

static i64 sys_call1(u64 nr, const i64 *args)
{
	TT(14);
	i64 a = args[0], b = args[1], d3 = args[2], d4 = args[3], d5 = args[4], d6 = args[5];
	i64 r;
	/* 動いている間の CPU 時間も 1 秒ごとに LKL に知らせる (ps、top、cgroup の cpu.stat に出る)。前は 100ms ごとで、syscall を
	 * 多く出すスレッドがたくさんあると、知らせの往復が ydkd の負荷になっていた。top の既定の更新は 3 秒ごと */
	struct lthread *ct = lkr_cur;
	if (ct) {
		u64 now = GetTickCount64();
		if (now - ct->cpu_report_at >= CPU_REPORT_MS) {
			ct->cpu_report_at = now;
			sys_report_cputime(2);
		}
	}
	if (lkr_verbose >= 2)
		lkr_log("syscall %llu (0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) ...",
			(unsigned long long)nr, (unsigned long long)a, (unsigned long long)b,
			(unsigned long long)d3, (unsigned long long)d4, (unsigned long long)d5,
			(unsigned long long)d6);
	if (sig_syscall(nr, args, &r))
		return r;
	/* /dev/kvm と VM、vCPU の fd (kvm.c。KVMIO の ioctl だけ見る) */
	if (nr == 16 && kvm_ioctl(a, (u64)b, d3, &r))
		return r;
	/* KVM_IRQFD の eventfd への write は、その場で割り込みを入れる (kvm_irq.c。write は続ける) */
	if (nr == 1)
		kvm_write_hook(a, b, d3);
	/* /dev/dxg (GPU。dxg.c) の ioctl は LKL に渡さない */
	if (nr == 16 /* ioctl */ && dxg_is_fd(a))
		return dxg_ioctl(a, (u64)b, d3);
	/* /dev/dri/renderD128 (drm.c) の ioctl も LKL に渡さない */
	if (nr == 16 && drm_is_ioctl(a, (u64)b))
		return drm_ioctl(a, (u64)b, d3);
	/* 共有の fd の NT ハンドル (dxg.c。fd は ydkd の unix ソケットなので、どの fd でも見る) */
	if (nr == 16 && (u64)b == YDK_DXG_IOC_NTHANDLE)
		return dxg_nthandle_ioctl(a, d3);
	/* binder: 受け取ったバッファを写像に写してから戻る (binder.c) */
	if (nr == 16 && (u32)b == BINDER_WRITE_READ_IOC)
		return binder_write_read(a, d3);
	/* 古い struct loop_info は形が違うので 64 の版に直す (ioctl の命令は下位 32 ビット) */
	if (nr == 16 && ((u32)b == LOOP_SET_STATUS || (u32)b == LOOP_GET_STATUS))
		return loop_old_status(a, (u32)b, d3);

	TT(15);
	switch (nr) {
	/* メモリ */
	case X_brk:
		return do_brk(a);
	case X_mmap:
		r = do_mmap(a, b, d3, d4, d5, d6);
		if (r >= 0)
			holes_remove((u64)r, (u64)r + PAGE_UP(b));
		return r;
	case X_munmap:
		return do_munmap(a, b);
	case X_mprotect:
		return do_mprotect(a, b, d3);
	case X_membarrier:
		/* MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE: ART の JIT がメソッドを書き終えた (jit.c)。答えは LKL のまま */
		if ((int)a == 32)
			jit_commit();
		return L3(__lkl__NR_membarrier, a, b, d3);
	case X_mremap:
		return do_mremap(a, b, d3, d4, d5);
	case X_madvise:
		return do_madvise(a, b, d3);
	case X_msync:
		return do_msync(a, b, d3);
	case X_mincore:
		return do_mincore(a, b, (u8 *)d3);
	case X_fadvise64:
		/* LKL に渡す (EBADF、パイプの ESPIPE、advice の確かめ)。キャッシュの扱いは LKL の中だけ */
		r = L4(__lkl__NR3264_fadvise64, a, b, d3, d4);
		return r == E(ENOSYS) ? 0 : r;
	case X_mlock:
	case X_munlock:
	case X_mlock2:
	case X_mlockall:
	case X_munlockall:
		return 0;
	case X_vmsplice:
		return do_vmsplice(a, b, d3, d4);
	case X_reboot:
		/* reboot(magic1, magic2, cmd, arg): LKL を止める命令 (RESTART、HALT、POWER_OFF、RESTART2、KEXEC、
		 * SW_SUSPEND) は渡さず EPERM。ほか (CAD_ON / CAD_OFF と知らない命令) は LKL が権限 (EPERM)、magic と
		 * 命令 (EINVAL) を Linux と同じ順に確かめる。arg (RESTART2 の文字列) は使わない */
		switch ((u32)d3) {
		case 0x01234567: case 0xCDEF0123: case 0x4321FEDC: case 0xA1B2C3D4: case 0x45584543: case 0xD000FCE2:
			return E(EPERM);
		}
		return L4(__lkl__NR_reboot, a, b, d3, 0);
	case X_utime:
		return do_utimes(AT_FDCWD, a, b, 0);
	case X_utimes:
		return do_utimes(AT_FDCWD, a, b, 1);
	case X_futimesat:
		return do_utimes(a, b, d3, 1);
	case X_sysinfo: {
		/* totalram / freeram / totalswap / freeswap は Windows の値 (procmaps.c の /proc/meminfo と同じ)。
		 * glibc の sysconf(_SC_PHYS_PAGES) などがこれを使う */
		u8 si[112];
		r = L1(__lkl__NR_sysinfo, si);
		if (r < 0)
			return r;
		u64 v[4];
		u32 unit;
		win_meminfo(&v[0], &v[1], &v[2], &v[3]);
		memcpy(&unit, si + 104, 4);
		if (!unit)
			unit = 1;
		if (v[0]) {
			for (int i = 0; i < 4; i++)
				v[i] /= unit;
			memcpy(si + 32, &v[0], 8); /* totalram */
			memcpy(si + 40, &v[1], 8); /* freeram */
			memcpy(si + 64, &v[2], 8); /* totalswap */
			memcpy(si + 72, &v[3], 8); /* freeswap */
		}
		return put_bytes(a, si, sizeof si) < 0 ? E(EFAULT) : 0;
	}
	/*
	 * LKL に無いスケジューラの syscall。Linux のスレッドは Windows のスレッドとして動き、LKL のスケジューラは
	 * 関わらないので、SCHED_OTHER / BATCH / IDLE (優先度 0) だけ受け付ける (nice は setpriority)。実時間の方針は
	 * EPERM (RLIMIT_RTPRIO が 0 の Linux と同じ)。タスクの有無は sched_getscheduler で確かめる
	 */
	case X_sched_getscheduler:
	case X_sched_getparam:
	case X_sched_setparam:
	case X_sched_setscheduler:
	case X_sched_getattr:
	case X_sched_setattr:
		return do_sched(nr, a, b, d3, d4);
	case X_prctl:
		if (a == 0x53564d41) /* PR_SET_VMA (無名の写像の名前。CONFIG_ANON_VMA_NAME の無い Linux と同じ) */
			return E(EINVAL);
		if (a == 0x59616d61) /* PR_SET_PTRACER (Yama の無い Linux と同じ) */
			return E(EINVAL);
		if (a == 21 || a == 22) /* PR_GET_SECCOMP、PR_SET_SECCOMP (seccomp.c) */
			return sc_prctl(a, b, d3);
		if (a == 40) { /* PR_GET_TID_ADDRESS: set_tid_address / CLONE_CHILD_CLEARTID の番地 (ydkproc が持つ。stress-ng の pthread) */
			u64 v = lkr_cur ? lkr_cur->clear_child_tid : 0;
			return put_bytes(b, &v, 8) < 0 ? E(EFAULT) : 0;
		}
		if (a == 35) { /* PR_SET_MM */
			/* 写像の配置は ydkproc にあって変えられない。Linux と同じ順に引数と CAP_SYS_RESOURCE を確かめ、
			 * 通れば EINVAL (LKL のホストのタスクには mm が無いので LKL には渡さない) */
			if (d5 || (d4 && b != 12 /* AUXV */ && b != 14 /* MAP */ && b != 15 /* MAP_SIZE */))
				return E(EINVAL);
			u32 hdr[2] = {0x20080522 /* _LINUX_CAPABILITY_VERSION_3 */, 0}, cap[6];
			if (b != 14 && b != 15 && L2(__lkl__NR_capget, hdr, cap) == 0 && !(cap[0] & (1u << 24 /* CAP_SYS_RESOURCE */)))
				return E(1); /* EPERM */
			return E(EINVAL);
		}
		return L5(__lkl__NR_prctl, a, b, d3, d4, d5);
	case 317: /* seccomp: フィルタは ydkproc の中で評価する (seccomp.c。LKL に CONFIG_SECCOMP は無い) */
		return sc_seccomp(a, b, d3);
	case X_setitimer:
		return do_itimer(1, a, b, d3);
	case X_getitimer:
		return do_itimer(0, a, b, 0);
	case X_timer_create:
		return do_timer_create(a, b, d3);
	case X_timer_settime:
		return do_timer_settime((int)a, b, d3, d4);
	case X_timer_gettime:
		return do_timer_gettime((int)a, b);
	case X_timer_getoverrun:
		return do_timer_getoverrun((int)a);
	case X_timer_delete:
		return do_timer_delete((int)a);
	case X_getrusage:
		return do_getrusage(a, b);
	case X_times:
		return do_times(a);
	case X_statfs:
	case X_fstatfs: {
		/* MMU の無い LKL では tmpfs (/dev/shm、/run、memfd) は ramfs になる。f_type は tmpfs のものを見せる
		 * (systemd や glibc の shm_open などが TMPFS_MAGIC を見る) */
		r = L2(nr == X_statfs ? __lkl__NR_statfs : __lkl__NR_fstatfs, a, b);
		u64 ft;
		if (r == 0 && uc_copy(&ft, (void *)b, 8) == 0 && ft == 0x858458f6 /* RAMFS_MAGIC */) {
			ft = 0x01021994; /* TMPFS_MAGIC */
			put_bytes(b, &ft, 8);
		}
		return r;
	}
	case X_sched_getaffinity:
		return do_getaffinity(a, (u64)b, d3);
	case X_sched_setaffinity:
		return do_setaffinity(a, (u64)b, d3);
	case X_keyctl:
	case X_add_key:
	case X_request_key:
		/* 鍵の管理は使わない (runc などは ENOSYS を許す) */
		return E(ENOSYS);
	case 154: /* modify_ldt: Windows の x64 にはプロセスの LDT が無い。CONFIG_MODIFY_LDT_SYSCALL の無い Linux と同じ */
		return E(ENOSYS);

	/* スレッド・プロセス */
	case X_arch_prctl:
		switch (a) {
		case 0x1002: /* ARCH_SET_FS */
			if ((u64)b >= (1ull << 47) - 4096) /* TASK_SIZE_MAX 以上 (正規でない番地を含む) は EPERM (Linux と同じ) */
				return E(1);
			trap_set_fsbase(b);
			return 0;
		case 0x1003: { /* ARCH_GET_FS */
			u64 fs = trap_get_fsbase();
			return put_bytes(b, &fs, 8);
		}
		case 0x1001: /* ARCH_SET_GS: %gs の命令を書き換えて使う (gs.c) */
			return gs_arch_prctl_set(b);
		case 0x1004: { /* ARCH_GET_GS */
			u64 gs = gs_get();
			return put_bytes(b, &gs, 8);
		}
		case 0x1011: /* ARCH_GET_CPUID: cpuid は使える */
			return 1;
		case 0x1012: /* ARCH_SET_CPUID: cpuid を例外にする機能は無い (Linux も引数に依らず ENODEV) */
			return E(19); /* ENODEV */
		}
		return E(EINVAL);
	case X_exit:
		thread_exit((int)(a & 0xff)); /* 最後のスレッドならプロセスの終了 */
	case X_exit_group:
		if (lkr_cur->vfork)
			thread_vfork_end((int)(a & 0xff), 0); /* 親の中で動かしている vfork の子: 子だけが終わる */
		thread_robust_exit_all();
		sys_report_cputime(1);
		lk_exit((int)(a & 0xff));
	case X_set_tid_address:
		/* LKL に渡すと、スレッドの終了時に LKL がこのアドレス (Linux 側のメモリ) に書き込む。
		 * clear_child_tid の処理は thread.c で行う */
		lkr_cur->clear_child_tid = a;
		return lkr_cur->tid;
	case X_gettid:
		return lkr_cur->tid;
	case X_getpid:
		return sys_getpid();
	case X_sched_yield:
		/*
		 * Linux のスレッドは Windows のスレッドとして動くので、譲る相手は Windows のスケジューラにいる。LKL に送ると
		 * 往復と LKL の中のスケジューリングだけがかかる (画面つきの Firefox の本体は 1 秒に数百回呼ぶ。1 回 2µs が
		 * 0.15µs になった)
		 */
		SwitchToThread();
		return 0;
	case X_set_robust_list:
		if (b != 24) /* sizeof(struct robust_list_head) */
			return E(EINVAL);
		lkr_cur->robust_head = a;
		return 0;
	case X_get_robust_list: {
		/* このプロセスのスレッドだけ (ほかのプロセスは ESRCH。Linux は ptrace の権限があれば読める) */
		struct lthread *t = (a == 0 || a == lkr_cur->tid) ? lkr_cur : thread_find((long)a);
		if (!t)
			return E(3); /* ESRCH */
		u64 len = 24;
		if (put_bytes(b, &t->robust_head, 8) < 0 || put_bytes(d3, &len, 8) < 0)
			return E(EFAULT);
		return 0;
	}
	case X_rseq:
		return E(ENOSYS);
	case X_futex:
		return futex_call(args);
	case X_restart_syscall:
		return L1(__lkl__NR_restart_syscall, 0);
	case X_clock_nanosleep:
		if ((int)a == 2 /* CLOCK_PROCESS_CPUTIME_ID */)
			return do_cpu_nanosleep(b, d3, d4);
		return L4(__lkl__NR_clock_nanosleep, a, b, d3, d4);
	case X_alarm: {
		/* asm-generic に alarm は無いので setitimer(ITIMER_REAL) で */
		struct {
			i64 is, iu, vs, vu;
		} n = {0, 0, a, 0}, o = {0};
		r = L3(__lkl__NR_setitimer, 0, &n, &o);
		if (r < 0)
			return r;
		return o.vs + (o.vu >= 500000 || (o.vs == 0 && o.vu > 0));
	}
	case X_fork:
		return lk_fork(17 /* SIGCHLD */);
	case X_vfork: /* clone(CLONE_VM | CLONE_VFORK | SIGCHLD) と同じ (子は親のスタックで続ける) */
		return do_clone(CLONE_VM | CLONE_VFORK | 17, 0, 0, 0, 0, 0);
	case X_clone:
		if (a & CLONE_PIDFD) {
			/* pidfd は parent_tid に書く (CLONE_PARENT_SETTID とは一緒に使えない)。clone3 と同じく後から作る */
			if (a & (CLONE_PARENT_SETTID | CLONE_THREAD))
				return E(EINVAL);
			r = do_clone(a & ~CLONE_PIDFD, b, d3, d4, d5, 0);
			if (r > 0) {
				int v = (int)L2(__lkl__NR_pidfd_open, r, 0);
				put_bytes(d3, &v, 4);
			}
			return r;
		}
		return do_clone(a, b, d3, d4, d5, 0);
	case X_clone3:
		return do_clone3(a, (u64)b);
	case X_execve:
		return lk_execveat(AT_FDCWD, (const char *)a, (char *const *)b, (char *const *)d3, 0);
	case X_execveat:
		return do_execveat(a, b, d3, d4, d5);

	/* パス系: 古い syscall を *at 系に読み替える */
	case X_open:
		/* /proc/self/maps は ydkproc が答える (procmaps.c)。/dev/dxg は dxg.c */
		if ((r = dxg_open(a, b)) != MAPS_NOT || (r = maps_open(a, b)) != MAPS_NOT)
			return r;
		return L4(__lkl__NR_openat, AT_FDCWD, a, b, d3);
	case X_openat:
		if ((r = dxg_open(b, d3)) != MAPS_NOT || (r = maps_openat(a, b, d3)) != MAPS_NOT)
			return r;
		return L4(__lkl__NR_openat, a, b, d3, d4);
	case X_creat:
		return L4(__lkl__NR_openat, AT_FDCWD, a, 01 | 0100 | 01000, b);
	case X_lseek:
		if (b == 0 && d3 == 0 /* SEEK_SET */)
			procfile_rewind(a); /* top は /proc/stat を開いたまま先頭に戻して読む (procmaps.c) */
		r = L3(__lkl__NR_lseek, a, b, d3);
		if (r == -29 /* ESPIPE */) {
			/* /dev/dxg の共有の fd (ydkd の unix ソケット) は dmabuf として配る。Linux の dmabuf は lseek の SEEK_END で
			 * 大きさを返し、Android の minigbm は取り込むときにそれを見る (失敗すると取り込まない)。共有したときに付けた
			 * 大きさで答える (位置は持たない: SEEK_SET と SEEK_CUR は指定の位置、SEEK_END は大きさ + 指定) */
			i64 sz = lk_dxg_size(a);
			if (sz > 0 && d3 >= 0 && d3 <= 2) {
				i64 pos = d3 == 2 ? sz + b : b;
				return pos < 0 ? E(EINVAL) : pos;
			}
		}
		return r;
	case X_pread64: {
		if (d4 == 0)
			procfile_rewind(a);
		i64 r = L4(__lkl__NR_pread64, a, b, d3, d4);
		return r == -EIO ? procmem_rw(a, b, d3, d4, 0) : r;
	}
	case X_pwrite64: {
		i64 r = L4(__lkl__NR_pwrite64, a, b, d3, d4);
		return r == -EIO ? procmem_rw(a, b, d3, d4, 1) : r;
	}
	case X_stat:
		return do_fstatat(AT_FDCWD, a, b, 0);
	case X_lstat:
		return do_fstatat(AT_FDCWD, a, b, AT_SYMLINK_NOFOLLOW);
	case X_fstat:
		return do_fstatat(a, (i64) "", b, AT_EMPTY_PATH);
	case X_newfstatat:
		return do_fstatat(a, b, d3, d4);
	case X_access:
		return L3(__lkl__NR_faccessat, AT_FDCWD, a, b);
	case X_mkdir:
		return L3(__lkl__NR_mkdirat, AT_FDCWD, a, b);
	case X_rmdir:
		return L3(__lkl__NR_unlinkat, AT_FDCWD, a, AT_REMOVEDIR);
	case X_unlink:
		return L3(__lkl__NR_unlinkat, AT_FDCWD, a, 0);
	case X_link:
		return L5(__lkl__NR_linkat, AT_FDCWD, a, AT_FDCWD, b, 0);
	case X_symlink:
		return L3(__lkl__NR_symlinkat, a, AT_FDCWD, b);
	case X_readlink:
		return L4(__lkl__NR_readlinkat, AT_FDCWD, a, b, d3);
	case X_readlinkat:
		return L4(__lkl__NR_readlinkat, a, b, d3, d4);
	case X_rename:
		return L5(__lkl__NR_renameat2, AT_FDCWD, a, AT_FDCWD, b, 0);
	case X_renameat:
		return L5(__lkl__NR_renameat2, a, b, d3, d4, 0);
	case X_chmod:
		return L3(__lkl__NR_fchmodat, AT_FDCWD, a, b);
	case X_chown:
		return L5(__lkl__NR_fchownat, AT_FDCWD, a, b, d3, 0);
	case X_lchown:
		return L5(__lkl__NR_fchownat, AT_FDCWD, a, b, d3, AT_SYMLINK_NOFOLLOW);
	case X_mknod:
		return L4(__lkl__NR_mknodat, AT_FDCWD, a, b, d3);

	/* fd 系 */
	case X_pipe:
		return L2(__lkl__NR_pipe2, a, 0);
	case X_dup2:
		if (a == b) {
			r = L2(__lkl__NR_fcntl, a, 1); /* F_GETFD で有効か確かめる */
			return r < 0 ? r : b;
		}
		return L3(__lkl__NR_dup3, a, b, 0);
	case X_poll: {
		/* nfds は unsigned int、timeout は int (Linux の型)。レジスタの上の 32 ビットは見ない。glibc 2.39 の poll は
		 * timeout を int のまま edx に入れるので、-1 は上の 32 ビットが 0 の値で届く */
		int ms = (int)d3;
		struct lkl_timespec ts, *tp = NULL;
		if (ms >= 0) {
			ts.tv_sec = ms / 1000;
			ts.tv_nsec = (ms % 1000) * 1000000;
			tp = &ts;
		}
		return L5(__lkl__NR_ppoll, a, (u32)b, tp, 0, 8);
	}
	case X_select: {
		struct {
			i64 tv_sec, tv_usec;
		} tv;
		struct lkl_timespec ts, *tp = NULL;
		if (d5) {
			if (uc_copy(&tv, (void *)d5, sizeof tv) < 0)
				return E(EFAULT);
			if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
				return E(EINVAL);
			ts.tv_sec = tv.tv_sec;
			ts.tv_nsec = tv.tv_usec * 1000;
			tp = &ts;
		}
		return L(__lkl__NR_pselect6, a, b, d3, d4, (i64)tp, 0);
	}
	case X_getdents:
		return do_getdents(a, b, (u64)(u32)d3);
	case X_getdents64:
		if ((u64)(u32)d3 > 0x7fffffff)
			return E(EINVAL);
		return L3(__lkl__NR_getdents64, a, b, (u32)d3);

	/* 情報 */
	case X_uname:
		r = L1(__lkl__NR_uname, a);
		if (r == 0)
			put_bytes(a + 4 * 65, "x86_64", 7); /* machine。LKL は "lkl" を返す */
		return r;
	case X_getpgrp:
		return L1(__lkl__NR_getpgid, 0);
	case X_getrlimit:
		return L4(__lkl__NR_prlimit64, 0, a, 0, b);
	case X_setrlimit:
		r = L4(__lkl__NR_prlimit64, 0, a, b, 0);
		if (r == 0 && a == 9 /* RLIMIT_AS */)
			as_limit_stale = 1;
		if (r == 0 && a == 0 /* RLIMIT_CPU */)
			sys_rlimit_cpu_refresh();
		return r;
	case X_prlimit64:
		r = L4(__lkl__NR_prlimit64, a, b, d3, d4);
		if (r == 0 && b == 9 && d3)
			as_limit_stale = 1;
		if (r == 0 && b == 0 && d3)
			sys_rlimit_cpu_refresh();
		return r;
	/* 時計 (vdso.c。vDSO を使わないプログラムもここで答える) */
	case X_time:
		return vdso_time(a);
	case X_clock_gettime:
		return vdso_clock_gettime(a, b);
	case X_gettimeofday:
		return vdso_gettimeofday(a, b);
	case X_clock_getres:
		return vdso_clock_getres(a, b);
	case X_getcpu:
		return vdso_getcpu(a, b);
	case X_process_vm_readv:
	case X_process_vm_writev:
		return do_process_vm(nr == X_process_vm_writev, a, (u64)b, (u64)d3, (u64)d4, (u64)d5, (u64)d6);
	case X_ppoll:
		/* nfds は unsigned int (上の 32 ビットは見ない。受け渡しの大きさも切り詰めた値で決める) */
		b = (u32)b;
		if (d4) {
			/* 一時的なマスク。中断されてハンドラを呼ぶなら、元のマスクは sigframe に積む */
			u64 mv;
			if (get_u64(d4, &mv) < 0)
				return E(EFAULT);
			sig_tempmask_begin(mv);
			r = L5(__lkl__NR_ppoll, a, b, d3, d4, d5);
			sig_tempmask_end(r);
			return r;
		}
		return L5(__lkl__NR_ppoll, a, b, d3, 0, d5);
	case X_pselect6: {
		u64 sm[2] = {0, 0}, mv;
		if (d6 && uc_copy(sm, (void *)d6, 16) < 0)
			return E(EFAULT);
		if (sm[0]) {
			if (get_u64(sm[0], &mv) < 0)
				return E(EFAULT);
			sig_tempmask_begin(mv);
			r = L(__lkl__NR_pselect6, a, b, d3, d4, d5, d6);
			sig_tempmask_end(r);
			return r;
		}
		return L(__lkl__NR_pselect6, a, b, d3, d4, d5, d6);
	}

	/* Phase 3 */
	case X_epoll_create:
		if ((int)a <= 0) /* size は int */
			return E(EINVAL);
		return L1(__lkl__NR_epoll_create1, 0);
	case X_epoll_wait:
		if ((int)d3 <= 0 || (int)d3 > EP_MAX_EVENTS)
			return E(EINVAL);
		return L(__lkl__NR_epoll_pwait, a, b, d3, d4, 0, 8);
	case X_epoll_pwait:
		return do_epoll_wait(__lkl__NR_epoll_pwait, a, b, d3, d4, d5, d6);
	case X_epoll_pwait2:
		return do_epoll_wait(__lkl__NR_epoll_pwait2, a, b, d3, d4, d5, d6);
	case X_eventfd:
		return L2(__lkl__NR_eventfd2, a, 0);
	case X_signalfd:
		return L4(__lkl__NR_signalfd4, a, b, d3, 0);
	case X_inotify_init:
		return L1(__lkl__NR_inotify_init1, 0);
	case X_semctl:
		return do_semctl(a, b, d3, d4);
	case X_sendmmsg:
		return do_mmsg(1, a, (u8 *)b, d3, d4, 0);
	case X_recvmmsg:
		return do_mmsg(0, a, (u8 *)b, d3, d4, d5);
	case X_shmat:
		return shm_attach(a, b, d3);
	case X_shmdt:
		return shm_detach(a);
	}

	if (nr < 512 && x2l[nr] >= 0)
		return L(x2l[nr], a, b, d3, d4, d5, d6);

	unimpl(nr, args);
	return E(ENOSYS);
}
