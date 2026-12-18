/*
 * Linux 側の実行部 (ydkproc と ydkrun で共有する)。
 *
 * Linux の ELF (静的リンク、または ld.so による動的リンク) を読み込み、syscall 命令をロード時と
 * mmap(PROT_EXEC) のときに int3 / トランポリンに書き換えて受け、x86-64 の syscall を LKL (asm-generic) の syscall に変換する。メモリ管理と FS base は
 * Windows の API でこのプロセスの中で処理する。
 *
 * LKL への syscall は lk_syscall() を通す。実装は2つある。
 * - ydkproc (src/ydkproc/rpc.c): 引数を受け渡し領域に詰め替えて、別プロセスの ydkd に送る
 * - ydkrun (src/ydkrun/main.c): 同じプロセスにある LKL を直接呼ぶ (比較用の単一プロセス版)
 *
 * Linux のスレッドは1つずつ Windows のスレッドで動かす (thread.c)。スレッドごとの状態は
 * struct lthread にまとめ、lkr_cur (スレッドローカル) で指す。
 */
#pragma once
#include <windows.h>
#include <stdint.h>
#include <stddef.h>

typedef int64_t i64;
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

#define PAGE_SZ 4096ull
#define PAGE_DOWN(x) ((u64)(x) & ~(PAGE_SZ - 1))
#define PAGE_UP(x) (((u64)(x) + PAGE_SZ - 1) & ~(PAGE_SZ - 1))

/* 読み込んだ ELF イメージ */
struct linux_image {
	u64 entry;      /* 始める番地 (動的リンクなら ld.so のエントリ) */
	u64 at_entry;   /* 実行ファイルのエントリ (AT_ENTRY) */
	u64 base;       /* ld.so を置いた位置 (AT_BASE)。静的リンクなら 0 */
	u64 phdr;       /* メモリ上の実行ファイルのプログラムヘッダ (AT_PHDR) */
	u64 phnum;
	u64 lo, hi;     /* 実行ファイルが占めるアドレス範囲 */
	u64 brk_start;  /* brk の開始位置 */
	u64 brk_max;    /* brk の上限 (予約済みの範囲の終わり) */
};

/*
 * ia32.c: i386 の ELF を x86 の互換モード (cs=0x23) で動かす (internal/ia32.md)。lkr_ia32 はこのプロセスのプログラムが
 * i386 のとき 1 (elf.c が立てる)
 */
extern int lkr_ia32;
#define IA32_TOP 0xffffe000ull       /* i386 のプログラムが使える番地の上端 (Linux の 64 ビットのカーネルの i386 と同じ) */
#define IA32_MMAP_TOP 0xf7ff0000ull  /* 番地の指定の無い mmap はここから下に置く */
int ia32_capable(void);              /* TEB が 4GB より下にある (ydkproc32.exe) */
u64 ia32_find_free(u64 size, u64 below); /* below より下の空いた所の一番上 (64KB 境界)。無ければ 0 */
u32 ia32_mmap_anon(u32 len);              /* 4GB より下の無名の写像 (Linux の mmap)。0 なら失敗 */
void ia32_munmap_anon(u32 addr, u32 len);
/* vk32.c: 32 ビットの Vulkan のブリッジ。i386 の yadokari だけの syscall (ia32.c の VK32_NR) */
i64 vk32_syscall(u32 id, u32 args, u32 retp);
__attribute__((noreturn)) void lkr_ia32_enter(u64 entry, u64 sp); /* 互換モードの entry へ (esp = sp) */
void ia32_fix_resume(struct _CONTEXT *c); /* VEH から続ける文脈が互換モードなら、64 ビットのスタブを通して戻す */
int ia32_trap(struct _CONTEXT *c, struct _EXCEPTION_RECORD *er); /* 互換モードの int $0x80 なら処理して 1 */
u64 ia32_sysinfo(void);              /* AT_SYSINFO (__kernel_vsyscall) */
u64 ia32_vdso_base(void);            /* AT_SYSINFO_EHDR (32 ビットの vDSO) */
u32 ia32_sigtrap_ret(u32 ip);        /* 速い経路の後でシグナルを配る int3 なら、戻り先 (vsyscall の ret)。違えば 0 */
void fast_xsave_init(void);          /* fast.c */
/* gs32.c: i386 のプログラムの %gs (Linux のベースは TEB の TLS の枠、%gs の命令はトランポリンへ) */
int gs32_init(void);
void gs32_set(u32 base);
u32 gs32_get(void);
void gs32_patch(u8 *code, u32 addr, u64 len); /* code は書ける写し (addr の中身) */
u32 gs32_redirect(u32 ip);           /* int3 にした %gs の命令ならそのトランポリン */
int gs32_seg_load(struct _CONTEXT *c); /* %gs / %fs へのセレクタの mov (#GP) を真似たら 1 */
void gs32_fork_lock(int lock);       /* fork の間 (elf_fork_lock から) */
void gs32_forget(u32 addr, u64 len); /* 外した範囲の int3 の行を消す (elf_forget から) */
void sig_sigreturn32(struct _CONTEXT *c);           /* signal.c: i386 の rt_sigreturn */
void sig_sigreturn32_old(struct _CONTEXT *c);       /* signal.c: i386 の sigreturn (119) */
void sig_siginfo_to32(const u8 *si, u8 *o);         /* signal.c: x86-64 の siginfo を i386 の形に */

/* ucopy.c: ユーザーのメモリの読み書き。例外 (不正なポインタ) なら -EFAULT (-14) */
i64 uc_copy(void *dst, const void *src, u64 n);
i64 uc_strnlen(const char *s, u64 max);
void uc_fault(void);
/* VEH から: 例外が uc_* の中なら戻り先を uc_fault にして 1 */
int uc_fixup(struct _CONTEXT *c);

/* util.c */
void lkr_log(const char *fmt, ...);
/* このプロセスを Windows の電力スロットリング (EcoQoS) の対象から外す */
void lkr_no_throttle(void);
extern int lkr_verbose;
void lkr_log_init(void); /* util.c: 起動時に呼ぶ (fork の子で msvcrt の getenv を使わないように) */
void lkr_console_utf8(void); /* util.c: コンソールの出力を終わるまで UTF-8 にする */
extern const char *lkr_progname;

/* LKL への syscall (番号は asm-generic)。ydkproc は rpc.c、ydkrun は main.c */
i64 lk_syscall(long nr, i64 *args);
/* プロセスを終える (exit_group) */
void lk_exit(int code) __attribute__((noreturn));
/* fork: 親には子の pid、子には 0、失敗なら負のエラー。子では thread_after_fork() を呼んでから戻る。
 * flags は clone の flags (CLONE_PARENT、終了シグナル、CLONE_NEW*、CLONE_VFORK を ydkd が使う) */
i64 lk_fork(u64 flags);
/* execveat (execve は dirfd が AT_FDCWD、flags が 0): 成功すれば戻らない。実行ファイルは ydkd が LKL に開かせる */
i64 lk_execveat(int dirfd, const char *path, char *const *argv, char *const *envp, int flags);
/* 実行中のファイルの絶対パス (/proc/self/maps とログに出す名前。/proc/self/exe は LKL が答える) */
extern const char *lkr_exe;

/* シグナルの受け渡し (ydkproc は rpc.c、ydkrun は何もしない)。すべて呼んだスレッドの分 */
struct lk_siginfo {
	int32_t sig;
	u32 pad;
	u8 info[128];
};
/* LKL のタスクから届いたシグナルを1つ取る。無ければ 0 */
int lk_sig_fetch(struct lk_siginfo *out);
/* まだ取っていないシグナルがあるか (非同期の配送で使う) */
int lk_sig_queued(void);
/* マスクを変えたことを知らせる (ydkd がシグナルを取り出すときに使う) */
void lk_sig_mask_changed(u64 mask);
/* LKL のタスクのシグナル 1〜64 の処理方法 (rt_sigaction の返り値、handler、flags、mask) とマスクをまとめて読む。
 * 失敗なら負 */
int lk_sig_init(u64 act[64][4], u64 *mask);
/* シグナルで死ぬ */
void lk_sigexit(int sig) __attribute__((noreturn));
/* ydkd がこのプロセスを外から終わらせる前に、robust list をたどるよう頼んだか (監視スレッドが、見ているスレッドの通信路で
 * 呼ぶ。ydkrun は 0)。たどったら lk_kill_robust_done で、起こす共有の futex (区画の番号、位置) を n 個渡す */
int lk_kill_robust_requested(void);
void lk_kill_robust_done(const u64 (*wake)[2], int n);
/* 例外のシグナル sig (si_code code、番地 addr) で死ぬところ。トレースされていて、トレーサーがシグナルを消すか替えたら
 * (Linux の signal-delivery-stop) 0 を返す (替えたものは配送するシグナルとして届いている)。トレースされていなければ 1 を
 * 返すので、呼んだ側が lk_sigexit で終わる。終わるときは戻らない */
int lk_sigexit_traced(int sig, int code, u64 addr);
/* seccomp のフィルタを入れてよいか: no_new_privs なら 2、CAP_SYS_ADMIN なら 1、どちらも無ければ 0 (ydkproc は
 * LKP_REQ_SECCOMP で ydkd に聞き、ydkd は CAP_SYS_ADMIN で入れたことを覚える。tsync はプロセスの全部のスレッドに) */
i64 lk_seccomp_may(int tsync);
/* 処理方法とマスクを LKL のタスクにコピーするか (ydkproc は 1) */
extern int lkr_sig_mirror;

/*
 * スレッドの通信路 (ydkproc は rpc.c、ydkrun は何もしない)。通信路は Linux のスレッドごとに1つで、
 * ydkproc ではスロットとイベントのハンドル。rpc は不透明なポインタ
 */
/* clone(CLONE_THREAD): ydkd に新しいタスクと通信路を作らせる。失敗なら NULL で *tid に負のエラー */
void *lk_thread_new(long *tid);
/* 呼んだスレッドの通信路にする */
void lk_thread_attach(void *rpc);
/* 呼んだ Windows のスレッドが、いまの通信路の Linux のスレッドを動かす (ydkd がその CPU 時間を測る) */
void lk_thread_owner(void);
/* Linux のスレッドが LKL の外で眠る間 (futex など。1 で始め 0 で終える)。ydkd が /proc の状態と負荷に使う */
void lk_native_wait(int on);
/* その通信路にシグナルが届いたときに鳴るイベント (無ければ NULL) */
void *lk_thread_sigevent(void *rpc);
/* その通信路のスレッドを futex の待ちから起こした: ydkd のサーバーが眠っていれば起こしておく (rpc.c) */
void lk_thread_poke(void *rpc);
/* LKL のタスクを exit で終え、通信路を閉じる (呼んだスレッドの通信路でなくてもよい) */
void lk_thread_exit(void *rpc, int code);
/* lk_thread_exit を分けたもの: exit の往復 (スレッドの CPU 時間 (ns) も一緒に知らせる)。1 を返したら通信路は次のスレッドに使い回す
 * ので閉じずに lk_thread_detach で外すだけにし、0 なら lk_thread_close で閉じる (ydkproc/rpc.c の exit_call) */
int lk_thread_exit_call(void *rpc, int code, u64 utime_ns, u64 stime_ns);
void lk_thread_close(void *rpc);
void lk_thread_detach(void *rpc);
/* fork の子で、親のほかのスレッドの通信路を外す */
void lk_thread_drop(void *rpc);
/*
 * vfork の子を同じプロセスの中のスレッドで動かす (thread.c の thread_vfork。ydkproc だけ。ydkrun の lk_vfork_new は
 * NULL で -ENOSYS)。lk_vfork_new: LKP_REQ_FORK で子のタスクと通信路を作る。lk_vfork_done: 子を動かす Windows の
 * スレッドの id を知らせ (LKP_REQ_FORK_DONE)、子の pid (親から見たもの) を返す。wtid が 0 か失敗なら子のタスクは
 * 終わり、通信路は閉じる。lk_vfork_release: 子の通信路を閉じる (how 0: exit で LKL のタスクを終える、1: execve の
 * 成功を受け取ったので exec_ack を立てる、2: LKL のタスクはもう終わっている)
 */
void *lk_vfork_new(u64 flags, long *tid);
i64 lk_vfork_done(void *rpc, unsigned long wtid);
void lk_vfork_release(void *rpc, int how, int code);
/* thread.c: vfork の子の LKL のタスクが終わっていた (rpc.c がスロットの dead を見た)。子のスレッドなら戻らない */
void thread_vfork_dead(void);

static inline i64 lk6(long nr, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f)
{
	i64 p[6] = {a, b, c, d, e, f};
	return lk_syscall(nr, p);
}
#define LK(n, a, b, c, d, e, f) lk6(n, (i64)(a), (i64)(b), (i64)(c), (i64)(d), (i64)(e), (i64)(f))
#define LK1(n, a) LK(n, a, 0, 0, 0, 0, 0)
#define LK2(n, a, b) LK(n, a, b, 0, 0, 0, 0)
#define LK3(n, a, b, c) LK(n, a, b, c, 0, 0, 0)
#define LK4(n, a, b, c, d) LK(n, a, b, c, d, 0, 0)
#define LK5(n, a, b, c, d, e) LK(n, a, b, c, d, e, 0)

/*
 * 共有メモリの区画 (ydkproc は rpc.c で ydkd に作ってもらう、ydkrun は -ENOSYS)。
 * kind: LK_SHM_ANON (a = 大きさ)、LK_SHM_FILE (a = fd、b = 要る大きさ (offset + len))、
 * LK_SHM_SYSV (a = shmid)。*section はこのプロセスのハンドル (呼んだ側が閉じる)、*gid は区画を
 * プロセスをまたいで見分ける番号 (futex の鍵)、*size は区画の大きさ
 */
#define LK_SHM_ANON 1
#define LK_SHM_FILE 2
#define LK_SHM_SYSV 3
#define LK_SHM_FILE_W 4 /* LK_SHM_FILE で、書き込める写像 (msync / munmap でファイルに書き戻す) */
i64 lk_shm_get(int kind, i64 a, i64 b, HANDLE *section, u64 *gid, u64 *size);
/* 直前の lk_shm_get がファイルの区画を返したときの、区画を作ったときのファイルの大きさ (その先の区画の中身は 0) */
u64 lk_shm_fsize(void);
/* 同じく、区画が予約だけで作ったもの (SEC_RESERVE。触ったページだけをコミットする) か */
u64 lk_shm_lazy(void);
/* 同じく、共有の写像で後から書けるようにできないか (VM_MAYWRITE 無し) */
u64 lk_shm_nowrite(void);
/* ファイルの区画 gid の [off, off + len) で、ファイルと違うページをファイルに書き戻す (msync、munmap) */
#define LK_SHM_SYNC 5
i64 lk_shm_sync(u64 gid, u64 off, u64 len);
/* 区画 gid と同じファイルで、need バイト以上ある区画 (mremap で写像を大きくする)。have はいま持っている区画の
 * ハンドル (ydkd はそれを確かめ、同じ権限で渡す) */
#define LK_SHM_REMAP 6
i64 lk_shm_remap(u64 gid, u64 need, HANDLE have, HANDLE *section, u64 *ngid, u64 *size);
/* SysV の共有メモリの写像を外した (ydkd が LKL に数えさせている attach を数え直す) */
#define LK_SHM_DETACH 7
/* LK_SHM_FILE で、fd が O_RDWR でも必ず読むだけのハンドルにする (読むだけのファイルの MAP_PRIVATE を共有の区画で
 * 写す。書き込みはそのプロセスの書き込み時コピーにする。shm.c の shm_mmap_private) */
#define LK_SHM_FILE_RO 8
/* LK_SHM_FAULT: オンデマンド読み込みのファイル区画 (lazy == 2) の [off, off + len) をコミットして読む */
#define LK_SHM_FAULT 9
/* LK_SHM_FILE と LK_SHM_FILE_RO に足す: 書き込みも実行も無いデータの写像で、MAP_FIXED でない。hostfs の大きなファイル
 * なら、ydkd は Windows のファイルを写す区画 (全体を読み込まない。大きさはファイルの大きさちょうどで、ページの倍数とは
 * 限らない) を渡してよい (ydkd/shm.c の file_section) */
#define LK_SHM_DIRECT 0x100
i64 lk_shm_detached(void);
i64 lk_shm_fault(u64 gid, u64 off, u64 len);
/* プロセスをまたぐ futex (共有の区画の上のもの)。op は LK_FX_*。timeout は 100ns 単位 (負なら無期限) */
#define LK_FX_QUEUE 1   /* 待つ者として並ぶ (値を確かめる前) */
#define LK_FX_UNQUEUE 2 /* 並んだのを取り消す */
#define LK_FX_WAIT 3    /* 並んだまま、起こされるまで待つ (0 / -ETIMEDOUT / -ERESTARTSYS) */
#define LK_FX_WAKE 4    /* n 個起こす。起こした数 */
i64 lk_futex_shared(int op, u64 gid, u64 off, u32 bitset, i64 n_or_timeout);

/*
 * syscall 命令の走査の結果のキャッシュ (ydkproc は ydkd が持つ。ydkrun は無し)。fd のファイル (ydkd が fstat で
 * 同一性を見る) と key (走査した範囲) ごと。get は要素の数 (*out は malloc したもの) か負のエラー
 */
/*
 * ptrace (ydkproc は rpc.c、ydkrun は何もしない)。lk_ptrace_flags は呼んだスレッドの LKL_PTRACE_* (スロットに
 * ydkd が書いたもの)。lk_ptrace_report は syscall の入口 / 出口の報告で、regs は x86-64 の
 * user_regs_struct (27 個の u64)。トレーサーが書き換えたものが regs に戻る
 */
u32 lk_ptrace_flags(void);
/* execve で資格情報が変わったか (AT_SECURE。ydkproc はスロット、ydkrun は 0) */
int lk_exec_secure(void);
i64 lk_ptrace_report(int op, u64 *regs);
/*
 * トレーサーに止まっている間のレジスタのありか (lkp.h の regs_at)。at は CONTEXT (tag 0 か LK_REGS_SYSCALL) か、速い経路の
 * args (LK_REGS_FAST)。NULL で下ろす。lk_ptrace_fsbase は FS base が変わったとき
 */
#define LK_REGS_FAST 1
#define LK_REGS_SYSCALL 2
void lk_ptrace_publish(const void *at, int tag);
void lk_ptrace_fsbase(u64 v);
/* execve の後の最初の停止 (start.c)。pending ならプログラムを読み込んで最初のスタックを積んだ後に lk_ptrace_exec で報告する */
int lk_ptrace_exec_pending(void);
i64 lk_ptrace_exec(struct _CONTEXT *c);
/* /proc/<pid>/mem の fd の読み書き (LKL だけでは EIO。sys.c が EIO のときに頼む)。-EINVAL なら mem のファイルでない */
i64 lk_ptrace_mem(int fd, u64 addr, void *buf, u64 len, int write);
/* トレースされたタスクの、ハンドラのある例外のシグナル (trap.c) */
void lk_sigfault_traced(struct _CONTEXT *c, int sig, int code, u64 addr);
/* sys.c: syscall の報告のためのレジスタ (user_regs_struct) を組む */
void sys_ptrace_regs(u64 *regs, u64 nr, const i64 *args);

#define SCAN_ID_N 5 /* ファイルの同一性の数 (src/lkp.h と同じ) */
i64 lk_scan_get(int fd, u64 key, u64 **out, u64 *id);
void lk_scan_put(int fd, u64 key, const u64 *ents, u64 n, u64 *id);
/* 同一性 (id。lk_scan_get / lk_scan_put が返した 5 個) で取る / 入れる (gs.c。読み込んだ後で fd が無いとき) */
i64 lk_scan_get_id(const u64 *id, u64 key, u64 **out);
void lk_scan_put_id(const u64 *id, u64 key, const u64 *ents, u64 n);
/* k 組の {同一性 5 個、鍵} (q。u64 × 6 × k) をまとめて取る。cnt[i] に要素の数 (無ければ -2、取れなければ -11)、*ents に
 * 取れたものの要素を組の順に並べたもの (free する)。成功なら 0 */
i64 lk_scan_get_many(const u64 *q, u64 k, i64 *cnt, u64 **ents);

/* shm.c: MAP_SHARED、SysV の shmat / shmdt */
/* MAP_SHARED の mmap。ydkrun など共有できないときは -ENOSYS (呼び出し元が私有の写像にする) */
i64 shm_mmap(u64 addr, u64 len, DWORD wprot, i64 flags, i64 fd, i64 off);
/* 読むだけのファイルの MAP_PRIVATE を共有の区画で写す (失敗したら負。呼んだ側が私有のコピーを作る)。direct なら
 * hostfs のファイルを Windows のファイルのまま写してよい (LK_SHM_DIRECT) */
i64 shm_mmap_private(u64 len, DWORD wprot, i64 fd, i64 off, int direct);
i64 shm_mmap_private_at(u64 addr, u64 len, DWORD wprot, i64 fd, i64 off);
/* 同じものを、私有の割り当て (ph_reserve_split の予約) の途中の [addr, addr+len) に置く (sys.c の seg_view)。何も
 * 変えずに断ったら -ENOSYS、割り当てを分けたが置けなかったらほかの負 (範囲は私有の予約に戻る) */
i64 shm_mmap_private_split(u64 addr, u64 len, DWORD wprot, i64 fd, i64 off);
/* 共有の写像 (MAP_SHARED | MAP_FIXED) を同じく私有の割り当ての途中に置く (sys.c の seg_shared)。返り値の意味は同じ */
i64 shm_mmap_split(u64 addr, u64 len, DWORD wprot, i64 flags, i64 fd, i64 off, int *lazy);
/* [addr, addr+len) の中にすっかり収まる、予約の途中に置いた共有のビューを外して私有の予約に戻す (MAP_FIXED で置き直す前) */
void shm_split_release(u64 addr, u64 len);
/* [addr, addr+len) が shm_mmap_private の範囲なら、書ける保護 *wprot を書き込み時コピーにして 1 (一部だけなら -1) */
int shm_priv_prot(u64 addr, u64 len, DWORD *wprot);
/* [lo, hi) にかかる shm_mmap_private のビューを同じ番地の私有のメモリに替える (all でなければ一部だけ覆うもの) */
int shm_priv_privatize(u64 lo, u64 hi, int all);
/* ELF のセグメントと bss の MAP_FIXED を、shm_mmap_private のビューの保護を変えるだけで済ませる (済めば 0) */
i64 shm_priv_overlay(u64 addr, u64 len, DWORD wprot, int anon, i64 fd, i64 off);
int shm_is_priv(u64 a);
/* [addr, addr+len) に共有の写像があれば外して 1。予約の途中に置いたビュー (shm_mmap_private_split) を外したら 2
 * (その範囲は私有の予約に戻る) */
int shm_munmap(u64 addr, u64 len);
i64 shm_msync(u64 addr, u64 len);
/* mprotect で書き込めるようにした: ファイルの写像なら msync / munmap で書き戻す */
void shm_mprotect(u64 addr, u64 len, DWORD wprot);
/* 共有の写像 [addr, addr+len) (shm_mmap が返したもの) を、後から書けるようにできないものにする (VM_MAYWRITE が無い) */
void shm_set_nowrite(u64 addr, u64 len);
/* [addr, addr+len) に書けるようにできない共有の写像がかかっているか */
int shm_nowrite(u64 addr, u64 len);
/* 共有の写像の mremap (ファイルの区画だけ。MREMAP_FIXED は無し) */
i64 shm_mremap(u64 addr, u64 old_len, u64 new_len, int maymove);
i64 shm_attach(i64 id, i64 addr, i64 flags);
i64 shm_detach(i64 addr);
/* プロセスが終わる前に、SysV とファイルの区画のハンドルを閉じて ydkd に数え直させる (写像はそのまま) */
void shm_exit(void);
/* addr が共有の写像の中なら 1 で、区画の番号と区画の中の位置 */
int shm_lookup(u64 addr, u64 *gid, u64 *off);
/* shm_lookup と同じだが、ロックを取れなければ (止めたスレッドが持っている) ms ミリ秒で諦めて -1 */
int shm_lookup_try(u64 addr, u64 *gid, u64 *off, unsigned ms);

/* ph.c: /dev/dxg を開いたプロセスの大きな PROT_NONE の予約を placeholder にして、途中に MAP_FIXED で
 * 私有の確保や共有の写像を置けるようにする (ROCm の WSL 版)。ph_reserve は使わないなら NULL。
 * ph_fixed_private は番地か負のエラー。ph_unmap_view と ph_munmap は placeholder の範囲なら 1 */
void ph_enable(void);
void *ph_reserve(u64 hint, u64 len);
int ph_overlaps(u64 addr, u64 len);
int ph_partial_priv(u64 addr, u64 len); /* 1 ならふつうの確保と同じ道で MAP_FIXED を重ねる */
i64 ph_fixed_private(u64 addr, u64 len, DWORD prot);
void *ph_map_view(HANDLE h, u64 voff, u64 at, u64 need, int *ro); /* *ro: 読むだけで写した (読むだけのハンドル) */
int ph_unmap_view(u64 base);
int ph_munmap(u64 addr, u64 len);
i64 ph_mprotect(u64 addr, u64 len, DWORD prot); /* 1 ならふつうの mprotect に任せる */
int ph_span(u64 a, u64 *lo, u64 *hi);           /* a を含む placeholder か穴の範囲。無ければ 0 */
/* どのプロセスでも: 途中を後からビューに置き換えられる予約 (無理なら NULL)、その途中を placeholder に戻す / 予約に
 * 戻す (できなければ 0)、戻した placeholder へのビュー (置けなければ予約に戻して NULL)、ビューを外して予約に戻す */
void *ph_reserve_split(u64 at, u64 len);
int ph_split(u64 addr, u64 len);
int ph_unsplit(u64 addr, u64 len);
void *ph_split_view(HANDLE h, u64 addr, u64 off, u64 len, int exec);
int ph_unsplit_view(u64 addr, u64 len);
void *ph_split_view_rw(HANDLE h, u64 addr, u64 off, u64 len, int *ro);
int ph_demand_ok(void);
void *ph_demand_reserve(u64 len);
int ph_demand_map(HANDLE h, u64 addr, u64 off, u64 len, DWORD prot);
void ph_demand_unmap(u64 base, u64 len);
/* ph.c: 予備のひな形の複製で動くプロセスの ASLR。lkr_aslr_seed は複製した子で呼び、Linux から見える確保の下限
 * (lkr_aslr_lo。0 なら Windows に任せる) をランダムに決める。aslr_alloc は VirtualAlloc(NULL, ...) の代わり、aslr_pick は
 * 番地を指定しないビューに渡す番地 (無ければ NULL) */
extern u64 lkr_aslr_lo;
void lkr_aslr_seed(void);
void *aslr_alloc(u64 len, DWORD type, DWORD prot);
void *aslr_pick(u64 len);

/* procmaps.c: /proc/self/maps を ydkproc が答える */
#define MAPS_NOT (1ll << 62)          /* maps_open: 自分の maps ではない (LKL に渡す) */
#define LKP_SLOT_BASE_ 0x600000000000ull /* src/lkp.h のスロットの範囲 (載せない) */
#define LKP_SLOT_SPAN_ (8192ull * (2ull << 20)) /* LKP_MAX_SLOTS * LKP_SLOT_SIZE */
void maps_note(u64 start, u64 len, const char *path, u64 off, u64 dev, u64 ino);
void maps_note_fd(u64 start, u64 len, int fd, u64 off);
int maps_file_of(u64 addr, char *path, size_t n, u64 *dev, u64 *ino);
/* elf.c: path の ELF の .eh_frame の関数の範囲 (ファイルの中の位置の [lo, hi) の組)。開き直したファイルの dev と ino が
 * 合わないか、読めなければ 0。gs.c が %gs の候補を絞るのに使う。.eh_frame の無い ART の oat なら、メソッドと
 * トランポリンの範囲を返して *oat を 1 にする (gs.c はその範囲ごとに走査し直す) */
size_t elf_fde_by_path(const char *path, u64 dev, u64 ino, u64 **out, int *oat);
size_t elf_fde_by_fd(int fd, u64 **out, int *oat); /* 同じく、開いている LKL の fd から */
int gs_is_active(void);
void maps_forget(u64 start, u64 len);
int maps_lookup(u64 addr, char *name, size_t n, u64 *off);
int maps_file_overlap(u64 start, u64 end, u64 *s, u64 *e);
void maps_note_special(u64 stack_low, u64 stack_high, u64 heap, u64 vdso);
i64 maps_open(i64 upath, i64 flags);
i64 maps_openat(i64 dirfd, i64 upath, i64 flags);
/* fd が作り直せる /proc のファイル (/proc/stat、/proc/meminfo) なら、いまの中身にする (先頭に戻すとき) */
void procfile_rewind(i64 fd);
/* dxg.c: /dev/dxg (GPU) を D3DKMT で。dxg_open は /dev/dxg でなければ MAPS_NOT */
i64 dxg_open(i64 upath, i64 flags);
int dxg_is_fd(i64 fd);
i64 dxg_ioctl(i64 fd, u64 cmd, i64 arg);
void dxg_preload(void);
int dxg_in_call(void);
void dxg_disable(void);
void dxg_fd_op(u64 nr, const i64 *a, i64 r);
/* Windows のイベント event が鳴ったら eventfd efd に 1 を書くよう ydkd に頼む (ydkrun は -ENOSYS) */
i64 lk_dxg_event(i64 efd, void *event);
/* /dev/dxg の共有の NT ハンドルを ydkd に預け、それを表す fd を返す。lk_dxg_import はその fd (ほかのプロセスから
 * 受け取ったものでもよい) の NT ハンドルを自分のプロセスに複製して返す (LKP_REQ_DXG_SHARE。ydkrun は -ENOSYS) */
i64 lk_dxg_share(void *nt, u64 size);
i64 lk_dxg_import(i64 fd);
/* lk_dxg_share の fd に付けた資源の大きさ (付けていなければ 0)。共有の fd でなければ -EINVAL (dmabuf の lseek。sys.c) */
i64 lk_dxg_size(i64 fd);
/* 共有の fd の NT ハンドルを返す ioctl (Weston の win32-gpu-rail が使う。dxg.c) */
#define YDK_DXG_IOC_NTHANDLE 0x80084770ull /* _IOR('G', 0x70, __u64) */
i64 dxg_nthandle_ioctl(i64 fd, i64 arg);
/* native_gpu: Windows の D3D12 の入口の関数を Linux のプログラムに渡したか (trap.c: その DLL の中の例外は SEH に任せる) */
int dxg_native_used(void);
/* native_gpu と kvm: fork の子で Windows の DLL を使えるように、親は fork の前に用意し (NLS を使っておく、KnownDlls の
 * ハンドルを継承させる、子に写らない区画を写す)、子は区画を戻す (rpc.c の lk_fork) */
void dxg_fork_before(void);
void dxg_fork_child(void);
/* 複製した子 (fork と予備のひな形) で win32k の syscall (D3DKMT) を使えるようにする */
void dxg_clone_child(void);
/* drm.c: /dev/dri/renderD128 (LKL の 226:128) の ioctl を答える。drm_is_ioctl は DRM の ioctl の番号で、fd がその
 * デバイスのとき真 */
int drm_is_ioctl(i64 fd, u64 cmd);
i64 drm_ioctl(i64 fd, u64 cmd, i64 arg);
/* virtgpu.c: YDK_VIRGL (受け側のソケット。start.c が環境変数から入れる) のプロセスは、renderD128 を virtio-gpu (virgl)
 * に見せて vtest の受け側に送る。vgpu_ioctl は扱ったら 1 (*ret)、vgpu_fd_op は close と dup を追う、vgpu_mmap_fd は
 * DRM の fd の mmap を資源の写しの memfd に替える (1 で *nfd、0 は関係なし、負はエラー) */
void vgpu_env(const char *path);
int vgpu_on(void);
int vgpu_is_fd(i64 fd);
int vgpu_ioctl(i64 fd, u64 cmd, i64 arg, i64 *ret);
void vgpu_fd_op(u64 nr, const i64 *a, i64 r);
int vgpu_mmap_fd(i64 fd, i64 off, i64 *nfd);
/* kvm.c: /dev/kvm (patches/lkl/0039) の ioctl を WHP で答える (YDK_KVM=1 のプロセスだけ)。kvm_ioctl は扱ったら 1 (*ret)、
 * kvm_fd_op は close、dup、close_range を追う、kvm_mmap_check は vCPU の fd の mmap なら 1 (sys.c が匿名の写像にして
 * kvm_mmap_done で知らせる。0 は関係なし、負はエラー)、kvm_cancel_thread は監視スレッドが KVM_RUN の中のスレッドを
 * 止める (止めたら 1) */
struct lthread;
int kvm_on(void);
int kvm_ioctl(i64 fd, u64 cmd, i64 arg, i64 *ret);
void kvm_fd_op(u64 nr, const i64 *a, i64 r);
int kvm_mmap_check(i64 fd, i64 off, u64 len);
void kvm_mmap_done(i64 fd, u64 addr);
int kvm_cancel_thread(struct lthread *t);
void kvm_after_fork(void); /* sys_after_fork から */
/* kvm_irq.c: write(2) が KVM_IRQFD の eventfd なら GSI を鳴らす (write はそのまま続ける) */
int kvm_write_hook(i64 fd, i64 buf, i64 len);
/* binder.c: binder の写像 (patches/lkl/0037、internal/android.md)。binder_is_dev は binderfs のデバイスか、binder_map は
 * sys.c が予約だけの匿名の写像を作った後でカーネルに知らせる、binder_unmap は munmap と MAP_FIXED の上書き、
 * binder_overlaps は写像にかかるか (mprotect の PROT_WRITE、mremap を断る)、binder_write_read は BINDER_WRITE_READ */
int binder_is_dev(u64 rdev);
i64 binder_map(u64 addr, u64 len, i64 fd);
void binder_unmap(u64 addr, u64 len);
int binder_overlaps(u64 addr, u64 len);
int binder_span(u64 a, u64 *lo, u64 *hi);
void binder_after_fork(void);
i64 binder_write_read(i64 fd, i64 uarg);
#define BINDER_WRITE_READ_IOC 0xc0306201u /* _IOWR('b', 1, struct binder_write_read) */
/* ydkd のデバッガに、このプロセスの Linux のコードの同期的な例外を最初の機会で受けてもらう (LKP_REQ_DEBUG) */
i64 lk_debug_me(u64 teb_off, u64 trap, u64 kstack_size);
/* trap.c: Go のコードを読み込んだら呼ぶ (1回だけ頼む。fork の子は、デバッグのポートを引き継げばそのまま) */
void trap_debug_request(void);
void lkr_dbg_sigtrap(void);
/* Windows のメモリの量 (バイト。/proc/meminfo と sysinfo に見せる) */
void win_meminfo(u64 *total, u64 *avail, u64 *swap_total, u64 *swap_free);
/* Windows のプロセス proc のメモリ (util.c。ydkd と ydkrun が LKL の task_mem に答える)。0 か負のエラー */
struct lkl_task_mem;
int win_task_mem(HANDLE proc, struct lkl_task_mem *mem);
/* Linux のコードをまだ動かしていないプロセスの VirtualSize を、VmSize から引く Windows の分として覚える (最小を使う) */
void win_task_mem_base(HANDLE proc);
int win_task_mem_has_base(void); /* win_task_mem_base でもう測ったか */
/* start.c: 最初のスレッドに積んだ auxv のコピー (/proc/self/auxv) */
extern u64 lkr_auxv[64];
extern size_t lkr_auxv_len;
/* Windows の論理プロセッサの数 (sys.c。Linux のプログラムに見せる CPU の数) */
int ncpu_count(void);
/* sys.c: タスクの CPU 時間を LKL に知らせる (1: 終わるプロセスの全体、0: 終わるスレッド、2: 動いているスレッド) */
void sys_report_cputime(int whole);
/* sys.c: 終わるスレッドの CPU 時間 (100ns) を数え、知らせ済みに足す (知らせるのは exit の要求で。lk_thread_exit_call) */
void sys_thread_exit_cputime(u64 *ut, u64 *st);
/* sys.c: RLIMIT_CPU を LKL から読み直す (起動したときと変えたとき) */
void sys_rlimit_cpu_refresh(void);

/* elf.c */
int elf_load(const char *path, struct linux_image *img);
/* xfd が 0 以上なら、実行ファイルを path で開かずにその fd から読み込む。ifd が 0 以上ならインタプリタ (PT_INTERP) も
 * そこから (ydkd が LKL の持つものから作った fd) */
int elf_load_fd(const char *path, int xfd, int ifd, struct linux_image *img);
/* 書き換えた syscall 命令の番地か / Linux のコード領域 (読み込んだ ELF、mmap(PROT_EXEC)) の中か */
int elf_is_syscall_site(u64 addr);
int elf_in_code(u64 addr);
/* ファイルを mmap(PROT_EXEC) した範囲 (まだ書き込める状態) の syscall 命令を書き換えて登録する */
void elf_scan_mapping(int fd, u64 addr, u64 len, u64 off);
/* munmap などで外した範囲のコード領域を消す */
void elf_forget(u64 addr, u64 len);
/* fork の前後 (1 で取り、0 で放す)。書き換えの途中で子ができないように */
void elf_fork_lock(int lock);

/* trap.c */
void trap_init(const struct linux_image *img);
void trap_set_fsbase(u64 v);
u64 trap_get_fsbase(void);
void trap_exit_thread(int code) __attribute__((noreturn));

/* sys.c: args は rdi, rsi, rdx, r10, r8, r9 の順 */
i64 sys_call(u64 nr, const i64 *args);
void sys_init(const struct linux_image *img);
/* elf_load の前に呼ぶ (sys_mmap_raw などを使えるようにする) */
void sys_early_init(void);
/* Linux のプログラムの mmap / mprotect / munmap と同じ処理 (elf.c が ld.so を写す) */
i64 sys_mmap_raw(u64 addr, u64 len, i64 prot, i64 flags, i64 fd, i64 off);
i64 sys_mprotect_raw(u64 addr, u64 len, i64 prot);
i64 sys_munmap_raw(u64 addr, u64 len);
/* 空いている addr (64KB 境界) に読むだけのファイルの区画のビューを置く (elf.c が ET_EXEC を写す) */
i64 sys_mmap_view_at(u64 addr, u64 len, i64 prot, i64 fd, i64 off);
void sys_after_fork(void); /* fork の子で呼ぶ (ITIMER_VIRTUAL / PROF は引き継がない) */
/* sys.c: 遅延コミット (予約だけにした読み書きできる匿名の写像)。
 * mem_lazy_fault: アクセス違反の番地 addr (kind は ExceptionInformation[0]) が遅延の範囲ならコミットして 1。
 * mem_commit_range: 範囲の遅延のページを今コミットする (カーネルモードで読み書きする Windows の API に渡す前)。
 * mem_commit_stack: 新しいスタック (clone の newsp) の下をコミットする。mem_lazy_off: 全部コミットしてやめる。
 * mem_query: VirtualQuery と同じだが、遅延の範囲はコミット済み (覚えた保護) に見せる。
 * mem_fork_lock: fork の前後 (1 で取り、0 で放す。子は sys_after_fork が作り直す)
 * mem_commit_low: Windows のコミットの残りが、want を使うと上限の 1/16 (1GB 以上) を切るなら 1 (確保を断る) */
int mem_commit_low(u64 want);
int mem_lazy_fault(u64 addr, u64 kind);
void mem_commit_range(u64 addr, u64 len);
void mem_commit_stack(u64 sp);
/* スタックを syscall のたびに伸ばす (sys.c)。mem_stack_lazy: スレッドが Linux のコードを始める前に、そのスレッド (t) の
 * スタック (sp) の下を遅延にする。mem_stack_check: syscall の入口で、rsp の下の余白が少なければコミットする */
struct lthread;
void mem_stack_lazy(struct lthread *t, u64 sp);
void mem_stack_grow(struct lthread *t, u64 rsp);
void mem_stack_stop(void);              /* このプロセスでやめる (今のスレッドは今、ほかは次の syscall で全部コミット) */
void mem_stack_unlazy(struct lthread *t);
void mem_stack_teb_restore(struct lthread *t); /* スレッドの終わりに TEB の DeallocationStack を戻す */
void mem_stack_enter(struct lthread *t);
/* fork の子と書き込み時コピーで共有する私有のメモリ (sys.c の cow) */
int mem_cow_fault(u64 addr, u64 kind);
DWORD mem_cow_prot(u64 a);
void mem_cow_stack(u64 lo, u64 hi);
int thread_stack_hit(u64 lo, u64 hi); /* thread.c */
extern int lkr_stk_stop;
#define mem_stack_check(t, rsp)                                                                                         \
	do {                                                                                                            \
		struct lthread *t_ = (t);                                                                               \
		u64 r_ = (rsp);                                                                                         \
		if (t_ && t_->stk_commit && lkr_stk_stop)                                                              \
			mem_stack_unlazy(t_);                                                                           \
		if (t_ && t_->stk_commit && r_ >= t_->stk_lo && r_ < t_->stk_top &&                         \
		    (r_ < t_->stk_commit || r_ - t_->stk_commit < t_->stk_grow / 2))                                         \
			mem_stack_grow(t_, r_);                                                                         \
		if (t_ && t_->stk_commit)                                                                               \
			mem_stack_enter(t_);                                                                            \
	} while (0)
/* TEB の StackLimit を 0x10000 に戻す (カーネルがガードページでスタックを伸ばすと書き換える。trap.c の kstack_enter) */
static inline void mem_stack_limit(void)
{
	u64 sl;
	__asm__ volatile("mov %%gs:0x10, %0" : "=r"(sl));
	if (sl != 0x10000)
		__asm__ volatile("movq $0x10000, %%gs:0x10" : : : "memory");
}
void mem_lazy_off(void);
void mem_lazy_forget(u64 addr, u64 len); /* 範囲を遅延の表から外す (解放する前に) */
/* 予約だけの共有の区画のビューを遅延の範囲にする / 保護を変える / コミット済みの所だけコピーする (sys.c) */
void mem_lazy_view(u64 lo, u64 hi, DWORD prot, int commit);
void mem_demand_view(u64 lo, u64 hi, DWORD prot, u64 gid, u64 goff, HANDLE h);
void mem_protect_range(u64 lo, u64 hi, DWORD prot);
void mem_copy_committed(void *dst, u64 a, u64 n);
/* jit.c: 遅延のコミットで [lo, hi) が使えるようになった (書く側のビューの見張りを付け直す) */
void jit_lazy_committed(u64 lo, u64 hi);
/* jit.c: jit_pair で見つけた W を読むだけにする (shm.c が自分の錠を放してから呼ぶ) */
void jit_pair_flush(void);
int mem_query(u64 addr, MEMORY_BASIC_INFORMATION *mi);
void mem_fork_lock(int lock);
/* trap.c: ydkd のデバッガが例外を最初の機会で受けている (Go のプロセス) */
int trap_debugged(void);
/* procmaps.c: 最初のスレッドのスタック (Windows のスレッドのスタック) の中か */
int maps_in_main_stack(u64 addr);

/* vdso.c: 自前の vDSO と時計 */
void vdso_init(void);      /* LKL の MONOTONIC と REALTIME の差を読む (最初のスレッドで、エントリの前に) */
u64 vdso_image(void);      /* AT_SYSINFO_EHDR に渡す ELF のイメージ */
/* syscall が終わるたびに 1 増える (sys_call)。粗い時計の控えを捨てる印。どのスレッドも書くので、読むだけの値と
 * キャッシュラインを分ける */
struct vdso_gen {
	u32 v;
	u8 pad[60];
} __attribute__((aligned(64)));
extern struct vdso_gen vdso_gen;
i64 vdso_clock_gettime(i64 clk, i64 ts);
i64 vdso_gettimeofday(i64 tv, i64 tz);
i64 vdso_time(i64 t);
i64 vdso_clock_getres(i64 clk, i64 res);
i64 vdso_getcpu(i64 cpu, i64 node);

/* fast.c */
extern int lkr_nofast;
/* [lo, hi) のコード領域の syscall 命令 (すでに cc 90) のうち、直前が mov $imm32,%eax のものを
 * 速い経路にする。速い経路にした数を返す */
size_t fast_install(u64 lo, u64 hi, const u64 *syscall_sites, size_t n);
/* sys.c: 速い経路では処理できず int3 でやり直させる syscall か */
int sys_needs_ctx(u64 nr, const i64 *args);
/* fast.c: ip がトランポリン (速い経路、g の読み書き) の中か */
int fast_in_tramp(u64 ip);
/* fast.c: syscall 命令 site を速い経路でやり直すときの飛び先 (rax = 番号で)。速い経路でなければ 0 */
u64 fast_restart_target(u64 site);
void fast_forget(u64 lo, u64 hi);
/* Go の g の読み出し (elf.c の FS_*) を、%fs を使わずに FS base の値から読み書きするスタブに替える */
size_t fs_install(u64 lo, u64 hi, const u64 *sites, size_t n);
/* elf.c: p が mov %fs:(%base),%reg か mov %reg,%fs:(%base) (64 REX.W 8b/89 modrm=00) なら長さ (4、base が r12 で
 * SIB の付くものは 5)、違えば 0。reg、base、書き込みか (89) を返す (NULL なら返さない) */
int fs_movbase(const u8 *p, int *reg, int *base, int *store);

/* gs.c: arch_prctl(ARCH_SET_GS) と %gs の命令の書き換え (internal/gs.md) */
extern u32 lkr_gs_teb;               /* %gs のベースを入れた TLS の枠の TEB の中の位置。0 なら無し */
i64 gs_arch_prctl_set(u64 v);        /* ARCH_SET_GS。初めてなら読み込み済みのコードを書き換える */
u64 gs_get(void);                    /* ARCH_GET_GS */
void gs_set_thread(u64 v);           /* 呼んだスレッドの値 (clone の子が親の値を受け継ぐ) */
u64 gs_redirect(u64 ip);             /* VEH: #UD か int3 の ip が書き換えた所なら、トランポリンの中の飛び先 */
/* elf.c: 走査したコードの範囲 (patch_lock の下)。id はファイルの同一性 (走査のキャッシュが返したもの。無ければ NULL)、
 * off はファイルの中の位置。fde は .eh_frame の関数の範囲 (ファイルの中の位置の [lo, hi) を nfde 組、lo の順。無ければ
 * NULL で、%gs の候補を絞らない)。gs.c は範囲にかかる分を写して持つ。fd は範囲の中身のファイル (LKL の fd。無ければ -1)
 * で、すぐ書き換えるときに関数の範囲を読み直すのに使う (mmap の途中で、まだ /proc/self/maps に載っていない) */
void gs_note_range(u64 addr, u64 len, const u64 *id, u64 off, const u64 *fde, size_t nfde, int fd);
void gs_forget(u64 lo, u64 hi);      /* elf.c: コードが外された (patch_lock の下) */
/* jit.c: 実行時に作られたコード [a, a+len) (ART の JIT のメソッド) の %gs の命令を書き換える (patch_lock の下)。数を返す */
size_t gs_patch_code(u64 a, u64 len);
size_t gs_count_code(u64 a, u64 len, u64 *first);

/* jit.c: ART の JIT が作るコードの %gs の命令を書き換える (internal/gs.md の「JIT」)。jit_pair は shm.c が、実行する写像
 * [xaddr, xaddr+len) (区画の位置 goff、それを重ねたビューの先頭 dlo) と同じ区画の書ける写像を見つけたとき。
 * jit_write_fault は VEH (書き込みの例外なら 1)、jit_commit は membarrier(SYNC_CORE)、jit_mprotect は do_mprotect、
 * jit_forget はビューを外したとき */
void jit_pair(u64 xaddr, u64 len, u64 goff, u64 dlo, u64 waddr, u64 wlen, u64 woff);
int jit_write_fault(u64 addr, u64 kind);
void jit_commit(void);
void jit_mprotect(u64 addr, u64 len, DWORD wprot);
void jit_forget(u64 addr, u64 len);

/* start.c: 初期スタックを組んでエントリに飛ぶスレッドを作る。execfn は AT_EXECFN (execve に渡された名前。NULL なら
 * argv[0])、rpc はそのスレッドの通信路 */
void *linux_start(struct linux_image *img, const char *execfn, int argc, char **argv, char **envp, void *rpc);

/* --- スレッド (thread.c) ----------------------------------------------------- */
/* sigframe の組み立て用のバッファ。VEH が rsi に番地を入れ、lkr_sig_tramp が rsp の位置にコピーする */
struct sigtramp {
	u64 len, rdi, rsi, rdx, handler;
	u8 buf[4096] __attribute__((aligned(64)));
};

/* Linux のスレッド1つ分の状態 */
struct lthread {
	struct lthread *next;
	long tid;                 /* LKL のタスクの tid */
	void *rpc;                /* 通信路 (lk_thread_*) */
	HANDLE handle;            /* このスレッド (監視スレッドが止めるのに使う) */
	void *monitor;            /* 監視スレッド (非同期の配送、futex の中断。signal.c の struct mon。使い回す) */
	HANDLE sig_evt;           /* 通信路にシグナルが届いたときに鳴る */
	HANDLE futex_evt;         /* futex の待ちを起こす (起こされたとき、シグナルが来たとき) */
	HANDLE futex_timer;       /* futex の時間切れ */
	volatile int in_futex;    /* futex で待っている (監視スレッドが見る) */
	void *volatile in_kvm;    /* KVM_RUN でゲストを動かしている vCPU (kvm.c。監視スレッドが止める) */
	volatile int in_sys;      /* syscall の処理中 (戻るときに local_sig を受け取る。監視スレッドが見る) */
	volatile int exiting;     /* 終わろうとしている (監視スレッドを止める) */
	int dying;                /* 終わりの処理に入った (thread_post_local が選ばない。一覧のロックの下で立てる) */
	u64 cpu_seen[2];          /* thread_post_local が前に見た CPU のサイクル数 (ITIMER_VIRTUAL、PROF ごと) */
	u64 cpu_report_at;        /* CPU 時間を LKL に前に知らせた時刻 (GetTickCount64。sys.c) */
	u64 base_k, base_u;       /* 始めたときの Windows のスレッドの CPU 時間 (100ns。スレッドを使い回すので引く。thread_times) */
	u64 base_cyc;             /* 同じく CPU のサイクル数 (CLOCK_THREAD_CPUTIME_ID。vdso.c の cpu_ns) */
	u64 exit_cpu[2];          /* 終わるスレッドのユーザーとカーネルの CPU 時間 (100ns。exit の要求に載せる。sys_thread_exit_cputime) */
	volatile int released;    /* 終わった後、Windows のスレッドが exit_stack を離れた (使い回すとき。reap が解放してよい) */
	u64 clear_child_tid;      /* set_tid_address / CLONE_CHILD_CLEARTID */
	u64 robust_head;          /* set_robust_list (futex.c が終わるときにたどる) */
	struct _CONTEXT *ctx;     /* int3 の経路で処理中の syscall の CONTEXT (clone が使う)。速い経路では NULL */
	u64 fast_nr;              /* 速い経路でいま処理している syscall */
	u64 sys_rsp;              /* いま処理している syscall の Linux のスタックの rsp (sigaltstack が見る) */
	/* syscall のたびに伸ばすスタック (sys.c の mem_stack_lazy)。[stk_lo, stk_commit) は遅延、[stk_commit, stk_top) は
	 * コミット済み。stk_commit が 0 なら扱っていない */
	u64 stk_lo, stk_top, stk_commit;
	u64 stk_grow; /* syscall のときに rsp の下をこれだけコミットしておく (スタックの大きさの 1/8、256KB〜1MB) */
	u64 stk_dealloc; /* 書き換える前の TEB の DeallocationStack (スレッドの終わりに戻す。0 なら書き換えていない) */
	u64 stk_dl;      /* 次の syscall の入口で TEB の DeallocationStack にする値 (0 なら無し) */
	u64 sys_ip;               /* いま処理している syscall の命令の次の番地 (seccomp_data の instruction_pointer) */
	/* seccomp (seccomp.c)。sc_mode は 0 (無し)、1 (strict)、2 (フィルタ)。ほかのスレッドの TSYNC も書く */
	struct sc_filter *sc;
	int sc_mode;
	volatile int sc_nnp;      /* no_new_privs のスレッドの TSYNC を受けた: 次の syscall の前に自分の no_new_privs を立てる */
	/* シグナル (signal.c)。処理方法 (sigaction) はプロセスで共有、ここにあるのはスレッドごとのもの */
	u64 blocked;
	u64 lkl_mask;             /* LKL のタスクにいま入っているマスク */
	u64 saved_mask;           /* sigsuspend などの一時的なマスクの前の値 */
	int saved_valid;
	u64 pending;              /* LKL から受け取り、まだ配送していないもの */
	volatile u64 local_sig;   /* ydkproc の中で起きたシグナル (ITIMER_VIRTUAL / PROF。thread_post_local) */
	volatile u64 local_info_set; /* local_sig のうち、siginfo を local_info に用意したもの (thread_post_info) */
	u8 local_info[65][128];
	volatile int busy;        /* 配送中 (sigframe を書いている間の例外で入れ子にならないように) */
	struct {
		u64 sp;
		u32 flags;
		u64 size;
	} altstack;
	volatile int async_pending;
	u8 pinfo[65][128];
	CONTEXT async_ctx;        /* 監視スレッドが止めたときの状態 */
	struct sigtramp tramp;
	/* syscall と例外を処理するスタック (Linux のカーネルスタックにあたる。trap.c)。Linux のスタックは
	 * 小さいことがある (Go のゴルーチンは数 KB) ので、ydkproc の C のコードはそこで動かさない */
	u8 *kstack;
	int veh_depth;            /* VEH の入れ子の深さ (trap.c) */
	u64 veh_first[6];         /* 一番外側の例外: コード、rip、rsp、番地、[rsp]、[rsp + 8] */
	/*
	 * vfork の子 (thread.c の thread_vfork): 親のプロセスの中のスレッドで、LKL では別のプロセス。スレッドの一覧 (threads) と
	 * nthreads には入れず、終わるときは自分だけを片付けて親を起こす (vfork_done)。sigacts はシグナルの処理方法のコピー
	 * (signal.c。NULL ならプロセスのもの)
	 */
	int vfork;
	int vfork_files;           /* vfork の子が CLONE_FILES で fd の表を親と共有している */
	long vk_pid;               /* 親の中で動かしている子の、親から見える pid (thread_vkid_pid) */
	volatile int vfork_ending; /* 片付けに入った (スロットの dead を見ても入れ子にしない) */
	HANDLE vfork_done;         /* 子が execve か終わったら鳴らす (親が持つ)。clone(CLONE_THREAD|CLONE_VFORK) のスレッドも */
	struct lthread *vnext;     /* vfork の子の一覧 (fork の子がそのスロットを外すため) */
	void *sigacts;
	/* LKL の粗い時計 (CLOCK_REALTIME_COARSE、CLOCK_MONOTONIC_COARSE) の控え (vdso.c)。値、取った Windows の時刻、
	 * 取る前の vdso_gen */
	i64 crs_ns[2], crs_at[2];
	u32 crs_gen[2];
	/* i386 のプログラム (ia32.c): set_thread_area の枠 (GDT の 12〜14) のベースと、使っているか。clone は親のものを受け継ぐ */
	u32 ia32_tls[3];
	u8 ia32_tls_set[3];
	int ia32_settls_idx;      /* clone の CLONE_SETTLS の user_desc の枠 (0〜2。ia32.c が入れ、thread_clone が見る) */
	int ia32_gs_idx;          /* いま %gs に入っている枠 (0〜2。gs32.c) */
	u64 ia32_unmap_at, ia32_unmap_len; /* 例外の記録が載っている自分のスタックの munmap。exit のときに外す (ia32.c) */
	/* 終了処理用のスタック。clear_child_tid に 0 を書くと glibc はこのスレッドのスタックを使い回すので、
	 * 書く前にここへ移る (Linux ではカーネルが最後に書く) */
	u8 exit_stack[64 << 10] __attribute__((aligned(16)));
};
extern __thread struct lthread *lkr_cur;

/* trap.c: 処理用のスタック */
#define KSTACK_SIZE (256u << 10)
extern u32 lkr_kstack_teb;   /* そのスタックの上端を入れた TLS の枠の TEB の中の位置 (fast.c の asm が読む)。0 なら無し */
extern u32 lkr_fs_teb;       /* Linux のスレッドの FS base を入れた TLS の枠の TEB の中の位置。0 なら無し */
extern u32 lkr_scratch_teb;  /* g の書き込みのスタブ (fast.c) が rax を退避する TLS の枠の位置 */
int kstack_tls_init(void);
int kstack_alloc(struct lthread *t);
void kstack_free(struct lthread *t);
void kstack_enter(struct lthread *t); /* 呼んだスレッドの処理用のスタックを t のものにする */
void trap_reset_thread(void);         /* FS base と処理用のスタックの TLS を空にする (Windows のスレッドを使い回すとき) */
/* Linux のスレッド t の CPU 時間 (100ns。h はその Windows のスレッド)。使い回した Windows のスレッドの前の分を引く */
int thread_times(struct lthread *t, HANDLE h, u64 *k, u64 *u);
u64 kstack_top(void);                 /* 呼んだスレッドの処理用のスタックの上端 (16 バイト境界)。0 なら無し */
/* 処理用のスタックから、中で例外を投げて受ける Windows の DLL を呼ぶ間、TEB の StackBase を処理用のスタックまで広げる
 * (例外の受け手を探せるように。trap.c)。leave には enter が返した値を渡す */
void *kstack_seh_enter(void);
void kstack_seh_leave(void *old);

/* 最初の Linux のスレッド (呼んだスレッド) を登録する。rpc は通信路 */
void thread_init_main(void *rpc);
/* clone(CLONE_THREAD)。lkr_cur->ctx (親の CONTEXT) が要る。子の tid か負のエラー */
i64 thread_clone(u64 flags, u64 newsp, u64 ptid, u64 ctid, u64 tls);
/* exit: スレッドを終える。最後のスレッドなら lk_exit */
void thread_exit(int code) __attribute__((noreturn));
/*
 * vfork (CLONE_VM | CLONE_VFORK) の子を、このプロセスの中の新しいスレッドで動かし、子が execve か終わるまで待つ。
 * CLONE_VFORK の無い CLONE_VM だけの子も同じく動かし、こちらは待たない。
 * lkr_cur->ctx (親の CONTEXT) が要る。子の pid か負のエラー。clear_sighand は clone3 の CLONE_CLEAR_SIGHAND。
 * 使えないとき (ydkrun、トレースされている、YDK_NOVFORK) は thread_vfork_ok が 0 で、呼ぶ側は fork にする
 */
int thread_vfork_ok(u64 flags, u64 newsp);
extern int lkr_novfork;
/* futex.c: FUTEX_WAIT で眠る前に回る長さ (TSC のサイクル。環境変数 YDK_FUTEX_SPIN) */
extern u64 lkr_futex_spin;
i64 thread_vfork(u64 flags, u64 newsp, u64 ptid, u64 ctid, u64 tls, int clear_sighand);
/* pid (親から見える pid) が、このプロセスの中で動かしている CLONE_VM / vfork の子 (thread_vfork) か */
int thread_vkid_pid(long pid);
/* vfork の子のスレッドを終える (how 0: exit / exit_group、1: execve が成功した)。親を起こす */
void thread_vfork_end(int code, int how) __attribute__((noreturn));
/* fork の子で呼ぶ (呼んだスレッドだけが残る) */
void thread_after_fork(void);
/* fork の前後 (1 で取り、0 で放す。親と子の両方で放す)。終わるスレッドがスロットを閉じてから一覧を外れるまでの間に
 * 子ができないように */
void thread_fork_lock(int lock);
/* 最初のスレッドが exit で終わった (ほかのスレッドは続いている) */
int thread_leader_exited(void);

/* thread.c: スレッドの一覧のロック (1 で取り、0 で放す) と一覧の先頭 (ロックの下で next でたどる)。seccomp の TSYNC が
 * 使う (一覧に入るときに親のフィルタを受け継ぐ thread_link と競らないように)。thread_count はプロセスのスレッドの数 */
void thread_list_lock(int lock);
struct lthread *thread_list_first(void);
int thread_count(void);

/* seccomp.c */
extern int lkr_noseccomp; /* YDK_NOSECCOMP (sys_init が読む): seccomp の無い Linux に見せる */
/* syscall の入口 (sys.c の sys_call。lkr_cur->sc_mode が 0 でないときだけ呼ぶ)。syscall を行うなら 0、行わずに *ret を
 * 返すなら 1 (TRAP なら *ret は syscall の番号で、SIGSYS を保留にしてある)。プロセスやスレッドを終わらせるときは戻らない */
int sc_check(u64 nr, const i64 *args, i64 *ret);
i64 sc_seccomp(u64 op, u64 flags, u64 uargs);  /* seccomp(2) */
i64 sc_prctl(u64 option, u64 mode, u64 filter); /* PR_GET_SECCOMP (21)、PR_SET_SECCOMP (22) */
/* 新しいスレッドに親のフィルタを受け継がせる。parent が NULL なら execve で受け取ったもの (最初のスレッド) */
void sc_inherit(struct lthread *child, const struct lthread *parent);
/* execve で ydkd に渡す形に書く (長さ、無ければ 0、room に入らなければ -1) / 新しい ydkproc で読む (壊れていれば -1) */
i64 sc_exec_put(u8 *dst, u64 room);
int sc_exec_get(const u8 *src, u64 len);

/* futex.c (プロセスの中だけ) */
i64 futex_call(const i64 *args);
void futex_robust_exit(struct lthread *t); /* robust list の futex に FUTEX_OWNER_DIED を立てる */
void thread_robust_exit_all(void);         /* thread.c: exit_group の前に全部のスレッドで */
/* ydkd に終わらされる前 (lk_kill_robust_requested): 立てるだけで起こさず、待っているものがいた共有の futex を
 * wake[*n] から足す (max まで)。プロセスの中の futex は、プロセスごと終わるので起こさない */
void futex_robust_kill(struct lthread *t, u64 (*wake)[2], int *n, int max);
void thread_robust_kill(void); /* thread.c: ほかのスレッドを止めて全部のスレッドで futex_robust_kill し、ydkd に返す */
void thread_robust_exec(void); /* thread.c: execve の成功の後に、同じことを exec したスレッドから */
struct lthread *thread_find(long tid);     /* thread.c: このプロセスのスレッド (無ければ NULL) */
int futex_wake(u64 addr, int n, u32 bitset);
void futex_thread_cleanup(struct lthread *t);
void futex_after_fork(void);

/* signal.c */
/* 処理方法とマスクを LKL のタスクから読む (execve の後と最初のプロセス) */
void sig_init_from_lkl(void);
/* 新しいスレッドの状態 (マスクは親から受け継ぐ) */
void sig_init_thread(struct lthread *t, const struct lthread *parent);
void sig_clear_handlers(void); /* clone3 の CLONE_CLEAR_SIGHAND */
/* vfork の子の処理方法: いまの (呼んだスレッドの) 処理方法のコピーを作る / 捨てる (t->sigacts) */
void *sig_actions_copy(void);
void sig_actions_free(struct lthread *t);
/* fork の子が vfork の子のスレッドだった: コピーをプロセスの処理方法にする */
void sig_actions_adopt(struct lthread *t);
/* thread.c: プロセスあてのシグナル s を ydkproc の中から送る (LKL を通さない)。cpu は CPU 時間のタイマーのとき
 * 1 (ITIMER_VIRTUAL) か 2 (ITIMER_PROF) で、CPU を使ったスレッドに送る */
void thread_post_local(int s, int cpu);
/* thread.c: siginfo 付きのシグナル s を ydkproc の中から送る (POSIX の CPU 時間のタイマー)。tid が 0 ならプロセスあて。
 * 送れなければ (スレッドが無い) -1 */
int thread_post_info(long tid, int s, const u8 *info);
/* thread.c: スレッドが使った CPU 時間 (100ns。ユーザー + カーネル)。スレッドが無ければ ~0 */
u64 thread_cpu_time(long tid);
int cpu_cyc_ns(u64 cyc, u64 *ns); /* vdso.c: CPU のサイクル数を ns に (TSC の速さが分からなければ 0) */
/* 非同期の配送のための監視スレッドを起こす / 止める */
void sig_monitor_start(struct lthread *t);
void sig_monitor_stop(struct lthread *t);
/* 監視スレッドに止まるように知らせるだけ (待たない)。sig_monitor_stop は後で (通信路を閉じる前に) 呼ぶ */
void sig_monitor_stop_begin(struct lthread *t);
/* fork の子で呼ぶ (保留中のシグナルを捨て、監視スレッドを作り直す) */
void sig_after_fork(void);
/* シグナルの syscall。扱ったら 1 を返し *ret に結果 */
int sig_syscall(u64 nr, const i64 *args, i64 *ret);
/* 配送が要るシグナル (ハンドラか、既定の動作が終了) があるか */
int sig_actionable(void);
/* VEH の中で、保留中のシグナルを1つ配送する。from_syscall なら c は syscall から戻るところで、
 * Rax が結果 (中断なら -ERESTART*)、sysnr がその syscall */
void sig_deliver(struct _CONTEXT *c, int from_syscall, u64 sysnr);
/* rt_sigreturn (VEH の中) */
void sig_sigreturn(struct _CONTEXT *c);
/* 例外を同期のシグナルとして配送する。ハンドラが無ければ死ぬ (sig_handled で先に分かる) */
void sig_force(struct _CONTEXT *c, int sig, int code, u64 addr);
int sig_handled(int sig);
/* seccomp の SECCOMP_RET_TRAP: SIGSYS (si_code SYS_SECCOMP) を保留にする。ブロックか無視か既定の動作なら死ぬ */
void sig_seccomp_trap(u64 nr, u32 data, u64 ip);
/* 非同期の配送: 監視スレッドが止めて書き換えたスレッドが VEH に来たとき、元の状態に戻す */
void sig_async_restore(struct _CONTEXT *c);
/* ppoll / pselect6 の一時的なマスク */
void sig_tempmask_begin(u64 mask);
void sig_tempmask_end(i64 ret);
/* 中断の戻り値か */
static inline int sig_is_restart(i64 r)
{
	return r <= -512 && r >= -516;
}

/* trap.c / fast.c の印 (この番地の int3 は VEH が特別に扱う) */
void lkr_fast_sigtrap(void);
void lkr_async_sigtrap(void);
