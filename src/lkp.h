/*
 * ydkd と ydkproc の間の取り決め。
 *
 * Linux のスレッドごとに「スロット」(slot) を1つ持つ。スロットはページファイルを裏付けにした共有メモリで、
 * ydkd と ydkproc の両方で同じ仮想アドレス (LKP_SLOT_BASE + 番号 * LKP_SLOT_SIZE) に置く。
 * ydkproc は syscall の引数のバッファをスロットのデータ部にコピーし、ポインタをデータ部の中を指すように
 * 書き換えてから送る。ydkd は受け取った値をそのまま LKL に渡せる (LKL は nommu で、
 * copy_from_user は memcpy なので、ydkd の中で有効なアドレスでなければならない)。
 *
 * 往復: ydkproc が nr/args を書いて req_seq を1増やす。ydkd は LKL を呼んで ret を書き、
 * resp_seq を req_seq と同じ値にする。待つ側はまず rdtsc で測りながら短くスピンし、来なければ
 * *_waiting を立ててからイベントで眠る。知らせる側は seq を書いた後に *_waiting を見て、
 * 立っていればイベントを鳴らす (どちらも seq_cst なので、取りこぼしは起きない。余分に鳴った
 * イベントは、待つ側が seq を見直すので害がない)。
 */
#pragma once
#include <windows.h>
#include <x86intrin.h>
#include <stdint.h>

#define LKP_SLOT_BASE 0x600000000000ull  /* Linux のプログラムも Windows も普通は使わない高い番地 */
#define LKP_SLOT_SIZE (2ull << 20)
/* Linux のスレッドの数の上限 (全プロセスの合計)。LKL の threads-max (8048) とユーザーごとの RLIMIT_NPROC (4024) より
 * 大きくして、Linux と同じくカーネルの上限が先に EAGAIN を返すようにする。1024 では、サイトごとにプロセスを分ける
 * Firefox がタブ 30 個ほどで届き、新しいプロセスもスレッドも作れなくなった (SandboxBroker の thread creation failed)。
 * スロットは SEC_RESERVE の区画で、触った 64KB の区切りだけをコミットする (lkp_slot_commit)。前は 2MB を全部コミット
 * していて、Waydroid のスレッド 1,062 本で 2.1GB だった。src/runtime/runtime.h の LKP_SLOT_SPAN_ も
 * 同じ値で (ydkd/server.c で確かめる) */
#define LKP_MAX_SLOTS 8192
#define LKP_HDR_SIZE 4096ull
#define LKP_DATA_SIZE (LKP_SLOT_SIZE - LKP_HDR_SIZE)

/* 待つ側のスピンの長さ (TSC のサイクル数。3GHz で約 30µs) */
#define LKP_SPIN_CYCLES 100000ull
/* 時間がかかると分かっている要求 (スレッドの作成。ydkd で 80µs ほど) と、作ったばかりのスレッドの最初の要求を待つときの
 * スピンの長さ (約 150µs)。眠ると起こされるまでに 20〜40µs かかる */
#define LKP_SPIN_LONG 500000ull
/*
 * 回って待つとき、初めのこの長さ (TSC のサイクル。3GHz で約 1µs) は _mm_pause を挟まずに読み続ける (lkp_wait、server.c の
 * srv_wait、boot/hostsync.c、runtime/futex.c)。Core Ultra 7 155H の P コアでは pause が 1 回 380 サイクルほどかかり、相手が書いて
 * から気づくまでが平均でその半分遅れていた。相手はふつう 1µs かからずに答えるので、その間だけ詰めて読み、後は pause を挟む
 */
#define LKP_SPIN_TIGHT 3000ull

#define LKP_F_VERBOSE1 1u
#define LKP_F_VERBOSE2 2u
#define LKP_F_NOFAST 4u

struct lkp_slot {
	/* 要求 (ydkproc が書く) */
	int64_t nr;
	int64_t args[6];
	uint32_t req_seq;
	uint32_t cli_waiting;   /* ydkproc が resp のイベントで眠っている */
	/* 応答 (ydkd が書く)。要求とキャッシュラインを分ける */
	_Alignas(64) int64_t ret;
	uint32_t resp_seq;
	uint32_t srv_waiting;   /* ydkd が req のイベントで眠っている */
	/* ydkd がスロットを用意したときに書く */
	_Alignas(64) int32_t tid; /* このスロットの LKL タスク */
	uint32_t flags;         /* LKP_F_* */
	uint32_t start_len;     /* データ部の先頭にある開始情報 (struct lkp_start) の長さ */
	uint32_t dead;          /* LKL のタスクが終わった */
	uint32_t exec_ack;      /* execve の成功の応答を古い ydkproc が読んだ (もうスロットを触らない) */
	uint32_t exit_ack;      /* 使い回しに取っておくスロットで、exit の応答をスレッドが読んだ (ydkd はこれが立ってから次のスレッドに渡す。
	                           ydkd/server.c の kept_take) */
	uint32_t ptrace;        /* LKL_PTRACE_* (ydkd が LKL のタスクからコピーする)。SYSCALL なら ydkproc は syscall ごとに報告する */
	uint32_t secure;        /* execve で資格情報が変わった (setuid など): AT_SECURE */
	uint32_t exec_fd;       /* 新しい ydkproc が実行ファイルを読み込んでから閉じる LKL の fd + 1 (0 なら無く、名前で開く)。
	                           LKL が execve で開いて持つもの (patches/lkl/0026)。実行だけ許されたファイルも読める */
	uint32_t interp_fd;     /* 同じく ELF のインタプリタ (PT_INTERP) の LKL の fd + 1 (patches/lkl/0026。0 なら名前で開く) */
	uint32_t orphaned;     /* fork の子のタスクを、ydkproc を知らされないまま終えた (親が FORK_DONE の前に終わったなど)。
	                           複製された ydkproc が残っていれば、これを見て自分を終わらせる (resp も鳴らす) */
	uint32_t sc_len;        /* execve の前のプログラムの seccomp のフィルタ (src/runtime/seccomp.c の sc_exec_put の形) の長さ。
	                           データ部の開始情報の後ろ (start_len を 8 の倍数に切り上げた位置) にある。0 なら無い */
	int64_t exec_report;    /* トレースされたタスクの execve: 前の tid + 1 (0 なら無い)。新しい ydkproc がプログラムを読み込み、
	                           最初のスタックを積んでから LKP_REQ_PTRACE (LKL_PTRACE_REPORT_EXEC) で報告する */

	/* ydkproc が書く。ydkd が /proc の CPU 時間と状態に使う (ydkproc は信用できないので、このタスクの値にだけ使い、
	 * wtid はこのスロットの ydkproc のスレッドであることを確かめる) */
	_Alignas(64) uint32_t wtid; /* この Linux のスレッドを動かす Windows のスレッドの id */
	uint32_t native_wait;   /* LKL の外で眠っている (futex など) */
	/* ptrace (ydkd の ptrace_state。patches/lkl/0051): このスレッドが要求の応答を待つ間の Linux のレジスタのありか
	 * (ydkproc の番地)。下のビットが 0 なら CONTEXT (int3 の経路の syscall、例外、execve の報告)、1 なら速い経路の
	 * lkr_fast_entry が積んだレジスタ (fast.c の build_ctx の形。args の番地 | 1)。0 なら無い。regs_fs はその時の
	 * FS base。auxv_at は最初のスタックに積んだ auxv の写し (start.c の lkr_auxv。/proc/<pid>/auxv) */
	uint64_t regs_at;
	uint64_t regs_fs;
	uint64_t auxv_at;

	/* シグナル。sigmask は ydkproc が書く (LKL のタスクのマスクと同じにしてある)。
	 * キューは ydkd が LKL のタスクから取り出したシグナルで、ydkd が書いて sig_head を進め、
	 * ydkproc が読んで sig_tail を進める。ydkproc が syscall の外にいるときに入れたら sig イベントを鳴らす */
	_Alignas(64) uint64_t sigmask;
	uint32_t sig_head, sig_tail;
	struct lkp_sig {
		int32_t sig;
		uint32_t pad;
		uint8_t info[128];      /* siginfo (x86-64 と LKL で同じ形) */
	} sigq[16];

	/* ydkd が ydkproc を外から終わらせる前 (SIGKILL など。server.c の stop_ydkproc) に、プロセスの全部のスレッドの
	 * robust list (set_robust_list) をたどらせる。ydkd が robust_done を 0、robust_req を 1 にして sig を鳴らすと、
	 * このスロットの監視スレッドがほかのスレッドを止めてからたどり、持っていた futex に FUTEX_OWNER_DIED を立てる。
	 * 待っているものがいた共有の写像の上の futex (区画の番号と位置) を robust_wake に robust_n 個書いて robust_done を
	 * 1 にする。ydkd は ydkproc を終わらせてから、それを自分の待ち行列から起こす (起こすのは ydkd でなければならない。
	 * 死んだタスクのスロットには応答が来ないので、ydkproc は LKP_REQ_FUTEX を出せない)。たどるのはプロセスで 1 回で、
	 * ほかのスロットの監視スレッドはそれが終わるのを待って 0 個を返す (runtime/thread.c の thread_robust_kill)。
	 * committed より前に置く (使い回すスロットは頭を committed の手前まで 0 に戻す。server.c の do_clone_thread) */
	_Alignas(64) uint32_t robust_req;
	uint32_t robust_done;
	uint32_t robust_n;
	uint64_t robust_wake[48][2];

	/* コミットした 64KB の区切り (ビット i が [i * 64KB, (i + 1) * 64KB))。ydkd と ydkproc のどちらも、コミットしてから
	 * ビットを立てる (lkp_slot_commit)。区切り 0 (この頭を含む) は ydkd が作るときにコミットする */
	_Alignas(64) uint32_t committed;
};
#define LKP_ROBUST_WAKE 48
_Static_assert(sizeof(struct lkp_slot) <= LKP_HDR_SIZE, "スロットの先頭に収まる");
#define LKP_SIGQ 16

/*
 * 開始情報 (データ部の先頭)。strings に実行するファイルの絶対パス、execve に渡された名前 (AT_EXECFN)、
 * argv[0..argc-1]、envp[0..envc-1] を NUL 区切りで並べる。execve の要求は、execve に渡されたパス、argv、envp
 */
struct lkp_start {
	uint32_t argc, envc;
	char strings[];
};

/*
 * LKL の syscall ではない要求 (nr が負)。
 *
 * fork は2段階で行う。
 * 1. LKP_REQ_FORK: ydkd が子のスロットとホストタスク (host_task_clone(親, SIGCHLD)) を作り、
 *    子のスロットとイベントのハンドルを継承可能にして親の ydkproc に複製する。データ部に lkp_fork を書く
 * 2. 親の ydkproc が RtlCloneUserProcess (ハンドルを継承) で自分を複製し、LKP_REQ_FORK_DONE で
 *    子の Windows の pid (失敗なら 0) を知らせる。ydkd は子のサーバースレッドを動かし始める
 * 子は親のスロットを外して自分のスロットを写し、以後はそちらを使う。
 *
 * LKP_REQ_EXECVE: データ部に lkp_start の形で path/argv/envp を置く。args[1] は execveat の dirfd (execve なら
 * AT_FDCWD)、args[2] はその flags (AT_EMPTY_PATH、AT_SYMLINK_NOFOLLOW)。args[3] は seccomp のフィルタの長さ (0 なら無い)
 * で、フィルタは lkp_start の後ろ (args[0] を 8 の倍数に切り上げた位置) に置く。ydkd は新しい ydkproc に sc_len で渡す。
 * 成功すると ydkd が新しい ydkproc を同じスロットにつないで起動するので、応答 (0) を受けた ydkproc はそのまま終わる。
 */
#define LKP_REQ_FORK (-1)
#define LKP_REQ_FORK_DONE (-2)
#define LKP_REQ_EXECVE (-3)
/* LKP_REQ_SIGEXIT: シグナル args[0] で死ぬ (既定の動作が終了のシグナルを ydkproc が受けたとき)。
 * 応答は来ない (ydkd が ydkproc を終わらせる)。args[1] が 1 なら例外の道からで、args[2] と args[3] は siginfo の si_code と
 * 番地。トレースされていなければ 1 を返し (ydkproc は args[1] を 0 にして送り直す)、トレースされていてトレーサーが
 * シグナルを消すか替えたら 0 を返す (ydkproc は続ける)。args[1] が 2 なら、トレースされたタスクのハンドラのある例外の
 * シグナル: 処理方法は変えずに送り、トレーサーに止まった後で配送するシグナルをキューに入れて 0 を返す (ydkproc が配送する) */
#define LKP_REQ_SIGEXIT (-4)
/* LKP_REQ_CLONE_THREAD: 同じプロセスのスレッドのタスクとスロットを作る
 * (host_task_clone(呼んだスレッド, CLONE_THREAD|CLONE_SIGHAND|CLONE_FILES|CLONE_FS))。データ部に
 * lkp_fork を書き、スレッドの tid を返す。スロットは ydkproc がスレッドを作って写す。
 * スレッドの終了は普通の exit (最後のスレッドは ydkproc が exit_group にする) */
#define LKP_REQ_CLONE_THREAD (-5)

/* LKP_REQ_SHM: 共有メモリの区画 (args[0] = LK_SHM_*、args[1], args[2] は lk_shm_get の a, b)。
 * ydkd が区画を用意して ydkproc にハンドルを複製し、データ部に lkp_shm を書く */
#define LKP_REQ_SHM (-6)
/* LKP_REQ_FUTEX: プロセスをまたぐ futex (args[0] = LK_FX_*、args[1] = 区画の番号、args[2] = 位置、
 * args[3] = bitset、args[4] = 起こす数か時間切れ (100ns 単位)) */
#define LKP_REQ_FUTEX (-7)

/*
 * 予備の ydkproc。Windows のプロセスの作成と起動 (DLL の読み込みなど) には 10ms 前後かかるので、ydkd は
 * スロットの決まっていない ydkproc を「ydkproc.exe spare 制御 go ydkd」で前もって起動しておく。予備は制御の区画
 * (struct lkp_spare) を写して go のイベントを待つ。ydkd は使うときにスロットとイベントのハンドルを予備に複製し
 * (継承可能)、その値を制御の区画に書いて go を鳴らす。予備はそれを受けて通常の ydkproc として続ける。
 * 予備は起動し終えて go を待つ前に ready を立てる (ydkd は立っているものを先に使う)
 */
struct lkp_spare {
	uint64_t slot, section, req, resp, sig; /* 通常の起動のコマンド行の値と同じ */
	volatile uint64_t ready;               /* 予備が書く。ydkd は使う順を決めるのにだけ見る */
};

/*
 * 予備のひな形 (ydkd の server.c の tmpl_*)。GPU を使う閉じ込めでは、ydkproc は起動時に gdi32 を読み込み (/dev/dxg)、
 * それが引き込む user32 の初期化は Windows のセッション全体で 1 つずつしか進まない。並列に exec すると予備の起動が
 * そこで順番待ちになるので、DLL を読み込み終えた ydkproc (ひな形) を「ydkproc.exe template 制御 req done ydkd」で
 * 起動しておき、予備はその複製 (RtlCloneUserProcess。fork と同じ) で作る。
 * ydkd は予備の制御の区画と go のイベントをひな形に継承可能なハンドルとして複製し、その値を ctl と go に書いて req を
 * 鳴らす。ひな形は自分を複製し、手元の 2 つのハンドルを閉じ、子のプロセスのハンドル (ひな形の中の値) を proc に書いて
 * done を鳴らす (失敗なら 0)。ydkd はそれを自分に移す。子は予備として、ふつうに起動した予備と同じく go を待つ
 */
struct lkp_tmpl {
	uint64_t ctl, go; /* ydkd が書く */
	uint64_t proc;    /* ひな形が書く */
};

/* LKP_REQ_PTRACE: syscall の入口 (args[0] = LKL_PTRACE_REPORT_ENTRY) / 出口 (EXIT) の報告。データ部に
 * x86-64 の struct user_regs_struct (216 バイト) を置く。ydkd は host_task_ptrace (patches/lkl/0008) を呼び
 * (トレーサーが続けるまで止まる)、トレーサーが書き換えたレジスタをデータ部に戻して、LKL_PTRACE_* を返す。
 * args[0] = LKL_PTRACE_REPORT_EXEC は execve の後の最初の停止 (スロットの exec_report が立っているときだけ)。レジスタは
 * regs_at の CONTEXT で、トレーサーが書き換えたらそこに入っている */
#define LKP_REQ_PTRACE (-9)

/* LKP_REQ_SCAN: 走査の結果のキャッシュ。args[0] = 1 (fd で取る) / 2 (fd で入れる) / 3 (同一性で取る) /
 * 4 (同一性で入れる)、args[1] = fd (1、2)、args[2] = 鍵、args[3] = 要素の数 (入れるとき)。要素 (u64) はデータ部の
 * 先頭。取るときは数を返す (無ければ -ENOENT)。ファイルの同一性 (デバイス、i ノード、大きさ、更新時刻の秒とナノ秒)
 * はデータ部の SCAN_ID_SLOT 番目から SCAN_ID_N 個: 1 と 2 は ydkd が fstat したものを書いて返し、3 と 4 は呼ぶ側が
 * 入れる (ydkd/scancache.c)。5 (同一性でまとめて取る): args[1] = 組の数 k。データ部の先頭に k 組の {同一性 5 個、鍵}
 * (u64 × 6)。返すときはデータ部の先頭に k 個の数 (i64。無ければ -ENOENT、データ部に入りきらず取っていなければ
 * -EAGAIN)、続けて取れたものの要素を組の順に並べる。戻り値は 0 */
#define LKP_REQ_SCAN (-8)
#define SCAN_ID_N 5
#define SCAN_ID_SLOT (LKP_DATA_SIZE / 8 - 8)
#define SCAN_MAX_ENTS SCAN_ID_SLOT
/* LKP_REQ_DXG_EVENT: /dev/dxg の非同期の待ち (src/runtime/dxg.c)。args[0] = eventfd の fd、args[1] = ydkproc の
 * Windows のイベントのハンドル。ydkd はハンドルを複製し、イベントが鳴ったらその eventfd に 1 を書く (dxgevt.c) */
#define LKP_REQ_DXG_EVENT (-10)
/* LKP_REQ_DEBUG: このプロセスの Linux のコードの同期的な例外を、ydkd のデバッガが最初の機会で受ける
 * (ydkd/faultdbg.c)。args[0] = 処理用のスタックの上端を入れた TLS の枠の TEB の中の位置、args[1] = lkr_dbg_sigtrap の
 * 番地、args[2] = 処理用のスタックの大きさ。デバッガは例外の起きたスレッドを処理用のスタックの上の
 * lkr_dbg_sigtrap (int3) に向け、[rsp + 8] に lkp_dbgfault を置く */
#define LKP_REQ_DEBUG (-11)
/* LKP_REQ_SIGINIT: 呼んだタスクのシグナルの処理方法とマスクをまとめて読む。データ部に、シグナル 1〜64 の
 * rt_sigaction の結果を 4 つずつ (返り値、handler、flags、mask) と、続けて rt_sigprocmask のマスクを書く。ydkproc は
 * 起動のたびに (execve の後も) これを 1 つずつ 64 回往復して読んでいた */
#define LKP_REQ_SIGINIT (-12)
#define LKP_SIGINIT_MASK (64 * 4)
/* LKP_REQ_DXG_SHARE: /dev/dxg の共有の NT ハンドルをプロセスをまたいで渡す (ydkd/dxgshare.c)。args[0] = 1 (共有):
 * args[1] = ydkproc の NT ハンドル。ydkd が複製して持ち、それを表す fd (unix ソケット) を返す。どのプロセスからも
 * 閉じられたら ydkd は NT ハンドルを閉じる。args[0] = 2 (取り出し): args[1] = 1 で返した fd (fork や SCM_RIGHTS で
 * 受け取ったもの)。NT ハンドルを呼んだ ydkproc に複製し、その値を返す */
#define LKP_REQ_DXG_SHARE (-13)
#define LKP_DXG_SHARE 1
#define LKP_DXG_IMPORT 2
/* args[0] = 3 (大きさ): args[1] = 1 で返した fd。1 のときに args[2] に付けた資源の大きさ (バイト) を返す (付けていなければ 0)。
 * 共有の fd でなければ -EINVAL。dmabuf の大きさ (lseek の SEEK_END) に使う (Android の minigbm が取り込むときに見る) */
#define LKP_DXG_SIZE 3
/* LKP_REQ_SECCOMP: 呼んだタスクが seccomp のフィルタを入れてよいか (no_new_privs なら 2、CAP_SYS_ADMIN なら 1、どちらも無ければ 0)。
 * ydkd は CAP_SYS_ADMIN で入れたことを覚え (args[0] が 1 なら TSYNC で、同じプロセスのスレッドの全部に)、そのフィルタを
 * 権限が上がる execve にも渡す。フィルタは ydkproc の中にあって偽れるので、ydkd が見たものだけを信じる */
#define LKP_REQ_SECCOMP (-14)
/*
 * 詰め替え表に無い ioctl (外部モジュールのドライバなど)。args は ioctl の (fd, cmd, arg) で、arg は ydkproc の番地のまま。
 * 引数の形はドライバしか知らないので、ydkd はその間だけカーネルのユーザーメモリの読み書きを ydkproc のメモリに向ける
 * (server.c の user_copy。patches/lkl/0050)
 */
#define LKP_REQ_IOCTL_DIRECT (-15)

struct lkp_dbgfault {
	uint64_t magic;                 /* LKP_DBGFAULT_MAGIC */
	uint64_t code, addr, info0, info1; /* ExceptionCode、ExceptionAddress、ExceptionInformation[0..1] */
	uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi;
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
	uint64_t rip, eflags;
};
#define LKP_DBGFAULT_MAGIC 0x746c756166676264ull /* "dbgfault" */

struct lkp_shm {
	uint64_t section;  /* ydkproc に複製したハンドル (継承しない) */
	uint64_t gid;      /* 区画の番号 */
	uint64_t size;     /* 区画の大きさ */
	uint64_t fsize;    /* ファイルの区画: 区画を作ったときのファイルの大きさ (その先の区画の中身は 0) */
	uint64_t lazy;     /* 予約だけで作った区画 (SEC_RESERVE)。触ったページだけをコミットする (ydkd/shm.c の new_section) */
	uint64_t nowrite;  /* 共有の写像で後から書けるようにできない (O_RDONLY または書き込み封印済み memfd) */
};

struct lkp_fork {
	uint64_t slot;                  /* 子のスロットの番地 */
	uint64_t section, req, resp, sig; /* 親の ydkproc に複製した、継承可能なハンドル */
	int64_t tid;                    /* 子の LKL のタスク */
};

static inline void *lkp_slot_addr(unsigned idx)
{
	return (void *)(LKP_SLOT_BASE + (uint64_t)idx * LKP_SLOT_SIZE);
}

static inline void *lkp_data(struct lkp_slot *s)
{
	return (char *)s + LKP_HDR_SIZE;
}

/*
 * スロットのコミット。区画は SEC_RESERVE で、コミットはビューをまたいで共有される (どちらのプロセスでコミットしても、
 * もう一方のビューにも見える。exp/secres.c)。ふつうのメモリの読み書きで予約だけのページに触れば例外になり、ydkd と
 * ydkproc の例外の受け皿が lkp_slot_fault でコミットして続ける。Windows のカーネルにバッファを渡すもの (ReadFile、
 * send、recv など) は予約だけのページで例外にならずに失敗するので、渡す前に lkp_slot_commit を呼ぶ
 */
#define LKP_COMMIT_CHUNK 0x10000ull
#define LKP_SLOT_END (LKP_SLOT_BASE + (uint64_t)LKP_MAX_SLOTS * LKP_SLOT_SIZE)

/* [p, p + n) のうちスロットの中の分をコミットする。スロットの外なら何もしない。コミットできなければ 0 (メモリが足りない) */
static inline int lkp_slot_commit(const void *p, size_t n)
{
	uint64_t a = (uint64_t)(uintptr_t)p, e = a + (n ? n : 1);
	if (e <= LKP_SLOT_BASE || a >= LKP_SLOT_END)
		return 1;
	if (a < LKP_SLOT_BASE)
		a = LKP_SLOT_BASE;
	if (e > LKP_SLOT_END)
		e = LKP_SLOT_END;
	while (a < e) {
		uint64_t base = a & ~(LKP_SLOT_SIZE - 1), se = base + LKP_SLOT_SIZE;
		uint64_t ce = e < se ? e : se;
		unsigned lo = (unsigned)((a - base) / LKP_COMMIT_CHUNK), hi = (unsigned)((ce - 1 - base) / LKP_COMMIT_CHUNK);
		uint32_t want = (hi >= 31 ? ~0u : ((2u << hi) - 1)) & ~((1u << lo) - 1);
		struct lkp_slot *s = (struct lkp_slot *)(uintptr_t)base;
		uint32_t have = __atomic_load_n(&s->committed, __ATOMIC_ACQUIRE);
		if ((have & want) != want) {
			/* 足りない区切りをまとめてコミットする (コミット済みの所にもう一度コミットしても中身は残る) */
			unsigned i = lo;
			while (i <= hi && (have >> i & 1))
				i++;
			unsigned j = hi;
			while (j > i && (have >> j & 1))
				j--;
			if (!VirtualAlloc((void *)(uintptr_t)(base + i * LKP_COMMIT_CHUNK), (j - i + 1) * LKP_COMMIT_CHUNK, MEM_COMMIT,
					  PAGE_READWRITE))
				return 0;
			__atomic_fetch_or(&s->committed, want, __ATOMIC_RELEASE);
		}
		a = ce;
	}
	return 1;
}

/*
 * 例外の受け皿から: addr が予約だけのスロットのページなら、その区切りをコミットして 1 (続けてよい)。頭のビットは
 * ydkproc も書けるので信じない (立っていても予約だけなら、飛ばすと同じ例外をくり返す)。VirtualQuery が予約だけと
 * 言った区切りを必ずコミットしてからビットを立てる
 */
static inline int lkp_slot_fault(uint64_t addr)
{
	if (addr < LKP_SLOT_BASE || addr >= LKP_SLOT_END)
		return 0;
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)(uintptr_t)addr, &mi, sizeof mi) || mi.State != MEM_RESERVE || mi.Type != MEM_MAPPED)
		return 0;
	uint64_t base = addr & ~(LKP_SLOT_SIZE - 1), c = (addr - base) / LKP_COMMIT_CHUNK;
	if (!VirtualAlloc((void *)(uintptr_t)(base + c * LKP_COMMIT_CHUNK), LKP_COMMIT_CHUNK, MEM_COMMIT, PAGE_READWRITE))
		return 0;
	__atomic_fetch_or(&((struct lkp_slot *)(uintptr_t)base)->committed, 1u << c, __ATOMIC_RELEASE);
	return 1;
}

/* seq を v にして、相手が眠っていれば起こす */
static inline void lkp_post(uint32_t *seq, uint32_t v, uint32_t *peer_waiting, HANDLE evt)
{
	__atomic_store_n(seq, v, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(peer_waiting, __ATOMIC_SEQ_CST))
		SetEvent(evt);
}

/* seq が want になるまで待つ (spin サイクルまで回ってから眠る)。相手のプロセス (peer) が終わったか、gone (NULL なら見ない)
 * が立ったら -1。gone は立ててから evt を鳴らすので、眠る前と起きた後に見る */
static inline int lkp_wait(uint32_t *seq, uint32_t want, uint32_t *waiting, HANDLE evt, HANDLE peer, uint64_t spin,
			   const uint32_t *gone)
{
	/* 初めの LKP_SPIN_TIGHT は _mm_pause を挟まない (上の注釈) */
	uint64_t t0 = __rdtsc(), dt;
	for (;;) {
		for (int i = 0; i < 16; i++)
			if (__atomic_load_n(seq, __ATOMIC_ACQUIRE) == want)
				return 0;
		dt = __rdtsc() - t0;
		if (dt > spin)
			goto sleep;
		if (dt > LKP_SPIN_TIGHT)
			_mm_pause();
	}
sleep:
	for (;;) {
		__atomic_store_n(waiting, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(seq, __ATOMIC_SEQ_CST) == want) {
			__atomic_store_n(waiting, 0, __ATOMIC_SEQ_CST);
			return 0;
		}
		if (gone && __atomic_load_n(gone, __ATOMIC_SEQ_CST)) {
			__atomic_store_n(waiting, 0, __ATOMIC_SEQ_CST);
			return -1;
		}
		HANDLE hs[2] = {evt, peer};
		DWORD r = WaitForMultipleObjects(peer ? 2 : 1, hs, FALSE, INFINITE);
		__atomic_store_n(waiting, 0, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(seq, __ATOMIC_SEQ_CST) == want)
			return 0;
		if (r != WAIT_OBJECT_0)
			return -1;
	}
}
