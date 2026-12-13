/*
 * ydkopen: Linux から URL とファイルを Windows の既定のアプリで開く (WSL の wslview に当たるもの。既定で入れ、ydk.conf の
 * open = false で切る)。
 *
 * - Linux 側の道具 (src/lx/ydkopen.c。xdg-open の名前でも置く) は OPEN_SOCK につなぎ、struct open_req と文字列を送る
 *   (形は src/open.h)。開くのは ydkd (分けたときは broker。閉じ込めたカーネル側は開けない) が ShellExecuteExW で
 * - 決まり (docs/security.md の「interop と hostfs」):ShellExecute にファイルを渡すと .exe、.bat、.lnk も動く。URL も、
 *   ms-settings: などの scheme は Windows のアプリを動かす。そこで、ファイルと、http、https、mailto 以外の URL は interop
 *   を入れたときだけ開く (interop は .exe をそのまま動かせるので、それより広くならない)。分けたときは broker が自分の
 *   読んだ ydk.conf で決める (カーネル側の言うことは信じない)
 * - URL は、決まった文字 (RFC 3986 の unreserved と reserved と %) のほかを %XX にする。ブラウザは既定の
 *   "browser.exe" "%1" の形のコマンド行で動くので、" や空白を残すとブラウザの引数を足せてしまう
 */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../open.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define LX_EPERM 1
#define LX_EINVAL 22
#define LX_ENOMEM 12

static int open_on = 1;

void open_set(int on)
{
	open_on = on;
}

int open_enabled(void)
{
	return open_on;
}

/* "scheme:" の scheme の長さ (無ければ 0) */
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

static int url_char_ok(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("-._~:/?#[]@!$&'()*+,;=%", c));
}

static wchar_t *wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	wchar_t *w = n > 0 ? malloc(n * sizeof *w) : NULL;
	if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
		free(w);
		w = NULL;
	}
	return w;
}

/*
 * 開く (ydkd か broker)。s は信用しない (分けたときはカーネル側から来る): n バイトの中で NUL で終わること。0 か、
 * Linux のエラー (負)、Windows のエラー (正)
 */
int open_do(unsigned kind, const char *s, size_t n)
{
	const char *z = memchr(s, 0, n);
	if (!z || z == s || (size_t)(z - s) > OPEN_MAX)
		return -LX_EINVAL;
	size_t len = (size_t)(z - s);
	wchar_t *w = NULL;
	if (kind == OPEN_URL) {
		size_t sl = scheme_len(s);
		if (sl < 2 || (sl == 4 && !_strnicmp(s, "file", 4)))
			return -LX_EINVAL;
		int web = (sl == 4 && !_strnicmp(s, "http", 4)) || (sl == 5 && !_strnicmp(s, "https", 5)) ||
			  (sl == 6 && !_strnicmp(s, "mailto", 6));
		if (!web && !interop_enabled())
			return -LX_EPERM;
		char *e = malloc(len * 3 + 1), *o = e;
		if (!e)
			return -LX_ENOMEM;
		for (const unsigned char *p = (const unsigned char *)s; *p; p++)
			if (url_char_ok(*p))
				*o++ = (char)*p;
			else
				o += sprintf(o, "%%%02X", *p);
		*o = 0;
		w = wide(e);
		free(e);
	} else if (kind == OPEN_FILE) {
		if (!interop_enabled())
			return -LX_EPERM;
		/* X:\ で始まるもの (lxpath.c が作る形) だけ。UNC (\\server\...) は開かない */
		if (!((s[0] | 0x20) >= 'a' && (s[0] | 0x20) <= 'z') || s[1] != ':' || s[2] != '\\')
			return -LX_EINVAL;
		w = wide(s);
	} else {
		return -LX_EINVAL;
	}
	if (!w)
		return 1113; /* ERROR_NO_UNICODE_TRANSLATION */
	HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	SHELLEXECUTEINFOW si;
	memset(&si, 0, sizeof si);
	si.cbSize = sizeof si;
	si.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	si.lpFile = w; /* 動詞は既定のもの (lpVerb = NULL) */
	si.nShow = SW_SHOWNORMAL;
	int err = ShellExecuteExW(&si) ? 0 : (int)GetLastError();
	if (SUCCEEDED(hr))
		CoUninitialize();
	if (err)
		lkr_log("ydkopen: %s を開けません (Windows のエラー %d)", kind == OPEN_URL ? "URL" : "ファイル", err);
	else if (lkr_verbose)
		lkr_log("ydkopen: %ls を開きました", w);
	free(w);
	return err;
}

/* 分けたときの broker: カーネル側の頼み (BK_OPEN。a[0] 種類、data は文字列)。開くかは broker が決める */
void open_on_broker(struct bk_slot *c)
{
	unsigned len = c->len;
	c->len = 0;
	c->r = c->op == BK_OPEN && open_on ? open_do((unsigned)c->a[0], (const char *)c->data, len) : -LX_EPERM;
}

/* --- LKL の側 (カーネル側) ------------------------------------------------------------- */
static DWORD WINAPI req_thread(void *arg)
{
	long long c = (long long)(intptr_t)arg;
	static const size_t cap = sizeof(struct open_req) + OPEN_MAX + 1;
	char *buf = malloc(cap);
	int err = -LX_EINVAL;
	size_t got = 0;
	struct open_req rq;
	int head = 0, ok = 0;
	/* 頭を読み (読み過ぎない)、len まで読む */
	while (buf) {
		size_t want = head ? rq.len : sizeof rq;
		if (got == want) {
			if (head) {
				ok = 1;
				break;
			}
			memcpy(&rq, buf, sizeof rq);
			if (rq.magic != OPEN_MAGIC || rq.len <= sizeof rq || rq.len > cap)
				break;
			head = 1;
			continue;
		}
		long long r = L(__lkl__NR_read, c, buf + got, want - got, 0);
		if (boot_interrupted(r)) {
			boot_host0_drain();
			continue;
		}
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	if (ok) {
		if (!split_is_kernel()) {
			err = open_do(rq.kind, buf + sizeof rq, got - sizeof rq);
		} else {
			long long a[1] = {rq.kind};
			err = (int)bk_call(BK_OPEN, a, 1, buf + sizeof rq, (unsigned)(got - sizeof rq), NULL, 0, NULL, NULL);
		}
	}
	for (size_t o = 0; o < sizeof err;) {
		long long a[6] = {c, (long long)(uintptr_t)((char *)&err + o), (long long)(sizeof err - o), 0x4000 /* MSG_NOSIGNAL */, 0, 0};
		long long w = lkl_syscall(__lkl__NR_sendto, a);
		if (boot_interrupted(w)) {
			boot_host0_drain();
			continue;
		}
		if (w <= 0)
			break;
		o += (size_t)w;
	}
	L(__lkl__NR_close, c, 0, 0, 0);
	free(buf);
	boot_thread_done();
	return 0;
}

static DWORD WINAPI listen_thread(void *arg)
{
	long long l = (long long)(intptr_t)arg;
	for (;;) {
		long long c = L(__lkl__NR_accept4, l, 0, 0, 02000000 /* SOCK_CLOEXEC */);
		if (boot_interrupted(c)) {
			boot_host0_drain();
			continue;
		}
		if (c < 0) {
			Sleep(10);
			continue;
		}
		c = boot_hi_fd(c);
		if (c < 0)
			continue;
		HANDLE t = CreateThread(NULL, 0, req_thread, (void *)(intptr_t)c, 0, NULL);
		if (t)
			CloseHandle(t);
		else
			L(__lkl__NR_close, c, 0, 0, 0);
	}
	return 0;
}

/* LKL の中で OPEN_SOCK を待ち始める (boot_kernel の後。/usr/lib/ydk があること)。待てなければ切る */
int open_start(void)
{
	if (!open_on)
		return 0;
	struct lkl_stat st;
	if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, "/usr/lib/ydk/ydkopen", &st, 0) < 0) {
		/* 読み取り専用の / では道具を置かない */
		open_on = 0;
		return -1;
	}
	long long l = boot_hi_fd(L(__lkl__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */ | 02000000 /* CLOEXEC */, 0, 0));
	struct {
		unsigned short family;
		char path[108];
	} sa;
	memset(&sa, 0, sizeof sa);
	sa.family = 1;
	strcpy(sa.path, OPEN_SOCK);
	L(__lkl__NR_unlinkat, LKL_AT_FDCWD, OPEN_SOCK, 0, 0);
	long long r = l < 0 ? l : L(__lkl__NR_bind, l, &sa, sizeof sa, 0);
	if (r >= 0)
		r = L(__lkl__NR_fchmodat, LKL_AT_FDCWD, OPEN_SOCK, 0666, 0);
	if (r >= 0)
		r = L(__lkl__NR_listen, l, 64, 0, 0);
	HANDLE t = r >= 0 ? CreateThread(NULL, 0, listen_thread, (void *)(intptr_t)l, 0, NULL) : NULL;
	if (!t) {
		lkr_log("ydkopen: %s で待てません (%lld)", OPEN_SOCK, r);
		if (l >= 0)
			L(__lkl__NR_close, l, 0, 0, 0);
		open_on = 0;
		return -1;
	}
	CloseHandle(t);
	return 0;
}
