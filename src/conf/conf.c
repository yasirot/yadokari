/* INI の形の設定 (conf.h)。ydk.exe と ydkd が使う */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "conf.h"

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

/* 1行を [b, e) で返し、*pos を次の行へ進める */
static int next_line(const char **pos, const char **b, const char **e)
{
	const char *p = *pos;
	if (!p || !*p)
		return 0;
	const char *nl = strchr(p, '\n');
	const char *end = nl ? nl : p + strlen(p);
	*pos = nl ? nl + 1 : end;
	while (p < end && is_space(*p))
		p++;
	while (end > p && is_space(end[-1]))
		end--;
	*b = p, *e = end;
	return 1;
}

static int same(const char *b, const char *e, const char *s)
{
	size_t len = strlen(s);
	return (size_t)(e - b) == len && !_strnicmp(b, s, len);
}

static void copy(char *out, size_t n, const char *b, const char *e)
{
	size_t len = (size_t)(e - b);
	if (len >= n)
		len = n - 1;
	memcpy(out, b, len);
	out[len] = 0;
}

/* 節の見出しなら名前を [nb, ne) に */
static int section_line(const char *b, const char *e, const char **nb, const char **ne)
{
	if (e - b < 2 || *b != '[' || e[-1] != ']')
		return 0;
	b++, e--;
	while (b < e && is_space(*b))
		b++;
	while (e > b && is_space(e[-1]))
		e--;
	*nb = b, *ne = e;
	return 1;
}

int ini_get(const char *text, const char *sec, const char *key, char *out, size_t n)
{
	const char *pos = text, *b, *e, *nb, *ne;
	int in = !*sec, found = 0; /* 最初の見出しより前は名前の無い節 */
	if (!text || !n)
		return 0;
	if ((unsigned char)pos[0] == 0xef && (unsigned char)pos[1] == 0xbb && (unsigned char)pos[2] == 0xbf)
		pos += 3;
	while (next_line(&pos, &b, &e)) {
		if (b == e || *b == '#' || *b == ';')
			continue;
		if (section_line(b, e, &nb, &ne)) {
			in = same(nb, ne, sec);
			continue;
		}
		const char *eq = memchr(b, '=', e - b);
		if (!in || !eq)
			continue;
		const char *ke = eq, *vb = eq + 1;
		while (ke > b && is_space(ke[-1]))
			ke--;
		if (!same(b, ke, key))
			continue;
		while (vb < e && is_space(*vb))
			vb++;
		const char *ve = e;
		if (ve - vb >= 2 && *vb == '"' && ve[-1] == '"')
			vb++, ve--;
		copy(out, n, vb, ve);
		found = 1;
	}
	return found;
}

int ini_next_section(const char **pos, char *out, size_t n)
{
	const char *b, *e, *nb, *ne;
	while (next_line(pos, &b, &e))
		if (section_line(b, e, &nb, &ne)) {
			copy(out, n, nb, ne);
			return 1;
		}
	return 0;
}

int ini_bool(const char *v, int def)
{
	static const char *const yes[] = {"true", "yes", "on", "1"}, *const no[] = {"false", "no", "off", "0"};
	for (int i = 0; i < 4; i++) {
		if (!_stricmp(v, yes[i]))
			return 1;
		if (!_stricmp(v, no[i]))
			return 0;
	}
	return def;
}

/* --- ホストの ydk.conf ------------------------------------------------------------------- */
static char conf_file[MAX_PATH];
static char *conf_text;
static int loaded;

static void load(void)
{
	if (loaded)
		return;
	loaded = 1;
	const char *e = getenv("YDK_CONFIG"), *home = getenv("USERPROFILE");
	if (e && *e)
		snprintf(conf_file, sizeof conf_file, "%s", e);
	else if (home)
		snprintf(conf_file, sizeof conf_file, "%s\\.ydk.conf", home);
	else
		return;
	FILE *f = fopen(conf_file, "rb");
	if (!f)
		return;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size >= 0 && size < (1 << 20) && (conf_text = malloc(size + 1))) {
		size_t r = fread(conf_text, 1, size, f);
		conf_text[r] = 0;
	}
	fclose(f);
}

const char *ydkconf_file(void)
{
	load();
	return conf_file;
}

const char *ydkconf_text(void)
{
	load();
	return conf_text;
}

int ydkconf_get(const char *sec, const char *key, char *out, size_t n)
{
	load();
	return ini_get(conf_text, sec, key, out, n);
}

int ydkconf_bool(const char *sec, const char *key, int def)
{
	char v[32];
	return ydkconf_get(sec, key, v, sizeof v) ? ini_bool(v, def) : def;
}

/* UTF-8 → ANSI のコードページ。そのコードページに無い文字があれば失敗 ('?' に替えたパスは別のものを指す) */
static int to_acp(const char *u8, char *out, size_t n)
{
	wchar_t w[MAX_PATH * 2];
	if (!MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, MAX_PATH * 2))
		return 0;
	BOOL lossy = FALSE;
	/* ANSI のコードページが UTF-8 のときは置き換えが起きず、lpUsedDefaultChar を渡すと失敗する */
	/* WC_NO_BEST_FIT_CHARS: 似た文字への置き換え (別のパスになる) も置き換えとして数える */
	int utf8 = GetACP() == CP_UTF8;
	if (WideCharToMultiByte(CP_ACP, utf8 ? 0 : WC_NO_BEST_FIT_CHARS, w, -1, out, (int)n, NULL, utf8 ? NULL : &lossy) <= 0)
		return 0;
	return !lossy;
}

int ydkconf_path(const char *sec, const char *key, char *out, size_t n, int mount)
{
	char v[MAX_PATH + 256], a[MAX_PATH + 256], full[MAX_PATH], mnt[256] = "";
	if (!ydkconf_get(sec, key, v, sizeof v) || !*v || !to_acp(v, a, sizeof a))
		return 0;
	if (mount) {
		/* boot_add_disk と同じく、末尾の ":ro" を外してから、ドライブ文字の ':' の後の、最後の ":/" で分ける */
		size_t al = strlen(a);
		int ro = al > 5 && !strcmp(a + al - 3, ":ro");
		if (ro)
			a[al - 3] = 0;
		char *sep = strrchr(a, ':');
		if (sep && sep - a >= 2 && sep[1] == '/') {
			snprintf(mnt, sizeof mnt, "%s", sep);
			*sep = 0;
		}
		if (ro)
			strncat(mnt, ":ro", sizeof mnt - strlen(mnt) - 1);
	}
	/* 相対パスは ydk.conf のフォルダから */
	int abs = (a[0] && a[1] == ':') || a[0] == '\\' || a[0] == '/';
	if (!abs) {
		char dir[MAX_PATH];
		snprintf(dir, sizeof dir, "%s", conf_file);
		char *s = strrchr(dir, '\\'), *s2 = strrchr(dir, '/');
		if (s2 > s)
			s = s2;
		if (s)
			*s = 0;
		else
			strcpy(dir, ".");
		char tmp[sizeof a];
		if (snprintf(tmp, sizeof tmp, "%s\\%s", dir, a) >= (int)sizeof tmp)
			return 0;
		memcpy(a, tmp, sizeof a);
	}
	if (!GetFullPathNameA(a, sizeof full, full, NULL))
		return 0;
	return snprintf(out, n, "%s%s", full, mnt) < (int)n;
}

int ydkconf_has_section(const char *sec)
{
	load();
	const char *pos = conf_text;
	char name[256];
	while (pos && ini_next_section(&pos, name, sizeof name))
		if (!_stricmp(name, sec))
			return 1;
	return 0;
}

/* 書いた後で読み直す */
static void reload(void)
{
	free(conf_text);
	conf_text = NULL;
	loaded = 0;
	load();
}

/* ファイルを tmp に書いてから置き換える (途中で失敗しても元のファイルは残る) */
static int replace_file(const char *text, size_t len)
{
	char tmp[MAX_PATH + 8];
	snprintf(tmp, sizeof tmp, "%s.new", conf_file);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return -1;
	int ok = fwrite(text, 1, len, f) == len;
	ok = fclose(f) == 0 && ok;
	if (!ok || !MoveFileExA(tmp, conf_file, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileA(tmp);
		return -1;
	}
	reload();
	return 0;
}

int ydkconf_add_section(const char *sec, const char *body)
{
	load();
	if (!conf_file[0] || ydkconf_has_section(sec))
		return -1;
	size_t old = conf_text ? strlen(conf_text) : 0;
	size_t n = old + strlen(sec) + strlen(body) + 8;
	char *t = malloc(n);
	if (!t)
		return -1;
	int len = snprintf(t, n, "%s%s%s[%s]\n%s", conf_text ? conf_text : "",
			   old && conf_text[old - 1] != '\n' ? "\n" : "", old ? "\n" : "", sec, body);
	int r = replace_file(t, (size_t)len);
	free(t);
	return r;
}

int ydkconf_remove_section(const char *sec)
{
	load();
	if (!conf_text || !ydkconf_has_section(sec))
		return -1;
	/* 見出しから次の見出しの前までを除く。ほかの行 (注釈も) はそのまま */
	char *t = malloc(strlen(conf_text) + 1);
	if (!t)
		return -1;
	size_t len = 0;
	int skip = 0;
	for (const char *p = conf_text; *p;) {
		const char *nl = strchr(p, '\n'), *end = nl ? nl + 1 : p + strlen(p), *b, *e, *nb, *ne, *q = p;
		next_line(&q, &b, &e);
		if (section_line(b, e, &nb, &ne))
			skip = same(nb, ne, sec);
		if (!skip) {
			memcpy(t + len, p, (size_t)(end - p));
			len += (size_t)(end - p);
		}
		p = end;
	}
	int r = replace_file(t, len);
	free(t);
	return r;
}

const char *ydkconf_default_name(void)
{
	static char name[128];
	if (!name[0] && (!ydkconf_get("ydk", "default", name, sizeof name) || !name[0]))
		strcpy(name, "default");
	return name;
}
