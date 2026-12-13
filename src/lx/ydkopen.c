/*
 * ydkopen: URL とファイルを Windows の既定のアプリで開く (WSL の wslview に当たるもの)。/usr/bin/xdg-open が無ければ、
 * ydkd がそこからもこれにリンクする (src/boot/boot.c の boot_lxtools)。
 *   ydkopen https://example.com/
 *   ydkopen ./memo.pdf
 *   ydkopen 'C:\Users'
 * 開くのは ydkd (src/ydkd/open.c)。ファイルと、http、https、mailto 以外の URL は ydk.conf の interop = true のときだけ
 * (ShellExecute にファイルを渡すと .exe なども動くため)。
 * 終了コードは xdg-open と同じ: 0 開いた、1 使い方の誤り、2 ファイルが無い、3 ydkd が受け付けていない、4 開けなかった
 */
#include "lxpath.h"
#include "../open.h"

#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_CLOEXEC 02000000
#define MSG_NOSIGNAL 0x4000
#define EINTR 4
#define EPERM 1

static void usage(void)
{
	lx_puts(2, "使い方: ydkopen <URL かファイル>\n"
		   "URL とファイルを Windows の既定のアプリで開きます (WSL の wslview に当たるもの)\n"
		   "ファイルと、http、https、mailto 以外の URL は、ydk.conf の interop = true のときだけ開けます\n");
}

static void fail(const char *a, const char *why)
{
	lx_puts(2, "ydkopen: ");
	lx_puts(2, a);
	lx_puts(2, ": ");
	lx_puts(2, why);
	lx_puts(2, "\n");
}

/* "scheme:" の scheme の長さ (無ければ 0)。英字で始まり、英数字と + - . が続く */
static size_t scheme_len(const char *s)
{
	if (!((*s | 0x20) >= 'a' && (*s | 0x20) <= 'z'))
		return 0;
	size_t i = 1;
	while (((s[i] | 0x20) >= 'a' && (s[i] | 0x20) <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '+' || s[i] == '-' ||
	       s[i] == '.')
		i++;
	return s[i] == ':' ? i : 0;
}

static int hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
}

/* file:///path (file://localhost/path) をパスにする (%XX を戻す)。できなければ -1 */
static int file_url(const char *u, char *out, size_t n)
{
	const char *p = u + 5;
	if (strncmp(p, "//", 2))
		return -1;
	p += 2;
	if (!strncmp(p, "localhost/", 10))
		p += 9;
	if (*p != '/')
		return -1;
	size_t o = 0;
	for (; *p; p++) {
		char c = *p;
		if (c == '#' || c == '?')
			break;
		if (c == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
			c = (char)(hexval(p[1]) * 16 + hexval(p[2]));
			p += 2;
		}
		if (!c || o + 1 >= n)
			return -1;
		out[o++] = c;
	}
	out[o] = 0;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
		usage();
		return argc == 2 ? 0 : 1;
	}
	const char *a = argv[1];
	static char buf[sizeof(struct open_req) + OPEN_MAX + 1];
	static char path[LXPATH_MAX];
	struct open_req *rq = (struct open_req *)buf;
	char *s = buf + sizeof *rq;
	size_t sl = scheme_len(a);
	unsigned kind;
	if (!*a) {
		usage();
		return 1;
	}
	if (sl >= 2 && !(sl == 4 && !strncmp(a, "file", 4))) {
		/* URL (scheme が 1 文字のものは C:\... のようなドライブ) */
		if (strlen(a) > OPEN_MAX) {
			fail(a, "長すぎます");
			return 1;
		}
		kind = OPEN_URL;
		memcpy(s, a, strlen(a) + 1);
	} else {
		const char *lin = a;
		if (sl == 4) {
			if (file_url(a, path, sizeof path) < 0) {
				fail(a, "file: の URL を読めません (file:///パス の形だけ)");
				return 1;
			}
			lin = path;
		}
		kind = OPEN_FILE;
		if (sl == 1 && (a[2] == '\\' || a[2] == '/')) {
			/* Windows のパス: そのまま (ydkd が形を確かめる) */
			if (strlen(a) > OPEN_MAX) {
				fail(a, "長すぎます");
				return 1;
			}
			memcpy(s, a, strlen(a) + 1);
			for (char *p = s; *p; p++)
				if (*p == '/')
					*p = '\\';
		} else {
			int fd = lx_openat(LX_AT_FDCWD, lin, LX_O_PATH | LX_O_CLOEXEC);
			if (fd < 0) {
				fail(a, "ありません");
				return 2;
			}
			lx_close(fd);
			int r = lxpath_to_win(lin, '\\', 1, s, OPEN_MAX + 1);
			if (r < 0) {
				fail(a, r == LXPATH_TOOLONG ? "長すぎます"
							    : "Windows から見えない場所です (/mnt/c などの下に置いてください)");
				return 4;
			}
		}
	}
	size_t len = sizeof *rq + strlen(s) + 1;
	rq->magic = OPEN_MAGIC;
	rq->len = (unsigned)len;
	rq->kind = kind;
	rq->pad = 0;

	int c = (int)lx_sys(41 /* socket */, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, 0);
	struct {
		unsigned short family;
		char path[108];
	} sa = {AF_UNIX, OPEN_SOCK};
	if (c < 0 || lx_sys(42 /* connect */, c, (long)&sa, sizeof sa, 0) < 0) {
		fail(a, "ydkd が受け付けていません (ydk.conf の open = false か、ydkd が古い)");
		return 3;
	}
	for (size_t o = 0; o < len;) {
		long w = lx_sys6(44 /* sendto */, c, (long)(buf + o), (long)(len - o), MSG_NOSIGNAL, 0, 0);
		if (w == -EINTR)
			continue;
		if (w <= 0) {
			fail(a, "ydkd に頼めません");
			return 4;
		}
		o += (size_t)w;
	}
	int err = 0;
	size_t got = 0;
	while (got < sizeof err) {
		long r = lx_read(c, (char *)&err + got, sizeof err - got);
		if (r == -EINTR)
			continue;
		if (r <= 0) {
			fail(a, "ydkd から答えがありません");
			return 4;
		}
		got += (size_t)r;
	}
	lx_close(c);
	if (!err)
		return 0;
	if (err == -EPERM) {
		fail(a, kind == OPEN_FILE ? "ファイルを開くには ydk.conf の interop = true が要ります (切っているときは http、https、mailto の URL だけ)"
					  : "この種類の URL を開くには ydk.conf の interop = true が要ります (切っているときは http、https、mailto だけ)");
		return 4;
	}
	static char num[24];
	char *p = num + sizeof num - 1;
	unsigned long v = err < 0 && err > -4096 ? (unsigned long)-err : (unsigned)err;
	*p = 0;
	do
		*--p = (char)('0' + v % 10);
	while (v /= 10);
	lx_puts(2, "ydkopen: ");
	lx_puts(2, a);
	lx_puts(2, err < 0 && err > -4096 ? ": 開けません (エラー " : ": 開けません (Windows のエラー ");
	lx_puts(2, p);
	lx_puts(2, ")\n");
	return 4;
}
