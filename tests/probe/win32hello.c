/*
 * Linux のプロセスから user32 を直接呼んで、Windows の窓を出す試し (Win32 のバックエンドを Linux で動かせるか)。
 * winprobe.c と同じく TEB → PEB → 読み込み済みの DLL をたどって kernel32 を見つけ、LoadLibrary で user32 と gdi32 を
 * 読む。WndProc は ms_abi の関数にして、Windows から Linux のコードへ呼び戻させる。
 *   win32hello          窓に EDIT を置いて待つ (閉じるまで)。打った文字 (IME の日本語も) を UTF-8 で標準出力に出す
 *   win32hello auto     窓を出して確かめ、自分で閉じる: デスクトップの名前、IsWindowVisible、WM_PAINT、WndProc の中の
 *                       TLS と errno と syscall、GetMessage で待っている間の SIGALRM
 *   win32hello thread   窓を作った Linux のスレッドが終わっても落ちないか (dxg.c の DLL_THREAD_DETACH の件)。
 *                       使い回しの数 (16) を超えるスレッドをまとめて終わらせる。窓を壊さずに終わったスレッドの窓
 *   win32hello fork     user32 を読んで窓を作った後に fork し、子で窓を作れるか。子が exec か _exit だけをする形
 *   win32hello desk     窓を作る前に WinSta0\Default に移れるか (閉じ込めの中から、ユーザーの画面に出せるか)
 *   win32hello layered [desk]  win32-rail に要るもの: 枠の無い layered window と UpdateLayeredWindow、タスクバー、
 *                       移動のモーダルループの中のメッセージ、ARGB のカーソル、増えた DLL。desk なら先に Default に移る
 *   win32hello poll     GetMessage で眠る UI スレッドを、poll(2) で fd を待つスレッドが PostMessage で起こす形
 *                       (ツールキットの待ちの作り)。起きるまでの時間と、シグナルを poll のスレッドが受けられるか
 * 結果は「ok」「BAD」「note」の行。終了コードは BAD の数。今の ydkproc で BAD になるもの:
 * - auto の SIGALRM: GetMessage の中 (Windows のコード) にいるスレッドにはシグナルを配れず、次のメッセージで Linux の
 *   コードに戻るまで遅れる (poll の形なら、poll で待つスレッドが受ける)
 * - thread の、窓を壊さずに終わったスレッドの窓: 残って応答しない。ydkproc が Windows のスレッドを終わらせずに眠らせて
 *   使い回すため (Windows ならスレッドの終わりで消える)。使い回しの数を超えて終わらせても落ちない
 * - fork の子が user32 を使うと、user32 の中で落ちる (RtlCloneUserProcess の子に、親のデスクトップのヒープなどが写って
 *   いないためと思われる。確かめていない)。子が user32 に触らずに exec か _exit するなら終わる
 * 閉じ込め (sandbox = true、gpu = true) でも同じに動き、窓は ydkd が作った別のウィンドウステーションの、画面に出ない
 * デスクトップ (ydk-sandbox-<pid>) にできる。desk の形は WinSta0 を開けず (err 5)、Default に移れない (docs/security.md の
 * 「残る弱いところ」)。gpu = false の閉じ込めでは LoadLibrary が
 * err 5 で user32 を読めない (起動の間のなりすましを捨てた後だからと思われる)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MS __attribute__((ms_abi))
typedef uint16_t WCH;

static uint64_t gs_read(uint64_t off)
{
	uint64_t v;
	__asm__ volatile("mov %%gs:(%1), %0" : "=r"(v) : "r"(off));
	return v;
}

static int name_is(const uint16_t *w, int len, const char *a)
{
	if (len != (int)strlen(a))
		return 0;
	for (int i = 0; i < len; i++) {
		int c = w[i] >= 'a' && w[i] <= 'z' ? w[i] - 32 : w[i];
		if (c != a[i])
			return 0;
	}
	return 1;
}

static uint8_t *module(const char *upper)
{
	uint8_t *ldr = *(uint8_t **)(gs_read(0x60) + 0x18);
	uint8_t *head = ldr + 0x10;
	for (uint8_t *e = *(uint8_t **)head; e != head; e = *(uint8_t **)e)
		if (name_is(*(uint16_t **)(e + 0x60), *(uint16_t *)(e + 0x58) / 2, upper))
			return *(uint8_t **)(e + 0x30);
	return NULL;
}

static void *sym(uint8_t *base, const char *fn)
{
	if (!base)
		return NULL;
	uint32_t nt = *(uint32_t *)(base + 0x3c);
	uint8_t *e = base + *(uint32_t *)(base + nt + 0x88);
	uint32_t n = *(uint32_t *)(e + 0x18);
	uint32_t *funcs = (uint32_t *)(base + *(uint32_t *)(e + 0x1c));
	uint32_t *names = (uint32_t *)(base + *(uint32_t *)(e + 0x20));
	uint16_t *ords = (uint16_t *)(base + *(uint32_t *)(e + 0x24));
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp((char *)base + names[i], fn))
			return base + funcs[ords[i]];
	return NULL;
}

/* Windows の構造体 (LLP64。long は 4 バイト、ポインタは 8 バイト) */
struct wndclassexw {
	uint32_t size, style;
	void *wndproc;
	int32_t cls_extra, wnd_extra;
	void *inst, *icon, *cursor, *brush;
	const WCH *menu, *cls;
	void *iconsm;
};
struct point {
	int32_t x, y;
};
struct msg {
	void *hwnd;
	uint32_t message;
	uint64_t wparam;
	int64_t lparam;
	uint32_t time;
	struct point pt;
	uint32_t priv;
};
struct rect {
	int32_t l, t, r, b;
};
struct paintstruct {
	void *hdc;
	int32_t erase;
	struct rect rc;
	int32_t restore, incupdate;
	uint8_t res[32];
};
_Static_assert(sizeof(struct wndclassexw) == 80, "WNDCLASSEXW");
_Static_assert(sizeof(struct msg) == 48, "MSG");
_Static_assert(sizeof(struct paintstruct) == 72, "PAINTSTRUCT");

enum {
	WM_DESTROY = 0x02, WM_SETFONT = 0x30, WM_PAINT = 0x0f, WM_CLOSE = 0x10, WM_COMMAND = 0x111, WM_TIMER = 0x113,
	WM_APP = 0x8000, EN_CHANGE = 0x300, SW_SHOWNOACTIVATE = 4, CW_USEDEFAULT = (int)0x80000000,
	WS_OVERLAPPEDWINDOW = 0x00cf0000, WS_CHILD = 0x40000000, WS_VISIBLE = 0x10000000, ES_AUTOHSCROLL = 0x80,
	WS_EX_CLIENTEDGE = 0x200, PM_REMOVE = 1, UOI_NAME = 2, TRANSPARENT = 1,
};

static struct {
	void *user32;
	void *(MS *GetProcAddress)(void *, const char *);
	void *(MS *LoadLibraryA)(const char *);
	void *(MS *GetModuleHandleW)(const WCH *);
	uint32_t(MS *GetLastError)(void);
	uint32_t(MS *GetCurrentThreadId)(void);
	int32_t(MS *DisableThreadLibraryCalls)(void *);
	uint16_t(MS *RegisterClassExW)(const struct wndclassexw *);
	void *(MS *CreateWindowExW)(uint32_t, const WCH *, const WCH *, uint32_t, int, int, int, int, void *, void *, void *,
				    void *);
	int64_t(MS *DefWindowProcW)(void *, uint32_t, uint64_t, int64_t);
	int64_t(MS *SendMessageW)(void *, uint32_t, uint64_t, int64_t);
	int32_t(MS *PostMessageW)(void *, uint32_t, uint64_t, int64_t);
	int32_t(MS *GetMessageW)(struct msg *, void *, uint32_t, uint32_t);
	int32_t(MS *PeekMessageW)(struct msg *, void *, uint32_t, uint32_t, uint32_t);
	int32_t(MS *TranslateMessage)(const struct msg *);
	int64_t(MS *DispatchMessageW)(const struct msg *);
	void(MS *PostQuitMessage)(int);
	int32_t(MS *ShowWindow)(void *, int);
	int32_t(MS *UpdateWindow)(void *);
	int32_t(MS *IsWindowVisible)(void *);
	int32_t(MS *DestroyWindow)(void *);
	uint64_t(MS *SetTimer)(void *, uint64_t, uint32_t, void *);
	int32_t(MS *KillTimer)(void *, uint64_t);
	void *(MS *BeginPaint)(void *, struct paintstruct *);
	int32_t(MS *EndPaint)(void *, const struct paintstruct *);
	int32_t(MS *GetWindowTextW)(void *, WCH *, int);
	void *(MS *LoadCursorW)(void *, const WCH *);
	void *(MS *GetThreadDesktop)(uint32_t);
	int32_t(MS *GetUserObjectInformationW)(void *, int, void *, uint32_t, uint32_t *);
	void *(MS *SetProcessDpiAwarenessContext)(void *);
	uint32_t(MS *GetDpiForWindow)(void *);
	int32_t(MS *TextOutW)(void *, int, int, const WCH *, int);
	void *(MS *CreateFontW)(int, int, int, int, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
				uint32_t, const WCH *);
	void *(MS *SelectObject)(void *, void *);
	int32_t(MS *SetBkMode)(void *, int);
} w;

static int bad;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "BAD ", what);
	bad += !ok;
}

static int load(void)
{
	uint8_t *k32 = module("KERNEL32.DLL");
	w.LoadLibraryA = sym(k32, "LoadLibraryA");
	w.GetModuleHandleW = sym(k32, "GetModuleHandleW");
	w.GetLastError = sym(k32, "GetLastError");
	w.GetCurrentThreadId = sym(k32, "GetCurrentThreadId");
	w.DisableThreadLibraryCalls = sym(k32, "DisableThreadLibraryCalls");
	if (!w.LoadLibraryA)
		return -1;
	/* user32 の関数は ほかの DLL への転送のこともある (エクスポートの番地が転送先の名前の文字列を指す)。sym() は
	 * 転送をたどらないので、kernel32 の GetProcAddress で引く */
	void *(MS *gpa)(void *, const char *) = sym(k32, "GetProcAddress");
	uint8_t *u = w.LoadLibraryA("user32.dll"), *g = w.LoadLibraryA("gdi32.dll");
	if (!u || !g || !gpa) {
		printf("BAD  user32 / gdi32 を読めない (err %u)\n", w.GetLastError());
		return -1;
	}
	w.user32 = u;
	w.GetProcAddress = gpa;
#define U(n) w.n = gpa(u, #n)
#define G(n) w.n = gpa(g, #n)
	U(RegisterClassExW), U(CreateWindowExW), U(DefWindowProcW), U(SendMessageW), U(PostMessageW), U(GetMessageW);
	U(PeekMessageW), U(TranslateMessage), U(DispatchMessageW), U(PostQuitMessage), U(ShowWindow), U(UpdateWindow);
	U(IsWindowVisible), U(DestroyWindow), U(SetTimer), U(KillTimer), U(BeginPaint), U(EndPaint), U(GetWindowTextW);
	U(LoadCursorW), U(GetThreadDesktop), U(GetUserObjectInformationW), U(SetProcessDpiAwarenessContext);
	U(GetDpiForWindow), G(TextOutW), G(CreateFontW), G(SelectObject), G(SetBkMode);
	return w.CreateWindowExW && w.TextOutW ? 0 : -1;
}

/* UTF-16 を UTF-8 で書く */
static void put_utf8(FILE *f, const WCH *s, int n)
{
	for (int i = 0; i < n; i++) {
		uint32_t c = s[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000)
			c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00);
		if (c < 0x80)
			fputc(c, f);
		else if (c < 0x800)
			fprintf(f, "%c%c", 0xc0 | c >> 6, 0x80 | (c & 63));
		else if (c < 0x10000)
			fprintf(f, "%c%c%c", 0xe0 | c >> 12, 0x80 | (c >> 6 & 63), 0x80 | (c & 63));
		else
			fprintf(f, "%c%c%c%c", 0xf0 | c >> 18, 0x80 | (c >> 12 & 63), 0x80 | (c >> 6 & 63), 0x80 | (c & 63));
	}
}

/* ASCII の文字列を UTF-16 に (描く行を作るため) */
static int widen(WCH *out, int max, const char *a)
{
	int n = 0;
	while (*a && n < max - 1)
		out[n++] = (unsigned char)*a++;
	out[n] = 0;
	return n;
}

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void *inst, *font, *edit;
static int automode, paints, paint_rect_ok, wndproc_tls_ok = 1, wndproc_errno_ok = 1;
static __thread int tls_hits;
static volatile sig_atomic_t alarms;
static volatile double t_alarm;
static double t_wait;

static volatile long alarm_tid;
enum { POLL_N = 40 };
static double lat_sum, lat_max, lat_min;
static int lat_n;

static void on_alarm(int s)
{
	(void)s;
	alarms++;
	t_alarm = now_ms();
	alarm_tid = gettid();
}

static int64_t MS wndproc(void *hwnd, uint32_t m, uint64_t wp, int64_t lp)
{
	/* Windows から呼び戻された所で、Linux の TLS (%fs)、errno、syscall が使えるか。GetMessage で眠っている間に
	 * Windows は %fs を 0 に戻すので、TLS を読むと例外になり、ydkproc の VEH が入れ直す (trap.c) */
	int before = tls_hits++;
	if (tls_hits != before + 1)
		wndproc_tls_ok = 0;
	errno = 0;
	if (write(-1, "", 0) != -1 || errno != EBADF)
		wndproc_errno_ok = 0;
	switch (m) {
	case WM_PAINT: {
		struct paintstruct ps;
		void *dc = w.BeginPaint(hwnd, &ps);
		if (ps.rc.r > ps.rc.l && ps.rc.b > ps.rc.t)
			paint_rect_ok = 1;
		paints++;
		struct utsname u;
		uname(&u);
		char line[256];
		WCH wl[256];
		void *old = w.SelectObject(dc, font);
		w.SetBkMode(dc, TRANSPARENT);
		static const WCH title[] = u"Linux のプロセスが user32 で描いた窓";
		w.TextOutW(dc, 16, 12, title, sizeof title / 2 - 1);
		snprintf(line, sizeof line, "%s %s %s  pid %d (Linux)", u.sysname, u.release, u.machine, getpid());
		w.TextOutW(dc, 16, 52, wl, widen(wl, 256, line));
		static const WCH hint[] = u"下の欄に打った文字は Linux の標準出力に出る";
		w.TextOutW(dc, 16, 92, hint, sizeof hint / 2 - 1);
		w.SelectObject(dc, old);
		w.EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_COMMAND:
		if ((wp & 0xffff) == 100 && (wp >> 16 & 0xffff) == EN_CHANGE) {
			WCH buf[512];
			int n = w.GetWindowTextW(edit, buf, 512);
			printf("入力: ");
			put_utf8(stdout, buf, n);
			printf("\n");
			fflush(stdout);
		}
		break;
	case WM_TIMER:
		if (wp == 1) {
			/* GetMessage で眠っていた間に 300ms の SIGALRM が来たか */
			w.KillTimer(hwnd, 1);
			double d = alarms ? t_alarm - t_wait : -1;
			printf("note SIGALRM: 回数 %d、待ち始めから %.0f ms 後に受けた (300 ms で鳴らした。WM_TIMER は %.0f ms 後)\n",
			       (int)alarms, d, now_ms() - t_wait);
			check(alarms == 1 && d < 800, "GetMessage で待っている間に SIGALRM を受ける");
			w.SetTimer(hwnd, 2, 100, NULL);
		} else if (wp == 2) {
			w.KillTimer(hwnd, 2);
			w.DestroyWindow(hwnd);
		}
		return 0;
	case WM_APP: {
		/* poll の試し: 助けのスレッドが poll(2) で読めると知らせてきた */
		double sent;
		memcpy(&sent, &lp, sizeof sent);
		double lat = now_ms() - sent;
		lat_sum += lat;
		lat_max = lat > lat_max ? lat : lat_max;
		lat_min = lat_n && lat_min < lat ? lat_min : lat;
		if (++lat_n == POLL_N)
			w.DestroyWindow(hwnd);
		return 0;
	}
	case WM_DESTROY:
		w.PostQuitMessage(0);
		return 0;
	}
	return w.DefWindowProcW(hwnd, m, wp, lp);
}

static const WCH CLS[] = u"ydk-win32hello";

/* EnumWindows の数え役: 見えていて題のある窓 (題そのものは読まない) */
static int titled;
static int32_t MS count_titled(void *h, int64_t l)
{
	(void)l;
	static int32_t(MS *len)(void *);
	if (!len)
		len = w.GetProcAddress(w.user32, "GetWindowTextLengthW");
	titled += w.IsWindowVisible(h) && len(h) > 0;
	return 1;
}

static void *make_window(int with_edit)
{
	void *hwnd = w.CreateWindowExW(0, CLS, u"yadokari: Linux から Win32", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				       720, 260, NULL, NULL, inst, NULL);
	if (!hwnd)
		return NULL;
	uint32_t dpi = w.GetDpiForWindow ? w.GetDpiForWindow(hwnd) : 96;
	if (!font)
		font = w.CreateFontW(-(int)(20 * dpi / 96), 0, 0, 0, 400, 0, 0, 0, 1 /* DEFAULT_CHARSET */, 0, 0,
				     5 /* CLEARTYPE_QUALITY */, 0, u"Yu Gothic UI");
	if (with_edit) {
		edit = w.CreateWindowExW(WS_EX_CLIENTEDGE, u"EDIT", u"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16,
					 (int)(140 * dpi / 96), (int)(660 * dpi / 96), (int)(36 * dpi / 96), hwnd, (void *)100,
					 inst, NULL);
		if (edit)
			w.SendMessageW(edit, WM_SETFONT, (uint64_t)font, 1);
	}
	return hwnd;
}

static void desktop_name(void)
{
	WCH name[128] = {0};
	uint32_t need = 0;
	void *d = w.GetThreadDesktop(w.GetCurrentThreadId());
	int ok = d && w.GetUserObjectInformationW(d, UOI_NAME, name, sizeof name - 2, &need);
	printf("note デスクトップ: ");
	if (ok)
		put_utf8(stdout, name, (int)(need / 2 ? need / 2 - 1 : 0));
	else
		printf("(取れない err %u)", w.GetLastError());
	printf("\n");
}

static int loop(void)
{
	struct msg m;
	int r;
	while ((r = w.GetMessageW(&m, NULL, 0, 0)) > 0) {
		w.TranslateMessage(&m);
		w.DispatchMessageW(&m);
	}
	return r;
}

/* 窓を作って、少しメッセージを回して壊す (このスレッドを GUI のスレッドにする)。arg が 0 でなければ壊さずに終わる */
static pthread_barrier_t thr_bar;
static void *thread_body(void *arg)
{
	void *h = make_window(0);
	if (h) {
		w.ShowWindow(h, SW_SHOWNOACTIVATE);
		struct msg m;
		for (int i = 0; i < 20; i++) {
			while (w.PeekMessageW(&m, NULL, 0, 0, PM_REMOVE))
				w.DispatchMessageW(&m);
			usleep(10000);
		}
		if (!arg)
			w.DestroyWindow(h);
	}
	if (!arg)
		pthread_barrier_wait(&thr_bar); /* まとめて終わらせる */
	return h;
}

/*
 * poll の試し: ツールキットの待ち (Linux の fd) と Windows のメッセージを 1 つの UI スレッドで扱う形。UI スレッドは
 * GetMessage で眠り、助けのスレッドが poll(2) で fd を待って、読めたら PostMessage で起こす。GetMessage で眠っている
 * スレッドにはシグナルを配れない (Windows のコードの中にいる) ので、UI スレッドでは塞ぎ、poll で眠っている助けの
 * スレッドに受けさせる
 */
static int pfd[2];
static void *hwnd_poll;

static void *writer(void *a)
{
	(void)a;
	for (int i = 0; i < POLL_N; i++) {
		usleep(25000);
		double t = now_ms();
		if (write(pfd[1], &t, sizeof t) != sizeof t)
			break;
	}
	return NULL;
}

static void *poller(void *a)
{
	(void)a;
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	struct pollfd p = {pfd[0], POLLIN, 0};
	for (int n = 0; n < POLL_N;) {
		int r = poll(&p, 1, -1);
		if (r < 0 && errno == EINTR)
			continue;
		double t;
		if (r == 1 && read(pfd[0], &t, sizeof t) == sizeof t) {
			int64_t lp;
			memcpy(&lp, &t, sizeof lp);
			w.PostMessageW(hwnd_poll, WM_APP, 0, lp);
			n++;
		} else if (r < 0) {
			break;
		}
	}
	return NULL;
}

/* 読み込み済みの DLL の名前 (PEB の InLoadOrderModuleList) */
static int list_dlls(char (*out)[64], int max)
{
	uint8_t *ldr = *(uint8_t **)(gs_read(0x60) + 0x18);
	uint8_t *head = ldr + 0x10;
	int n = 0;
	for (uint8_t *e = *(uint8_t **)head; e != head && n < max; e = *(uint8_t **)e) {
		uint16_t *s = *(uint16_t **)(e + 0x60);
		int len = *(uint16_t *)(e + 0x58) / 2, k;
		for (k = 0; k < len && k < 63; k++)
			out[n][k] = s[k] < 128 ? (char)(s[k] >= 'A' && s[k] <= 'Z' ? s[k] + 32 : s[k]) : '?';
		out[n++][k] = 0;
	}
	return n;
}

/* ユーザーのデスクトップに移る (窓を作る前のスレッドで) */
static int to_default_desktop(void)
{
	void *(MS *OpenDesktopW)(const WCH *, uint32_t, int32_t, uint32_t) = w.GetProcAddress(w.user32, "OpenDesktopW");
	int32_t(MS *SetThreadDesktop)(void *) = w.GetProcAddress(w.user32, "SetThreadDesktop");
	void *d = OpenDesktopW(u"Default", 0, 0, 0x0002 | 0x0001 | 0x0040);
	return d && SetThreadDesktop(d) ? 0 : -1;
}

/*
 * win32-rail の作りに要るもの: 枠の無い layered window に premultiplied ARGB の DIB を UpdateLayeredWindow で出す、
 * タスクバーに出す拡張スタイル、移動のモーダルループの中でも PostMessage したメッセージが WndProc に届くか
 * (Weston の待ちを起こすのに使う)、カーソルを ARGB から作る、前後で増えた DLL (閉じ込めた ydkproc が起動の間に
 * 先に読み込んでおく一覧)
 */
enum { WM_ENTERSIZEMOVE = 0x231, WM_EXITSIZEMOVE = 0x232, WM_KEYDOWN = 0x100, WM_SYSCOMMAND = 0x112 };
static volatile int in_move, wake_total, wake_in_move;
static void *lay_hwnd;

static void *layered_poster(void *a)
{
	(void)a;
	usleep(200000);
	w.PostMessageW(lay_hwnd, WM_SYSCOMMAND, 0xF010 /* SC_MOVE (キーボードで動かす) */, 0);
	for (int i = 0; i < 60; i++) {
		usleep(20000);
		w.PostMessageW(lay_hwnd, WM_APP + 1, 0, 0);
		if (i >= 10 && i < 20)
			w.PostMessageW(lay_hwnd, WM_KEYDOWN, 0x27 /* VK_RIGHT */, 0);
		if (i == 30)
			w.PostMessageW(lay_hwnd, WM_KEYDOWN, 0x0d /* VK_RETURN */, 0);
	}
	w.PostMessageW(lay_hwnd, WM_CLOSE, 0, 0);
	return NULL;
}

static int64_t MS lay_proc(void *hwnd, uint32_t m, uint64_t wp, int64_t lp)
{
	switch (m) {
	case WM_ENTERSIZEMOVE:
		in_move = 1;
		break;
	case WM_EXITSIZEMOVE:
		in_move = 0;
		break;
	case WM_APP + 1:
		wake_total++;
		wake_in_move += in_move;
		return 0;
	case WM_CLOSE:
		w.DestroyWindow(hwnd);
		return 0;
	case WM_DESTROY:
		w.PostQuitMessage(0);
		return 0;
	}
	return w.DefWindowProcW(hwnd, m, wp, lp);
}

static char before[256][64]; /* main の初め (user32 と gdi32 を読む前) */
static int nb;

static int layered_mode(int desk)
{
	static char after[256][64];
	if (desk) {
		check(to_default_desktop() == 0, "Default に移る");
		desktop_name();
	}
	struct wndclassexw wc = {sizeof wc, 0, (void *)lay_proc, 0, 0, inst, NULL,
				 w.LoadCursorW(NULL, (const WCH *)(uintptr_t)32512), NULL, NULL, u"ydk-layered", NULL};
	w.RegisterClassExW(&wc);
	enum { W = 420, H = 260, M = 16 };
	lay_hwnd = w.CreateWindowExW(0x00080000 /* WS_EX_LAYERED */ | 0x00040000 /* WS_EX_APPWINDOW */, u"ydk-layered",
				     u"yadokari: layered", 0x80000000 /* WS_POPUP */, 200, 200, W, H, NULL, NULL, inst, NULL);
	check(lay_hwnd != NULL, "枠の無い layered window を作る");
	if (!lay_hwnd)
		return bad;
	uint8_t *g32 = w.LoadLibraryA("gdi32.dll");
	void *(MS *CreateDIBSection)(void *, const void *, uint32_t, void **, void *, uint32_t) =
		w.GetProcAddress(g32, "CreateDIBSection");
	void *(MS *CreateCompatibleDC)(void *) = w.GetProcAddress(g32, "CreateCompatibleDC");
	int32_t(MS *UpdateLayeredWindow)(void *, void *, struct point *, const int32_t *, void *, struct point *, uint32_t,
					  const uint8_t *, uint32_t) = w.GetProcAddress(w.user32, "UpdateLayeredWindow");
	int64_t(MS *GetWindowLongPtrW)(void *, int) = w.GetProcAddress(w.user32, "GetWindowLongPtrW");
	int32_t(MS *GetWindowRect)(void *, struct rect *) = w.GetProcAddress(w.user32, "GetWindowRect");
	void *(MS *CreateIconIndirect)(const void *) = w.GetProcAddress(w.user32, "CreateIconIndirect");
	void *(MS *CreateBitmap)(int, int, uint32_t, uint32_t, const void *) = w.GetProcAddress(g32, "CreateBitmap");
	/* BITMAPINFOHEADER: 上から下 (高さを負)、32 ビット */
	struct {
		uint32_t size;
		int32_t wd, ht;
		uint16_t planes, bits;
		uint32_t comp, img, xppm, yppm, used, imp;
	} bi = {40, W, -H, 1, 32, 0, 0, 0, 0, 0, 0};
	uint32_t *px = NULL;
	void *dib = CreateDIBSection(NULL, &bi, 0, (void **)&px, NULL, 0);
	void *mdc = CreateCompatibleDC(NULL);
	check(dib && px && mdc, "32 ビットの DIB を作る");
	if (!dib || !px || !mdc)
		return bad;
	w.SelectObject(mdc, dib);
	/* 外側 M は透明、中は半透明の地に不透明の帯 (premultiplied ARGB。Wayland の ARGB8888 と同じ並び) */
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			int in = x >= M && x < W - M && y >= M && y < H - M;
			uint32_t a = !in ? 0 : y < M + 40 ? 255 : 0xe0;
			uint32_t r = y < M + 40 ? 0x30 : 0xf0, g = y < M + 40 ? 0x60 : 0xf0, b = y < M + 40 ? 0xc0 : 0xf0;
			px[y * W + x] = a << 24 | (r * a / 255) << 16 | (g * a / 255) << 8 | (b * a / 255);
		}
	struct point dst = {200, 200}, src = {0, 0};
	int32_t size[2] = {W, H};
	uint8_t blend[4] = {0 /* AC_SRC_OVER */, 0, 255, 1 /* AC_SRC_ALPHA */};
	int ok = UpdateLayeredWindow(lay_hwnd, NULL, &dst, size, mdc, &src, 0, blend, 2 /* ULW_ALPHA */);
	check(ok, "UpdateLayeredWindow で premultiplied ARGB を出す");
	if (!ok)
		printf("note UpdateLayeredWindow の err %u\n", w.GetLastError());
	w.ShowWindow(lay_hwnd, SW_SHOWNOACTIVATE);
	check(w.IsWindowVisible(lay_hwnd) && (GetWindowLongPtrW(lay_hwnd, -20 /* GWL_EXSTYLE */) & 0x00040000),
	      "見えていて、WS_EX_APPWINDOW (タスクバーに出る) が付いている");
	/* ARGB のカーソル */
	struct {
		int32_t icon;
		uint32_t x, y;
		void *mask, *color;
	} ii = {0, 4, 4, CreateBitmap(32, 32, 1, 1, NULL), NULL};
	bi.wd = 32, bi.ht = -32;
	uint32_t *cpx = NULL;
	ii.color = CreateDIBSection(NULL, &bi, 0, (void **)&cpx, NULL, 0);
	for (int i = 0; cpx && i < 32 * 32; i++)
		cpx[i] = (i % 32) < (i / 32) ? 0xff000000 : 0;
	check(cpx && CreateIconIndirect(&ii) != NULL, "ARGB の DIB からカーソルを作る");
	struct rect r0, r1;
	GetWindowRect(lay_hwnd, &r0);
	pthread_t th;
	pthread_create(&th, NULL, layered_poster, NULL);
	loop();
	pthread_join(th, NULL);
	GetWindowRect(lay_hwnd, &r1);
	printf("note 移動のモーダルループ: 起こしのメッセージ %d 回のうち %d 回をループの中で受けた。窓の左 %d → %d\n",
	       wake_total, wake_in_move, r0.l, r1.l);
	check(wake_in_move > 0, "移動のモーダルループの中でも PostMessage したメッセージが WndProc に届く");
	int na = list_dlls(after, 256);
	printf("note 増えた DLL:");
	for (int i = 0; i < na; i++) {
		int seen = 0;
		for (int k = 0; k < nb && !seen; k++)
			seen = !strcmp(after[i], before[k]);
		if (!seen)
			printf(" %s", after[i]);
	}
	printf("\n");
	return bad;
}

static int poll_mode(void)
{
	hwnd_poll = make_window(0);
	if (!hwnd_poll || pipe(pfd) < 0)
		return 1;
	w.ShowWindow(hwnd_poll, SW_SHOWNOACTIVATE);
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	pthread_sigmask(SIG_BLOCK, &s, NULL); /* UI スレッドと、ここから作るスレッドは塞ぐ (poller は外す) */
	struct sigaction sa = {0};
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	pthread_t pt, wt;
	pthread_create(&pt, NULL, poller, NULL);
	pthread_create(&wt, NULL, writer, NULL);
	struct itimerval it = {{0, 0}, {0, 300000}};
	t_wait = now_ms();
	setitimer(ITIMER_REAL, &it, NULL);
	loop();
	pthread_join(wt, NULL);
	pthread_join(pt, NULL);
	printf("note fd が読めてから UI スレッドの WndProc まで: %d 回、最小 %.2f ms、平均 %.2f ms、最大 %.2f ms\n", lat_n,
	       lat_min, lat_n ? lat_sum / lat_n : 0, lat_max);
	check(lat_n == POLL_N, "poll(2) で待つスレッドが PostMessage で UI スレッドを起こす");
	printf("note SIGALRM: 回数 %d、%.0f ms 後、受けたスレッド %ld (UI スレッドは %d)\n", (int)alarms,
	       alarms ? t_alarm - t_wait : -1, (long)alarm_tid, gettid());
	check(alarms == 1 && t_alarm - t_wait < 600 && alarm_tid != gettid(),
	      "UI スレッドが GetMessage で眠っている間も、poll のスレッドが SIGALRM を間に合って受ける");
	return bad;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	nb = list_dlls(before, 256);
	const char *mode = argc > 1 ? argv[1] : "";
	automode = !strcmp(mode, "auto");
	if (load() < 0) {
		printf("BAD  Windows の関数が見つからない\n");
		return 1;
	}
	if (w.SetProcessDpiAwarenessContext)
		w.SetProcessDpiAwarenessContext((void *)-4 /* PER_MONITOR_AWARE_V2 */);
	inst = w.GetModuleHandleW(NULL);
	struct wndclassexw wc = {sizeof wc, 3 /* CS_HREDRAW | CS_VREDRAW */, (void *)wndproc, 0, 0, inst, NULL,
				 w.LoadCursorW(NULL, (const WCH *)(uintptr_t)32512 /* IDC_ARROW */), (void *)(uintptr_t)6 /* COLOR_WINDOW + 1 */,
				 NULL, CLS, NULL};
	if (!w.RegisterClassExW(&wc)) {
		printf("BAD  RegisterClassExW (err %u)\n", w.GetLastError());
		return 1;
	}
	desktop_name();

	if (!strcmp(mode, "poll"))
		return poll_mode();
	if (!strcmp(mode, "layered"))
		return layered_mode(argc > 2 && !strcmp(argv[2], "desk"));
	if (!strcmp(mode, "thread")) {
		/* ydkproc は終わった Linux のスレッドの Windows のスレッドを 16 個まで眠らせて使い回す (thread.c)。それを
		 * 超える数を同時に終わらせ、ExitThread (DLL_THREAD_DETACH) まで行かせる */
		enum { NT = 24 };
		pthread_t th[NT];
		void *res;
		int made = 0;
		pthread_barrier_init(&thr_bar, NULL, NT);
		for (int i = 0; i < NT; i++)
			pthread_create(&th[i], NULL, thread_body, NULL);
		for (int i = 0; i < NT; i++) {
			pthread_join(th[i], &res);
			made += res != NULL;
		}
		printf("note 窓を作れたスレッド %d / %d\n", made, NT);
		check(made == NT, "24 個の Linux のスレッドで窓を作って壊し、まとめて終わる");
		/* 窓を壊さずに終わるスレッド: Windows ならスレッドの終わりで窓も消える */
		pthread_t keep;
		void *kh = NULL;
		pthread_create(&keep, NULL, thread_body, (void *)1);
		pthread_join(keep, &kh);
		usleep(300000);
		int32_t(MS *IsWindow)(void *) = w.GetProcAddress(w.user32, "IsWindow");
		int64_t(MS *SendMessageTimeoutW)(void *, uint32_t, uint64_t, int64_t, uint32_t, uint32_t, uint64_t *) =
			w.GetProcAddress(w.user32, "SendMessageTimeoutW");
		uint64_t res2 = 0;
		int alive = kh && IsWindow(kh);
		int answers = alive && SendMessageTimeoutW(kh, 0 /* WM_NULL */, 0, 0, 2 /* SMTO_ABORTIFHUNG */, 1000, &res2);
		printf("note 壊さずに終わったスレッドの窓: %s%s\n", alive ? "残っている" : "消えた",
		       alive ? (answers ? "、応答する" : "、応答しない") : "");
		check(!alive, "窓を壊さずに終わったスレッドの窓は消える (Windows と同じ)");
		if (alive)
			w.DestroyWindow(kh); /* 別のスレッドの窓は壊せない (失敗してもよい) */
		/* 終わったスレッドの後も、このスレッドで窓を作れる */
		void *h = make_window(0);
		check(h != NULL, "スレッドが終わった後も最初のスレッドで窓を作れる");
		if (h)
			w.DestroyWindow(h);
		printf("note ここまで来れば落ちていない\n");
		return bad;
	}

	if (!strcmp(mode, "desk")) {
		/* 閉じ込めの中から、ユーザーのデスクトップ (WinSta0\Default) に移って窓を作れるか。窓を作る前のスレッドでないと
		 * SetThreadDesktop は通らない */
		void *(MS *OpenDesktopW)(const WCH *, uint32_t, int32_t, uint32_t) = w.GetProcAddress(w.user32, "OpenDesktopW");
		int32_t(MS *SetThreadDesktop)(void *) = w.GetProcAddress(w.user32, "SetThreadDesktop");
		/* 別のウィンドウステーションに置かれていたら、まず WinSta0 (ユーザーの画面のあるもの) に移る */
		void *(MS *OpenWindowStationW)(const WCH *, int32_t, uint32_t) = w.GetProcAddress(w.user32, "OpenWindowStationW");
		int32_t(MS *SetProcessWindowStation)(void *) = w.GetProcAddress(w.user32, "SetProcessWindowStation");
		void *ws = OpenWindowStationW(u"WinSta0", 0, 0x37f /* WINSTA_ALL_ACCESS */);
		printf("note OpenWindowStation(WinSta0): %s (err %u)\n", ws ? "開けた" : "開けない", ws ? 0 : w.GetLastError());
		if (ws) {
			int ok = SetProcessWindowStation(ws);
			printf("note SetProcessWindowStation: %s (err %u)\n", ok ? "通った" : "断られた", ok ? 0 : w.GetLastError());
		}
		void *d = OpenDesktopW(u"Default", 0, 0, 0x0002 | 0x0001 | 0x0040 /* CREATEWINDOW | READOBJECTS | ENUMERATE */);
		printf("note OpenDesktop(Default): %s (err %u)\n", d ? "開けた" : "開けない", d ? 0 : w.GetLastError());
		if (d) {
			int ok = SetThreadDesktop(d);
			printf("note SetThreadDesktop: %s (err %u)\n", ok ? "通った" : "断られた", ok ? 0 : w.GetLastError());
			desktop_name();
			/* 移った先で届くもの (中身は出さない): 画面の点、ほかのプロセスの窓の題 */
			void *(MS *GetDC)(void *) = w.GetProcAddress(w.user32, "GetDC");
			int32_t(MS *ReleaseDC)(void *, void *) = w.GetProcAddress(w.user32, "ReleaseDC");
			int32_t(MS *EnumWindows)(void *, int64_t) = w.GetProcAddress(w.user32, "EnumWindows");
			uint32_t(MS *GetPixel)(void *, int, int) = w.GetProcAddress(w.LoadLibraryA("gdi32.dll"), "GetPixel");
			void *dc = GetDC(NULL);
			int seen = 0;
			for (int y = 0; dc && y < 400 && !seen; y += 37)
				for (int x = 0; x < 800 && !seen; x += 41) {
					uint32_t px = GetPixel(dc, x, y);
					seen = px != 0xffffffffu && px != 0;
				}
			if (dc)
				ReleaseDC(NULL, dc);
			printf("note 画面の点 (GetDC(NULL)): %s\n", seen ? "読めた" : "読めない");
			titled = 0;
			EnumWindows((void *)count_titled, 0);
			printf("note 題のある見える窓 (EnumWindows): %d 個\n", titled);
			void *h = make_window(0);
			printf("note その後の CreateWindowExW: %s (err %u)\n", h ? "作れた" : "作れない", h ? 0 : w.GetLastError());
			if (h) {
				w.ShowWindow(h, SW_SHOWNOACTIVATE);
				w.UpdateWindow(h);
				usleep(500000);
				w.DestroyWindow(h);
			}
		}
		return 0;
	}

	if (!strcmp(mode, "fork")) {
		void *h = make_window(0);
		check(h != NULL, "fork の前に親で窓を作る");
		int p[2];
		if (pipe(p) < 0)
			return 1;
		pid_t c = fork();
		if (c == 0) {
			close(p[0]);
			void *ch = make_window(0);
			char out[96];
			int n = snprintf(out, sizeof out, "%p %u", ch, ch ? 0 : w.GetLastError());
			if (write(p[1], out, n) < 0)
				_exit(1);
			if (ch)
				w.DestroyWindow(ch);
			_exit(ch ? 0 : 2);
		}
		close(p[1]);
		char got[96] = {0};
		int st = 0, done = 0;
		for (int i = 0; i < 500 && !done; i++) {
			done = waitpid(c, &st, WNOHANG) == c;
			if (!done)
				usleep(10000);
		}
		if (!done) {
			kill(c, SIGKILL);
			waitpid(c, &st, 0);
		}
		if (read(p[0], got, sizeof got - 1) < 0)
			got[0] = 0;
		printf("note fork の子: %s、終わり方 %s %d (窓とエラー: %s)\n", done ? "終わった" : "5 秒で止まらず止めた",
		       WIFSIGNALED(st) ? "シグナル" : "終了コード", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st),
		       got[0] ? got : "なし");
		check(done && WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork の子で窓を作れる");
		/* ツールキットのアプリがふつうにする形: 窓を持つ親から fork して、子は user32 に触らず exec するか _exit する */
		for (int k = 0; k < 2; k++) {
			c = fork();
			if (c == 0) {
				if (k == 0)
					execl("/bin/true", "true", (char *)NULL);
				_exit(0);
			}
			st = 0, done = 0;
			for (int i = 0; i < 500 && !done; i++) {
				done = waitpid(c, &st, WNOHANG) == c;
				if (!done)
					usleep(10000);
			}
			if (!done) {
				kill(c, SIGKILL);
				waitpid(c, &st, 0);
			}
			check(done && WIFEXITED(st) && WEXITSTATUS(st) == 0,
			      k == 0 ? "窓を持つ親から fork した子が exec (/bin/true) して終わる"
				     : "窓を持つ親から fork した子が _exit(0) で終わる");
		}
		if (h)
			w.DestroyWindow(h);
		return bad;
	}

	void *hwnd = make_window(!automode);
	if (!hwnd) {
		printf("BAD  CreateWindowExW (err %u)\n", w.GetLastError());
		return 1;
	}
	w.ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	w.UpdateWindow(hwnd);
	if (!automode) {
		printf("窓を閉じると終わる\n");
		loop();
		return 0;
	}
	check(w.IsWindowVisible(hwnd), "窓が見えている (IsWindowVisible)");
	check(paints >= 1 && paint_rect_ok, "WM_PAINT が空でない範囲で来る (UpdateWindow)");
	struct sigaction sa = {0};
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	struct itimerval it = {{0, 0}, {0, 300000}};
	t_wait = now_ms();
	setitimer(ITIMER_REAL, &it, NULL);
	w.SetTimer(hwnd, 1, 1500, NULL);
	loop();
	check(wndproc_tls_ok && tls_hits > 3, "WndProc の中で Linux の TLS を読み書きできる");
	check(wndproc_errno_ok, "WndProc の中で syscall と errno が使える");
	printf("note WndProc が呼ばれた回数 %d、WM_PAINT %d\n", tls_hits, paints);
	return bad;
}
