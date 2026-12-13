/*
 * interop の Linux 側の中継: Windows の .exe を動かす (WSL の interop の /init に当たるもの)。
 *   /usr/lib/ydk/interop <.exe のパス> [引数...]
 * ふつうは直接呼ばず、ydkd が MZ で始まるファイルの execve をこれに替える (src/ydkd/server.c の do_execve。#! と同じく、
 * argv は このファイル、.exe のパス、元の argv[1] から)。
 *
 * - .exe と作業フォルダーのパスは lxpath.c で Windows のパスにする。作業フォルダーが Windows から見えなければ空で送り、
 *   ydkd が決める
 * - 標準入出力の中継はこのプロセスがする (ydkd のホストのタスクは端末の前面のプロセスグループにいないので、端末を
 *   読めない)。ydkd とは socketpair を 3 つ (標準入力、標準出力、標準エラー) と、つないだソケット (制御) でやり取りする
 * - 標準入力と標準出力が端末で、端末の前面にいるなら、ydkd は疑似コンソールで動かす。端末は raw にし (Ctrl-C は
 *   文字として渡り、コンソールが Windows のプログラムに Ctrl-C を送る)、大きさの変化 (SIGWINCH) を知らせる。端末が
 *   カーソルの位置の問い合わせに答えるときだけ、疑似コンソールにカーソルの位置を引き継がせる (ask_cursor)
 * - バックグラウンド (foo.exe &) ではパイプで動かし、端末の標準入力は前面に戻るまで読まない
 * - SIGINT、SIGQUIT、SIGTERM、SIGHUP は ydkd に知らせ (ydkd が Windows のプロセスを終わらせるか閉じさせる)、
 *   終わったら同じシグナルで自分も終わる。無視されていたシグナルは無視のまま
 * - 終了コードは Windows の終了コードの下の 8 ビット (WSL と同じ)
 * - 環境変数は、WSLENV に挙がったものだけを渡す (WSL と同じ。put_wslenv)。ほかは ydkd の Windows の環境を受け継ぐ
 */
#include "lxpath.h"
#include "../interop.h"

#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_CLOEXEC 02000000
#define MSG_DONTWAIT 0x40
#define MSG_NOSIGNAL 0x4000
#define SOL_SOCKET 1
#define SCM_RIGHTS 1
#define F_GETFL 3
#define F_SETFL 4
#define O_NONBLOCK 04000
#define POLLIN 0x1
#define POLLOUT 0x4
#define TCGETS 0x5401
#define TCSETS 0x5402
#define TIOCGWINSZ 0x5413
#define TIOCGPGRP 0x540F
#define EAGAIN 11
#define EINTR 4
#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGTERM 15
#define SIGWINCH 28

struct iovec {
	void *base;
	size_t len;
};
struct msghdr {
	void *name;
	unsigned namelen;
	struct iovec *iov;
	size_t iovlen;
	void *control;
	size_t controllen;
	int flags;
};
struct pollfd {
	int fd;
	short events, revents;
};
struct termios {
	unsigned iflag, oflag, cflag, lflag;
	unsigned char line, cc[19];
};
struct winsize {
	unsigned short row, col, xpixel, ypixel;
};
struct ksigaction {
	unsigned long handler, flags, restorer, mask;
};

static long sys_socket(int d, int t, int p) { return lx_sys(41, d, t, p, 0); }
static long sys_connect(int fd, const void *a, int n) { return lx_sys(42, fd, (long)a, n, 0); }
static long sys_sendmsg(int fd, const struct msghdr *m, int fl) { return lx_sys(46, fd, (long)m, fl, 0); }
static long sys_recvmsg(int fd, struct msghdr *m, int fl) { return lx_sys(47, fd, (long)m, fl, 0); }
static long sys_shutdown(int fd, int how) { return lx_sys(48, fd, how, 0, 0); }
static long sys_socketpair(int d, int t, int p, int *sv) { return lx_sys(53, d, t, p, (long)sv); }
static long sys_fcntl(int fd, int cmd, long arg) { return lx_sys(72, fd, cmd, arg, 0); }
static long sys_ppoll_t(struct pollfd *f, unsigned n, void *ts) { return lx_sys(271, (long)f, n, (long)ts, 0); }
static long sys_sigprocmask(int how, const unsigned long *set, unsigned long *old)
{
	return lx_sys(14, how, (long)set, (long)old, 8);
}

static char numbuf[24];
static const char *num(unsigned long v)
{
	char *p = numbuf + sizeof numbuf - 1;
	*p = 0;
	do
		*--p = (char)('0' + v % 10);
	while (v /= 10);
	return p;
}

static void err3(const char *a, const char *b, const char *c)
{
	lx_puts(2, "interop: ");
	lx_puts(2, a);
	lx_puts(2, b);
	lx_puts(2, c);
	lx_puts(2, "\n");
	lx_flush();
}

/* 全部書く (書けなくなったら止める)。send なら MSG_NOSIGNAL で (相手が閉じても SIGPIPE で落ちない) */
static int write_all(int fd, const void *b, size_t n, int sock)
{
	const char *p = b;
	while (n) {
		long w;
		if (sock) {
			struct iovec iov = {(void *)p, n};
			struct msghdr m = {0};
			m.iov = &iov, m.iovlen = 1;
			w = sys_sendmsg(fd, &m, MSG_NOSIGNAL);
		} else {
			w = lx_write(fd, p, n);
		}
		if (w == -EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w, n -= (size_t)w;
	}
	return 0;
}

static long recv_dontwait(int fd, void *b, size_t n)
{
	struct iovec iov = {b, n};
	struct msghdr m = {0};
	m.iov = &iov, m.iovlen = 1;
	return sys_recvmsg(fd, &m, MSG_DONTWAIT);
}

static int is_tty(int fd, struct termios *t)
{
	return lx_ioctl(fd, TCGETS, t) == 0;
}

static struct termios saved;
static int raw_on;
/* 標準入力から読んで、まだ送っていないもの */
static char ibuf[65536];
static size_t ipend, ioff;

/* 端末の前面のプロセスグループにいる (バックグラウンドで端末を読むと SIGTTIN、端末の設定を変えると SIGTTOU で止まる)。
 * 制御端末でない端末 (setsid の下など) は TIOCGPGRP が失敗し、ジョブ制御が効かないので前面とみなす */
static int foreground(void)
{
	int pg = 0;
	if (lx_ioctl(0, TIOCGPGRP, &pg) < 0)
		return 1;
	return pg == (int)lx_sys(121 /* getpgid */, 0, 0, 0, 0);
}

static void tty_restore(void)
{
	if (raw_on)
		lx_ioctl(0, TCSETS, &saved);
	raw_on = 0;
}

static void tty_raw(void)
{
	struct termios t = saved;
	t.iflag &= ~(01u | 02u | 010u | 040u | 0100u | 0200u | 0400u | 02000u); /* IGNBRK BRKINT PARMRK ISTRIP INLCR IGNCR ICRNL IXON */
	t.oflag &= ~01u;                                                     /* OPOST */
	t.lflag &= ~(010u | 0100u | 02u | 01u | 0100000u);                  /* ECHO ECHONL ICANON ISIG IEXTEN */
	t.cflag &= ~(060u | 0400u);                                          /* CSIZE PARENB */
	t.cflag |= 060u;                                                     /* CS8 */
	t.cc[6] = 1;                                                         /* VMIN */
	t.cc[5] = 0;                                                         /* VTIME */
	if (lx_ioctl(0, TCSETS, &t) == 0)
		raw_on = 1;
}

/*
 * 端末にカーソルの位置を問い合わせる (ESC[6n)。1 秒のうちに答え (ESC[行;桁R) が来れば 1。答えのほかに読んだもの (先に
 * 打った文字) は ibuf に残し、Windows のプログラムに渡す。答えなければ、疑似コンソールにカーソルの位置を引き継がせない
 * (引き継がせると、疑似コンソールが同じ問い合わせの答えを待って固まる)
 */
static int ask_cursor(void)
{
	tty_raw();
	if (!raw_on)
		return 0;
	int ok = 0, semi = 0;
	char seq[32];
	size_t sn = 0;
	if (write_all(1, "\033[6n", 4, 0) == 0) {
		for (int tick = 0; tick < 20 && !ok; tick++) {
			struct pollfd pf = {0, POLLIN, 0};
			struct {
				long sec, nsec;
			} ts = {0, 50 * 1000 * 1000};
			if (sys_ppoll_t(&pf, 1, &ts) <= 0)
				continue;
			char b[64];
			long r = lx_read(0, b, sizeof b);
			for (long i = 0; i < r; i++) {
				char ch = b[i];
				if (ok || (!sn && ch != '\033')) {
					if (ipend < sizeof ibuf)
						ibuf[ipend++] = ch;
					continue;
				}
				if (!sn)
					semi = 0;
				seq[sn++] = ch;
				/* ESC [ 数字 ; 数字 R */
				int good = sn == 1 ? 1 : sn == 2 ? ch == '[' : (ch >= '0' && ch <= '9') || ch == ';' || ch == 'R';
				if (sn > 2 && ch == ';')
					semi = 1;
				if (good && ch == 'R') {
					ok = semi;
					if (ok)
						sn = 0;
					else
						good = 0;
				}
				if (!good || sn == sizeof seq) {
					for (size_t k = 0; k < sn && ipend < sizeof ibuf; k++)
						ibuf[ipend++] = seq[k];
					sn = 0;
				}
			}
		}
	}
	for (size_t k = 0; k < sn && ipend < sizeof ibuf; k++)
		ibuf[ipend++] = seq[k];
	tty_restore();
	return ok;
}

static const char *win_error(int e)
{
	switch (e) {
	case 2:
	case 3:
		return "見つかりません";
	case 5:
		return "アクセスが拒否されました";
	case 193:
		return "Windows で動くプログラムではありません";
	case 216:
		return "この PC では動かない種類のプログラムです";
	case 740:
		return "管理者の権限が要るプログラムです (yadokari からは昇格できません)";
	case 1260:
		return "グループ ポリシーで止められています";
	default:
		return 0;
	}
}

static const char *hex(unsigned long v)
{
	char *p = numbuf + sizeof numbuf - 1;
	*p = 0;
	do
		*--p = "0123456789abcdef"[v & 15];
	while (v >>= 4);
	*--p = 'x', *--p = '0';
	return p;
}

/* --- WSLENV ------------------------------------------------------------------------------ */
#define WE_P 1 /* /p: パス */
#define WE_L 2 /* /l: ':' 区切りのパスの一覧 */
static char wtmp[LXPATH_MAX], wone[LXPATH_MAX];

/* パスを 1 つ Windows のパスにして buf[*p] から足す。Windows から見えないパスはそのまま */
static int put_path(char *buf, size_t *p, size_t cap, const char *lin)
{
	const char *v = *lin && lxpath_to_win(lin, '\\', 0, wtmp, sizeof wtmp) == 0 ? wtmp : lin;
	size_t n = strlen(v);
	if (n >= cap - *p)
		return -1;
	memcpy(buf + *p, v, n);
	*p += n;
	return 0;
}

/* Linux の環境変数 name (長さ nl) があれば、"名前=値" を buf[*o] から足す。入りきらなければ -1 (*o はそのまま) */
static int put_var(char *buf, size_t *o, size_t cap, const char *name, size_t nl, int fl)
{
	const char *val = 0;
	for (char **e = lx_environ; e && *e && !val; e++)
		if (!strncmp(*e, name, nl) && (*e)[nl] == '=')
			val = *e + nl + 1;
	if (!val || !*val)
		return 0; /* 無いものと空のものは渡さない (WSL と同じ) */
	size_t p = *o;
	if (nl + 2 > cap - p)
		return -1;
	memcpy(buf + p, name, nl);
	p += nl;
	buf[p++] = '=';
	if (fl & WE_L) {
		/* 空の要素は捨てる */
		int n = 0;
		for (const char *q = val;;) {
			const char *c = strchr(q, ':');
			size_t il = c ? (size_t)(c - q) : strlen(q);
			if (il && il < sizeof wone) {
				memcpy(wone, q, il);
				wone[il] = 0;
				if (n++) {
					if (p + 1 >= cap)
						return -1;
					buf[p++] = ';';
				}
				if (put_path(buf, &p, cap, wone) < 0)
					return -1;
			}
			if (!c)
				break;
			q = c + 1;
		}
	} else if (fl & WE_P) {
		if (put_path(buf, &p, cap, val) < 0)
			return -1;
	} else {
		size_t n = strlen(val);
		if (n >= cap - p)
			return -1;
		memcpy(buf + p, val, n);
		p += n;
	}
	if (p >= cap)
		return -1;
	buf[p++] = 0;
	*o = p;
	return 0;
}

/*
 * WSLENV (WSL と同じ形): ':' で区切った「名前[/フラグ]」に挙がった Linux の環境変数を、Windows のプログラムに渡す。
 * フラグ: p は値を Windows のパスにする、l は ':' 区切りのパスの一覧を 1 つずつ Windows のパスにして ';' でつなぐ、
 * u は Windows から Linux へだけ (ここでは渡さない)、w は Linux から Windows へだけ。WSLENV そのものも渡す。
 * Linux に無い変数と空の変数は渡さない (Windows のプログラムは ydkd の値を受け継ぐ)。Windows から見えないパスは
 * そのまま渡す (WSL2 は \\wsl.localhost\... にする)。入りきらなければ -1 (そこまでは渡す)
 */
static int put_wslenv(char *buf, size_t *o, size_t cap)
{
	const char *w = lx_getenv("WSLENV");
	if (!w)
		return 0;
	if (put_var(buf, o, cap, "WSLENV", 6, 0) < 0)
		return -1;
	for (const char *q = w;;) {
		const char *c = strchr(q, ':');
		size_t il = c ? (size_t)(c - q) : strlen(q), nl = 0;
		int fl = 0, ok = 1;
		while (nl < il && q[nl] != '/') {
			if (q[nl] == '=')
				ok = 0;
			nl++;
		}
		for (size_t k = nl + 1; k < il; k++)
			if (q[k] == 'p')
				fl |= WE_P;
			else if (q[k] == 'l')
				fl |= WE_L;
			else if (q[k] == 'u')
				ok = 0;
		if (nl && ok && !(nl == 6 && !strncmp(q, "WSLENV", 6)) && put_var(buf, o, cap, q, nl, fl) < 0)
			return -1;
		if (!c)
			break;
		q = c + 1;
	}
	return 0;
}

static void usage(void)
{
	lx_puts(2, "使い方: " IX_TOOL " <Windows のプログラム (.exe) のパス> [引数...]\n"
		   "ふつうは .exe をそのまま実行すれば、ydkd がこれを通して動かします (ydk.conf の interop = true のとき)\n");
}

int main(int argc, char **argv)
{
	/* 0〜2 が閉じていれば /dev/null をあてる。閉じた 0 に後で開く signalfd やソケットが入ると、標準入力として読んで
	 * しまう (シグナルを読んだ後の空の signalfd を読んで固まり、終わりの知らせを受けられなかった。ydk.exe の標準入力が
	 * NUL のとき、セッションの標準入力は閉じている) */
	for (int fd = 0; fd < 3; fd++)
		if (sys_fcntl(fd, 1 /* F_GETFD */, 0) < 0)
			lx_sys(257 /* openat */, LX_AT_FDCWD, (long)"/dev/null", 2 /* O_RDWR */, 0);
	if (argc < 2 || !strcmp(argv[1], "--help")) {
		usage();
		return 2;
	}
	const char *exe = argv[1];
	static char buf[IX_REQ_MAX];
	struct ix_req *rq = (struct ix_req *)buf;
	size_t o = sizeof *rq;
	/* .exe と作業フォルダーの Windows のパス */
	if (lxpath_to_win(exe, '\\', 1, buf + o, sizeof buf - o) < 0) {
		err3(exe, ": Windows から見えない場所です (/mnt/c などの下に置いてください)", "");
		return 126;
	}
	o += strlen(buf + o) + 1;
	if (o >= sizeof buf || lxpath_to_win(".", '\\', 1, buf + o, sizeof buf - o) < 0)
		buf[o] = 0;
	o += strlen(buf + o) + 1;
	for (int i = 2; i < argc; i++) {
		size_t n = strlen(argv[i]) + 1;
		if (n > sizeof buf - o) {
			err3(exe, ": 引数が長すぎます", "");
			return 126;
		}
		memcpy(buf + o, argv[i], n);
		o += n;
	}
	if (put_wslenv(buf, &o, sizeof buf) < 0)
		err3(exe, ": WSLENV の環境変数が長すぎるので、一部を渡しません", "");
	/* 疑似コンソールは、標準入力と標準出力が端末で、前面にいるときだけ (バックグラウンドの foo.exe & はパイプで。端末を
	 * raw にすると SIGTTOU で止まる) */
	struct termios t0, t1;
	int in_tty = is_tty(0, &t0);
	int pty = in_tty && is_tty(1, &t1) && foreground();
	int cursor = 0;
	struct winsize ws = {0};
	if (pty) {
		saved = t0;
		if (lx_ioctl(1, TIOCGWINSZ, &ws) < 0 || !ws.col || !ws.row)
			ws.col = 80, ws.row = 25;
		cursor = ask_cursor();
	}
	rq->magic = IX_MAGIC;
	rq->len = (unsigned)o;
	rq->flags = (pty ? IX_F_PTY : 0) | (cursor ? IX_F_CURSOR : 0);
	rq->cols = ws.col, rq->rows = ws.row;
	rq->argc = (unsigned)(argc - 2);
	rq->pad = 0;

	/* シグナルは signalfd で受ける (ハンドラを置くと sa_restorer を自分で書くことになる)。無視されているものは
	 * そのまま (nohup の SIGHUP など) */
	static const int sigs[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGWINCH};
	unsigned long mask = 0, oldmask = 0;
	for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
		struct ksigaction sa;
		if (lx_sys(13, sigs[i], 0, (long)&sa, 8) == 0 && sa.handler == 1 /* SIG_IGN */)
			continue;
		mask |= 1ul << (sigs[i] - 1);
	}
	sys_sigprocmask(0 /* SIG_BLOCK */, &mask, &oldmask);
	int sfd = (int)lx_sys(289, -1, (long)&mask, 8, 02000000 /* SFD_CLOEXEC */ | 04000 /* SFD_NONBLOCK */);

	int c = (int)sys_socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct {
		unsigned short family;
		char path[108];
	} sa = {AF_UNIX, IX_SOCK};
	if (c < 0 || sys_connect(c, &sa, sizeof sa) < 0) {
		err3("ydkd が Windows のプログラムの実行を受け付けていません (ydk.conf の interop = true が要ります): ", exe, "");
		return 126;
	}
	/* 通り道: [0] はこちら、[1] は ydkd に渡す */
	int sp[3][2];
	for (int i = 0; i < 3; i++)
		if (sys_socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp[i]) < 0) {
			err3("ソケットを作れません", "", "");
			return 126;
		}
	{
		struct iovec iov = {buf, o};
		union {
			struct {
				size_t len;
				int level, type;
				int fds[3];
			} h;
			char space[32];
		} cm;
		memset(&cm, 0, sizeof cm);
		cm.h.len = 16 + 3 * sizeof(int);
		cm.h.level = SOL_SOCKET, cm.h.type = SCM_RIGHTS;
		cm.h.fds[0] = sp[0][1], cm.h.fds[1] = sp[1][1], cm.h.fds[2] = sp[2][1];
		struct msghdr m = {0};
		m.iov = &iov, m.iovlen = 1, m.control = &cm, m.controllen = sizeof cm.space;
		long w = sys_sendmsg(c, &m, MSG_NOSIGNAL);
		if (w > 0 && (size_t)w < o)
			w = write_all(c, buf + w, o - (size_t)w, 1) < 0 ? -1 : (long)o;
		if (w != (long)o) {
			err3("ydkd に頼めません", "", "");
			return 126;
		}
		for (int i = 0; i < 3; i++)
			lx_close(sp[i][1]);
	}
	struct ix_reply rep;
	size_t got = 0;
	while (got < sizeof rep) {
		long r = lx_read(c, (char *)&rep + got, sizeof rep - got);
		if (r == -EINTR)
			continue;
		if (r <= 0) {
			err3("ydkd から答えがありません: ", exe, "");
			return 126;
		}
		got += (size_t)r;
	}
	if (rep.err) {
		/* -4095 から -1 は Linux のエラー。ほかは Windows のエラー (0xC0070005 のように上の桁が立つものもある) */
		int lxe = rep.err < 0 && rep.err > -4096;
		unsigned we = (unsigned)rep.err;
		const char *why = !lxe ? win_error(rep.err) : rep.err == -7 ? "引数が長すぎます" : 0;
		lx_puts(2, "interop: ");
		lx_puts(2, exe);
		lx_puts(2, ": ");
		if (why) {
			lx_puts(2, why);
			lx_puts(2, " (");
		} else {
			lx_puts(2, "動かせません (");
		}
		lx_puts(2, lxe ? "エラー " : "Windows のエラー ");
		lx_puts(2, lxe ? num((unsigned long)-rep.err) : we >= 0x10000 ? hex(we) : num(we));
		lx_puts(2, ")\n");
		lx_flush();
		return rep.err == 2 || rep.err == 3 ? 127 : 126;
	}
	if (pty)
		tty_raw();

	int in = sp[0][0], out = sp[1][0], er = sp[2][0];
	sys_fcntl(in, F_SETFL, sys_fcntl(in, F_GETFL, 0) | O_NONBLOCK);
	int in_open = 1; /* 標準入力を読んで送る */
	static char obuf[65536];
	struct ix_msg msg;
	size_t mgot = 0;
	for (;;) {
		struct pollfd pf[5];
		int n = 0, ps = -1, pc, po = -1, pe = -1, pi = -1;
		if (sfd >= 0)
			pf[ps = n++] = (struct pollfd){sfd, POLLIN, 0};
		pf[pc = n++] = (struct pollfd){c, POLLIN, 0};
		if (out >= 0)
			pf[po = n++] = (struct pollfd){out, POLLIN, 0};
		if (er >= 0)
			pf[pe = n++] = (struct pollfd){er, POLLIN, 0};
		/* 端末の標準入力は、バックグラウンドにいる間は読まない (読むと SIGTTIN で止まり、出力も中継できなくなる。
		 * notepad.exe & など)。前面に戻ったかは 0.3 秒ごとに見る */
		int bg = in_open && !ipend && in_tty && !foreground();
		if (in_open && !bg)
			pf[pi = n++] = ipend ? (struct pollfd){in, POLLOUT, 0} : (struct pollfd){0, POLLIN, 0};
		struct {
			long sec, nsec;
		} ts = {0, 300 * 1000 * 1000};
		long pr = sys_ppoll_t(pf, (unsigned)n, bg ? &ts : 0);
		if (pr == -EINTR)
			continue;
		if (pr < 0)
			break;
		if (ps >= 0 && pf[ps].revents) {
			unsigned char si[128];
			if (lx_read(sfd, si, sizeof si) == sizeof si) {
				unsigned sig = *(unsigned *)si;
				struct ix_msg m = {0, 0, 0};
				if (sig == SIGWINCH) {
					if (pty && lx_ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.col && ws.row)
						m = (struct ix_msg){IX_RESIZE, ws.col, ws.row};
				} else {
					m = (struct ix_msg){IX_SIGNAL, sig, 0};
				}
				if (m.type)
					write_all(c, &m, sizeof m, 1);
			}
		}
		if (po >= 0 && pf[po].revents) {
			long r = lx_read(out, obuf, sizeof obuf);
			if (r > 0)
				write_all(1, obuf, (size_t)r, 0);
			else if (r != -EINTR && r != -EAGAIN)
				lx_close(out), out = -1;
		}
		if (pe >= 0 && pf[pe].revents) {
			long r = lx_read(er, obuf, sizeof obuf);
			if (r > 0)
				write_all(2, obuf, (size_t)r, 0);
			else if (r != -EINTR && r != -EAGAIN)
				lx_close(er), er = -1;
		}
		if (pi >= 0 && pf[pi].revents) {
			if (ipend) {
				struct iovec iov = {ibuf + ioff, ipend};
				struct msghdr m = {0};
				m.iov = &iov, m.iovlen = 1;
				long w = sys_sendmsg(in, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
				if (w > 0)
					ioff += (size_t)w, ipend -= (size_t)w;
				else if (w != -EAGAIN && w != -EINTR)
					in_open = 0; /* ydkd が閉じた (Windows のプロセスが標準入力を閉じた) */
			} else {
				long r = lx_read(0, ibuf, sizeof ibuf);
				if (r > 0) {
					ioff = 0, ipend = (size_t)r;
				} else if (r != -EINTR && r != -EAGAIN) {
					/* 標準入力の終わり (か読めない): Windows のプロセスの標準入力を閉じる */
					sys_shutdown(in, 1 /* SHUT_WR */);
					in_open = 0;
				}
			}
		}
		if (pf[pc].revents) {
			long r = lx_read(c, (char *)&msg + mgot, sizeof msg - mgot);
			if (r == -EINTR)
				continue;
			if (r <= 0) {
				tty_restore();
				err3("ydkd との接続が切れました: ", exe, "");
				return 255;
			}
			mgot += (size_t)r;
			if (mgot < sizeof msg)
				continue;
			mgot = 0;
			if (msg.type != IX_EXIT)
				continue;
			/* ydkd は Windows のプロセスが書いた分を全部送ってから IX_EXIT を送る。こちらに届いている残りを出す */
			for (int k = 0; k < 2; k++) {
				int fd = k ? er : out;
				while (fd >= 0) {
					long r2 = recv_dontwait(fd, obuf, sizeof obuf);
					if (r2 == -EINTR)
						continue;
					if (r2 <= 0)
						break;
					write_all(k ? 2 : 1, obuf, (size_t)r2, 0);
				}
			}
			tty_restore();
			lx_flush();
			if (msg.b) {
				/* シグナルで終わらせた: 同じシグナルで終わる (親のシェルが止めたと分かるように) */
				lx_sys(62 /* kill */, lx_sys(39 /* getpid */, 0, 0, 0, 0), msg.b, 0, 0);
				sys_sigprocmask(2 /* SIG_SETMASK */, &oldmask, 0);
			}
			return (int)(msg.a & 0xff);
		}
	}
	tty_restore();
	return 255;
}
