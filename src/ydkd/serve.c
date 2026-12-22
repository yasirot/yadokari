/*
 * 常駐の ydkd とサービス化 (Phase 3d)。
 *
 *   ydkd serve [オプション]... [rootfs.img]   (オプションの一覧は serve_command の使い方の表示と internal/usage.md)
 *     LKL を起動したまま、名前付きパイプ \\.\pipe\ydkd-<名前> で ydk.exe を待つ (session.c)。
 *     コマンドラインで指定しなかったものは、ホストの ydk.conf の [名前] の節から取る (merge_conf。src/conf/conf.h)。
 *     --no-gpu は Windows の GPU の部品を /usr/lib/wsl に見せない (boot.c の boot_gpu)。
 *     --native-gpu (ydk.conf の native_gpu = true) は、Linux のプログラムに Windows の d3d12.dll を直接呼ばせる
 *     (/dev/dxg の ioctl で関数を渡す。閉じ込めのトークンは UWP のアプリと同じ形にする。internal/android.md)。
 *     --kvm (ydk.conf の kvm = true) は /dev/kvm を作り、KVM の ioctl に ydkproc が WHP で答える (runtime/kvm.c)。
 *     --boot は起動時に /bin/sh -c で動かすコマンド (サーバーの起動など)。Ctrl-C か
 *     `ydk --shutdown` で、すべてのプロセスに SIGTERM (5秒後に SIGKILL) を送って止める。
 *     --disk はもう1つの ext4 のイメージ (boot.c)、--pipe は Windows の名前付きパイプと LKL の中の
 *     unix ソケットの中継 (relay.c。例: docker_engine=/var/run/docker.sock)、--net は eth0 を libslirp につなぐ
 *     (netslirp.c。Docker の bridge ネットワーク)、--upper は / に OverlayFS で重ねる上の層 (ext4 のディスク。
 *     元の root は読むだけの下の層になる。boot.c の boot_set_upper)、--no-upper は ydk.conf の upper を使わない
 *   ydkd service uninstall [--name 名前]
 *     前の版の `ydkd service install` で登録したサービス ydkd-<名前> を消す。
 *   ydkd service-run ...: サービスとして起動されたときの入口 (引数は serve と同じ)
 *
 * サービスとしての登録 (service install) はやめた。LocalSystem で動かすと、LKL の中のプロセスがみな SYSTEM の
 * 権限を持ち (LKL の中のコードは Windows の API を直接呼べる)、ydkd.exe、lkl.dll、イメージ、ログがユーザーの
 * 書ける場所にあれば、それを書き換えるだけで SYSTEM になれる (docs/security.md)。service-run も、SYSTEM などの
 * サービス用のアカウントでは動かない。常駐は ydk.exe が起動する ydkd serve (ユーザーの権限) で行う
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"
#include "../conf/conf.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define LX_ECHILD 10
#define MAX_LIST 8

struct opts {
	const char *name, *boot, *log, *img;
	const char *disks[MAX_LIST], *pipes[MAX_LIST]; /* --disk、--pipe (サービスの登録で引き継ぐ) */
	int ndisks, npipes;
	int net;
	int nogpu; /* --no-gpu か ydk.conf の gpu = false */
	int noaudio; /* --no-audio か ydk.conf の audio = false */
	int nosandbox; /* --no-sandbox か ydk.conf の sandbox = false (既定は閉じ込める。sandbox.c) */
	int native_gpu; /* --native-gpu か ydk.conf の native_gpu = true (Windows の d3d12.dll を直接。sandbox.c、dxg.c) */
	/* --kvm か ydk.conf の kvm = true: /dev/kvm を作り、ydkproc に Windows ハイパーバイザー プラットフォーム (WHP) を
	 * 使わせる (トークンを native_gpu の形にして能力 hypervisorPlatform を足す。sandbox.c、runtime/kvm.c)。WHP が使えな
	 * ければ apply が使わない (kvm_ok) */
	int kvm;
	/* --interop か ydk.conf の interop = true: Linux から Windows の .exe を動かす (interop.c)。分けたときは broker が決め、
	 * カーネル側に --interop を渡す */
	int interop;
	/* --no-interop-path か ydk.conf の interop_path = false: interop のとき Windows の PATH を Linux の PATH に足さない */
	int nointerop_path;
	/* --no-open か ydk.conf の open = false: ydkopen (URL とファイルを Windows で開く。open.c) を受け付けない。分けたときは
	 * broker が決め、カーネル側に --no-open を渡す */
	int noopen;
	const char *system; /* --system / ydk.conf の system。"" なら使わない (--no-system、system = false) */
	const char *envs[MAX_LIST]; /* ydk.conf の env、env2… */
	int nenvs;
	/* --memory-min / --memory-max か ydk.conf の memory-min / memory-max (LKL のメモリ。例 1G、512M。最初に min を
	 * コミットし、足りなければ max まで足す。省くと 1G と 4G。boot.c の memory_defaults)。--memory か ydk.conf の memory (前の書き方) は、
	 * 書いていないほうの min と max を両方その値にする (前と同じく、起動の時にその大きさを全部取る) */
	const char *memory_min, *memory_max, *memory;
	/* --cpus か ydk.conf の cpus: LKL の CPU の数 (1〜8。省くと物理コアの半分で 1〜4。boot.c の boot_cpus_auto)。2 以上なら、ホストタスクは
	 * プロセスやスレッドごとに CPU を割り当てられ、別の CPU のものと同時に syscall を進める (internal/smp-plan.md) */
	const char *cpus;
	/* LKL の冷えたキャッシュを捨てて、空いたページの物理メモリを Windows に返す (boot.c の mem_trim_thread と mem_discard、
	 * patches/lkl/0038)。既定は返す。--no-memory-return か ydk.conf の memory-return = false で -1 (返さない)。
	 * --memory-return は 1 */
	int memory_return;
	/* --fork-share か ydk.conf の fork-share = true: 2 回目からの fork の前に、私有のメモリを子と書き込み時コピーで
	 * 共有するビューに置き換え、子ごとの Windows のコミットを減らす (runtime/sys.c の cow_prepare_fork)。既定は使わない
	 * (-1)。プログラムが自分で作ったスタック (コルーチンなど) が置き換えた所にあると、子も親も消えるため。環境変数
	 * YDK_FORK_SHARE で ydkproc に渡す */
	int fork_share;
	/* --file-cache か ydk.conf の file-cache (Windows のディレクトリ): 読むだけの MAP_PRIVATE に写すファイルの写しを
	 * そこのファイルに置く (ydkd/shm.c。触ったページだけが常駐し、Windows が捨てて読み直せる)。分けたときは使わない */
	const char *file_cache;
	int split;          /* --split か ydk.conf の split = true: broker とカーネル側に分ける (split.c) */
	int nosplit;        /* --no-split: ydk.conf に split = true があっても分けない */
	const char *kernel; /* --kernel <broker のハンドル>: 分けたときのカーネル側 (broker が付ける) */
	const char *owner;  /* --owner uid,gid,umask: 分けたときのカーネル側に broker が渡す、ydk.conf の automount */
	/* --upper か ydk.conf の upper: / に OverlayFS で重ねる上の層 (ext4 のディスク。boot.c の boot_set_upper)。
	 * --no-upper は重ねずに元の root だけで起動する (元の root の初期設定をするとき。upper_skipped が付く) */
	const char *upper;
	int noupper, upper_skipped;
	const char *upper_direct; /* --upper-direct か ydk.conf の upper-direct: 重ねを通さないパス (boot_set_upper_direct) */
};

/* 上の層の値がメモリ (tmpfs)。まだ使えない (boot.c の upper_path の説明) */
static int upper_is_mem(const char *v)
{
	return !_stricmp(v, "tmpfs") || !_stricmp(v, "memory");
}

/* "1G"、"512M"、"512" (MB) を MB にする。128MB〜64GB の外か、形が違えば 0 */
static unsigned memory_mb(const char *v)
{
	char *end;
	unsigned long n = strtoul(v, &end, 10);
	if (end == v)
		return 0;
	while (*end == ' ')
		end++;
	if (*end == 'G' || *end == 'g')
		n *= 1024, end++;
	else if (*end == 'M' || *end == 'm')
		end++;
	if (*end == 'B' || *end == 'b')
		end++;
	if (*end || n < 128 || n > 64 * 1024)
		return 0;
	return (unsigned)n;
}

static int parse(int argc, char **argv, int ai, struct opts *o)
{
	o->name = ydkconf_default_name();
	for (; ai < argc; ai++) {
		if (!strcmp(argv[ai], "-v"))
			lkr_verbose = 1;
		else if (!strcmp(argv[ai], "-vv"))
			lkr_verbose = 2;
		else if (!strcmp(argv[ai], "--name") && ai + 1 < argc)
			o->name = argv[++ai];
		else if (!strcmp(argv[ai], "--boot") && ai + 1 < argc)
			o->boot = argv[++ai];
		else if (!strcmp(argv[ai], "--log") && ai + 1 < argc)
			o->log = argv[++ai];
		else if (!strcmp(argv[ai], "--net"))
			o->net = 1;
		else if (!strcmp(argv[ai], "--no-gpu"))
			o->nogpu = 1;
		else if (!strcmp(argv[ai], "--memory-max") && ai + 1 < argc)
			o->memory_max = argv[++ai];
		else if (!strcmp(argv[ai], "--memory") && ai + 1 < argc)
			o->memory = argv[++ai];
		else if (!strcmp(argv[ai], "--memory-min") && ai + 1 < argc)
			o->memory_min = argv[++ai];
		else if (!strcmp(argv[ai], "--cpus") && ai + 1 < argc)
			o->cpus = argv[++ai];
		else if (!strcmp(argv[ai], "--memory-return"))
			o->memory_return = 1;
		else if (!strcmp(argv[ai], "--no-memory-return"))
			o->memory_return = -1;
		else if (!strcmp(argv[ai], "--fork-share"))
			o->fork_share = 1;
		else if (!strcmp(argv[ai], "--no-fork-share"))
			o->fork_share = -1;
		else if (!strcmp(argv[ai], "--file-cache") && ai + 1 < argc)
			o->file_cache = argv[++ai];
		else if (!strcmp(argv[ai], "--system") && ai + 1 < argc)
			o->system = argv[++ai];
		else if (!strcmp(argv[ai], "--no-system"))
			o->system = "";
		else if (!strcmp(argv[ai], "--no-audio"))
			o->noaudio = 1;
		else if (!strcmp(argv[ai], "--no-sandbox"))
			o->nosandbox = 1;
		else if (!strcmp(argv[ai], "--native-gpu"))
			o->native_gpu = 1;
		else if (!strcmp(argv[ai], "--kvm"))
			o->kvm = 1;
		else if (!strcmp(argv[ai], "--interop"))
			o->interop = 1;
		else if (!strcmp(argv[ai], "--no-interop-path"))
			o->nointerop_path = 1;
		else if (!strcmp(argv[ai], "--no-open"))
			o->noopen = 1;
		else if (!strcmp(argv[ai], "--sandbox"))
			; /* 既定 (前の版の書き方) */
		else if (!strcmp(argv[ai], "--split"))
			o->split = 1;
		else if (!strcmp(argv[ai], "--no-split"))
			o->nosplit = 1;
		else if (!strcmp(argv[ai], "--kernel") && ai + 1 < argc)
			o->kernel = argv[++ai];
		else if (!strcmp(argv[ai], "--owner") && ai + 1 < argc)
			o->owner = argv[++ai];
		else if (!strcmp(argv[ai], "--env") && ai + 1 < argc && o->nenvs < MAX_LIST)
			o->envs[o->nenvs++] = argv[++ai];
		else if (!strcmp(argv[ai], "--disk") && ai + 1 < argc && o->ndisks < MAX_LIST)
			o->disks[o->ndisks++] = argv[++ai];
		else if (!strcmp(argv[ai], "--upper") && ai + 1 < argc)
			o->upper = argv[++ai];
		else if (!strcmp(argv[ai], "--upper-direct") && ai + 1 < argc)
			o->upper_direct = argv[++ai];
		else if (!strcmp(argv[ai], "--no-upper"))
			o->noupper = 1;
		else if (!strcmp(argv[ai], "--upper-skipped"))
			o->upper_skipped = 1; /* 分けたときのカーネル側: broker が --no-upper で上の層を外した */
		else if (!strcmp(argv[ai], "--pipe") && ai + 1 < argc && o->npipes < MAX_LIST)
			o->pipes[o->npipes++] = argv[++ai]; /* 名前付きパイプ=unix ソケット (relay.c) */
		else if (argv[ai][0] == '-')
			return -1;
		else if (!o->img)
			o->img = argv[ai];
		else
			return -1;
	}
	return 0;
}

/* 指定しなかったものを ydk.conf の [名前] から取る。disk と pipe は、コマンドラインで1つでも指定したら
 * ydk.conf のものは使わない (足し合わせない) */
static void merge_conf(struct opts *o)
{
	static char img[MAX_PATH], log[MAX_PATH], boot[4096], disks[MAX_LIST][MAX_PATH + 256], pipes[MAX_LIST][512];
	static char sys[MAX_PATH], envs[MAX_LIST][1024], memmin[64], memmax[64], mem[64], fcache[MAX_PATH], upper[MAX_PATH];
	static char cpus[16];
	const char *s = o->name;
	if (!o->cpus && ydkconf_get(s, "cpus", cpus, sizeof cpus) && cpus[0])
		o->cpus = cpus;
	if (!o->memory_return)
		o->memory_return = ydkconf_bool(s, "memory-return", 1) ? 1 : -1;
	if (!o->fork_share)
		o->fork_share = ydkconf_bool(s, "fork-share", 0) ? 1 : -1;
	if (!o->file_cache && ydkconf_path(s, "file-cache", fcache, sizeof fcache, 0))
		o->file_cache = fcache;
	if (!o->memory_min && ydkconf_get(s, "memory-min", memmin, sizeof memmin) && memmin[0])
		o->memory_min = memmin;
	if (!o->memory_max && ydkconf_get(s, "memory-max", memmax, sizeof memmax) && memmax[0])
		o->memory_max = memmax;
	if (!o->memory && ydkconf_get(s, "memory", mem, sizeof mem) && mem[0])
		o->memory = mem;
	/* system: パスか false。書かなければ ydkd.exe と同じフォルダの system.img (あれば) */
	if (!o->system) {
		char v[MAX_PATH];
		int b = ydkconf_get(s, "system", v, sizeof v) && v[0] ? ini_bool(v, -1) : 1; /* -1: パス */
		if (b == 0)
			o->system = "";
		else if (b < 0 && ydkconf_path(s, "system", sys, sizeof sys, 0))
			o->system = sys;
		else {
			char *slash;
			GetModuleFileNameA(NULL, sys, sizeof sys);
			if ((slash = strrchr(sys, '\\')) && (size_t)(slash - sys) + 12 < sizeof sys) {
				strcpy(slash + 1, "system.img");
				o->system = GetFileAttributesA(sys) == INVALID_FILE_ATTRIBUTES ? "" : sys;
			}
		}
	}
	if (!o->img && ydkconf_path(s, "image", img, sizeof img, 0))
		o->img = img;
	if (!o->log && ydkconf_path(s, "log", log, sizeof log, 0))
		o->log = log;
	if (!o->boot && ydkconf_get(s, "boot", boot, sizeof boot) && boot[0])
		o->boot = boot;
	if (!o->net)
		o->net = ydkconf_bool(s, "net", 0);
	if (!o->nogpu)
		o->nogpu = !ydkconf_bool(s, "gpu", 1);
	if (!o->noaudio)
		o->noaudio = !ydkconf_bool(s, "audio", 1);
	if (!o->nosandbox)
		o->nosandbox = !ydkconf_bool(s, "sandbox", 1);
	if (!o->native_gpu)
		o->native_gpu = ydkconf_bool(s, "native_gpu", 0);
	if (!o->kvm)
		o->kvm = ydkconf_bool(s, "kvm", 0);
	if (!o->interop)
		o->interop = ydkconf_bool(s, "interop", 0);
	if (!o->nointerop_path)
		o->nointerop_path = !ydkconf_bool(s, "interop_path", 1);
	if (!o->noopen)
		o->noopen = !ydkconf_bool(s, "open", 1);
	if (!o->split && !o->nosplit)
		o->split = ydkconf_bool(s, "split", 0);
	/* upper: ディスクのパス。--no-upper なら重ねない (書いてあったことは覚えておき、重ねていると思っている
	 * ydk.exe のセッションを断る。session.c) */
	if (!o->upper && ydkconf_get(s, "upper", upper, sizeof upper) && upper[0]) {
		/* パスを扱えなければ ("" にして) 起動しない。黙って重ねずに起動すると、元の root に書いてしまう */
		if (!upper_is_mem(upper) && !ydkconf_path(s, "upper", upper, sizeof upper, 0))
			upper[0] = 0;
		o->upper = upper;
	}
	static char udirect[8 * 256 + 64];
	if (!o->upper_direct && ydkconf_get(s, "upper-direct", udirect, sizeof udirect) && udirect[0])
		o->upper_direct = udirect;
	if (o->noupper && o->upper) {
		o->upper = NULL;
		o->upper_skipped = 1;
		/* 元の root を直すための起動なので、ydk.conf の boot は動かさない (イメージの /etc/ydk.conf の [boot] は動く。
		 * コマンドラインの --boot も動く) */
		if (o->boot == boot)
			o->boot = NULL;
	}
	char key[16];
	if (!o->ndisks)
		for (int i = 1; i <= MAX_LIST; i++) {
			snprintf(key, sizeof key, i == 1 ? "disk" : "disk%d", i);
			if (ydkconf_path(s, key, disks[o->ndisks], sizeof disks[0], 1))
				o->disks[o->ndisks] = disks[o->ndisks], o->ndisks++;
		}
	if (!o->npipes)
		for (int i = 1; i <= MAX_LIST; i++) {
			snprintf(key, sizeof key, i == 1 ? "pipe" : "pipe%d", i);
			if (ydkconf_get(s, key, pipes[o->npipes], sizeof pipes[0]) && pipes[o->npipes][0])
				o->pipes[o->npipes] = pipes[o->npipes], o->npipes++;
		}
	if (!o->nenvs)
		for (int i = 1; i <= MAX_LIST; i++) {
			snprintf(key, sizeof key, i == 1 ? "env" : "env%d", i);
			if (ydkconf_get(s, key, envs[o->nenvs], sizeof envs[0]) && envs[o->nenvs][0])
				o->envs[o->nenvs] = envs[o->nenvs], o->nenvs++;
		}
}

/*
 * hostfs で断るもの (boot.c の既定に足す): ydk.conf (書き換えれば次の起動で許可を広げられる)、ログ、ydk.conf に書いた
 * ほかのディストリのイメージとディスク。あわせて ydk.conf の automount (uid=、gid=、umask=。WSL の automount の
 * options と同じ書き方) で、Windows のファイルに見せる持ち主と umask を決める。
 * share、share2… (許可の一覧。"C:\path" か "C:\path:ro"、"none" で何も見せない) があれば、Windows のファイルはそこだけを
 * 見せる。書き方の誤り (空の値、無い場所) では起動しない。黙って飛ばすと、制限の無いまま動くか、気づかないうちに
 * 何も見えなくなる
 */
#define MAX_SHARES 16
static int hostfs_shares(const struct opts *o)
{
	char key[16], v[MAX_PATH * 3 + 8];
	for (int i = 0; i <= MAX_SHARES; i++) {
		snprintf(key, sizeof key, i ? "share%d" : "share", i);
		if (!ydkconf_get(o->name, key, v, sizeof v))
			continue;
		if (!*v) {
			fprintf(stderr, "ydkd: %s の [%s] %s が空です (何も見せないなら none と書いてください)\n", ydkconf_file(), o->name, key);
			return -1;
		}
		if (!_stricmp(v, "none")) {
			hostfs_share(NULL, 0);
			continue;
		}
		size_t n = strlen(v);
		int ro = n > 5 && !_stricmp(v + n - 3, ":ro");
		if (ro)
			v[n - 3] = 0;
		/* 相対パスは ydk.conf の置き場ではなく ydkd の作業フォルダからになるので、絶対パスだけ */
		if (!(((v[0] | 0x20) >= 'a' && (v[0] | 0x20) <= 'z') && v[1] == ':' && (v[2] == '\\' || v[2] == '/'))) {
			fprintf(stderr, "ydkd: %s の [%s] %s は C:\\... の形で書いてください: %s\n", ydkconf_file(), o->name, key, v);
			return -1;
		}
		if (hostfs_share(v, ro) < 0) {
			fprintf(stderr, "ydkd: %s の [%s] %s の場所がありません: %s\n", ydkconf_file(), o->name, key, v);
			return -1;
		}
	}
	return 0;
}

/* [sec] の key に書いたパスを断る。書いてあるのに扱えない (ANSI のコードページに無い文字など) なら負 (断る規則を
 * 作れないまま動かない) */
static int deny_conf_path(const char *sec, const char *key, int mount)
{
	char p[MAX_PATH + 256], raw[MAX_PATH * 3 + 8];
	if (!ydkconf_path(sec, key, p, sizeof p, mount)) {
		if (ydkconf_get(sec, key, raw, sizeof raw) && *raw) {
			fprintf(stderr, "ydkd: %s の [%s] %s のパスを扱えません (ANSI のコードページに無い文字があるか、長すぎます): %s\n",
				ydkconf_file(), sec, key, raw);
			return -1;
		}
		return 0;
	}
	if (mount) {
		/* "イメージ:マウント先[:ro]" のイメージだけ */
		size_t pl = strlen(p);
		if (pl > 5 && !strcmp(p + pl - 3, ":ro"))
			p[pl - 3] = 0;
		char *sep = strstr(p + 2, ":/");
		if (sep)
			*sep = 0;
	}
	boot_hostfs_deny(p);
	return 0;
}

static unsigned own_uid = 1000, own_gid = 1000, own_umask = 077;

static int hostfs_policy(const struct opts *o)
{
	/* 分けたときのカーネル側は規則を持たない (broker が判定する)。fd で stat するときの持ち主だけ受け取る */
	if (o->kernel) {
		if (o->owner && sscanf(o->owner, "%u,%u,%o", &own_uid, &own_gid, &own_umask) != 3)
			return -1;
		hostfs_set_owner(own_uid, own_gid, own_umask);
		return 0;
	}
	boot_hostfs_deny(ydkconf_file());
	if (o->log)
		boot_hostfs_deny(o->log);
	const char *pos = ydkconf_text();
	char sec[128], key[16];
	while (pos && ini_next_section(&pos, sec, sizeof sec)) {
		/* file-cache はほかのディストリの LKL のファイルの中身 (root だけが読めるものも) のコピー */
		if (deny_conf_path(sec, "image", 0) < 0 || deny_conf_path(sec, "log", 0) < 0 ||
		    deny_conf_path(sec, "file-cache", 0) < 0)
			return -1;
		/* upper (上の層のディスク。生の ext4)。tmpfs はパスではない */
		char uv[16];
		if (!(ydkconf_get(sec, "upper", uv, sizeof uv) && upper_is_mem(uv)) && deny_conf_path(sec, "upper", 0) < 0)
			return -1;
		for (int i = 1; i <= MAX_LIST; i++) {
			snprintf(key, sizeof key, i == 1 ? "disk" : "disk%d", i);
			if (deny_conf_path(sec, key, 1) < 0)
				return -1;
		}
	}
	char v[128];
	unsigned uid = 1000, gid = 1000, um = 077;
	if (ydkconf_get(o->name, "automount", v, sizeof v))
		for (char *t = strtok(v, ", "); t; t = strtok(NULL, ", ")) {
			if (!strncmp(t, "uid=", 4))
				uid = (unsigned)strtoul(t + 4, NULL, 10);
			else if (!strncmp(t, "gid=", 4))
				gid = (unsigned)strtoul(t + 4, NULL, 10);
			else if (!strncmp(t, "umask=", 6))
				um = (unsigned)strtoul(t + 6, NULL, 8);
		}
	hostfs_set_owner(uid, gid, um);
	own_uid = uid, own_gid = gid, own_umask = um;
	return hostfs_shares(o);
}

/* 値を確かめて、カーネルの起動の前に要るもの (--net、--disk) を boot に渡す */
/* apply で決めた kvm (--kvm か kvm = true で、WHP を使えるとき) */
static int kvm_ok;

static int apply(const struct opts *o)
{
	if (hostfs_policy(o) < 0)
		return -1;
	if (!o->img) {
		fprintf(stderr, "ydkd: rootfs のイメージがありません (rootfs.img を書くか、%s の [%s] に image = を書いてください)\n",
			ydkconf_file(), o->name);
		return -1;
	}
	for (int i = 0; i < o->npipes; i++)
		if (!strchr(o->pipes[i], '=')) {
			fprintf(stderr, "ydkd: pipe は 名前=unixソケット の形で書いてください (例: docker_engine=/var/run/docker.sock): %s\n",
				o->pipes[i]);
			return -1;
		}
	unsigned minmb = 0, maxmb = 0;
	const char *mmin = o->memory_min ? o->memory_min : o->memory, *mmax = o->memory_max ? o->memory_max : o->memory;
	if (o->memory && !memory_mb(o->memory)) {
		fprintf(stderr, "ydkd: memory は 128M〜64G の大きさで書いてください (例: 1G、512M): %s\n", o->memory);
		return -1;
	}
	if (o->memory_min && !(minmb = memory_mb(o->memory_min))) {
		fprintf(stderr, "ydkd: memory-min は 128M〜64G の大きさで書いてください (例: 256M、1G): %s\n", o->memory_min);
		return -1;
	}
	if (o->memory_max && !(maxmb = memory_mb(o->memory_max))) {
		fprintf(stderr, "ydkd: memory-max は 128M〜64G の大きさで書いてください (例: 4G、1G): %s\n", o->memory_max);
		return -1;
	}
	if (mmin && !minmb)
		minmb = memory_mb(mmin);
	if (mmax && !maxmb)
		maxmb = memory_mb(mmax);
	if (minmb && maxmb && minmb > maxmb) {
		fprintf(stderr, "ydkd: memory-min (%s) が memory-max (%s) より大きくなっています\n", mmin, mmax);
		return -1;
	}
	boot_set_memory_mb(minmb, maxmb);
	boot_set_memory_return(o->memory_return > 0);
	/* この後に作る ydkproc が引き継ぐ (分けたときは ydkproc を作る broker でも apply を呼ぶ) */
	SetEnvironmentVariableA("YDK_FORK_SHARE", o->fork_share > 0 ? "1" : NULL);
	if (o->cpus) {
		char *end;
		unsigned long n = strtoul(o->cpus, &end, 10);
		if (end == o->cpus || *end || n < 1 || n > 8) {
			fprintf(stderr, "ydkd: cpus は 1〜8 の数で書いてください: %s\n", o->cpus);
			return -1;
		}
		boot_set_cpus((unsigned)n);
	}
	if (o->file_cache && !o->kernel) {
		/* 写しは LKL の中のファイルの中身 (root だけが読めるものも) なので、hostfs から見せない。置き場が無いか
		 * ディレクトリでなければ起動しない (気づかないうちにページファイルの写しに戻らないように) */
		char full[MAX_PATH];
		DWORD at = GetFullPathNameA(o->file_cache, sizeof full, full, NULL) ? GetFileAttributesA(full)
										      : INVALID_FILE_ATTRIBUTES;
		if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
			fprintf(stderr, "ydkd: file-cache のディレクトリがありません: %s\n", o->file_cache);
			return -1;
		}
		boot_hostfs_deny(full);
		if (o->split)
			lkr_log("file-cache は分けたとき (split = true) には使いません (カーネル側はファイルを作れません)");
		else
			shm_set_file_cache(full);
	}
	if (o->net)
		boot_enable_net();
	boot_set_gpu(!o->nogpu);
	sandbox_set(!o->nosandbox, !o->nogpu);
	sandbox_set_native_gpu(o->native_gpu);
	boot_set_native_gpu(o->native_gpu);
	/* WHP を確かめるのは ydkd (分けたときは broker。カーネル側は閉じ込めてあり、能力が無いので確かめられない。broker は
	 * 使えたときだけ --kvm を渡す) */
	kvm_ok = o->kvm;
	if (kvm_ok && !o->kernel && !sandbox_whp_present()) {
		lkr_log("kvm = true ですが、Windows ハイパーバイザー プラットフォームを使えません (Windows の機能「Windows ハイパー"
			"バイザー プラットフォーム」を有効にして再起動してください)。/dev/kvm は作りません");
		kvm_ok = 0;
	}
	boot_set_kvm(kvm_ok);
	sandbox_set_kvm(kvm_ok);
	interop_set(o->interop);
	interop_set_path(!o->nointerop_path);
	open_set(!o->noopen);
	boot_set_system(o->system && *o->system ? o->system : NULL);
	for (int i = 0; i < o->nenvs; i++)
		if (session_add_env(o->envs[i]) < 0) {
			fprintf(stderr, "ydkd: env は 名前=値 の形で書いてください (例: MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA): %s\n",
				o->envs[i]);
			return -1;
		}
	for (int i = 0; i < o->ndisks; i++)
		if (boot_add_disk(o->disks[i]) < 0) {
			fprintf(stderr, "ydkd: disk は イメージ:マウント先 の形で書いてください (例: D:\\x\\docker.img:/var/lib/docker): %s\n",
				o->disks[i]);
			return -1;
		}
	if (o->upper && upper_is_mem(o->upper)) {
		lkr_log("upper = %s はまだ使えません (LKL の tmpfs は拡張属性の無い ramfs で、OverlayFS の上の層にすると下の層の"
			"ディレクトリを消せません)。ydk --new-disk で作ったディスクを書き、捨てるときは ydk --reset-upper を使ってください",
			o->upper);
		return -1;
	}
	if (o->upper && (!*o->upper || boot_set_upper(o->upper) < 0)) {
		lkr_log("%s の [%s] upper のパスを扱えません (ANSI のコードページに無い文字があるか、長すぎます)", ydkconf_file(),
			o->name);
		return -1;
	}
	if (o->upper && boot_set_upper_direct(o->upper_direct) < 0) {
		lkr_log("upper-direct は / で始まるパスを空白で区切って書いてください (8 個まで。. と .. は使えません): %s",
			o->upper_direct);
		return -1;
	}
	session_set_upper_skipped(o->upper_skipped);
	return 0;
}

static HANDLE make_job(void)
{
	HANDLE job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
	return job;
}

static BOOL WINAPI on_ctrl(DWORD type)
{
	if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
		session_shutdown();
		return TRUE;
	}
	return FALSE;
}

static void open_log(const char *path)
{
	static int opened; /* serve_command が設定を確かめる前にも開く (ydk.exe が起動に失敗したときにログの最後を見せる) */
	if (opened)
		return;
	opened = 1;
	HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	SetStdHandle(STD_ERROR_HANDLE, h);
	SetStdHandle(STD_OUTPUT_HANDLE, h); /* カーネルのメッセージ */
}

/*
 * 分けるとき (split.c。docs/ydkd-split.md) の broker: ydk.conf を読み、hostfs の守りの規則を入れ、イメージを開いて、
 * カーネル側を起動し、終わるのを待つ。カーネル側には決まった値とイメージのハンドル ("@<16 進>") だけを渡す
 * (カーネル側は ydk.conf を読まない)
 */
static int split_serve(struct opts *o)
{
	if (o->log)
		open_log(o->log);
	/* 守りの強さはいちばん緩い ydkproc で決まる (カーネル側は ydkproc のメモリを書くので、乗っ取られたカーネル側は
	 * ydkproc の権限で動ける)。閉じ込めない ydkproc と一緒に分けても何も守らず、fork の子もカーネル側から開けない */
	/* fprintf でなく lkr_log (コンソールの無いとき、CRT の stderr は open_log の先に向かない) */
	if (o->nosandbox) {
		lkr_log("split = true は sandbox = false と一緒に使えません (ydkproc をサンドボックスに入れないと、分けてもセキュリティは高まりません。"
			"docs/ydkd-split.md)");
		return 2;
	}
	if (apply(o) < 0)
		return 2;
	if (boot_broker_policy(o->img) < 0)
		return 1;
	scan_broker_name(o->name);
	/* パイプは broker が作って待つ: 0 番はセッション、1 番からは中継 (カーネル側の relay_start と同じ順) */
	if (session_broker_listen(o->name) < 0)
		return 1;
	for (int i = 0; i < o->npipes; i++) {
		char pn[256];
		if (relay_pipe_name(o->pipes[i], pn, sizeof pn) == 0 &&
		    split_pipe_add(pn, RELAY_PIPE_OPEN, RELAY_PIPE_MODE, 64 << 10) < 0)
			lkr_log("中継を始められません: %s", o->pipes[i]);
	}
	static const char *args[64 + 4 * MAX_LIST];
	static char bufs[3 + 2 * MAX_LIST][MAX_PATH + 300];
	HANDLE inh[3 + MAX_LIST]; /* system、disk、upper、rootfs (split.c は 16 個まで) */
	int na = 0, nb = 0, nin = 0;
#define ARG(s) (args[na++] = (s))
	ARG("serve");
	ARG("--name");
	ARG(o->name);
	if (lkr_verbose)
		ARG(lkr_verbose >= 2 ? "-vv" : "-v");
	if (o->boot)
		ARG("--boot"), ARG(o->boot);
	if (o->net)
		ARG("--net");
	if (o->nogpu)
		ARG("--no-gpu");
	if (o->noaudio)
		ARG("--no-audio");
	if (o->nosandbox)
		ARG("--no-sandbox");
	if (o->native_gpu)
		ARG("--native-gpu");
	if (kvm_ok)
		ARG("--kvm"); /* apply が WHP を確かめた後 (使えなければ渡さない) */
	if (o->interop) {
		ARG("--interop");
		if (o->nointerop_path)
			ARG("--no-interop-path");
		lkr_log("interop = true と split = true を一緒に使っています。乗っ取られたカーネル側も、broker に頼んで Windows の"
			"プログラムをユーザーの権限で動かせます (docs/security.md の「interop と hostfs」)");
	}
	if (o->noopen)
		ARG("--no-open");
	if (o->memory_min)
		ARG("--memory-min"), ARG(o->memory_min);
	if (o->memory_max)
		ARG("--memory-max"), ARG(o->memory_max);
	if (o->memory)
		ARG("--memory"), ARG(o->memory);
	if (o->memory_return)
		ARG(o->memory_return > 0 ? "--memory-return" : "--no-memory-return");
	if (o->fork_share)
		ARG(o->fork_share > 0 ? "--fork-share" : "--no-fork-share");
	if (o->cpus)
		ARG("--cpus"), ARG(o->cpus);
	for (int i = 0; i < o->nenvs; i++)
		ARG("--env"), ARG(o->envs[i]);
	for (int i = 0; i < o->npipes; i++)
		ARG("--pipe"), ARG(o->pipes[i]);
	snprintf(bufs[nb], sizeof bufs[nb], "%u,%u,%o", own_uid, own_gid, own_umask);
	ARG("--owner"), ARG(bufs[nb++]);
	/* イメージは broker が開いて渡す (カーネル側は閉じ込めると開けない) */
#define OPEN_IMG(path, ro, fmt, tail)                                                                                \
	do {                                                                                                         \
		HANDLE h_ = boot_open_image((path), (ro));                                                           \
		if (h_ == INVALID_HANDLE_VALUE) {                                                                    \
			lkr_log("%s を開けません (err %lu)", (path), GetLastError());                                 \
			return 1;                                                                                    \
		}                                                                                                    \
		SetHandleInformation(h_, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);                                  \
		inh[nin++] = h_;                                                                                     \
		snprintf(bufs[nb], sizeof bufs[nb], fmt, (unsigned long long)(uintptr_t)h_, tail);                    \
	} while (0)
	if (o->system && *o->system) {
		OPEN_IMG(o->system, 1, "@%llx%s", "");
		ARG("--system"), ARG(bufs[nb++]);
	} else {
		ARG("--no-system");
	}
	for (int i = 0; i < o->ndisks; i++) {
		char path[MAX_PATH], mnt[256], tail[300];
		int ro;
		if (boot_disk_spec(o->disks[i], path, mnt, &ro) < 0)
			return 2;
		snprintf(tail, sizeof tail, "%s%s%s", mnt[0] ? ":" : "", mnt, ro ? ":ro" : "");
		OPEN_IMG(path, ro, "@%llx%s", tail);
		ARG("--disk"), ARG(bufs[nb++]);
	}
	if (o->upper) {
		OPEN_IMG(o->upper, 0, "@%llx%s", "");
		ARG("--upper"), ARG(bufs[nb++]);
	}
	if (o->upper && o->upper_direct)
		ARG("--upper-direct"), ARG(o->upper_direct);
	if (o->upper_skipped)
		ARG("--upper-skipped");
	/* rootfs: ディレクトリなら絶対パスのまま (hostfs を / にする。守りは broker の規則) */
	DWORD at = GetFileAttributesA(o->img);
	if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
		if (!GetFullPathNameA(o->img, sizeof bufs[nb], bufs[nb], NULL))
			return 1;
	} else {
		OPEN_IMG(o->img, 0, "@%llx%s", "");
	}
	ARG(bufs[nb++]);
#undef OPEN_IMG
#undef ARG
	return split_broker(args, na, inh, nin, o->net);
}

/* 起動して、止めるよう頼まれるまで動く。終了コードを返す */
static int serve(const struct opts *o)
{
	if (o->log)
		open_log(o->log);
	if (boot_kernel(o->img, lkr_verbose) < 0)
		return 1;
	scan_disk_open(o->name);
	/* host0 は SIGCHLD を無視していて子がすぐ回収されるので、wait4 で受け取れるよう既定に戻す */
	struct lkl_sigaction act;
	memset(&act, 0, sizeof act);
	act.lkl_sa_handler = LKL_SIG_DFL;
	L(__lkl__NR_rt_sigaction, LKL_SIGCHLD, &act, 0, sizeof(lkl_sigset_t));
	/* fd 0/1/2 を先にふさぐ: interop_start は Windows の PATH を確かめるのに時間がかかり (hostfs を数十回引く)、
	 * その間に空いた fd 0〜2 を使われると、端末のセッションが「制御端末にできません (-9)」ですぐ終わった */
	session_std_fds();
	server_init(make_job());
	interop_start();
	open_start();
	if (session_listen(o->name) < 0)
		return 1;
	lkr_log("%s を \\\\.\\pipe\\ydkd-%s で動かしています (ydk.exe で接続できます)", o->img, o->name);
	/* システムディストリ (音など)。ユーザーのディストリの起動時のコマンドより先に */
	if (boot_system_mounted()) {
		const char *envs[2] = {o->noaudio ? NULL : "YDKG_AUDIO_SOCK=" AUDIO_SOCK, NULL};
		/* Weston の RDP の名前空間と、自分だけを中継する待ち受け (ydkg-init より先に /run/ydkg に用意する) */
		if (rdp_start() < 0)
			lkr_log("RDP: 用意できません。ydk --desktop weston は使えません");
		if (session_run_system("exec /usr/local/sbin/ydkg-init", envs) < 0)
			lkr_log("システムディストリの ydkg-init を動かせません");
		else if (!o->noaudio && audio_start() < 0)
			lkr_log("音: スレッドを始められません");
	}
	session_gpu_profile();
	/* Waydroid の GPU の部品 (起動時のコマンドの systemd がコンテナを起動する前に) */
	{
		/* GPU の名前は、Linux のプロセスと同じく ydk.conf の env の指定を先に使う (session.c の e_gpuname) */
		const char *an = session_conf_env("MESA_D3D12_DEFAULT_ADAPTER_NAME");
		waydroid_gpu_sync(!o->nogpu && o->native_gpu, an ? an : boot_gpu_gl());
	}
	/* 起動時のコマンド: GPU の部品を ld.so のキャッシュに入れる ldconfig (要るときだけ)、Linux 側の /etc/ydk.conf の
	 * [boot] command、続けてホストの ydk.conf の boot (--boot) */
	/* ldconfig は読み取り専用の /usr/lib/wsl/lib にリンクを作ろうとして警告を出す (WSL2 と同じ) ので捨てる */
	const char *ldc = boot_gpu_needs_ldconfig() ? "/sbin/ldconfig 2>/dev/null\n" : "";
	char *lboot = session_linux_conf();
	if (*ldc || lboot || o->boot) {
		size_t n = strlen(ldc) + (lboot ? strlen(lboot) : 0) + (o->boot ? strlen(o->boot) : 0) + 2;
		char *cmd = malloc(n);
		snprintf(cmd, n, "%s%s%s%s", ldc, lboot ? lboot : "", lboot && o->boot ? "\n" : "", o->boot ? o->boot : "");
		if (session_run_detached(cmd) < 0)
			lkr_log("起動時のコマンドを動かせません: %s", cmd);
		free(cmd);
		free(lboot);
	}
	for (int i = 0; i < o->npipes; i++)
		if (relay_start(o->pipes[i]) < 0)
			lkr_log("中継を始められません: %s", o->pipes[i]);

	/* host0 の子 (セッションのプロセスと、引き取った孤児) を回収する */
	for (;;) {
		int status = 0;
		long long w = L(__lkl__NR_wait4, -1, &status, 0x40000000 /* __WALL */ | 2 /* WUNTRACED */, 0);
		if (w == -LX_ECHILD) {
			if (session_shutting_down())
				break;
			session_wait_child(1000);
			continue;
		}
		if (w <= 0) {
			if (w == -512 || w == -4)
				host0_drain_signals(); /* main.c と同じ */
			else
				Sleep(10);
			continue;
		}
		if ((status & 0xff) == 0x7f) {
			/* host0 はジョブ制御をしないので、止まった子はすぐ続けさせる */
			L(__lkl__NR_kill, w, 18 /* SIGCONT */, 0, 0);
			continue;
		}
		if (lkr_verbose)
			lkr_log("pid %lld が終わりました (status 0x%x)", w, status);
		session_exited((long)w, status);
	}
	L(__lkl__NR_sync, 0, 0, 0, 0);
	vhdx_flush_all();
	lkr_log("止めました");
	return 0;
}

/* --- サービス ------------------------------------------------------------------------ */
static SERVICE_STATUS_HANDLE svc_handle;
static SERVICE_STATUS svc_status;
static struct opts svc_opts;

static void svc_report(DWORD state, DWORD code)
{
	svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
	svc_status.dwCurrentState = state;
	svc_status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
	svc_status.dwWin32ExitCode = code;
	svc_status.dwWaitHint = state == SERVICE_STOP_PENDING ? 10000 : 3000;
	SetServiceStatus(svc_handle, &svc_status);
}

static DWORD WINAPI svc_ctrl(DWORD ctrl, DWORD type, void *data, void *ctx)
{
	(void)type, (void)data, (void)ctx;
	if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
		svc_report(SERVICE_STOP_PENDING, 0);
		session_shutdown();
		return NO_ERROR;
	}
	return ctrl == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI svc_main(DWORD argc, char **argv)
{
	(void)argc, (void)argv;
	char name[300];
	snprintf(name, sizeof name, "ydkd-%s", svc_opts.name);
	svc_handle = RegisterServiceCtrlHandlerExA(name, svc_ctrl, NULL);
	if (!svc_handle)
		return;
	svc_report(SERVICE_START_PENDING, 0);
	/* serve は LKL を起動してから待ち受けるので、起動できた時点で RUNNING にする */
	svc_report(SERVICE_RUNNING, 0);
	int r = serve(&svc_opts);
	svc_report(SERVICE_STOPPED, r ? ERROR_SERVICE_SPECIFIC_ERROR : 0);
	TerminateProcess(GetCurrentProcess(), r);
}

/* SYSTEM、LocalService、NetworkService (サービス用の組み込みのアカウント) で動いているか。分からなければそうとみなす */
static int running_as_service_account(void)
{
	HANDLE tok;
	char tu[256];
	DWORD n;
	int r = 1;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		if (GetTokenInformation(tok, TokenUser, tu, sizeof tu, &n)) {
			PSID sid = ((TOKEN_USER *)tu)->User.Sid;
			r = IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) ||
			    IsWellKnownSid(sid, WinNetworkServiceSid);
		}
		CloseHandle(tok);
	}
	return r;
}

static int svc_uninstall(const struct opts *o)
{
	char name[300];
	snprintf(name, sizeof name, "ydkd-%s", o->name);
	SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	SC_HANDLE svc = scm ? OpenServiceA(scm, name, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS) : NULL;
	if (!svc) {
		fprintf(stderr, "%s を開けません (err %lu)\n", name, GetLastError());
		return 1;
	}
	SERVICE_STATUS st;
	if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
		for (int i = 0; i < 100 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; i++)
			Sleep(100);
	}
	int r = DeleteService(svc) ? 0 : 1;
	if (r)
		fprintf(stderr, "DeleteService に失敗しました (err %lu)\n", GetLastError());
	else
		printf("削除しました: %s\n", name);
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	return r;
}

int serve_command(int argc, char **argv)
{
	struct opts o = {0};
	if (!strcmp(argv[1], "serve")) {
		if (parse(argc, argv, 2, &o) < 0) {
			fprintf(stderr, "使い方: ydkd serve [-v|-vv] [--name 名前] [--boot コマンド] [--log ファイル] [--net] [--no-gpu] [--native-gpu] [--kvm] [--interop [--no-interop-path]] [--no-open] "
					"[--no-sandbox] [--split | --no-split] [--system system.img | --no-system] [--no-audio] [--env 名前=値]... "
					"[--disk イメージ:マウント先[:ro]]... [--pipe 名前=unixソケット]... [--memory-min 大きさ] [--memory-max 大きさ] "
					"[--memory-return | --no-memory-return] [--fork-share | --no-fork-share] [--cpus 数] [--file-cache ディレクトリ] [--upper ディスク [--upper-direct パス...] | --no-upper] [rootfs.img]\n"
					"  (指定しなかったものは %s の [名前] から)\n", ydkconf_file());
			return 2;
		}
		/* 分けたときのカーネル側は ydk.conf を読まない (broker が値を渡す) */
		if (!o.kernel)
			merge_conf(&o);
		/* broker とカーネル側に分ける (split.c)。broker は LKL を起動せず、カーネル側の終わりを待つ */
		if (o.split && !o.nosplit && !o.kernel) {
			int r = split_serve(&o);
			TerminateProcess(GetCurrentProcess(), r);
			return r;
		}
		if (o.kernel && split_kernel_start(o.kernel) < 0)
			return 1;
		/* 設定の誤りをログに残す (ydk.exe が起動した ydkd にはコンソールが無い) */
		if (o.log)
			open_log(o.log);
		if (apply(&o) < 0)
			return 2;
		/* 閉じ込められたカーネル側: 要る DLL を読み込んでから起動の間のトークンを捨てる */
		if (o.kernel)
			split_kernel_enter();
		SetConsoleCtrlHandler(NULL, FALSE);
		SetConsoleCtrlHandler(on_ctrl, TRUE);
		int r = serve(&o);
		TerminateProcess(GetCurrentProcess(), r);
		return r;
	}
	if (!strcmp(argv[1], "service-run")) {
		if (running_as_service_account()) {
			fprintf(stderr, "ydkd: SYSTEM などのサービス用のアカウントでは動きません (LKL の中のプロセスがその権限を持つためです。"
					"docs/security.md)。ydkd service uninstall で削除してください\n");
			return 1;
		}
		/* 値はすべて登録のときに書き込んである (ydk.conf は読まない) */
		if (parse(argc, argv, 2, &svc_opts) < 0 || apply(&svc_opts) < 0)
			return 2;
		char name[300];
		snprintf(name, sizeof name, "ydkd-%s", svc_opts.name);
		SERVICE_TABLE_ENTRYA tab[] = {{name, svc_main}, {NULL, NULL}};
		if (!StartServiceCtrlDispatcherA(tab)) {
			fprintf(stderr, "サービスとして起動されていません (err %lu)\n", GetLastError());
			return 1;
		}
		return 0;
	}
	if (!strcmp(argv[1], "service") && argc > 2) {
		if (!strcmp(argv[2], "install")) {
			fprintf(stderr, "ydkd: サービスとしての登録はやめました。サービスは SYSTEM の権限で動き、LKL の中のプロセスが"
					"みなその権限を持つためです (docs/security.md)。常駐は ydk.exe が起動する ydkd serve で行います\n");
			return 2;
		}
		if (!strcmp(argv[2], "uninstall") && parse(argc, argv, 3, &o) == 0)
			return svc_uninstall(&o);
	}
	fprintf(stderr, "使い方: ydkd service uninstall [--name 名前]   (前の版で登録したサービスを削除します)\n");
	return 2;
}
