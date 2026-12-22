/*
 * LKL の起動 (ydkd と ydkrun で共有する)。
 */
#pragma once
#include <wchar.h>

/* ydkd を分けたとき (src/ydkd/split.c) のカーネル側が broker に頼む関数 (src/ydkd/split.c の bk_call と同じ形) */
typedef long long (*hostfs_broker_fn)(unsigned op, const long long *a, int na, const void *in, unsigned inlen, void *out,
				      unsigned outcap, unsigned *outlen, long long *h);

/* LKL を起動し、rootfs.img (ext4) をマウントして chroot する。/proc と /dev も用意する */
int boot_kernel(const char *imgpath, int verbose);

/* vhdx.c: VHDX (可変長と固定長) をブロックデバイスにする。vhdx_is はファイルの頭が "vhdxfile" か。vhdx_open は
 * lkl_disk の handle に入れるものを返し (使えなければ NULL)、ops には vhdx_blk_ops を入れる */
int vhdx_is(void *h);
void *vhdx_open(void *h, int ro, const char *path);
extern struct lkl_dev_blk_ops vhdx_blk_ops;
/* 開いている VHDX の、まだ書いていない BAT を書く (ydkd が終わる前、sync の後) */
void vhdx_flush_all(void);

/* ydkd が終わる前に呼ぶ: sync し、読み書きでマウントした --disk を外し、読み書きの / を読み取り専用にし直す
 * (ext4 のジャーナルを残さない)。外せなければ知らせてそのまま */
void boot_unmount_disks(void);

/* boot_kernel の前に呼ぶ: ディスクのイメージ (ext4) をもう1つ足し、起動後に mountpoint にマウントする
 * ("イメージ:マウント先" の形の引数。ydkd --disk)。最大 8 個。負なら形が違う */
int boot_add_disk(const char *spec);

/* boot_kernel の前に呼ぶ: Windows の GPU の部品を /usr/lib/wsl に見せるか (既定は見せる。ydkd --no-gpu、
 * ydk.conf の gpu = false で止める) */
void boot_set_gpu(int on);
/* boot_kernel の前に呼ぶ: /dev/kvm (10:232。パッチ 0039、ioctl は ydkproc の runtime/kvm.c) を作るか (既定は作らない。
 * ydk.conf の kvm = true) */
void boot_set_kvm(int on);
/* boot_kernel の後: /usr/lib/wsl/lib をマウントしたのに ld.so のキャッシュに入っていない (ldconfig を動かす) */
int boot_gpu_needs_ldconfig(void);
/* boot_kernel の後: d3d12 の OpenGL を既定にするなら、Mesa に選ばせる GPU の名前 (要らなければ "")。しないなら NULL
 * (session.c が GALLIUM_DRIVER=d3d12 と MESA_D3D12_DEFAULT_ADAPTER_NAME を付ける) */
const char *boot_gpu_gl(void);
/* boot_kernel の前に呼ぶ: native_gpu (ydk.conf) か。そのときだけ、ユーザーのディストリの glvnd と GBM の置き場に
 * system.img の yadokari の Mesa (/opt/ydk-mesa-native) を差し込む。違えば前に置いたものを外す (boot.c の boot_mesa_native) */
void boot_set_native_gpu(int on);

/* boot_kernel の前に呼ぶ: LKL のメモリの大きさ (MB。.ydk.conf の memory-min と memory-max)。最初に min をコミットし、
 * memfd や tmpfs など捨てられないもので足りなくなると max まで足す。ページキャッシュでは増えないので、キャッシュを
 * 大きくしたいときは min を上げる。0 は既定 (min 256、max は 4G と RAM の半分の小さいほう) */
void boot_set_memory_mb(unsigned min_mb, unsigned max_mb);
/* boot_kernel の前に呼ぶ: LKL の CPU の数 (.ydk.conf の cpus。呼ばなければ物理コアの半分で 1〜4) */
void boot_set_cpus(unsigned n);
/* boot_kernel の前に呼ぶ: LKL の空いたページの物理メモリを Windows に返すか (.ydk.conf の memory-return。既定は返さない)。
 * boot_memory_return はその値 (ydkd/shm.c が、区画に写したファイルを LKL のキャッシュから落とすかを決める) */
void boot_set_memory_return(int on);
int boot_memory_return(void);

/* boot_kernel の前に呼ぶ: rootfs のイメージを読み取り専用で使う (ydkd --ro-root。ydk --import が system.img を / に
 * するとき)。/tmp は tmpfs になり、GPU の部品は見せない */
void boot_set_root_ro(int on);
/* boot_kernel の前に呼ぶ: / に OverlayFS を重ねる (ydk.conf の upper。Windows の Write Filter のような形)。rootfs の
 * イメージは読むだけの下の層になり、書いたものは上の層に入る。spec は上の層の ext4 のディスク (イメージか VHDX。
 * 分けたときは broker が開いた "@<16 進>")。NULL か "" なら重ねない。長すぎれば負。ext4 のイメージの root だけで
 * 使え、ほかの root では boot_kernel が失敗する。メモリ (tmpfs) には置けない (boot.c の upper_path の説明) */
int boot_set_upper(const char *spec);
/* boot_kernel の前に呼ぶ: 重ねを通さないパス (ydk.conf の upper-direct。空白で区切った絶対パス、8 個まで)。上の層の
 * ディスクの direct/<パス> をそこへ bind する (Podman や Docker の overlay の置き場)。形が違えば負 */
int boot_set_upper_direct(const char *list);
/* boot_kernel の後: 上の層を重ねて動いている */
int boot_upper_active(void);
/* boot_kernel の前に呼ぶ: システムディストリ (system.img。tools/image/mksystem.sh) を読み取り専用で
 * /mnt/ydkg/distro にマウントする。NULL なら使わない */
void boot_set_system(const char *path);
/* boot_kernel の後: システムディストリをマウントできた (session_run_system で動かせる) */
int boot_system_mounted(void);
/* システムディストリに bind した /tmp/.X11-unix が古ければ bind し直す (システムディストリのセッションを始めるとき) */
void boot_system_rebind_x11(void);
/* システムディストリの / (ユーザーのディストリから見たパス) と、共有の場所 */
#define YDKG_DIR "/mnt/ydkg"
#define YDKG_ROOT YDKG_DIR "/distro"

/* boot_kernel の前に呼ぶ: eth0 を libslirp (NAT) につなぐ (ydkd --net。netslirp.c)。Docker の bridge ネットワークの
 * コンテナが外へ出る道 */
void boot_enable_net(void);
/* netslirp.c: boot_kernel が呼ぶ。カーネルの起動の前 (デバイスを足す) と後 (eth0 を上げる) */
int netslirp_add(void);
void netslirp_up(void);
/* 分けたときのカーネル側: 閉じ込める前に libslirp を読み込む (--net のときだけ)。libslirp のソケットは broker に作って
 * もらう (netslirp_broker は空いている枠を使う頼み。src/ydkd/split.c の bk_call) */
void netslirp_preload(void);
extern hostfs_broker_fn netslirp_broker;

/*
 * 標準入出力を用意して、ホスト側のスレッドで Windows の標準入出力と中継する。中継に使う fd (200 番台)
 * は CLOEXEC。
 * - tty が 0: LKL のパイプを呼び出し元のタスクの fd 0/1/2 にする
 * - tty が 1: LKL の pty (devpts) を作り、従側を fd 0/1/2 にする (O_NOCTTY。制御端末にするのは
 *   最初のプロセスが setsid の後で TIOCSCTTY)。主側を Windows のコンソール (VT モード) と中継する。
 *   キー入力はそのまま pty に入れるので、Ctrl-C / Ctrl-Z などは LKL の端末の処理がシグナルにする
 */
int console_setup(int tty);
/* 標準入出力がどちらも Windows のコンソールか (端末として使えるか) */
int console_is_tty(void);
/* fd 0/1/2 を閉じる。Linux 側も閉じていれば中継スレッドが残りを出し切って終わるので、少し待つ。
 * コンソールの設定を元に戻す */
void console_finish(void);

/* /etc/resolv.conf (Windows の DNS サーバーから)、ホスト名、/etc/localtime (Windows のタイムゾーンから) を用意する
 * (boot_kernel が呼ぶ) */
void boot_net_files(void);

/* hosttime.c: LKL の時計とタイマーを高分解能のものにする (lkl_init の前に呼ぶ) */
void hosttime_install(void);
/* hostsync.c: LKL のセマフォと mutex をユーザーモードで済むものにする (lkl_init の前に呼ぶ) */
void hostsync_install(void);
/* modmem.c: カーネルモジュールのメモリを lkl.dll の近くから取る (lkl_init の前に呼ぶ) */
void modmem_install(void);
/* このスレッドに LKL のホストタスクが結び付いているか (hostsync.c が tls_set を包んで覚える) */
int hostsync_thread_has_task(void);

/* hostsock.c: AF_INET / AF_INET6 のソケットを Winsock に中継する (patches/lkl/0006)。lkl_init の前に
 * lkl_host_ops.hostsock_ops に入れる */
struct lkl_hostsock_ops *hostsock_ops(void);

/* hostfs.c: Windows のファイルを hostfs (patches/lkl/0007) で見せる。lkl_init の前に
 * lkl_host_ops.hostfs_ops に入れる。boot_kernel がドライブを /mnt/c などにマウントする */
struct lkl_hostfs_ops *hostfs_ops(void);
/* hostfs.c: ydkd を分けたとき (src/ydkd/split.c) のカーネル側は、パスの操作を broker に頼む (hostfs_broker を入れる。
 * NULL なら自分で行う)。broker は hostfs_serve でそれを処理し、開いたハンドルを *oh に返す (呼ぶ側がカーネル側に渡す) */
extern hostfs_broker_fn hostfs_broker;
long long hostfs_serve(unsigned op, const long long *a, unsigned char *data, unsigned *len, void **oh, long long *ov);
/* boot.c: 分けたときの broker の側。hostfs の守りの規則を入れる (分けないときは boot_kernel が入れるもの)、カーネル側に
 * 渡す Windows の値を調べる (ドライブ、GPU の部品、DNS、状態の置き場。"名前=値" の行)、イメージを開く、--disk の
 * 書き方を分ける (path は MAX_PATH、mnt は 256 バイト) */
int boot_broker_policy(const char *imgpath);
/* Windows の DNS サーバー (3 つまで。分けたときのカーネル側は broker から受け取ったもの)。数を返す */
int boot_winenv_dns(char out[3][64]);
unsigned boot_winenv_collect(char *buf, unsigned size);
void *boot_open_image(const char *path, int ro);
int boot_disk_spec(const char *spec, char *path, char *mnt, int *ro);
/* hostsock.c: 同じく、ソケットと ICMP のハンドルを作るのを broker に頼む。broker は hostsock_serve で作る */
extern hostfs_broker_fn hostsock_broker;
long long hostsock_serve(unsigned op, const long long *a, void **oh);
long long hostsock_serve_accept(void *listen_dup, void **oh);
/* hostfs.c: Windows のディレクトリ ("D:\x") の下で、持ち主・モード・デバイスファイルを NTFS の拡張属性に持つ
 * (WSL の DrvFs の metadata と同じ形)。hostfs を / にするときと、環境変数 YDK_HOSTFS_META */
void hostfs_add_meta_dir(const char *dir);
/* hostfs.c の守り: Windows のパスの規則 (いちばん長く一致したもの)。pol は HOSTFS_RW / RO / DENY、owner は見せる持ち主と
 * モード (USER: 既定のユーザーと umask、ROOT: root の 0555、YDKG: 1000 の 0700)。partial なら区切りの境目でなくても一致 */
#define HOSTFS_RW 0
#define HOSTFS_RO 1
#define HOSTFS_DENY 2
#define HOSTFS_OWNER_USER 0
#define HOSTFS_OWNER_ROOT 1
#define HOSTFS_OWNER_YDKG 2
void hostfs_rule(const char *win, int pol, int owner, int partial); /* win は ANSI */
void hostfs_rule_w(const wchar_t *win, int pol, int owner, int partial);
/* 規則を表に入れられなかった (起動を止める。断る規則を落とすと見せてしまう) */
int hostfs_rules_lost(void);
/* 許可の一覧 (ydk.conf の share) に足す。1 つでも足すと、規則の当たらない場所は共有の中だけを見せる。win は UTF-8 の
 * Windows のパスで、NULL なら何も足さずに一覧だけを有効にする (share = none)。無い場所や足せないときは負 */
int hostfs_share(const char *win, int ro);
/* ふつうのファイルに見せる持ち主と umask (既定 1000、1000、077) */
void hostfs_set_owner(unsigned uid, unsigned gid, unsigned umask);
/* boot_kernel の前に呼ぶ: hostfs で断る Windows のパスを足す (ydk.conf、ログ。ANSI) */
void boot_hostfs_deny(const char *win);

/*
 * LKL の syscall を呼んだホストのスレッドが終わる前に呼ぶ。そのスレッドのホストタスクを exit で終える
 * (パッチ 0001 の経路)。そのままスレッドが終わると LKL は TLS の後始末 (del_host_task) でタスクを
 * 終えるが、Windows ではそれがスレッドの終了処理 (ローダーのロックを持った状態) の中で走るので避ける
 */
void boot_thread_done(void);

/*
 * ホストのスレッドの LKL の syscall がシグナルで中断されたか (-EINTR、-ERESTART*)。ホストのスレッドは全部 host0 の
 * タスクで、親が先に終わった子は host0 に引き取られるので、トレースされていた子が死んだときなどに host0 にシグナルが
 * 保留され、中継の read などが中断される。host0 はシグナルを処理しないので、boot_host0_drain で取り除いてやり直す
 */
static inline int boot_interrupted(long long r)
{
	return r == -4 || r == -512 || r == -513 || r == -514 || r == -516;
}
void boot_host0_drain(void);

/* LKL の syscall を1つ呼ぶ (ホスト側の補助) */
long long boot_sys(long nr, long long a, long long b, long long c, long long d);
/* ydkd のホストのタスクが開いた fd を、CLOEXEC で 100 番以上に移す (元は閉じる)。ホストのタスクは fd の表を共有し、
 * セッションは子の標準入出力を 0、1、2 番に dup3 で置くので、低い番号のままだと上書きされる */
long long boot_hi_fd(long long fd);
