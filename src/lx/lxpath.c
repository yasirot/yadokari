/*
 * Linux のパスと Windows のパスの変換 (lxpath.h)。
 */
#include "lxpath.h"

#define MAXC 512 /* パスの部分の数 */

/* --- 名前の文字 (src/boot/hostfs.c の escaped と同じ集合) ---------------------------------- */
static int escaped(unsigned c)
{
	return (c >= 1 && c < 32) || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
	       c == '>' || c == '|';
}

struct sb {
	char *p;
	size_t n, o;
	int over;
};

static void put(struct sb *b, char c)
{
	if (b->o + 1 >= b->n) {
		b->over = 1;
		return;
	}
	b->p[b->o++] = c;
	b->p[b->o] = 0;
}

static void puts_(struct sb *b, const char *s)
{
	while (*s)
		put(b, *s++);
}

/* Linux の名前を Windows の名前にして足す (使えない文字は U+F000 + 文字の UTF-8) */
static void put_win_name(struct sb *b, const char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c < 0x80 && escaped(c)) {
			put(b, (char)0xef);
			put(b, (char)(0x80 | (c >> 6)));
			put(b, (char)(0x80 | (c & 0x3f)));
		} else
			put(b, (char)c);
	}
}

/* Windows の名前を Linux の名前にする (U+F000 + 使えない文字を戻す)。その場で書き換える */
static void unescape_name(char *s)
{
	char *o = s;
	for (unsigned char *p = (unsigned char *)s; *p;) {
		if (p[0] == 0xef && (p[1] == 0x80 || p[1] == 0x81) && (p[2] & 0xc0) == 0x80) {
			unsigned c = ((p[1] & 0x3fu) << 6) | (p[2] & 0x3fu);
			if (c < 0x80 && escaped(c)) {
				*o++ = (char)c;
				p += 3;
				continue;
			}
		}
		*o++ = (char)*p++;
	}
	*o = 0;
}

static int lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int eq_nocase(const char *a, const char *b)
{
	while (*a && lower((unsigned char)*a) == lower((unsigned char)*b))
		a++, b++;
	return *a == *b;
}

/* --- パスを部分に分ける ------------------------------------------------------------------ */
struct comps {
	char buf[LXPATH_MAX];
	char *c[MAXC];
	int n;
};

/*
 * s を部分に分ける。区切りは '/' (win なら '\\' も)。"." は捨て、".." は 1 つ戻す (絶対パスの / より上には出ない。
 * 相対パスで戻せなければ ".." を残す)。win なら各部分の U+F000 の文字を戻す。部分が多すぎるか長すぎれば負
 */
static int split(const char *s, int abs, int win, struct comps *c)
{
	size_t len = strlen(s);
	if (len >= sizeof c->buf)
		return LXPATH_TOOLONG;
	memcpy(c->buf, s, len + 1);
	c->n = 0;
	char *p = c->buf;
	while (*p) {
		while (*p == '/' || (win && *p == '\\'))
			*p++ = 0;
		if (!*p)
			break;
		char *start = p;
		while (*p && *p != '/' && !(win && *p == '\\'))
			p++;
		if (*p)
			*p++ = 0;
		if (win)
			unescape_name(start);
		if (!strcmp(start, "."))
			continue;
		if (!strcmp(start, "..")) {
			if (c->n && strcmp(c->c[c->n - 1], ".."))
				c->n--;
			else if (!abs)
				c->c[c->n++] = start;
			continue;
		}
		if (c->n >= MAXC)
			return LXPATH_TOOLONG;
		c->c[c->n++] = start;
	}
	return 0;
}

/* --- マウントの表 (/proc/self/mountinfo) -------------------------------------------------- */
struct mnt {
	char *mp, *root, *src;
	int hostfs, rw;
};
static struct mnt mt[512];
static int nmt = -1;
static char mbuf[256 * 1024];

/* mountinfo の \ooo を戻す */
static void unoct(char *s)
{
	char *o = s;
	for (char *p = s; *p;) {
		if (p[0] == '\\' && p[1] >= '0' && p[1] <= '3' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
			*o++ = (char)(((p[1] - '0') << 6) | ((p[2] - '0') << 3) | (p[3] - '0'));
			p += 4;
		} else
			*o++ = *p++;
	}
	*o = 0;
}

static void load_mounts(void)
{
	if (nmt >= 0)
		return;
	nmt = 0;
	if (lx_read_file("/proc/self/mountinfo", mbuf, sizeof mbuf) <= 0)
		return;
	for (char *line = mbuf; *line && nmt < (int)(sizeof mt / sizeof mt[0]);) {
		char *end = strchr(line, '\n');
		if (end)
			*end = 0;
		char *f[16];
		int nf = 0;
		for (char *p = line; *p && nf < 16;) {
			while (*p == ' ')
				*p++ = 0;
			if (!*p)
				break;
			f[nf++] = p;
			while (*p && *p != ' ')
				p++;
		}
		/* id parent maj:min root mountpoint options [optional...] - fstype source superopts */
		int dash = -1;
		for (int i = 6; i < nf; i++)
			if (!strcmp(f[i], "-")) {
				dash = i;
				break;
			}
		if (nf >= 6 && dash > 0 && dash + 2 < nf) {
			struct mnt *m = &mt[nmt++];
			unoct(f[3]);
			unoct(f[4]);
			unoct(f[dash + 2]);
			m->root = f[3];
			m->mp = f[4];
			m->src = f[dash + 2];
			m->hostfs = !strcmp(f[dash + 1], "hostfs");
			m->rw = !strncmp(f[5], "rw", 2) && (f[5][2] == 0 || f[5][2] == ',');
		}
		if (!end)
			break;
		line = end + 1;
	}
}

/* --- Linux から Windows へ ---------------------------------------------------------------- */
static int path_exists(const char *p)
{
	int fd = lx_openat(LX_AT_FDCWD, p, LX_O_PATH | LX_O_CLOEXEC);
	if (fd < 0)
		return 0;
	lx_close(fd);
	return 1;
}

/* リンクをたどった絶対パス (/proc/self/fd の名前から) */
static int real_path(const char *p, char *out, size_t n)
{
	int fd = lx_openat(LX_AT_FDCWD, p, LX_O_PATH | LX_O_CLOEXEC);
	if (fd < 0)
		return fd;
	char link[32] = "/proc/self/fd/";
	char num[12];
	int k = 0;
	for (int v = fd; k == 0 || v; v /= 10)
		num[k++] = (char)('0' + v % 10);
	int o = 14;
	while (k)
		link[o++] = num[--k];
	link[o] = 0;
	ssize_t r = lx_readlink(link, out, n - 1);
	lx_close(fd);
	if (r <= 0 || out[0] != '/')
		return LXPATH_NOTWIN;
	out[r] = 0;
	return 0;
}

/* 部分に分けた絶対パスを、いちばん長く一致するマウントで Windows のパスにする */
static int map_to_win(struct comps *c, int sep, struct sb *b)
{
	load_mounts();
	struct mnt *best = 0;
	int bestn = -1;
	static struct comps mc;
	for (int i = 0; i < nmt; i++) {
		if (split(mt[i].mp, 1, 0, &mc) < 0 || mc.n > c->n)
			continue;
		int j;
		for (j = 0; j < mc.n && !strcmp(mc.c[j], c->c[j]); j++)
			;
		/* 同じ長さなら後のもの (上に重ねたマウント) */
		if (j == mc.n && mc.n >= bestn) {
			best = &mt[i];
			bestn = mc.n;
		}
	}
	if (!best || !best->hostfs)
		return LXPATH_NOTWIN;
	const char *s = best->src;
	if (!(((s[0] | 0x20) >= 'a' && (s[0] | 0x20) <= 'z') && s[1] == ':'))
		return LXPATH_NOTWIN;
	put(b, (char)(s[0] & ~0x20));
	put(b, ':');
	/* ソースの残り ("/" か "/dir/root"。ydkd が書いた Windows の名前) */
	for (s += 2; *s; s++)
		if (*s == '/' || *s == '\\') {
			if (b->o && b->p[b->o - 1] != sep && s[1])
				put(b, (char)sep);
		} else
			put(b, *s);
	static struct comps rc;
	if (split(best->root, 1, 0, &rc) < 0)
		return LXPATH_TOOLONG;
	for (int i = 0; i < rc.n; i++) {
		put(b, (char)sep);
		put_win_name(b, rc.c[i]);
	}
	for (int i = bestn; i < c->n; i++) {
		put(b, (char)sep);
		put_win_name(b, c->c[i]);
	}
	if (b->o == 2) /* "C:" だけなら "C:\" */
		put(b, (char)sep);
	return b->over ? LXPATH_TOOLONG : 0;
}

static int cwd_join(const char *rel, char *out, size_t n)
{
	long r = lx_getcwd(out, n);
	if (r < 0)
		return LXPATH_NOTWIN;
	size_t l = strlen(out), k = strlen(rel);
	if (l + 1 + k >= n)
		return LXPATH_TOOLONG;
	out[l] = '/';
	memcpy(out + l + 1, rel, k + 1);
	return 0;
}

int lxpath_to_win(const char *lin, int sep, int absolute, char *out, size_t n)
{
	struct sb b = {out, n, 0, 0};
	out[0] = 0;
	size_t len = strlen(lin);
	if (!len) {
		puts_(&b, ".");
		return b.over ? LXPATH_TOOLONG : 0;
	}
	int trailing = len > 1 && lin[len - 1] == '/';
	static char abuf[LXPATH_MAX];
	static struct comps c;
	int r;
	if (lin[0] != '/') {
		if ((r = split(lin, 0, 0, &c)) < 0)
			return r;
		/* 無い相対パスは相対のまま (wslpath と同じ) */
		if (!absolute && !path_exists(lin) && !(c.n && !strcmp(c.c[0], ".."))) {
			if (!c.n)
				put(&b, '.');
			for (int i = 0; i < c.n; i++) {
				if (i)
					put(&b, (char)sep);
				put_win_name(&b, c.c[i]);
			}
			if (trailing && c.n)
				put(&b, (char)sep);
			return b.over ? LXPATH_TOOLONG : 0;
		}
		if ((r = cwd_join(lin, abuf, sizeof abuf)) < 0)
			return r;
		lin = abuf;
	}
	if ((r = split(lin, 1, 0, &c)) < 0)
		return r;
	r = map_to_win(&c, sep, &b);
	if (r == LXPATH_NOTWIN) {
		/* hostfs の外 (/home/x/c から /mnt/c へのリンクなど): あればリンクをたどってもう一度 */
		static char rp[LXPATH_MAX];
		b.o = 0, b.over = 0, out[0] = 0;
		if (real_path(lin, rp, sizeof rp) < 0 || (r = split(rp, 1, 0, &c)) < 0)
			return LXPATH_NOTWIN;
		r = map_to_win(&c, sep, &b);
	}
	if (r < 0)
		return r;
	if (trailing && b.o && out[b.o - 1] != sep)
		put(&b, (char)sep);
	return b.over ? LXPATH_TOOLONG : 0;
}

/* --- Windows から Linux へ ---------------------------------------------------------------- */
int lxpath_to_lin(const char *win, int absolute, char *out, size_t n)
{
	struct sb b = {out, n, 0, 0};
	out[0] = 0;
	const char *p = win;
	/* \\?\C:\x と //?/C:/x */
	if ((p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/') && p[2] == '?' && (p[3] == '\\' || p[3] == '/'))
		p += 4;
	/* UNC (\\server\share) は見えない */
	if ((p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/'))
		return LXPATH_NOTWIN;
	size_t len = strlen(p);
	int trailing = len > 1 && (p[len - 1] == '\\' || p[len - 1] == '/');
	static struct comps c;
	int r;
	int drive = ((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':';
	if (drive && !p[2]) {
		/* "C:" だけ (ドライブごとの今のフォルダー) は、wslpath と同じくそのまま */
		puts_(&b, p);
		return b.over ? LXPATH_TOOLONG : 0;
	}
	if (drive && p[2] != '\\' && p[2] != '/')
		return LXPATH_NOTWIN; /* "C:x" (ドライブの今のフォルダーからの相対) */
	if (!drive) {
		if (p[0] == '\\' || p[0] == '/')
			return LXPATH_NOTWIN; /* "\x" (今のドライブの根から) */
		if ((r = split(p, 0, 1, &c)) < 0)
			return r;
		if (!absolute && !(c.n && !strcmp(c.c[0], ".."))) {
			if (!c.n)
				put(&b, '.');
			for (int i = 0; i < c.n; i++) {
				if (i)
					put(&b, '/');
				puts_(&b, c.c[i]);
			}
			if (trailing && c.n)
				put(&b, '/');
			return b.over ? LXPATH_TOOLONG : 0;
		}
		/* 今のフォルダー (Linux) からの絶対パスにする */
		static char cwd[LXPATH_MAX];
		if (lx_getcwd(cwd, sizeof cwd) < 0)
			return LXPATH_NOTWIN;
		static struct comps cc;
		if ((r = split(cwd, 1, 0, &cc)) < 0)
			return r;
		for (int i = 0; i < c.n; i++) {
			if (!strcmp(c.c[i], "..")) {
				if (cc.n)
					cc.n--;
			} else if (cc.n < MAXC)
				cc.c[cc.n++] = c.c[i];
		}
		if (!cc.n)
			put(&b, '/');
		for (int i = 0; i < cc.n; i++) {
			put(&b, '/');
			puts_(&b, cc.c[i]);
		}
		if (trailing && cc.n)
			put(&b, '/');
		return b.over ? LXPATH_TOOLONG : 0;
	}
	if ((r = split(p + 3, 1, 1, &c)) < 0)
		return r;
	/* 当てはまるマウント: ソースのドライブとフォルダー、root の欄の順に前から一致するもの */
	load_mounts();
	struct mnt *best = 0;
	int bestn = -1, bestrw = -1;
	static struct comps sc, rc;
	for (int i = 0; i < nmt; i++) {
		struct mnt *m = &mt[i];
		const char *s = m->src;
		if (!m->hostfs || lower((unsigned char)s[0]) != lower((unsigned char)p[0]) || s[1] != ':')
			continue;
		if (split(s + 2, 1, 1, &sc) < 0 || split(m->root, 1, 0, &rc) < 0 || sc.n + rc.n > c.n)
			continue;
		int k = 0, ok = 1;
		for (int j = 0; ok && j < sc.n; j++, k++)
			ok = eq_nocase(sc.c[j], c.c[k]);
		for (int j = 0; ok && j < rc.n; j++, k++)
			ok = eq_nocase(rc.c[j], c.c[k]);
		if (!ok)
			continue;
		/* 書けるものを先に、次に長く一致するもの、同じなら前のもの (ドライブの /mnt/c が先に並ぶ) */
		if (m->rw > bestrw || (m->rw == bestrw && k > bestn)) {
			best = m;
			bestn = k;
			bestrw = m->rw;
		}
	}
	if (!best)
		return LXPATH_NOTWIN;
	if (strcmp(best->mp, "/"))
		puts_(&b, best->mp);
	for (int i = bestn; i < c.n; i++) {
		put(&b, '/');
		puts_(&b, c.c[i]);
	}
	if (!b.o)
		put(&b, '/');
	if (trailing && out[b.o - 1] != '/')
		put(&b, '/');
	return b.over ? LXPATH_TOOLONG : 0;
}
