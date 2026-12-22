/*
 * ydkd: LKL を動かすプロセス。Linux のプロセスごとに ydkproc.exe を動かし、
 * その syscall を受け渡し領域 (src/lkp.h) 経由で受けて LKL に渡す。
 */
#pragma once
#include <windows.h>
#include "../lkp.h"

#define LKP_PATH_MAX 4096

struct bk_slot; /* src/split.h (broker とカーネル側の受け渡し) */

/* 最初のプロセス (exec) の資格情報と作業ディレクトリ (ydk.exe -u など) */
struct server_cred {
	int uid, gid, ngroups;
	unsigned groups[64];
	char cwd[LKP_PATH_MAX];
};

/* Linux のスレッド1つ分 (サーバースレッド1つとスロット1つ)。同じプロセスのスレッドは pid が同じ */
struct server {
	int ctty;                  /* exec: fd 0 (pty の従側) を制御端末にする */
	struct server_cred *cred;  /* exec: setsid の後でこの資格情報と作業ディレクトリにする (NULL なら root のまま) */
	unsigned idx;              /* スロットの番号 */
	struct lkp_slot *sh;       /* スロット (ydkproc と同じ番地) */
	HANDLE section, req, resp, sig; /* ydkproc に引き継ぐ (継承可能)。sig はシグナルのキューに入れたとき鳴らす */
	volatile int sigcheck;     /* ほかのタスクが kill したなど: 保留中のシグナルを見直す */
	HANDLE proc;               /* いまつながっている ydkproc (execve で替わる。スレッドごとに複製したハンドル) */
	HANDLE wait;               /* proc の終了の監視 */
	/* done: サーバースレッドが s を使い終えた (始められなかったときと、execve で die にしたもの。サーバースレッドは
	 * 作り置きを使い回すので、スレッドの終わりは待てない) */
	HANDLE ready, go, done;
	int started;               /* ready と同じ (タスクを作り終えた。server_start は回ってこれを見る) */
	volatile int go_set;       /* go と同じ (server_go。サーバースレッドは回ってこれを見て、眠るときだけ go を待つ) */
	volatile int go_sleeping;  /* サーバースレッドが go で眠っている (server_go はこのときだけ go を鳴らす) */
	struct server *jan_next;   /* 片付け役が解放するのを待つ列 (server.c の jan_free) */
	int keep_req;              /* ydkproc が exit でスロットを取っておくと知らせた (server.c の kept_put) */
	long from;                 /* host_task_clone の複製元 */
	unsigned long clone_flags;
	int exec;                  /* 複製の後で CLOEXEC の fd を閉じる (execve 相当) */
	long tid;                  /* LKL のタスク (初期の pid 名前空間での tid。ydkd の中の参照はこれ) */
	long pid;                  /* そのプロセス (tgid。初期の pid 名前空間) */
	long vtid;                 /* タスクが自分の pid 名前空間で見る tid (ydkproc の gettid など) */
	int dead;                  /* LKL のタスクが終わった */
	int thread_exit;           /* exit (スレッドの終了) で終わった: ydkproc は続いている */
	volatile int die;          /* 同じプロセスの別のスレッドが execve した: タスクを exit で終える */
	int finished;              /* サーバースレッドが終わった (slot_lock の下で見る) */
	struct server *pending;    /* fork の途中の子 (LKP_REQ_FORK と LKP_REQ_FORK_DONE の間) */
	char exe[LKP_PATH_MAX];    /* 実行中のファイル (/proc/self/exe の代わり) */
	char cmd[4096];            /* 開始時の argv を NUL で区切ったもの (/proc/<pid>/cmdline と ydk --ps。fork と
	                            * スレッドは引き継ぐ) */
	unsigned cmdlen;
	char comm[16];             /* タスクの名前 (Linux の comm)。execve に渡した名前の最後の部分。exe はリンクを
	                            * たどった実体なので別に持つ (busybox のアプレットが busybox にならないように) */
	HANDLE prego;              /* ptrace で自動で付けられた: ydkproc が動き出す前に (go の前に) 停止を処理する */
	HANDLE fx_evt;             /* プロセスをまたぐ futex で起こされたとき鳴る (shm.c) */
	void *fxw;                 /* その待ち (並んでいる間) */
	volatile int host_wait;    /* 要求の処理の中で、LKL の外で眠っている (プロセスをまたぐ futex。/proc の状態と負荷) */
	/* ptrace (server.c の ptrace_state): idle_stop は syscall の外のシグナルを取り出す間 ydkproc を止めている (レジスタは
	 * スレッドの CONTEXT)。auxv_done は今のプログラムの auxv を LKL に入れた (execve で下ろす) */
	volatile int idle_stop;
	int auxv_done;
	/* fork の後で親を止める PTRACE_EVENT_FORK / VFORK (LKL_PTRACE_REPORT_*。0 なら無い) と子の tid。LKP_REQ_FORK で決め、
	 * 子の ydkproc ができた FORK_DONE で止める */
	int fork_report;
	long fork_report_tid;
	/*
	 * vfork の子 (CLONE_VM | CLONE_VFORK) を、親の ydkproc の中のスレッドで動かしている (server.c の do_fork_done)。
	 * proc は親のプロセスの複製なので、終わらせたり終わるのを待ったりしない (親ごと終わる)。vthread はそのスレッドで、
	 * 停止の処理の間はプロセスでなくこれだけを止める。ydkd が FORK_DONE のときに立て (vfork_ok の要求だけ)、execve で
	 * 新しい ydkproc につないだら下ろす。ydkproc の要求からは立てない
	 */
	int vfork_ok;              /* LKP_REQ_FORK の flags に CLONE_VM があった (vfork か CLONE_VM だけ。子の server に立てる) */
	int vshared;
	HANDLE vthread;
	/*
	 * win32-rail (internal/gui.md)。gui_spawn: 次に作る ydkproc を GUI の ydkproc (ユーザーのデスクトップに窓を出せる)
	 * にする。session.c が Weston を起動するときだけ立て、server_spawn が下ろす。gui: この ydkproc は GUI の ydkproc
	 * (fork の子は受け継ぎ、execve で新しい ydkproc になったら下ろす)。ptrace でメモリを読み書きさせず、トレースされたら
	 * 止める
	 */
	int gui_spawn;
	int gui;
	/* 次に作る ydkproc を ydkproc32.exe (i386 の ELF を動かすもの。internal/ia32.md) にする。do_execve が立て、
	 * server_spawn が下ろす */
	int ia32_spawn;
	/* seccomp のフィルタを、no_new_privs なしに CAP_SYS_ADMIN で入れた (LKP_REQ_SECCOMP)。fork とスレッドは受け継ぎ、execve を
	 * またいで残る。権限が上がる execve にフィルタを渡してよいかを見る (server.c の do_execve) */
	int sc_admin;
};

/* win32-rail の Weston (システムディストリの中のパス。tools/build/ydkg-rail.sh) */
#define WIN32RAIL_WESTON "/opt/ydkg-rail/bin/weston"

/*
 * [p, p + len) が s のスロットの受け渡し領域の中か。ydkproc から来たポインタを ydkd が読み書きする前に確かめる
 * (ydkproc は閉じ込めた信用できないプロセスで、ydkd のメモリの番地を渡してくるかもしれない。docs/security.md)
 */
static inline int slot_has(const struct server *s, unsigned long long p, unsigned long long len)
{
	unsigned long long lo = (unsigned long long)(uintptr_t)lkp_data(s->sh), hi = lo + LKP_DATA_SIZE;
	return p >= lo && p <= hi && len <= hi - p;
}

/* main.c: host0 (呼んだホストスレッドのタスク) に保留中のシグナルを取り除く (wait4 が ERESTARTSYS で戻るとき) */
int host0_drain_signals(void);

/* serve.c: ydkd serve / service ... */
int serve_command(int argc, char **argv);
/* upper.c: ydkd upper reset|commit ... (/ に重ねる上の層を空にする、下の層に書き込む) */
int upper_command(int argc, char **argv);
/* split.c: broker とカーネル側に分ける (docs/ydkd-split.md)。split_broker はカーネル側を起動して終わりを待ち、その
 * 終了コードを返す。split_kernel_start はカーネル側で、broker のハンドル (--kernel の値) を見張り始める */
int split_broker(const char *const *args, int nargs, HANDLE *inherit, int ninherit, int net);
/* broker: 名前付きパイプを作って待ち受けに足す (番号 0 はセッション、1 からは中継。カーネル側はこの番号で受け取る)。
 * 負なら作れない */
int split_pipe_add(const char *name, DWORD open_mode, DWORD pipe_mode, DWORD bufsz);
/* rdp.c: broker で Windows の 127.0.0.1:RDP_PORT につないできた (確かめた) ものを 1 つ受け取って渡す */
void rdp_on_accept(struct bk_slot *c);
/* session.c / relay.c: パイプの作り方 (broker が同じものを作る) */
#define SESSION_PIPE_OPEN (PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED)
#define SESSION_PIPE_MODE (PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS)
#define SESSION_PIPE_BUF (64 << 10)
#define RELAY_PIPE_OPEN (PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED)
#define RELAY_PIPE_MODE (PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS)
/* relay.c: "名前=パス" の名前を \\.\pipe\名前 にする (broker と同じ名前を作る)。形が違えば -1 */
int relay_pipe_name(const char *spec, char *out, size_t n);
int split_kernel_start(const char *arg);
void split_kernel_enter(void);
/* 分けたときの broker か、カーネル側か (どちらでもなければ 0) */
int split_is_broker(void);
int split_is_kernel(void);
/* broker: カーネル側のプロセス、ハンドルの受け渡し (bk_give は h を閉じてカーネル側の値を返す。bk_take はカーネル側の
 * 値を broker に複製する)、要求の種類 (上位の 24 ビット) ごとの処理 */
typedef void (*bk_handler)(struct bk_slot *c);
HANDLE split_kernel_process(void);
long long bk_give(HANDLE h, DWORD access);
HANDLE bk_take(long long kh);
int bk_handle_type(HANDLE h, const wchar_t *want);
void split_register(unsigned base, bk_handler fn);
/* カーネル側: broker に頼む (bk_call_host は LKL のホスト操作だけ。1 つずつ枠 0 で)。h には答えのハンドルの値 (4 つ) */
long long bk_call(unsigned op, const long long *a, int na, const void *in, unsigned inlen, void *out, unsigned outcap,
		  unsigned *outlen, long long *h);
long long bk_call_host(unsigned op, const long long *a, int na, const void *in, unsigned inlen, void *out,
		       unsigned outcap, unsigned *outlen, long long *h);

/* session.c: 常駐 (ydkd serve) の待ち受けとセッション。session_broker_listen は分けたときの broker で、パイプを作って
 * 待ち受けの 0 番にする */
int session_listen(const char *name);
/* host0 の fd 0/1/2 を /dev/null でふさぐ (session_listen もする)。ほかのスレッドが LKL を使い始める前に呼ぶ。空いた
 * fd 0〜2 をほかのスレッドの open が受け取ると、セッションの端末の fd 0 を閉じられることがある */
void session_std_fds(void);
int session_broker_listen(const char *name);
/* pipesec.c: ydkd を動かしているユーザー、SYSTEM、Administrators だけが触れるパイプの属性。作れなければ NULL */
SECURITY_ATTRIBUTES *pipe_user_sa(void);
/* sandbox.c: ydkproc を閉じ込めて起動する (既定。ydk.conf の sandbox = false、--no-sandbox で切る)。sandbox_set は server_init の前に、
 * sandbox_start は server_init が呼ぶ */
void sandbox_set(int on, int gpu);
/* ydk.conf の native_gpu: Linux のプログラムに Windows の d3d12.dll を直接呼ばせる (トークンを UWP の形にする。sandbox.c) */
void sandbox_set_native_gpu(int on);
/* ydk.conf の kvm: ydkproc に WHP を使わせる (/dev/kvm。トークンを native_gpu の形にし、能力 hypervisorPlatform を足す。
 * YDK_KVM で知らせる)。sandbox_whp_present は WHP の DLL を読めてハイパーバイザーがあるか (ydkd で確かめる) */
void sandbox_set_kvm(int on);
int sandbox_whp_present(void);
int sandbox_start(HANDLE job);
DWORD64 sandbox_mitigation(void);
/* 分けたとき: ydkproc の記述子と既定の DACL にカーネル側の SID を足す (sandbox_start の前に)。カーネル側のトークンを作る */
void sandbox_split_sids(const char *inst, const char *kpkg);
int sandbox_kernel_tokens(const char *inst, HANDLE *primary, HANDLE *init, PSID *pkg, char *pkgstr, size_t n,
			  SID_AND_ATTRIBUTES *caps, DWORD ncaps);
const SECURITY_CAPABILITIES *sandbox_caps(void);
/* ふつうの ydkproc (GUI でないもの) に付ける AppContainer と能力 (kvm のときは hypervisorPlatform も)。閉じ込めが有効で
 * なければ NULL */
const SECURITY_CAPABILITIES *sandbox_proc_caps(void);
BOOL sandbox_create_process(const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si, PROCESS_INFORMATION *pi);
/* win32-rail の GUI の ydkproc: ユーザーのデスクトップ (WinSta0\Default) に置き、win32k を切らない。トークンは
 * 制限の SID の無いもの (IME のため。ログオンの SID は有効。Low と AppContainer は同じ)。ジョブは別 (server.c の gui_job) で、
 * UI の制限はクリップボードのほかは同じ (sandbox_limit_gui_job) */
DWORD64 sandbox_mitigation_gui(void);
BOOL sandbox_create_process_gui(const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si, PROCESS_INFORMATION *pi);
int sandbox_limit_gui_job(HANDLE job);
int session_run_detached(const char *cmd);
/* ydk.conf の env で付けた値 (session.c。無ければ NULL) */
const char *session_conf_env(const char *name);
/* /etc/profile.d/ydk-gpu.sh に、セッションと同じ GPU の環境変数を書く (su -l などで消えたログインシェルのため) */
void session_gpu_profile(void);
/* Waydroid の overlay に GPU の部品を置く / 外す (waydroid.c) */
void waydroid_gpu_sync(int on, const char *adapter);
/* システムディストリ (boot_set_system) に chroot して root で /bin/sh -c cmd を動かす。envs は NULL で終わる
 * 追加の環境変数 (NULL でもよい)。マウントできていなければ -1 */
int session_run_system(const char *cmd, const char *const *envs);
/* ホストの ydk.conf の env = 名前=値。セッションのプロセスに足す (同じ名前は置き換える。ydk -e が優先) */
int session_add_env(const char *kv);
/* ydk.conf の upper を --no-upper で外して動いている。LKC_F_NOUPPER の無いセッションを断る (lkc.h) */
void session_set_upper_skipped(int on);
/* Linux 側の /etc/ydk.conf を読む ([user] default を覚える)。起動時に root で動かすものを返す (malloc。systemd の
 * 無いときは D-Bus の system bus を起こすものと [boot] command、[boot] systemd = true なら systemd を起動するもの) */
char *session_linux_conf(void);
/* main の wait4 が受け取ったプロセスの終了を知らせる */
void session_exited(long pid, int status);
void session_shutdown(void);
int session_shutting_down(void);
void session_wait_child(DWORD ms);

/*
 * 要求の引数 a は、サーバースレッドがスロットからコピーしたもの。ydkproc はスロットをいつでも書き換えられるので、
 * 確かめた値をもう一度スロットから読まない
 */
/* shm.c: 共有メモリの区画 (LKP_REQ_SHM) とプロセスをまたぐ futex (LKP_REQ_FUTEX) */
long long shm_request(struct server *s, const long long *a);
long long futex_request(struct server *s, const long long *a);
void futex_cleanup(struct server *s);
/* 呼んだタスクの shmctl(IPC_RMID) が成功した: LKL が区画を消していれば手放す */
void shm_sysv_removed(long id);
/* ydkproc が終わった: 写していた SysV の共有メモリを数え直させる */
void shm_proc_exited(void);
/* Windows のコミットの残りが、want を使うと上限の 1/16 (1GB 以上) を切るなら、what をログに書いて 1 (server.c) */
int commit_low(unsigned long long want, const char *what);
/* ファイルの MAP_SHARED の区画があるか / syscall がファイルの中身を変えたら区画にもコピーする */
int shm_file_active(void);
void shm_file_written(struct server *s, long long nr, const long long *a, long long r);
long long shm_file_reading(long long nr, const long long *a); /* 負なら syscall を渡さずにその値を返す */
/* umount の前に、誰も写していない区画を片付け、残しておいた読むだけの区画も捨てる (ファイルを開いたまま持つので) */
void shm_file_cache_flush(void);
/* 誰も写していない区画を片付ける (書き戻して、ファイルの参照を手放す) */
void shm_file_settle(void);
/* 起動の前に呼ぶ: 読むだけの MAP_PRIVATE に写すファイルの写しを、ページファイルでなく dir (Windows のディレクトリ) の
 * ファイルに置く (ydk.conf の file-cache)。NULL なら置かない (既定) */
void shm_set_file_cache(const char *dir);
/* LKL のタスクが終わったのに、まだ終わりきっていない ydkproc を ms まで待つ (写した区画のハンドルが閉じられるまで) */
void server_wait_exited(DWORD ms);
/* fd か同一性 id (newfstatat の st_dev、st_ino、大きさ、更新時刻の秒とナノ秒) のファイルの、読むだけの区画の中身の
 * ハッシュ (走査の結果をディスクに残す鍵)。無ければ 0 */
int shm_file_hash(long long fd, const unsigned long long *id, unsigned long long out[2]);
/* audio.c: システムディストリの pulseaudio が流す PCM を受けて WASAPI で鳴らす。pulseaudio は AUDIO_SOCK (システム
 * ディストリから見たパス。ydkg-init の YDKG_AUDIO_SOCK) の unix ソケットで流し、audio_start は LKL の中でそこへつなぐ
 * スレッドを始める (Windows のポートは使わない) */
#define AUDIO_SOCK "/run/ydkg/audio"
int audio_start(void);
/* 分けたときの broker: カーネル側から PCM を受けるパイプを作って鳴らし始める (BK_AUDIO) */
void audio_on_broker(struct bk_slot *c);
/* rdp.c: Weston の RDP (ydk --desktop weston) を自分だけに。RDP_NETNS (システムディストリから見たパス) に Windows から
 * 見えないネットワーク名前空間を用意し、Weston はその中の 127.0.0.1:RDP_PORT で待つ。ydkd は Windows の
 * 127.0.0.1:RDP_PORT で待ち、ydkd と同じ Windows のユーザーの (閉じ込めた ydkproc でない) プロセスだけを中継する */
#define RDP_PORT 3390
#define RDP_NETNS "/run/ydkg/rdp-netns"
int rdp_start(void);
/* interop.c: Linux から Windows の .exe を動かす (ydk.conf の interop = true)。interop_set は起動の前に、interop_start は
 * boot_kernel の後で (LKL の中で待ち始める。待てなければ切る)。interop_enabled は do_execve が MZ を中継に替えるか */
void interop_set(int on);
int interop_enabled(void);
int interop_start(void);
/* Windows の PATH を Linux の PATH の最後に足すか (ydk.conf の interop_path。既定は足す。interop_start の前に)。
 * interop_winpath は足すもの (':' 区切り。足さないときは NULL) */
void interop_set_path(int on);
const char *interop_winpath(void);
/* 分けたときの broker: Windows のプロセスを作るなどの頼み (BK_INTEROP*) */
void interop_on_broker(struct bk_slot *c);
/* open.c: Linux から URL とファイルを Windows の既定のアプリで開く (ydkopen。ydk.conf の open。既定は入れる)。open_set は
 * 起動の前に、open_start は boot_kernel の後で。open_on_broker は分けたときの broker の頼み (BK_OPEN) */
void open_set(int on);
int open_enabled(void);
int open_start(void);
void open_on_broker(struct bk_slot *c);
/* server.c: ydkproc を入れるジョブ */
HANDLE server_job(void);
/* relay.c: 名前付きパイプと LKL の中の unix ソケットの中継を始める ("名前=パス") */
int relay_start(const char *spec);
/* dxgevt.c: /dev/dxg の非同期の待ちの eventfd (LKP_REQ_DXG_EVENT) */
long long dxg_event_request(struct server *s, const long long *a);
/* dxgshare.c: /dev/dxg の共有の NT ハンドルをプロセスをまたいで渡す (LKP_REQ_DXG_SHARE) */
long long dxg_share_request(struct server *s, const long long *a);
/* scancache.c: 走査の結果のキャッシュ (LKP_REQ_SCAN)。scan_disk_open は名前のインスタンスの、ディスクに残した結果を
 * 読み込み、これからの結果を足していく (serve。最初のプロセスより前に) */
long long scan_request(struct server *s, const long long *a);
void scan_disk_open(const char *name);
int scan_disk_on(void);
/* 分けたときの broker: ディストリの名前を覚え、カーネル側の頼みでキャッシュのファイルを開いて渡す (BK_SCANFILE) */
void scan_broker_name(const char *name);
void scan_on_broker(struct bk_slot *c);
/* faultdbg.c: Linux のコードの同期的な例外をデバッガの最初の機会で受ける (LKP_REQ_DEBUG) */
long long debug_request(struct server *s, const long long *a);
/* server.c: ブロックされていない保留中のシグナルがあるか (サーバースレッドから呼ぶ) */
int sig_pending_now(void);

/* server.c */
void server_init(HANDLE job);
/* server.c: 分けたときの broker。ydkproc のジョブと閉じ込めを用意する (負なら失敗)、ydkproc の起動の頼みを受ける */
int server_broker_init(void);
void server_on_broker(struct bk_slot *c);
/* スロットを割り当てる */
struct server *server_new(void);
/* 絶対パスのシンボリックリンクをたどって正規の形にする (/proc/self/exe と同じ)。たどれなければ変えずに -1 */
int canon_path(char *path, size_t size);
/* path の最後の部分を comm の形 (15 文字まで) にする */
void comm_of(char name[16], const char *path);
/* 開始情報をスロットに書く (execfn は AT_EXECFN。NULL なら exe) */
int server_put_start(struct server *s, const char *exe, const char *execfn, int argc, char *const *argv,
		     char *const *envp);
/* ydkproc.exe を止めた状態で起動し、s のスロットとイベントを引き継ぐ */
int server_spawn(struct server *s, PROCESS_INFORMATION *pi);
/* server_spawn した ydkproc を動かす (予備なら go を鳴らす)。pi->hThread を閉じる */
void server_resume(PROCESS_INFORMATION *pi);
/* サーバースレッドを起こしてホストタスクを作る。作ったタスクの tid か負のエラーを返す。
 * from のホストスレッドは、戻るまで LKL の syscall に入ってはいけない */
long server_start(struct server *s, long from, unsigned long clone_flags, int exec);
/* ydkproc をつないで要求の受け付けを始める */
void server_go(struct server *s, HANDLE proc);
/* すべてのサーバースレッドに、保留中のシグナルを見直させる (self は除く。NULL なら全部) */
void server_broadcast(struct server *self);

/* 動いている Linux のプロセス (ydk --ps)。pid ごとに1つ (スレッドはまとめて数える) */
struct server_ps {
	long pid;
	unsigned long winpid; /* ydkproc の Windows の pid */
	int threads;
	char cmd[256];
};
/* 一覧を malloc して返し、数を *n に入れる */
struct server_ps *server_list(int *n);
