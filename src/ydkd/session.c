/*
 * 常駐の ydkd (ydkd serve) のセッション (Phase 3d)。
 *
 * 名前付きパイプ \\.\pipe\ydkd-<名前> で ydk.exe からのつながりを待ち、1つのつながりにつき Linux の
 * プロセスを1つ起動する (src/lkc.h)。標準入出力は、クライアントがコンソールなら LKL の pty (制御端末に
 * する)、そうでなければ LKL のパイプ3本で、ホストのスレッドがパイプの枠と中継する。
 *
 * プロセスは host0 のスレッド (このセッションのスレッド) から host_task_clone で作るので host0 の子になり、
 * main の wait4 が終了状態を受け取って session_exited で知らせる。デーモン (親が先に終わったプロセス) は
 * host0 に引き取られ、ydkd が止まるまで動き続ける。
 *
 * 子の fd 0/1/2 は、作る間だけ host0 の fd 0/1/2 に置く (host0 の fd 表は全ホストスレッドで共有なので、
 * ロックで1つずつ)。中継に使う側は CLOEXEC で 100 番以上に置くので、子には残らない。
 */
#include <windows.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../split.h"
#include "../lkc.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"
#include "../conf/conf.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define LX_EIO 5
#define LX_EAGAIN 11
#define LX_TIOCSWINSZ 0x5414
#define LX_TIOCGPTN 0x80045430
#define LX_TIOCSPTLCK 0x40045431
#define LX_F_DUPFD_CLOEXEC 1030

static long long L6(long nr, long long a, long long b, long long c, long long d, long long e, long long f)
{
	long long p[6] = {a, b, c, d, e, f};
	return lkl_syscall(nr, p);
}

struct session {
	struct session *next;
	HANDLE pipe;               /* NULL: クライアント無し (起動時のコマンド。出力は ydkd の標準エラー) */
	SRWLOCK wlock;
	volatile int gone;         /* クライアントが切れた */
	int tty;
	int master, in_w, out_r, err_r; /* LKL の fd (host0)。使わないものは -1 */
	long pid;
	int system;                /* システムディストリ (YDKG_ROOT に chroot) で動かす。session_run_system */
	int win32rail;             /* win32-rail の Weston を、決まった argv と環境と ydkg の資格情報で、GUI の ydkproc で
	                            * 動かす (win32rail_start だけが立てる。クライアントからは立てられない)。W32R_GDI か
	                            * W32R_GPU (win32-gpu-rail。窓を DirectComposition で出す) */
	int w32_scale;             /* win32-rail の Weston の倍率 (%、ydk.conf の gui-scale)。0 は Weston が主モニターから決める */
	char w32_frame[160];       /* win32-rail の Windows の枠を付ける窓 (ydk.conf の gui-frame)。空なら Weston の既定 */
	HANDLE done;               /* プロセスが終わった */
	volatile int exited;
	int status;
	HANDLE pump;
	volatile int stop_pump;
};

enum { W32R_GDI = 1, W32R_GPU = 2 };
static int win32rail_start(struct session *client, int mode);
static void win32rail_forget(struct session *s);

/* @/tmp/.X11-unix/X0 (抽象名前空間の X のソケット) で待つものがいるか (/proc/net/unix) */
static int x0_abstract_listening(void)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/proc/net/unix", LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	enum { CAP = 16 << 10 };
	char *buf = malloc(CAP);
	long long n, len = 0;
	int found = 0;
	while (buf && !found && (n = L(__lkl__NR_read, fd, buf + len, CAP - 1 - len, 0)) > 0) {
		len += n;
		buf[len] = 0;
		found = strstr(buf, " @/tmp/.X11-unix/X0\n") != NULL;
		/* 行の途中で切れていてもよいよう、終わりの 64 バイトを残して読み続ける */
		if (!found && len == CAP - 1) {
			memmove(buf, buf + len - 64, 64);
			len = 64;
		}
	}
	free(buf);
	L(__lkl__NR_close, fd, 0, 0, 0);
	return found;
}

static SRWLOCK sess_lock = SRWLOCK_INIT;  /* セッションの一覧 */
static SRWLOCK fd_lock = SRWLOCK_INIT;    /* host0 の fd 0/1/2 を使う間 */
static long long fd_null = -1;            /* fd 0/1/2 をふさいでおく /dev/null (std_fds_fill) */
static struct session *sessions;
static HANDLE child_evt;                  /* 新しいプロセスを作った / 止める */
static volatile int shutting_down;
static char pipe_name[256];
static char conf_name[128]; /* ydk.conf の節の名前 (この ydkd の名前) */

/* --- パイプの読み書き ---------------------------------------------------------- */
static int pipe_io(HANDLE h, void *buf, DWORD len, int write, HANDLE extra)
{
	OVERLAPPED ov;
	DWORD done = 0;
	char *p = buf;
	while (len) {
		memset(&ov, 0, sizeof ov);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		BOOL ok = write ? WriteFile(h, p, len, NULL, &ov) : ReadFile(h, p, len, NULL, &ov);
		if (!ok && GetLastError() != ERROR_IO_PENDING) {
			CloseHandle(ov.hEvent);
			return -1;
		}
		HANDLE hs[2] = {ov.hEvent, extra};
		DWORD w = WaitForMultipleObjects(extra ? 2 : 1, hs, FALSE, INFINITE);
		if (w != WAIT_OBJECT_0) {
			/* extra が鳴った: 読むのをやめる */
			CancelIoEx(h, &ov);
			GetOverlappedResult(h, &ov, &done, TRUE);
			CloseHandle(ov.hEvent);
			return 1;
		}
		ok = GetOverlappedResult(h, &ov, &done, TRUE);
		CloseHandle(ov.hEvent);
		if (!ok || !done)
			return -1;
		p += done;
		len -= done;
	}
	return 0;
}

static void send_frame(struct session *s, uint32_t type, const void *data, uint32_t len)
{
	if (!s->pipe) {
		/* クライアントの無いセッション: 出力は ydkd の標準エラーへ */
		if (type == LKC_STDOUT || type == LKC_STDERR || type == LKC_ERROR) {
			DWORD w;
			WriteFile(GetStdHandle(STD_ERROR_HANDLE), data, len, &w, NULL);
		}
		return;
	}
	if (s->gone)
		return;
	struct lkc_hdr hd = {type, len};
	AcquireSRWLockExclusive(&s->wlock);
	if (pipe_io(s->pipe, &hd, sizeof hd, 1, NULL) || (len && pipe_io(s->pipe, (void *)data, len, 1, NULL)))
		s->gone = 1;
	ReleaseSRWLockExclusive(&s->wlock);
}

static void send_error(struct session *s, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0 || n > (int)sizeof buf - 2)
		n = sizeof buf - 2;
	buf[n++] = '\n';
	send_frame(s, LKC_ERROR, buf, n);
	uint32_t code = 255;
	send_frame(s, LKC_EXIT, &code, 4);
}

/* --- ユーザー ------------------------------------------------------------------ */
struct pwent {
	char name[64], home[512], shell[256];
	int uid, gid;
};

static long long read_lkl_file(const char *path, char **out)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	size_t cap = 4096, len = 0;
	char *buf = malloc(cap);
	for (;;) {
		if (len + 1024 > cap)
			buf = realloc(buf, cap *= 2);
		long long n = L(__lkl__NR_read, fd, buf + len, cap - len - 1, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		len += n;
	}
	L(__lkl__NR_close, fd, 0, 0, 0);
	buf[len] = 0;
	*out = buf;
	return len;
}

/*
 * Linux 側の /etc/ydk.conf (WSL の /etc/wsl.conf に当たるもの。internal/history/usability.md)。INI の形:
 *   [boot] command = 起動時に root で /bin/sh -c で動かすコマンド (service docker start など)
 *   [user] default = ydk で -u を省いたときのユーザー
 */
static char conf_default_user[64];
static int conf_systemd;          /* [boot] systemd = true */
static struct session *boot_sess; /* 起動時のコマンドのセッション (systemd を起動する側。待たない) */

static void wslconf_get(const char *buf, const char *sec, const char *key, char *out, size_t n)
{
	char cur[64] = "";
	out[0] = 0;
	for (const char *l = buf; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		const char *e = strchr(l, '\n');
		size_t len = e ? (size_t)(e - l) : strlen(l);
		while (len && (*l == ' ' || *l == '\t'))
			l++, len--;
		while (len && (l[len - 1] == '\r' || l[len - 1] == ' ' || l[len - 1] == '\t'))
			len--;
		if (!len || *l == '#' || *l == ';')
			continue;
		if (*l == '[' && l[len - 1] == ']') {
			snprintf(cur, sizeof cur, "%.*s", (int)(len - 2), l + 1);
			continue;
		}
		const char *eq = memchr(l, '=', len);
		if (!eq || strcmp(cur, sec))
			continue;
		size_t kl = (size_t)(eq - l);
		while (kl && (l[kl - 1] == ' ' || l[kl - 1] == '\t'))
			kl--;
		if (kl != strlen(key) || strncmp(l, key, kl))
			continue;
		const char *v = eq + 1;
		while (v < l + len && (*v == ' ' || *v == '\t'))
			v++;
		size_t vl = (size_t)(l + len - v);
		if (vl >= 2 && *v == '"' && v[vl - 1] == '"')
			v++, vl -= 2;
		snprintf(out, n, "%.*s", (int)vl, v);
	}
}

/*
 * [boot] systemd = true (WSL の wsl.conf と同じキー): systemd を新しい PID とマウントの名前空間の PID 1 として起動し
 * (LKL の PID 1 は host0 なので)、そのホストから見た pid を /run/ydk-systemd.pid に書く。セッションはその名前空間に
 * 入る (ns_helper)。/run はマウントの伝播を共有にして、systemd の側と同じものが見える
 */
#define SYSTEMD_PID_FILE "/run/ydk-systemd.pid"
static const char systemd_start[] =
	/* ydkd が /etc/resolv.conf (stub-resolv.conf) に Windows の DNS を書いていたら、systemd-resolved をこの起動の
	 * 間だけ止める (mask --runtime と同じ)。resolved は stub-resolv.conf を 127.0.0.53 に書き換えるが、その待ち受け
	 * (hostsock の UDP) が答えない。WSL が resolv.conf を作るのと同じ形 */
	"grep -q '^nameserver' /etc/resolv.conf 2>/dev/null && ! grep -q '^nameserver 127\\.' /etc/resolv.conf && "
	"mkdir -p /run/systemd/system && ln -sf /dev/null /run/systemd/system/systemd-resolved.service\n"
	/* 初期の名前空間の / は共有 (boot.c) なので、写したマウントは初期の側と同じ peer group になり、マウントと
	 * アンマウントが行き来する。いったん private にして切り離してから、新しい名前空間の中で共有にする (systemd は
	 * コンテナの中では自分で共有にしない) */
	"setsid unshare --pid --fork --mount --propagation private --mount-proc sh -c "
	"'mount --make-rshared / && exec env container=yadokari /lib/systemd/systemd --show-status=no' "
	"</dev/null >/dev/null 2>&1 &\n"
	"i=0; while [ $i -lt 300 ]; do for p in /proc/[0-9]*; do "
	"[ \"$(cat $p/comm 2>/dev/null)\" = systemd ] && grep -qE '^NSpid:[[:space:]]+[0-9]+[[:space:]]+1$' $p/status "
	"2>/dev/null && echo ${p#/proc/} > " SYSTEMD_PID_FILE " && break 2; done; i=$((i+1)); sleep 0.1; done\n";

/*
 * systemd の無いとき: D-Bus の system bus (/run/dbus/system_bus_socket) を起こす。Debian の service dbus start や
 * Alpine の OpenRC と同じく dbus-daemon --system (system.conf の <fork/> で、待ち受けができてから戻る)。無いと
 * system bus につなぐものが起動してすぐ落ち、起こす側が起こし直し続ける (KDE の bluedevil と obexd の
 * 「Activating service name='org.bluez.obex'」が続く)。polkitd や upowerd などは、頼まれたときに起動される
 * ようになる。dbus-daemon が無いディストリや、もう動いているときは何もしない。/run は起動のたびに作り直す tmpfs
 */
static const char sysbus_start[] =
	"if [ ! -S /run/dbus/system_bus_socket ] && command -v dbus-daemon >/dev/null 2>&1; then "
	"mkdir -p /run/dbus && rm -f /run/dbus/pid && dbus-daemon --system </dev/null >/dev/null; fi\n";

char *session_linux_conf(void)
{
	char *buf, boot[4096] = "", sd[16] = "";
	if (read_lkl_file("/etc/ydk.conf", &buf) >= 0) {
		wslconf_get(buf, "user", "default", conf_default_user, sizeof conf_default_user);
		wslconf_get(buf, "boot", "command", boot, sizeof boot);
		wslconf_get(buf, "boot", "systemd", sd, sizeof sd);
		free(buf);
	}
	if (conf_default_user[0])
		lkr_log("/etc/ydk.conf: 既定のユーザーは %s です", conf_default_user);
	int systemd = !_stricmp(sd, "true") || !strcmp(sd, "1") || !_stricmp(sd, "yes");
	conf_systemd = systemd;
	if (!systemd) {
		/* system bus を [boot] command より先に (そのコマンドが D-Bus を使うものを起動してもよいように) */
		size_t n = sizeof sysbus_start + strlen(boot);
		char *cmd = malloc(n);
		snprintf(cmd, n, "%s%s", sysbus_start, boot);
		return cmd;
	}
	lkr_log("/etc/ydk.conf: systemd を PID 1 として起動します");
	/*
	 * 既定のユーザーのユーザーの systemd (user@<uid>.service) も起動する。WSL は systemd のとき、シェルを開くとログインの
	 * セッションを作り、ユーザーの systemd とセッションの D-Bus (/run/user/<uid>/bus) ができる。Waydroid のセッションは
	 * そのバスを使う。ydk のセッションは logind のセッションを作らないので、ここで起動しておき、セッションには
	 * DBUS_SESSION_BUS_ADDRESS を渡す (session_start)。名前はシェルに渡すので、英数字と ._- のものだけ。
	 * systemd のプロセスが見えた直後に 1 度だけ頼んでいたときは、Arch の systemd 262 で user@ が起動しないまま残り、
	 * journal にも頼まれた跡が無かった (まだ systemctl の頼みを受けられないうちに頼んだと見ている。手で頼み直すと
	 * 起動した)。受け付けられるまで 0.2 秒ごとに 60 秒やり直す (--no-block: 受け付けたら戻るので、失敗はつなげなかったとき)
	 */
	char user_start[600] = "";
	int name_ok = conf_default_user[0] != 0;
	for (const char *p = conf_default_user; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.')
			name_ok = 0;
	if (name_ok)
		snprintf(user_start, sizeof user_start,
			 "u=$(id -u '%s' 2>/dev/null) && [ \"$u\" != 0 ] && [ -s " SYSTEMD_PID_FILE " ] && "
			 "(i=0; until nsenter -t \"$(cat " SYSTEMD_PID_FILE ")\" -m -u -i -p systemctl --no-block start "
			 "\"user@$u.service\"; do i=$((i+1)); [ $i -ge 300 ] && break; sleep 0.2; done) "
			 "</dev/null >/dev/null 2>&1 &\n",
			 conf_default_user);
	size_t n = sizeof systemd_start + strlen(user_start) + strlen(boot) + 1;
	char *cmd = malloc(n);
	snprintf(cmd, n, "%s%s%s", systemd_start, user_start, boot);
	return cmd;
}

/* systemd が動いていれば、そのホストから見た pid (セッションが入る名前空間)。無ければ 0 */
static long systemd_pid(void)
{
	char *buf;
	if (read_lkl_file(SYSTEMD_PID_FILE, &buf) < 0)
		return 0;
	long pid = atol(buf);
	free(buf);
	return pid > 0 ? pid : 0;
}

/*
 * セッションを systemd の名前空間 (マウント、UTS、IPC、PID) で動かすための仲立ちのタスク。host0 から複製して
 * 名前空間に入り (setns の PID は子にだけ効く)、セッションのプロセスはこのタスクから CLONE_PARENT で複製する。
 * そうすると、セッションのプロセス自身が systemd の PID の名前空間にいて (その /proc で自分が見える)、親は
 * host0 のまま (serve の wait4 が回収する)。fd 0〜2 (端末やパイプ) もこのタスクから受け継ぐ。
 * 複製が済んだら exit する (host0 が回収する)。
 * root があれば名前空間の代わりにそこへ chroot する (システムディストリ。session_run_system)
 */
struct ns_helper {
	long from, sd, tid;
	HANDLE ready, done;
	const char *root;
	int ok; /* 名前空間に入れた / chroot できた */
};

static DWORD WINAPI ns_helper_thread(void *arg)
{
	struct ns_helper *h = arg;
	static const struct {
		const char *name;
		long long type;
	} ns[] = {{"uts", 0x04000000}, {"ipc", 0x08000000}, {"pid", 0x20000000}, {"mnt", 0x00020000}};
	h->tid = (long)L(__lkl__NR_host_task_clone, h->from, LKL_SIGCHLD, 0, 0);
	h->ok = h->tid >= 0;
	if (h->tid >= 0 && h->root) {
		if (L(__lkl__NR_chroot, h->root, 0, 0, 0) < 0 || L(__lkl__NR_chdir, "/", 0, 0, 0) < 0) {
			lkr_log("%s に chroot できません", h->root);
			h->ok = 0;
		}
	} else if (h->tid >= 0) {
		long long fds[4];
		for (int i = 0; i < 4; i++) {
			char path[64];
			snprintf(path, sizeof path, "/proc/%ld/ns/%s", h->sd, ns[i].name);
			fds[i] = L(__lkl__NR_openat, LKL_AT_FDCWD, path, 0x80000 /* O_CLOEXEC */, 0);
		}
		for (int i = 0; i < 4; i++) {
			if (fds[i] < 0 || L(__lkl__NR_setns, fds[i], ns[i].type, 0, 0) < 0)
				lkr_log("systemd (pid %ld) の %s の名前空間に入れません", h->sd, ns[i].name);
			if (fds[i] >= 0)
				L(__lkl__NR_close, fds[i], 0, 0, 0);
		}
	}
	SetEvent(h->ready);
	WaitForSingleObject(h->done, INFINITE);
	if (h->tid >= 0)
		boot_thread_done();
	return 0;
}

/* /etc/passwd から名前 (空なら /etc/ydk.conf の既定のユーザー、それも無ければ root) を探す */
static int find_user(const char *name, struct pwent *pw)
{
	char *buf;
	if (!*name)
		name = conf_default_user[0] ? conf_default_user : "root";
	if (read_lkl_file("/etc/passwd", &buf) < 0)
		buf = strdup("");
	int found = 0;
	for (char *line = strtok(buf, "\n"); line && !found; line = strtok(NULL, "\n")) {
		char *f[7] = {0};
		int n = 0;
		for (char *p = line; n < 7; n++) {
			f[n] = p;
			p = strchr(p, ':');
			if (!p)
				break;
			*p++ = 0;
		}
		if (n < 6 || strcmp(f[0], name))
			continue;
		snprintf(pw->name, sizeof pw->name, "%s", f[0]);
		pw->uid = atoi(f[2]);
		pw->gid = atoi(f[3]);
		snprintf(pw->home, sizeof pw->home, "%s", *f[5] ? f[5] : "/");
		snprintf(pw->shell, sizeof pw->shell, "%s", f[6] && *f[6] ? f[6] : "/bin/sh");
		found = 1;
	}
	free(buf);
	if (!found && !strcmp(name, "root")) {
		*pw = (struct pwent){"root", "/root", "/bin/sh", 0, 0};
		found = 1;
	}
	return found;
}

/* 補助グループ (/etc/group で名前が並んでいるもの) */
static void find_groups(const struct pwent *pw, struct server_cred *c)
{
	char *buf;
	c->groups[0] = pw->gid;
	c->ngroups = 1;
	if (read_lkl_file("/etc/group", &buf) < 0)
		return;
	for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
		char *f[4] = {0};
		int n = 0;
		for (char *p = line; n < 4; n++) {
			f[n] = p;
			p = strchr(p, ':');
			if (!p)
				break;
			*p++ = 0;
		}
		if (n < 3 || !f[3])
			continue;
		for (char *m = strtok_r(f[3], ",", &f[3]); m; m = strtok_r(NULL, ",", &f[3]))
			if (!strcmp(m, pw->name) && c->ngroups < 64 && (unsigned)atoi(f[2]) != (unsigned)pw->gid)
				c->groups[c->ngroups++] = atoi(f[2]);
	}
	free(buf);
}

/* /usr/lib/wsl/lib は GPU の部品 (nvidia-smi。boot.c の boot_gpu)。WSL2 も最後に足す */
/* 最後の /mnt/ydkg/distro/opt/ydk/bin は system.img の道具 (ydk-start-session。tools/image/system-setup.sh) */
#define SESSION_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/usr/lib/wsl/lib:/mnt/ydkg/distro/opt/ydk/bin"

/* "PATH=" SESSION_PATH と、interop を入れたときは Windows の PATH (interop.c の interop_winpath。WSL の
 * appendWindowsPath)。interop_start の後で 1 度だけ作る */
static char *session_path;
static BOOL CALLBACK make_session_path(INIT_ONCE *o, void *p, void **c)
{
	(void)o, (void)p, (void)c;
	const char *wp = interop_winpath();
	if (wp && (session_path = malloc(strlen(wp) + sizeof "PATH=" SESSION_PATH ":")))
		sprintf(session_path, "PATH=" SESSION_PATH ":%s", wp);
	return TRUE;
}

static const char *session_path_env(void)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	InitOnceExecuteOnce(&once, make_session_path, NULL, NULL);
	return session_path ? session_path : "PATH=" SESSION_PATH;
}

/* ホストの ydk.conf の env = 名前=値 (session_add_env) */
#define MAX_CONF_ENV 16
static char *conf_env[MAX_CONF_ENV];
static int nconf_env;

int session_add_env(const char *kv)
{
	if (nconf_env == MAX_CONF_ENV || !strchr(kv, '=') || *kv == '=')
		return -1;
	conf_env[nconf_env++] = strdup(kv);
	return 0;
}

/* ydk.conf の env で付けた値 (無ければ NULL。後のものが勝つ) */
const char *session_conf_env(const char *name)
{
	size_t n = strlen(name);
	const char *v = NULL;
	for (int i = 0; i < nconf_env; i++)
		if (!strncmp(conf_env[i], name, n) && conf_env[i][n] == '=')
			v = conf_env[i] + n + 1;
	return v;
}

/*
 * /etc/profile.d/ydk-gpu.sh: ydk のセッションに付ける GPU の環境変数 (start_process の GALLIUM_DRIVER など) を、ログイン
 * シェルにも付ける。su -l (term の端末など) や環境を作り直すログインでは、ydk が付けた値が消える。消えると Mesa は
 * llvmpipe になり (GALLIUM_DRIVER が無い)、d3d12 を既定にする ydk-mesa は内蔵の GPU を選ぶ。デスクトップの PC の
 * 使っていない Intel の iGPU で入れ子の KWin が描き、ドライバーがタイムアウトして Windows の画面ごと止まった。
 * 値は ydk.conf の env を先に使う (セッションと同じ)。すでに付いている変数は変えない (ydk -e や自分で付けたもの)。
 * d3d12 の OpenGL を既定にしない起動では消す
 */
#define GPU_PROFILE "/etc/profile.d/ydk-gpu.sh"

void session_gpu_profile(void)
{
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/etc/profile.d", 0, 0) < 0)
		return;
	const char *gl = boot_gpu_gl();
	if (!gl) {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, GPU_PROFILE, 0, 0);
		return;
	}
	static const char *const names[] = {"GALLIUM_DRIVER", "GALLIUM_THREAD", "MESA_D3D12_DEFAULT_ADAPTER_NAME"};
	const char *vals[] = {"d3d12", "0", gl[0] ? gl : NULL};
	char prof[4096];
	size_t len = (size_t)snprintf(prof, sizeof prof,
				      "# yadokari: GPU の OpenGL の既定 (ydkd が起動のたびに書く)。ydk で入ったときと同じ値を、su -l などで\n"
				      "# 環境変数が消えたログインシェルにも付ける。付いているものは変えない (ydk.conf の env で値を替えられる)\n");
	for (int i = 0; i < 3; i++) {
		const char *c = session_conf_env(names[i]);
		const char *v = c ? c : vals[i];
		if (!v)
			continue;
		/* ' で囲む (中の ' は '\'') */
		char q[1024];
		size_t ql = 0;
		q[ql++] = '\'';
		for (const char *s = v; *s && ql < sizeof q - 6; s++) {
			if (*s == '\'' || *s == '\n') {
				if (*s == '\n')
					continue;
				memcpy(q + ql, "'\\''", 4);
				ql += 4;
			} else
				q[ql++] = *s;
		}
		q[ql++] = '\'';
		q[ql] = 0;
		if (len < sizeof prof)
			len += (size_t)snprintf(prof + len, sizeof prof - len, "[ -n \"${%s+x}\" ] || export %s=%s\n", names[i],
						names[i], q);
	}
	if (len >= sizeof prof)
		return;
	char *cur = NULL;
	long long n = read_lkl_file(GPU_PROFILE, &cur);
	int same = n >= 0 && !strcmp(cur, prof);
	free(cur);
	if (same)
		return;
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, GPU_PROFILE, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	if (fd < 0 || L(__lkl__NR_write, fd, prof, len, 0) != (long long)len)
		lkr_log("%s を書けません", GPU_PROFILE);
	if (fd >= 0)
		L(__lkl__NR_close, fd, 0, 0, 0);
}

/* 環境変数を足す。同じ名前があれば置き換える */
static void env_put(char **env, int *ec, const char *kv)
{
	size_t kl = strcspn(kv, "=");
	if (!kv[kl])
		return;
	for (int i = 0; i < *ec; i++)
		if (!strncmp(env[i], kv, kl + 1)) {
			env[i] = (char *)kv;
			return;
		}
	env[(*ec)++] = (char *)kv;
}

/* コマンドのパスを PATH から探す。見つからなければ -1 */
static int find_prog(const char *cmd, char *out, size_t size)
{
	if (strchr(cmd, '/')) {
		snprintf(out, size, "%s", cmd);
		return 0;
	}
	char path[] = SESSION_PATH;
	for (char *d = strtok(path, ":"); d; d = strtok(NULL, ":")) {
		snprintf(out, size, "%s/%s", d, cmd);
		if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, out, 1 /* X_OK */, 0) == 0)
			return 0;
	}
	return -1;
}

/* --- fd ----------------------------------------------------------------------- */
/* fd を CLOEXEC で 100 番以上に移す */
static int hi_fd(long long fd)
{
	if (fd < 0)
		return (int)fd;
	long long r = L(__lkl__NR_fcntl, fd, LX_F_DUPFD_CLOEXEC, 100, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	return (int)r;
}

static void set_nonblock(int fd)
{
	long long fl = L(__lkl__NR_fcntl, fd, LKL_F_GETFL, 0, 0);
	if (fl >= 0)
		L(__lkl__NR_fcntl, fd, LKL_F_SETFL, fl | LKL_O_NONBLOCK, 0);
}

/*
 * host0 の fd の表はほかのスレッドのタスクと共有している。fd 0/1/2 が空いていると、fd_lock を持たないスレッドの
 * open が 0〜2 を受け取り、make_fds の dup3 でセッションのパイプに置き換えられる (起動時のコマンドを作る main の
 * スレッドが /etc/passwd のつもりで rail のセッションの入力のパイプを読み、ydkd が子を回収しなくなった)。
 * なので fd 0/1/2 はいつも /dev/null でふさぎ、セッションが使い終わったら閉じずに戻す
 */
static void std_fds_fill(void)
{
	if (fd_null < 0)
		fd_null = boot_hi_fd(L(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/null", LKL_O_RDWR | LKL_O_CLOEXEC, 0));
	if (fd_null < 0) {
		lkr_log("/dev/null を開けません (%lld)", fd_null);
		return;
	}
	for (int fd = 0; fd < 3; fd++)
		L(__lkl__NR_dup3, fd_null, fd, LKL_O_CLOEXEC, 0);
}

/* 起動の早いうちに fd 0/1/2 をふさぐ (serve.c が interop_start の前に。interop_start は Windows の PATH を確かめるのに
 * 時間がかかり、その間にほかのスレッドが LKL を使い始める。ydkd.h) */
void session_std_fds(void)
{
	std_fds_fill();
}

/* 子の fd 0/1/2 (host0 の fd 0/1/2 に置く) と中継の fd を作る。fd_lock を持って呼ぶ */
static int make_fds(struct session *s, int rows, int cols)
{
	s->master = s->in_w = s->out_r = s->err_r = -1;
	if (s->tty) {
		long long m = L(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/ptmx", LKL_O_RDWR | LKL_O_NOCTTY | LKL_O_CLOEXEC, 0);
		int unlock = 0;
		unsigned ptn = 0;
		if (m < 0 || L(__lkl__NR_ioctl, m, LX_TIOCSPTLCK, &unlock, 0) < 0 ||
		    L(__lkl__NR_ioctl, m, LX_TIOCGPTN, &ptn, 0) < 0)
			return -1;
		s->master = hi_fd(m);
		struct {
			unsigned short row, col, x, y;
		} ws = {(unsigned short)(rows ? rows : 25), (unsigned short)(cols ? cols : 80), 0, 0};
		L(__lkl__NR_ioctl, s->master, LX_TIOCSWINSZ, &ws, 0);
		char name[32];
		snprintf(name, sizeof name, "/dev/pts/%u", ptn);
		long long sl = L(__lkl__NR_openat, LKL_AT_FDCWD, name, LKL_O_RDWR | LKL_O_NOCTTY, 0);
		if (sl < 0)
			return -1;
		sl = hi_fd(sl);
		for (int fd = 0; fd < 3; fd++)
			L(__lkl__NR_dup3, sl, fd, 0, 0);
		L(__lkl__NR_close, sl, 0, 0, 0);
		set_nonblock(s->master);
		return 0;
	}
	int p[3][2];
	for (int i = 0; i < 3; i++) {
		if (L(__lkl__NR_pipe2, p[i], LKL_O_CLOEXEC, 0, 0) < 0)
			return -1;
		p[i][0] = hi_fd(p[i][0]);
		p[i][1] = hi_fd(p[i][1]);
	}
	/* 子: 0 = 入力の読み口、1 / 2 = 出力の書き口 */
	L(__lkl__NR_dup3, p[0][0], 0, 0, 0);
	L(__lkl__NR_dup3, p[1][1], 1, 0, 0);
	L(__lkl__NR_dup3, p[2][1], 2, 0, 0);
	L(__lkl__NR_close, p[0][0], 0, 0, 0);
	L(__lkl__NR_close, p[1][1], 0, 0, 0);
	L(__lkl__NR_close, p[2][1], 0, 0, 0);
	s->in_w = p[0][1];
	s->out_r = p[1][0];
	s->err_r = p[2][0];
	set_nonblock(s->out_r);
	set_nonblock(s->err_r);
	return 0;
}

static void close_fd(int *fd)
{
	if (*fd >= 0)
		L(__lkl__NR_close, *fd, 0, 0, 0);
	*fd = -1;
}

/* --- 出力の中継 ------------------------------------------------------------------ */
/* LKL の出力 (pty の主側、またはパイプ2本) を枠にして送る。プロセスが終わった後は、出し切るか少し待って終わる */
static DWORD WINAPI pump_thread(void *arg)
{
	struct session *s = arg;
	struct {
		int fd;
		short events, revents;
	} pf[2];
	int n = 0;
	uint32_t types[2];
	if (s->tty) {
		pf[n] = (typeof(pf[0])){s->master, 1 /* POLLIN */, 0};
		types[n++] = LKC_STDOUT;
	} else {
		pf[n] = (typeof(pf[0])){s->out_r, 1, 0};
		types[n++] = LKC_STDOUT;
		pf[n] = (typeof(pf[0])){s->err_r, 1, 0};
		types[n++] = LKC_STDERR;
	}
	char *buf = malloc(LKC_MAX_PAYLOAD);
	ULONGLONG quiet_since = 0;
	int open = n;
	while (open > 0) {
		long long ts[2] = {0, 100000000}; /* 100ms */
		for (int i = 0; i < n; i++)
			pf[i].revents = 0;
		long long r = L6(__lkl__NR_ppoll, (long long)pf, n, (long long)ts, 0, 8, 0);
		if (boot_interrupted(r))
			boot_host0_drain();
		int got = 0;
		for (int i = 0; r > 0 && i < n; i++) {
			if (pf[i].fd < 0 || !pf[i].revents)
				continue;
			long long k = L(__lkl__NR_read, pf[i].fd, buf, LKC_MAX_PAYLOAD, 0);
			if (k > 0) {
				send_frame(s, types[i], buf, (uint32_t)k);
				got = 1;
			} else if (boot_interrupted(k)) {
				boot_host0_drain(); /* host0 に保留されたシグナルで中断されただけ (boot.h) */
			} else if (k != -LX_EAGAIN) {
				/* 終わり (パイプの EOF、pty の従側がすべて閉じた EIO) */
				pf[i].fd = -1;
				open--;
			}
		}
		if (s->stop_pump)
			break;
		if (s->exited) {
			/* プロセスは終わった。出力が 200ms 止まったら終える (後ろで動くプロセスが端末を持っていても) */
			ULONGLONG now = GetTickCount64();
			if (got || !quiet_since)
				quiet_since = now;
			else if (now - quiet_since > 200)
				break;
		}
	}
	free(buf);
	boot_thread_done();
	return 0;
}

/* --- セッション --------------------------------------------------------------------- */
static void session_free(struct session *s)
{
	AcquireSRWLockExclusive(&sess_lock);
	for (struct session **p = &sessions; *p; p = &(*p)->next)
		if (*p == s) {
			*p = s->next;
			break;
		}
	ReleaseSRWLockExclusive(&sess_lock);
	close_fd(&s->master);
	close_fd(&s->in_w);
	close_fd(&s->out_r);
	close_fd(&s->err_r);
	if (s->pipe) {
		FlushFileBuffers(s->pipe);
		DisconnectNamedPipe(s->pipe);
		CloseHandle(s->pipe);
	}
	if (s->pump)
		CloseHandle(s->pump);
	CloseHandle(s->done);
	free(s);
}

void session_exited(long pid, int status)
{
	AcquireSRWLockShared(&sess_lock);
	for (struct session *s = sessions; s; s = s->next)
		if (s->pid == pid && !s->exited) {
			s->status = status;
			s->exited = 1;
			SetEvent(s->done);
		}
	ReleaseSRWLockShared(&sess_lock);
}

/* ydk.conf の upper を --no-upper で外して動いている (serve.c) */
static int upper_skipped;

void session_set_upper_skipped(int on)
{
	upper_skipped = on;
}

/* プロセスを作って動かし始める。失敗ならクライアントに理由を送って -1 */
/* #! のスクリプトか (先頭の2バイト) */
static int is_script(const char *path)
{
	char h[2];
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	long long n = L(__lkl__NR_read, fd, h, 2, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	return n == 2 && h[0] == '#' && h[1] == '!';
}

static int start_process(struct session *s, const struct lkc_start *st, uint32_t len)
{
	/* strings: ユーザー、作業ディレクトリ、argv、追加の環境変数 */
	const char *p = st->strings, *end = (const char *)st + len;
	const char *v[2 + 4096];
	uint32_t total = 2 + st->argc + st->envc;
	if (total > sizeof v / sizeof v[0]) {
		send_error(s, "引数が多すぎます");
		return -1;
	}
	for (uint32_t i = 0; i < total; i++) {
		if (p >= end) {
			send_error(s, "開始の要求が壊れています");
			return -1;
		}
		v[i] = p;
		p += strnlen(p, end - p) + 1;
	}
	const char *user = v[0], *cwd = v[1];
	const char *const *argv = v + 2, *const *xenv = v + 2 + st->argc;

	/* 上の層を重ねているかの食い違い (lkc.h の LKC_F_NOUPPER)。ydk.exe などのクライアントからのものだけ (起動時の
	 * コマンドは今の形で動く)。システムディストリは重ねに関係しない */
	if (s->pipe && !(st->flags & LKC_F_SYSTEM) && !s->win32rail) {
		if ((st->flags & LKC_F_NOUPPER) && boot_upper_active()) {
			send_error(s, "ydkd は上の層 (upper) を重ねて動いています。元の root で動かすには、ydk --shutdown で止めてから "
				      "ydk --no-upper で起動してください");
			return -1;
		}
		if (!(st->flags & LKC_F_NOUPPER) && upper_skipped) {
			send_error(s, "ydkd は上の層 (upper) を重ねずに元の root で動いています (--no-upper)。そのまま使うなら ydk --no-upper を"
				      "付け、重ねるなら ydk --shutdown で止めてから起動し直してください");
			return -1;
		}
	}
	if (st->flags & LKC_F_SYSTEM) {
		if (!boot_system_mounted()) {
			send_error(s, "システムディストリがありません (ydk --setup で system.img を組み立て、ydk --shutdown で止めてから起動し直してください)");
			return -1;
		}
		s->system = 1;
	}
	if (s->system)
		boot_system_rebind_x11(); /* Weston (ydkg-weston、win32-rail) の Xwayland が X0 を作れるように */
	struct pwent pw;
	if (s->win32rail) {
		/* システムディストリの ydkg (tools/image/system-setup.sh が uid 1000 で作る) */
		pw = (struct pwent){"ydkg", "/", "/usr/sbin/nologin", 1000, 1000};
	} else if (s->system) {
		/* システムディストリの /etc/passwd はユーザーのディストリからは読まない。root で動かす */
		pw = (struct pwent){"root", "/", "/bin/sh", 0, 0};
	} else if (!find_user(user, &pw)) {
		/* -u を省いたときは、探した名前 (/etc/ydk.conf の既定) を出す */
		if (*user)
			send_error(s, "ユーザー %s が /etc/passwd にありません", user);
		else
			send_error(s, "ユーザー %s (/etc/ydk.conf の [user] default) が /etc/passwd にありません",
				   conf_default_user[0] ? conf_default_user : "root");
		return -1;
	}
	struct server_cred *cred = calloc(1, sizeof *cred);
	cred->uid = pw.uid;
	cred->gid = pw.gid;
	if (s->system) {
		cred->groups[0] = pw.gid;
		cred->ngroups = 1;
	} else {
		find_groups(&pw, cred);
	}
	snprintf(cred->cwd, sizeof cred->cwd, "%s", *cwd ? cwd : pw.home);

	/* 実行するファイルと argv */
	char exe[LKP_PATH_MAX], argv0[300];
	char **av = calloc(st->argc + 2, sizeof(char *));
	int ac = 0;
	if (s->win32rail) {
		/* クライアントの argv は使わない。sh も挟まない (exec のたびに別の ydkproc になり、GUI の印は exec で外れる) */
		static char *const wv[] = {"weston", "--backend=win32-backend.so", "--shell=rdprail-shell.so", "--xwayland",
					   "--socket=wayland-0", "--no-config", "--log=/run/ydkg/weston.log", NULL};
		free(av);
		av = calloc(sizeof wv / sizeof wv[0], sizeof(char *));
		snprintf(exe, sizeof exe, "%s", WIN32RAIL_WESTON);
		for (; wv[ac]; ac++)
			av[ac] = wv[ac];
	} else if (s->system) {
		/* ここでコマンドを探すとユーザーのディストリを見てしまうので、システムディストリの sh に探させる
		 * (#! のスクリプトもそのまま動く)。コマンドが無ければ bash のログインシェル */
		free(av);
		av = calloc(st->argc + 5, sizeof(char *));
		snprintf(exe, sizeof exe, "/bin/sh");
		av[ac++] = "sh";
		av[ac++] = "-c";
		if (st->argc && !(st->flags & LKC_F_LOGIN)) {
			av[ac++] = "exec \"$0\" \"$@\"";
			for (uint32_t i = 0; i < st->argc; i++)
				av[ac++] = (char *)argv[i];
		} else {
			av[ac++] = "exec /bin/bash -l";
		}
	} else if (st->flags & LKC_F_LOGIN || !st->argc) {
		const char *b = strrchr(pw.shell, '/');
		snprintf(argv0, sizeof argv0, "-%s", b ? b + 1 : pw.shell);
		snprintf(exe, sizeof exe, "%s", pw.shell);
		av[ac++] = argv0;
	} else {
		if (find_prog(argv[0], exe, sizeof exe) < 0) {
			send_error(s, "%s: コマンドが見つかりません", argv[0]);
			free(av);
			free(cred);
			return -1;
		}
		/* #! のスクリプトは、最初のプロセスとしては読み込めない (ydkproc は ELF だけを読み込み、#! は execve が
		 * 扱う)。sh から exec させる: sh -c 'exec "$0" "$@"' スクリプト 引数... */
		if (is_script(exe)) {
			free(av);
			av = calloc(st->argc + 5, sizeof(char *));
			av[ac++] = "sh";
			av[ac++] = "-c";
			av[ac++] = "exec \"$0\" \"$@\"";
			av[ac++] = strdup(exe);
			snprintf(exe, sizeof exe, "/bin/sh");
			for (uint32_t i = 1; i < st->argc; i++)
				av[ac++] = (char *)argv[i];
		} else {
			for (uint32_t i = 0; i < st->argc; i++)
				av[ac++] = (char *)argv[i];
		}
	}
	av[ac] = NULL;

	/* 環境変数 */
	char e_home[600], e_user[100], e_logname[100], e_shell[300], e_term[64], e_w32scale[32], e_w32frame[180], e_dbus[100];
	snprintf(e_home, sizeof e_home, "HOME=%s", pw.home);
	snprintf(e_user, sizeof e_user, "USER=%s", pw.name);
	snprintf(e_logname, sizeof e_logname, "LOGNAME=%s", pw.name);
	snprintf(e_shell, sizeof e_shell, "SHELL=%s", pw.shell);
	snprintf(e_term, sizeof e_term, "TERM=%s", s->tty ? "xterm-256color" : "dumb");
	/* 後から足したものが同じ名前のものを置き換える: 決まったもの → システムディストリのソケット →
	 * ydk.conf の env → ydk -e */
	/* 決まったものは 16 まで (PATH から BROWSER、DISPLAY と GPU の 3 つ、セッションの D-Bus まで。win32rail は 14) と
	 * 終わりの NULL */
	char **env = calloc(18 + MAX_CONF_ENV + st->envc, sizeof(char *));
	int ec = 0;
	if (s->win32rail) {
		/* 決まったものだけ (ydk.conf の env もクライアントの -e も足さない)。rdprail-shell のアプリの一覧は、
		 * WSL2_DISTRO_NAME が無いとディストリの名前を付けるところで落ちるので、付けさせない。
		 * HOME と XDG の置き場は、読み取り専用のシステムディストリの、無い所にする: /run/ydkg は ydkg (uid 1000)
		 * の持ち物で、ユーザーのディストリの uid 1000 のアプリからも書けるので、xkb の配列、fontconfig の設定と
		 * フォント、アイコン、キャッシュを Weston に読ませられてしまう */
		static const char *const we[] = {"PATH=/opt/ydkg-rail/bin:/usr/bin:/bin", "HOME=/", "USER=ydkg", "LOGNAME=ydkg",
						  "LANG=C.UTF-8", "XDG_RUNTIME_DIR=" YDKG_DIR "/runtime-dir",
						  "XDG_CONFIG_HOME=/nonexistent", "XDG_DATA_HOME=/nonexistent",
						  "XDG_CACHE_HOME=/nonexistent", "WESTON_RDPRAIL_SHELL_APPEND_DISTRONAME_STARTMENU=false",
						  NULL};
		for (int i = 0; we[i]; i++)
			env[ec++] = (char *)we[i];
		/* キーボードの配列。閉じ込めた Weston の中の GetKeyboardType は、日本語のキーボードでも 7 (日本語) を
		 * 返さなかったので、ydkd が調べて渡す */
		env[ec++] = (char *)(GetKeyboardType(0) == 7 ? "YDK_KEYBOARD=jp" : "YDK_KEYBOARD=us");
		/* win32-gpu-rail: 窓を DirectComposition で出す (win32-backend.so が ydkproc.exe の ydk_present_* を使う) */
		if (s->win32rail == W32R_GPU)
			env[ec++] = (char *)"YDK_W32_PRESENT=gpu";
		/* HiDPI の倍率 (ydk.conf の gui-scale。無ければ Weston が主モニターの表示倍率から決める) */
		if (s->w32_scale) {
			snprintf(e_w32scale, sizeof e_w32scale, "YDK_W32_SCALE=%d", s->w32_scale);
			env[ec++] = e_w32scale;
		}
		/* Windows の枠を付ける窓 (ydk.conf の gui-frame。無ければ Weston が Waydroid の窓に付ける。frame.c) */
		if (s->w32_frame[0]) {
			snprintf(e_w32frame, sizeof e_w32frame, "YDK_W32_FRAME=%s", s->w32_frame);
			env[ec++] = e_w32frame;
		}
		goto env_done;
	}
	env_put(env, &ec, s->system ? "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" : session_path_env());
	env_put(env, &ec, e_home);
	env_put(env, &ec, e_user);
	env_put(env, &ec, e_logname);
	env_put(env, &ec, e_shell);
	env_put(env, &ec, e_term);
	env_put(env, &ec, "LANG=C.UTF-8");
	if (!s->system) {
		/* ydkopen (open.c) を受け付けていれば、ブラウザは Windows の既定のもの (xdg-utils の xdg-open と Python の
		 * webbrowser などが見る。WSL の wslview と同じ使い方)。ydk.conf の env と ydk -e で替えられる */
		if (open_enabled())
			env_put(env, &ec, "BROWSER=/usr/lib/ydk/ydkopen");
		if (boot_system_mounted())
			env_put(env, &ec, "PULSE_SERVER=unix:" YDKG_DIR "/PulseServer");
		/* d3d12 の OpenGL が使える GPU があれば既定にする (boot.c の gpu_gl_probe。付けないと Mesa は llvmpipe)。
		 * ydk.conf の env と ydk -e で替えられる (GALLIUM_DRIVER= で llvmpipe に戻る) */
		static char e_gpuname[300];
		const char *gl = boot_gpu_gl();
		if (gl) {
			env_put(env, &ec, "GALLIUM_DRIVER=d3d12");
			/* d3d12 を Mesa の threaded context で動かすと、GPU の WebRender の Firefox が解放した GPU のメモリを読み、
			 * 絵が崩れ、GPU がタイムアウトしてデバイスを失う (WSLg でも同じ。Mesa 25.2.8。internal/history/win32-rail-log.md) */
			env_put(env, &ec, "GALLIUM_THREAD=0");
			/* native_gpu で差し込んだ yadokari の Mesa は、この名前より Weston が絵を出す GPU を先に選ぶ (patches/mesa-android
			 * の 0004)。名前はディストリの Mesa (X のアプリ) のため */
			if (gl[0]) {
				snprintf(e_gpuname, sizeof e_gpuname, "MESA_D3D12_DEFAULT_ADAPTER_NAME=%s", gl);
				env_put(env, &ec, e_gpuname);
			}
		}
		/* システムディストリの Weston が動いていれば (ydk --desktop weston)、Wayland のアプリをそこに出す。動いて
		 * いないときに付けると、GTK や Qt が X11 に切り替えるまで待たされる */
		if (boot_system_mounted() &&
		    L(__lkl__NR_faccessat, LKL_AT_FDCWD, YDKG_DIR "/runtime-dir/wayland-0", 0, 0) == 0) {
			env_put(env, &ec, "WAYLAND_DISPLAY=wayland-0");
			env_put(env, &ec, "XDG_RUNTIME_DIR=" YDKG_DIR "/runtime-dir");
			/* X のアプリは Weston の Xwayland へ (WSLg と同じ :0)。gui = apps なら ydk が付ける DISPLAY が後で勝つ。
			 * win32-rail の Weston は抽象名前空間のソケットで待つ所を見る (systemd-tmpfiles が /tmp/.X11-unix を
			 * 作り直すと、システムディストリに bind した /tmp/.X11-unix のソケットはユーザーのディストリから見えなく
			 * なる。Xlib は抽象名前空間から先につなぐ) */
			if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/tmp/.X11-unix/X0", 0, 0) == 0 || x0_abstract_listening())
				env_put(env, &ec, "DISPLAY=:0");
		}
		/* systemd が動いていて、ユーザーの systemd のセッションの D-Bus があれば渡す (session_linux_conf の注釈) */
		long sdpid = pw.uid ? systemd_pid() : 0;
		if (sdpid) {
			/* /run/user/<uid> は systemd の名前空間の中のマウントなので、その / (/proc/<pid>/root) から見る */
			char bus[48], seen[96];
			snprintf(bus, sizeof bus, "/run/user/%u/bus", (unsigned)pw.uid);
			snprintf(seen, sizeof seen, "/proc/%ld/root%s", sdpid, bus);
			if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, seen, 0, 0) == 0) {
				snprintf(e_dbus, sizeof e_dbus, "DBUS_SESSION_BUS_ADDRESS=unix:path=%s", bus);
				env_put(env, &ec, e_dbus);
			}
		}
		for (int i = 0; i < nconf_env; i++)
			env_put(env, &ec, conf_env[i]);
	}
	for (uint32_t i = 0; i < st->envc; i++)
		env_put(env, &ec, xenv[i]);
env_done:
	env[ec] = NULL;

	char comm[16]; /* comm はリンクをたどる前の名前 (Linux と同じ) */
	comm_of(comm, exe);
	char execfn[LKP_PATH_MAX]; /* AT_EXECFN も (シェルが PATH から見つけて execve に渡す名前) */
	snprintf(execfn, sizeof execfn, "%s", exe);
	if (!s->system)
		canon_path(exe, sizeof exe); /* /proc/self/exe (ld.so の $ORIGIN) のため */
	struct server *srv = server_new();
	if (srv)
		memcpy(srv->comm, comm, sizeof srv->comm);
	int ok = srv && server_put_start(srv, exe, execfn, ac, av, env) == 0;
	free(av);
	free(env);
	if (!ok) {
		send_error(s, "プロセスを用意できません");
		free(cred);
		return -1;
	}
	snprintf(srv->exe, sizeof srv->exe, "%s", exe);
	srv->ctty = s->tty;
	srv->cred = cred;
	srv->gui_spawn = s->win32rail;
	srv->sh->flags = (lkr_verbose >= 1 ? LKP_F_VERBOSE1 : 0) | (lkr_verbose >= 2 ? LKP_F_VERBOSE2 : 0);

	PROCESS_INFORMATION pi;
	if (server_spawn(srv, &pi) < 0) {
		send_error(s, "ydkproc を起動できません");
		return -1;
	}
	AcquireSRWLockExclusive(&fd_lock);
	if (make_fds(s, st->rows, st->cols) < 0) {
		std_fds_fill();
		ReleaseSRWLockExclusive(&fd_lock);
		TerminateProcess(pi.hProcess, 1);
		send_error(s, "端末やパイプを用意できません");
		return -1;
	}
	/* このスレッド (host0 のスレッド) のタスクから複製する。このスレッドは複製の間 LKL の外にいる */
	long me = (long)L(__lkl__NR_gettid, 0, 0, 0, 0);
	/* systemd が動いていれば、その名前空間に入った仲立ちのタスクから複製する (ns_helper) */
	/* システムディストリなら、そこに chroot した仲立ちのタスクから複製する (systemd の名前空間には入らない) */
	long from = me, flags = LKL_SIGCHLD;
	struct ns_helper nh = {me, s->system ? 0 : systemd_pid(), -1, NULL, NULL, s->system ? YDKG_ROOT : NULL, 0};
	/* 起動の直後: systemd が pid を書くまで待つ (起動時のコマンド自身は待たない) */
	for (int i = 0; !s->system && conf_systemd && !nh.sd && s != boot_sess && i < 300; i++) {
		Sleep(100);
		nh.sd = systemd_pid();
	}
	HANDLE ht = NULL;
	if (nh.sd || nh.root) {
		nh.ready = CreateEventA(NULL, TRUE, FALSE, NULL);
		nh.done = CreateEventA(NULL, TRUE, FALSE, NULL);
		ht = CreateThread(NULL, 0, ns_helper_thread, &nh, 0, NULL);
		if (ht) {
			WaitForSingleObject(nh.ready, INFINITE);
			if (nh.tid >= 0 && (nh.ok || !nh.root))
				from = nh.tid, flags |= 0x8000 /* CLONE_PARENT */;
		}
	}
	/* chroot できなかったものをユーザーのディストリで動かさない */
	long tid = nh.root && from == me ? -1 : server_start(srv, from, flags, 1);
	if (ht) {
		SetEvent(nh.done);
		WaitForSingleObject(ht, INFINITE);
		CloseHandle(ht);
	}
	if (nh.ready) {
		CloseHandle(nh.ready);
		CloseHandle(nh.done);
	}
	std_fds_fill();
	ReleaseSRWLockExclusive(&fd_lock);
	if (tid < 0) {
		TerminateProcess(pi.hProcess, 1);
		send_error(s, "Linux のプロセスを作れません (%ld)", tid);
		return -1;
	}
	s->pid = tid;
	AcquireSRWLockExclusive(&sess_lock);
	s->next = sessions;
	sessions = s;
	ReleaseSRWLockExclusive(&sess_lock);
	SetEvent(child_evt);
	if (lkr_verbose)
		lkr_log("セッション: %s (pid %ld、%s、%s)", exe, tid, pw.name, s->tty ? "端末" : "パイプ");
	server_go(srv, pi.hProcess);
	server_resume(&pi);
	s->pump = CreateThread(NULL, 0, pump_thread, s, 0, NULL);
	return 0;
}

static void signal_group(struct session *s, int sig)
{
	long long pg = L(__lkl__NR_getpgid, s->pid, 0, 0, 0);
	if (pg > 0)
		L(__lkl__NR_kill, -pg, sig, 0, 0);
	server_broadcast(NULL);
}

static void request_shutdown(void);

static int cmp_ps(const void *a, const void *b)
{
	long x = ((const struct server_ps *)a)->pid, y = ((const struct server_ps *)b)->pid;
	return x < y ? -1 : x > y;
}

/*
 * ydk --ps: 動いている Linux のプロセスの一覧。PPID、状態、comm は LKL の /proc/<pid>/stat から読む
 * (「pid (comm) 状態 ppid ...」。comm には空白や括弧が入りうるので最後の ')' で区切る)
 */
static void send_ps(struct session *s)
{
	int n;
	struct server_ps *v = server_list(&n);
	if (v)
		qsort(v, n, sizeof *v, cmp_ps);
	size_t cap = 128 + (size_t)n * 360, len = 0;
	char *out = malloc(cap);
	if (!out) {
		free(v);
		return;
	}
	len += snprintf(out, cap, "%7s %7s %8s %4s %s %-15s %s\n", "PID", "PPID", "WINPID", "THR", "S", "COMM", "COMMAND");
	for (int i = 0; i < n; i++) {
		char path[64], st[512] = "", comm[32] = "?", state = '?';
		long ppid = 0;
		snprintf(path, sizeof path, "/proc/%ld/stat", v[i].pid);
		long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY, 0);
		if (fd >= 0) {
			long long r = L(__lkl__NR_read, fd, st, sizeof st - 1, 0);
			L(__lkl__NR_close, fd, 0, 0, 0);
			if (r > 0) {
				st[r] = 0;
				char *lp = strchr(st, '('), *rp = strrchr(st, ')');
				if (lp && rp && rp > lp) {
					snprintf(comm, sizeof comm, "%.*s", (int)(rp - lp - 1), lp + 1);
					sscanf(rp + 1, " %c %ld", &state, &ppid);
				}
			}
		} else {
			continue; /* もう終わった */
		}
		len += snprintf(out + len, cap - len, "%7ld %7ld %8lu %4d %c %-15s %s\n", v[i].pid, ppid, v[i].winpid,
				v[i].threads, state, comm, v[i].cmd);
	}
	free(v);
	for (size_t off = 0; off < len;) {
		size_t k = len - off < LKC_MAX_PAYLOAD ? len - off : LKC_MAX_PAYLOAD;
		send_frame(s, LKC_STDOUT, out + off, (uint32_t)k);
		off += k;
	}
	free(out);
	uint32_t code = 0;
	send_frame(s, LKC_EXIT, &code, 4);
}

/* つながり1つ分。最初の枠 (LKC_START) を読んでプロセスを作り、入力を中継して、終わったら終了コードを返す */
static DWORD WINAPI session_thread(void *arg)
{
	struct session *s = arg;
	struct lkc_hdr hd;
	char *buf = malloc(LKC_MAX_PAYLOAD + 1);
	if (pipe_io(s->pipe, &hd, sizeof hd, 0, NULL) || hd.len > LKC_MAX_PAYLOAD ||
	    (hd.len && pipe_io(s->pipe, buf, hd.len, 0, NULL)))
		goto out;
	if (hd.type == LKC_SHUTDOWN) {
		uint32_t code = 0;
		send_frame(s, LKC_EXIT, &code, 4);
		request_shutdown();
		goto out;
	}
	if (hd.type == LKC_PS) {
		send_ps(s);
		goto out;
	}
	if (hd.type == LKC_WIN32RAIL) {
		buf[hd.len] = 0;
		if (shutting_down) {
			send_error(s, "ydkd は止まるところです");
		} else if (win32rail_start(s, !strcmp(buf, "gpu") ? W32R_GPU : W32R_GDI) == 0) {
			uint32_t code = 0;
			send_frame(s, LKC_EXIT, &code, 4);
		}
		goto out;
	}
	if (hd.type != LKC_START || hd.len < sizeof(struct lkc_start)) {
		send_error(s, "知らない要求です (%u)", hd.type);
		goto out;
	}
	if (shutting_down) {
		send_error(s, "ydkd は止まるところです");
		goto out;
	}
	struct lkc_start *st = (struct lkc_start *)buf;
	buf[hd.len] = 0;
	s->tty = (st->flags & LKC_F_TTY) != 0;
	if (start_process(s, st, hd.len) < 0)
		goto out;

	/* 入力を中継する。プロセスが終わったら (done) やめる */
	for (;;) {
		int r = pipe_io(s->pipe, &hd, sizeof hd, 0, s->done);
		if (r == 0 && hd.len <= LKC_MAX_PAYLOAD && hd.len)
			r = pipe_io(s->pipe, buf, hd.len, 0, s->done);
		if (r > 0 || hd.len > LKC_MAX_PAYLOAD)
			break; /* 終わった */
		if (r < 0) {
			/* クライアントが切れた: 端末なら主側を閉じる (ハングアップで SIGHUP)、パイプなら SIGHUP を送る */
			s->gone = 1;
			if (lkr_verbose)
				lkr_log("セッション %ld: クライアントが切れました", s->pid);
			s->stop_pump = 1;
			WaitForSingleObject(s->pump, INFINITE);
			if (!s->exited) {
				if (s->tty)
					close_fd(&s->master);
				else
					signal_group(s, 1 /* SIGHUP */);
			}
			goto out;
		}
		switch (hd.type) {
		case LKC_STDIN: {
			int fd = s->tty ? s->master : s->in_w;
			for (uint32_t off = 0; fd >= 0 && off < hd.len;) {
				long long w = L(__lkl__NR_write, fd, buf + off, hd.len - off, 0);
				if (w == -LX_EAGAIN) {
					Sleep(1);
					continue;
				}
				if (boot_interrupted(w)) {
					boot_host0_drain();
					continue;
				}
				if (w <= 0)
					break;
				off += w;
			}
			break;
		}
		case LKC_STDIN_EOF:
			if (!s->tty)
				close_fd(&s->in_w);
			break;
		case LKC_RESIZE:
			if (s->tty && hd.len >= 4) {
				struct {
					unsigned short row, col, x, y;
				} ws = {((uint16_t *)buf)[0], ((uint16_t *)buf)[1], 0, 0};
				L(__lkl__NR_ioctl, s->master, LX_TIOCSWINSZ, &ws, 0);
			}
			break;
		case LKC_SIGNAL:
			if (hd.len >= 4)
				signal_group(s, *(uint32_t *)buf);
			break;
		}
	}
	/* プロセスが終わった: 出力を出し切ってから終了コードを送る */
	WaitForSingleObject(s->pump, INFINITE);
	uint32_t code = (s->status & 0x7f) ? 128 + (s->status & 0x7f) : (s->status >> 8) & 0xff;
	send_frame(s, LKC_EXIT, &code, 4);
out:
	free(buf);
	if (s->pump && !s->exited) {
		s->stop_pump = 1;
		WaitForSingleObject(s->pump, INFINITE);
	}
	session_free(s);
	boot_thread_done();
	return 0;
}

static struct session *session_alloc(HANDLE pipe)
{
	struct session *s = calloc(1, sizeof *s);
	s->pipe = pipe;
	InitializeSRWLock(&s->wlock);
	s->done = CreateEventA(NULL, TRUE, FALSE, NULL);
	s->master = s->in_w = s->out_r = s->err_r = -1;
	return s;
}

/* --- 待ち受け ----------------------------------------------------------------------- */
static HANDLE new_pipe(SECURITY_ATTRIBUTES *sa, int first)
{
	return CreateNamedPipeA(pipe_name, SESSION_PIPE_OPEN | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
				SESSION_PIPE_MODE, PIPE_UNLIMITED_INSTANCES, SESSION_PIPE_BUF, SESSION_PIPE_BUF, 0, sa);
}

/* 分けたとき (split.c) のカーネル側: パイプは broker が待ち、つないできた (相手を確かめた) ものを受け取る */
static DWORD WINAPI broker_listen_thread(void *arg)
{
	(void)arg;
	for (;;) {
		long long h[4] = {0};
		if (bk_call(BK_SESSION_ACCEPT, NULL, 0, NULL, 0, NULL, 0, NULL, h) < 0 || !h[0]) {
			Sleep(100);
			continue;
		}
		struct session *s = session_alloc((HANDLE)(uintptr_t)h[0]);
		HANDLE t = CreateThread(NULL, 0, session_thread, s, 0, NULL);
		if (t)
			CloseHandle(t);
		else
			session_free(s);
	}
	return 0;
}

/* broker: パイプ ydkd-<名前> を作って待ち受ける (カーネル側は broker_listen_thread で受け取る) */
int session_broker_listen(const char *name)
{
	char pn[300];
	snprintf(pn, sizeof pn, LKC_PIPE_FMT, name);
	return split_pipe_add(pn, SESSION_PIPE_OPEN, SESSION_PIPE_MODE, SESSION_PIPE_BUF) == 0 ? 0 : -1;
}

/* arg は FILE_FLAG_FIRST_PIPE_INSTANCE で作った最初のインスタンス。閉じてから作り直すと、その間にほかの人が
 * 同じ名前のパイプを作れてしまうので、そのまま待ち受けに使う */
static DWORD WINAPI listen_thread(void *arg)
{
	SECURITY_ATTRIBUTES *sa = pipe_user_sa();
	HANDLE h = arg;
	for (;;) {
		OVERLAPPED ov;
		memset(&ov, 0, sizeof ov);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		BOOL ok = ConnectNamedPipe(h, &ov);
		DWORD e = GetLastError();
		if (!ok && e == ERROR_IO_PENDING) {
			DWORD n;
			ok = GetOverlappedResult(h, &ov, &n, TRUE);
		} else if (!ok && e == ERROR_PIPE_CONNECTED) {
			ok = TRUE;
		}
		CloseHandle(ov.hEvent);
		if (!ok) {
			CloseHandle(h);
			h = new_pipe(sa, 0);
			continue;
		}
		struct session *s = session_alloc(h);
		HANDLE t = CreateThread(NULL, 0, session_thread, s, 0, NULL);
		if (t)
			CloseHandle(t);
		else
			session_free(s);
		h = new_pipe(sa, 0);
	}
	return 0;
}

int session_listen(const char *name)
{
	snprintf(pipe_name, sizeof pipe_name, LKC_PIPE_FMT, name);
	snprintf(conf_name, sizeof conf_name, "%s", name);
	child_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
	/* セッションのスレッドや rdp、音のスレッドが LKL を使い始める前に */
	std_fds_fill();
	if (split_is_kernel()) {
		HANDLE bt = CreateThread(NULL, 0, broker_listen_thread, NULL, 0, NULL);
		if (!bt)
			return -1;
		CloseHandle(bt);
		return 0;
	}
	/* つなげるのは ydkd を動かしているユーザーだけ (pipesec.c) */
	SECURITY_ATTRIBUTES *sa = pipe_user_sa();
	if (!sa)
		return -1;
	/* 同じ名前の ydkd が動いていないか (最初のインスタンスとして作れるか) */
	HANDLE first = new_pipe(sa, 1);
	if (first == INVALID_HANDLE_VALUE) {
		lkr_log("%s を作れません (同じ名前の ydkd が動いているかもしれません。err %lu)", pipe_name, GetLastError());
		return -1;
	}
	HANDLE t = CreateThread(NULL, 0, listen_thread, first, 0, NULL);
	if (!t) {
		CloseHandle(first);
		return -1;
	}
	CloseHandle(t);
	return 0;
}

static DWORD WINAPI detached_thread(void *arg)
{
	struct session *s = arg;
	close_fd(&s->in_w); /* 入力は無い (EOF) */
	WaitForSingleObject(s->done, INFINITE);
	WaitForSingleObject(s->pump, INFINITE);
	uint32_t code = (s->status & 0x7f) ? 128 + (s->status & 0x7f) : (s->status >> 8) & 0xff;
	if (code || lkr_verbose || s->win32rail)
		lkr_log("%sが終わりました (終了コード %u)",
			s->win32rail ? "win32-rail の Weston" : s->system ? "システムディストリのコマンド" : "起動時のコマンド",
			code);
	if (s->win32rail)
		win32rail_forget(s);
	session_free(s);
	boot_thread_done();
	return 0;
}

/* root で /bin/sh -c cmd を動かす開始の要求を作る (envs は NULL で終わる追加の環境変数。NULL でもよい) */
static struct lkc_start *detached_start(const char *cmd, const char *const *envs, uint32_t *lenp)
{
	static const char *const none[] = {NULL};
	if (!envs)
		envs = none;
	/* "root"、ホームの空文字列、"/bin/sh"、"-c"、cmd、envs。前は "/bin/sh" の長さを数え違えて 2 バイトはみ出し、
	 * ヒープを壊した (--boot のコマンドの長さによっては ydkd が 0xc0000374 で落ちた) ので、長さは文字列から求める */
	const char *head[] = {"root", "", "/bin/sh", "-c", cmd};
	size_t len = sizeof(struct lkc_start);
	uint32_t envc = 0;
	for (size_t i = 0; i < sizeof head / sizeof head[0]; i++)
		len += strlen(head[i]) + 1;
	for (; envs[envc]; envc++)
		len += strlen(envs[envc]) + 1;
	struct lkc_start *st = calloc(1, len);
	char *p = st->strings;
	for (size_t i = 0; i < sizeof head / sizeof head[0]; i++)
		p += strlen(strcpy(p, head[i])) + 1;
	for (uint32_t i = 0; i < envc; i++)
		p += strlen(strcpy(p, envs[i])) + 1;
	st->argc = 3;
	st->envc = envc;
	*lenp = (uint32_t)len;
	return st;
}

/* クライアントの無いセッションでコマンドを動かす。出力は ydkd の標準エラー */
static int run_detached(const char *cmd, const char *const *envs, int system)
{
	uint32_t len;
	struct lkc_start *st = detached_start(cmd, envs, &len);
	struct session *s = session_alloc(NULL);
	s->system = system;
	if (!system)
		boot_sess = s;
	int r = start_process(s, st, len);
	free(st);
	if (r < 0) {
		session_free(s);
		return -1;
	}
	/* 終わったら片付けるスレッド (入力は無い) */
	HANDLE t = CreateThread(NULL, 0, detached_thread, s, 0, NULL);
	if (t)
		CloseHandle(t);
	return 0;
}

int session_run_detached(const char *cmd)
{
	return run_detached(cmd, NULL, 0);
}

int session_run_system(const char *cmd, const char *const *envs)
{
	return boot_system_mounted() ? run_detached(cmd, envs, 1) : -1;
}

/* --- win32-rail (internal/gui.md) -------------------------------------------------------------------- */
/*
 * システムディストリの Weston (/opt/ydkg-rail の weston-mirror と win32-backend.so) を、クライアントの無いセッションで
 * 動かす。Weston だけはユーザーのデスクトップ (WinSta0\Default) に窓を出せる GUI の ydkproc で動かす (server.c の
 * gui_spawn、sandbox.c)。argv、環境、資格情報 (ydkg) は決まったもので、クライアントからは変えられない。Weston が
 * 動いている間はもう 1 つ起動しない。RDP の Weston (gui = rail、--desktop weston) と同じソケットを使うので、それが
 * 動いていれば断る (ydkg-weston の側は /run/ydkg/weston.mode を見て断る)
 */
static SRWLOCK w32r_lock = SRWLOCK_INIT;
static struct session *w32r_sess; /* 動いている Weston のセッション (detached_thread が終わりで片付ける) */

static void win32rail_forget(struct session *s)
{
	AcquireSRWLockExclusive(&w32r_lock);
	if (w32r_sess == s)
		w32r_sess = NULL;
	ReleaseSRWLockExclusive(&w32r_lock);
}

/* argv[0] の最後の部分が weston の Linux のプロセスがいるか (ydkd が動かしているものの一覧から。cmd は argv を
 * 空白でつないだもので、後ろの引数にもパスがある) */
static int weston_running(void)
{
	int n = 0, found = 0;
	struct server_ps *v = server_list(&n);
	for (int i = 0; v && i < n && !found; i++) {
		char a0[256];
		size_t k = strcspn(v[i].cmd, " ");
		snprintf(a0, sizeof a0, "%.*s", (int)k, v[i].cmd);
		const char *b = strrchr(a0, '/');
		found = !strcmp(b ? b + 1 : a0, "weston");
	}
	free(v);
	return found;
}

static int win32rail_start(struct session *client, int mode)
{
	const char *name = mode == W32R_GPU ? "win32-gpu-rail" : "win32-rail";
	if (split_is_kernel() || split_is_broker()) {
		send_error(client, "split = true の ydkd では win32-rail は使えません (gui = rail を使ってください)");
		return -1;
	}
	if (!boot_system_mounted()) {
		send_error(client, "システムディストリがありません (ydk --setup で system.img を組み立て、ydk --shutdown で止めてから起動し直してください)");
		return -1;
	}
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, YDKG_ROOT WIN32RAIL_WESTON, 1 /* X_OK */, 0) < 0) {
		send_error(client, "system.img に %s がありません (tools/build/ydkg-rail.sh の後で system.img を作り直してください)",
			   WIN32RAIL_WESTON);
		return -1;
	}
	/* HiDPI の倍率: ydk.conf の gui-scale (auto か 100〜500 の %)。auto (書かない) なら Weston が主モニターの表示倍率に
	 * する。書き方の誤りで黙って auto にしない */
	int scale = 0;
	char sc[32];
	if (ydkconf_get(conf_name, "gui-scale", sc, sizeof sc) && sc[0] && _stricmp(sc, "auto")) {
		char *end;
		long v = strtol(sc, &end, 10);
		if (*end == '%')
			end++;
		if (end == sc || *end || v < 100 || v > 500) {
			send_error(client, "ydk.conf の gui-scale には auto か 100〜500 の数 (%%) を書いてください (%s)", sc);
			return -1;
		}
		scale = (int)v;
	}
	/* Windows の枠を付ける窓: ydk.conf の gui-frame (app_id、ssd、none を , か空白で並べる。internal/gui.md)。Weston に
	 * 環境変数で渡すので、使える文字だけにする */
	char frame[160] = "";
	if (ydkconf_get(conf_name, "gui-frame", frame, sizeof frame) && frame[0]) {
		for (const char *p = frame; *p; p++)
			if (!(isalnum((unsigned char)*p) || strchr("._-*+, ", *p))) {
				send_error(client, "ydk.conf の gui-frame には app_id (英数字と ._-*+)、ssd、none を , か空白で区切って書いて"
						   "ください (%s)", frame);
				return -1;
			}
	}
	AcquireSRWLockExclusive(&w32r_lock);
	struct session *s = w32r_sess;
	long pid = s && !s->exited ? s->pid : 0;
	if (pid && s->win32rail != mode) {
		ReleaseSRWLockExclusive(&w32r_lock);
		send_error(client, "%s の Weston が動いています。%s を使うには、ydkd を起動し直してください",
			   mode == W32R_GPU ? "win32-rail" : "win32-gpu-rail", name);
		return -1;
	}
	if (!pid) {
		if (weston_running()) {
			ReleaseSRWLockExclusive(&w32r_lock);
			send_error(client, "ほかの形の Weston (gui = rail か --desktop weston) が動いています。win32-rail を使うには、"
					   "ydkd を起動し直してください");
			return -1;
		}
		/* Weston のログの置き場。ydkg-init と同じく ydkg の持ち物で 700 にする (ydkd の起動の直後に頼まれると、
		 * ydkg-init より先になる) */
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG_ROOT "/run/ydkg", 0700, 0);
		L6(__lkl__NR_fchownat, LKL_AT_FDCWD, (long long)(uintptr_t)(YDKG_ROOT "/run/ydkg"), 1000, 1000, 0, 0);
		L6(__lkl__NR_fchmodat, LKL_AT_FDCWD, (long long)(uintptr_t)(YDKG_ROOT "/run/ydkg"), 0700, 0, 0, 0);
		uint32_t len;
		struct lkc_start *st = detached_start("", NULL, &len);
		s = session_alloc(NULL);
		s->system = 1;
		s->win32rail = mode;
		s->w32_scale = scale;
		snprintf(s->w32_frame, sizeof s->w32_frame, "%s", frame);
		int r = start_process(s, st, len);
		free(st);
		if (r < 0) {
			session_free(s);
			ReleaseSRWLockExclusive(&w32r_lock);
			send_error(client, "%s の Weston を起動できません (ydkd のログを見てください)", name);
			return -1;
		}
		w32r_sess = s;
		pid = s->pid;
		HANDLE t = CreateThread(NULL, 0, detached_thread, s, 0, NULL);
		if (t)
			CloseHandle(t);
		/* ydkg-weston (rail と desktop の形) に、win32-rail が動いていることを知らせる (起動できてから書く。ydkg-weston は
		 * weston の名前のプロセスがいれば、この中身と頼まれた形を比べて断る) */
		long long fd = L6(__lkl__NR_openat, LKL_AT_FDCWD, (long long)(uintptr_t)(YDKG_ROOT "/run/ydkg/weston.mode"),
				  LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644, 0, 0);
		if (fd >= 0) {
			char line[32];
			int n = snprintf(line, sizeof line, "%s\n", name);
			L(__lkl__NR_write, fd, line, n, 0);
			L(__lkl__NR_close, fd, 0, 0, 0);
		}
		lkr_log("%s: Weston (pid %ld) を起動しました", name, pid);
	}
	ReleaseSRWLockExclusive(&w32r_lock);
	/* アプリがすぐつなげるよう、Wayland と X の待ち受けを待つ (ydkd はソケットがあるときだけ WAYLAND_DISPLAY と
	 * DISPLAY を付ける) */
	for (int i = 0; i < 150; i++) {
		if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, YDKG_DIR "/runtime-dir/wayland-0", 0, 0) == 0 &&
		    x0_abstract_listening())
			return 0;
		if (L(__lkl__NR_kill, pid, 0, 0, 0) < 0)
			break;
		Sleep(100);
	}
	send_error(client, "%s の Weston が待ち受けを始めません (システムディストリの /run/ydkg/weston.log を見てください)", name);
	return -1;
}

/* --- 停止 --------------------------------------------------------------------------- */
static DWORD WINAPI shutdown_thread(void *arg)
{
	(void)arg;
	lkr_log("止めます: すべてのプロセスに SIGTERM");
	L(__lkl__NR_kill, -1, 15, 0, 0);
	server_broadcast(NULL);
	SetEvent(child_evt);
	Sleep(5000);
	lkr_log("止まらないプロセスに SIGKILL");
	L(__lkl__NR_kill, -1, 9, 0, 0);
	server_broadcast(NULL);
	SetEvent(child_evt);
	boot_thread_done();
	return 0;
}

static void request_shutdown(void)
{
	if (shutting_down)
		return;
	shutting_down = 1;
	/* Ctrl-C のハンドラやサービスの制御から呼ばれるので、LKL を呼ぶのは別のスレッドで */
	HANDLE t = CreateThread(NULL, 0, shutdown_thread, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
}

void session_shutdown(void)
{
	request_shutdown();
}

int session_shutting_down(void)
{
	return shutting_down;
}

/* 新しいプロセスができるか止めるまで待つ (子がいないとき main が使う) */
void session_wait_child(DWORD ms)
{
	WaitForSingleObject(child_evt, ms);
}
