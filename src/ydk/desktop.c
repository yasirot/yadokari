/*
 * ydk --desktop [xfce|weston|apps]: LKL の中のデスクトップ (tools/image/desktop-setup.sh で入れたもの) を Windows に出す。
 * tools/desktop.ps1 を ydk.exe に移したもの (internal/history/usability.md)。
 *
 * - xfce: VcXsrv を1つの窓の X サーバー (空いている :1 から) として起動し、XFCE のセッションを出す。X は TCP で、
 *   認証は MIT-MAGIC-COOKIE (毎回作る。-ac は使わない)。VcXsrv に渡す認証ファイルは xauth.exe を使わずに書く。
 *   ydk.conf の gui = win32-rail (win32-gpu-rail) なら、VcXsrv の代わりにその Weston の Xwayland の窓に出す
 *   (start_xfce_weston)
 * - weston: システムディストリ (system.img) の Weston の RDP バックエンドを起動し、ydkrdp.exe (RDP の ActiveX の窓。
 *   無ければ mstsc) で 127.0.0.1:3390 につなぐ
 *   (そこで待つのは ydkd で、同じ Windows のユーザーのプロセスだけを Weston に中継する。src/ydkd/rdp.c)。もう動いて
 *   いればつなぐだけ。ユーザーのディストリには何も入れなくてよい (Wayland のアプリは ydkd が付ける WAYLAND_DISPLAY で
 *   そこに出る)
 *
 * - rail: システムディストリの RAIL の Weston (ydkg-weston -r。weston-mirror の rdprail-shell) を起動し、ydkrdp.exe -r
 *   (RemoteApp の形) でつなぐ。Linux のアプリの窓が 1 枚ずつ Windows の窓に出る (WSLg と同じ形。internal/gui.md)。
 *   ydk.conf の gui = rail なら、ydk のたびに動いているかを見て、動いていなければ起動する (desktop_rail_ensure)
 * - win32-rail: システムディストリの Weston (win32-backend.so) を ydkd が直接起動し、Linux の窓を 1 枚ずつ本物の
 *   Windows の窓にする (RDP を通らない。internal/gui.md)。ydk は ydkd に LKC_WIN32RAIL を送るだけ (main.c)。
 *   ydk.conf の gui = win32-rail なら、ydk のたびに送る (desktop_win32rail_ensure。動いていれば ydkd はすぐ返す)
 * - win32-gpu-rail: win32-rail と同じで、Weston が窓を DirectComposition で GPU に出す (LKC_WIN32RAIL の中身が "gpu")
 *
 * xfce は LKL の中で一般ユーザー (ydk.conf の desktop-user、既定は user) で `setsid -f /usr/local/bin/ydk-desktop ...`
 * を、weston はシステムディストリで root で `/usr/local/sbin/ydkg-weston` を動かす。セッションはすぐ終わり、
 * デスクトップは ydkd が止まるまで動き続ける。出力は ~/.cache/ydk-desktop.log と、システムディストリの
 * /run/ydkg/weston.log。ydk.conf のキー: desktop (既定のモード)、desktop-size、desktop-scale (weston)、desktop-user、
 * desktop-display、vcxsrv
 */
#include <windows.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../conf/conf.h"
#include "desktop.h"
#include "distro.h"

#define RDP_PORT 3390

static const char *cur_mode;
static char cur_size[32] = "1600x900";
static int cur_scale; /* Weston の倍率。0 は ydkrdp が Windows の表示倍率から決める */
static char cur_name[64];

int desktop_mode_ok(const char *mode)
{
	return !strcmp(mode, "xfce") || !strcmp(mode, "weston") || !strcmp(mode, "apps") || !strcmp(mode, "rail") ||
	       desktop_is_win32rail(mode);
}

int desktop_is_win32rail(const char *mode)
{
	return !strcmp(mode, "win32-rail") || !strcmp(mode, "win32-gpu-rail");
}

int desktop_win32rail_ensure(const char *name, const char *mode)
{
	char exe[MAX_PATH], cmd[MAX_PATH + 128];
	if (!GetModuleFileNameA(NULL, exe, sizeof exe))
		return -1;
	snprintf(cmd, sizeof cmd, "\"%s\" -n \"%s\"%s --desktop %s", exe, name ? name : "", ydk_no_upper ? " --no-upper" : "", mode);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		fprintf(stderr, "ydk: ydk --desktop %s を動かせません (err %lu)\n", mode, GetLastError());
		return -1;
	}
	DWORD code = 1;
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return (int)code;
}

/* ydkrdp.exe -r が 3390 につないでいれば持っている mutex (src/ydkrdp/main.c) */
static int rail_connected(void)
{
	char m[64];
	snprintf(m, sizeof m, "Local\\ydkrdp-rail-%d", RDP_PORT);
	HANDLE h = OpenMutexA(SYNCHRONIZE, FALSE, m);
	if (!h)
		return 0;
	CloseHandle(h);
	return 1;
}

/* 主モニターの表示倍率 (100 が 100%)。ydk.exe は DPI を意識しないプロセスなので、問い合わせる間だけ意識する */
static int primary_scale_percent(void)
{
	typedef HRESULT(WINAPI * dpi_for_monitor_t)(HMONITOR, int, UINT *, UINT *);
	typedef DPI_AWARENESS_CONTEXT(WINAPI * set_ctx_t)(DPI_AWARENESS_CONTEXT);
	HMODULE sh = LoadLibraryExA("shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	dpi_for_monitor_t f = sh ? (dpi_for_monitor_t)(void *)GetProcAddress(sh, "GetDpiForMonitor") : NULL;
	set_ctx_t set = (set_ctx_t)(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetThreadDpiAwarenessContext");
	if (!f || !set)
		return 100;
	DPI_AWARENESS_CONTEXT old = set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	POINT origin = {0, 0};
	UINT x = 96, y = 96;
	HRESULT hr = f(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), 0 /* MDT_EFFECTIVE_DPI */, &x, &y);
	if (old)
		set(old);
	return SUCCEEDED(hr) && x >= 96 ? (int)(x * 100 / 96) : 100;
}

/* name=... が ydk -e か ydk.conf の env にあるか */
static int env_given(const char *name, const char **env, int envc, const char *var)
{
	size_t n = strlen(var);
	for (int i = 0; i < envc; i++)
		if (!strncmp(env[i], var, n) && env[i][n] == '=')
			return 1;
	for (int i = 1; i <= 8; i++) {
		char key[16], v[256];
		snprintf(key, sizeof key, i == 1 ? "env" : "env%d", i);
		if (ydkconf_get(name, key, v, sizeof v) && !strncmp(v, var, n) && v[n] == '=')
			return 1;
	}
	return 0;
}

int desktop_rail_scale_env(const char *name, const char **env, int envc, int max)
{
	static char gdk[32], qt[32];
	int pct = primary_scale_percent();
	if (pct <= 100)
		return envc;
	if (envc < max && !env_given(name, env, envc, "GDK_DPI_SCALE")) {
		snprintf(gdk, sizeof gdk, "GDK_DPI_SCALE=%d.%02d", pct / 100, pct % 100);
		env[envc++] = gdk;
	}
	if (envc < max && !env_given(name, env, envc, "QT_SCALE_FACTOR")) {
		snprintf(qt, sizeof qt, "QT_SCALE_FACTOR=%d.%02d", pct / 100, pct % 100);
		env[envc++] = qt;
	}
	return envc;
}

int desktop_scale_env(const char *name, const char **env, int envc, int max)
{
	static char e[32];
	if (envc >= max || env_given(name, env, envc, "YDK_GUI_SCALE"))
		return envc;
	char v[16];
	int pct = 0;
	if (ydkconf_get(name, "gui-scale", v, sizeof v) && _stricmp(v, "auto"))
		pct = atoi(v);
	if (pct < 100 || pct > 500)
		pct = primary_scale_percent();
	snprintf(e, sizeof e, "YDK_GUI_SCALE=%d", pct);
	env[envc++] = e;
	return envc;
}

int desktop_rail_ensure(const char *name)
{
	if (rail_connected())
		return 0;
	char exe[MAX_PATH], cmd[MAX_PATH + 128];
	if (!GetModuleFileNameA(NULL, exe, sizeof exe))
		return -1;
	snprintf(cmd, sizeof cmd, "\"%s\" -n \"%s\"%s --desktop rail", exe, name ? name : "", ydk_no_upper ? " --no-upper" : "");
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		fprintf(stderr, "ydk: ydk --desktop rail を動かせません (err %lu)\n", GetLastError());
		return -1;
	}
	DWORD code = 1;
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return (int)code;
}

/* 127.0.0.1 か 0.0.0.0 で TCP の port を待ち受けているものがあるか (Windows の一覧。VcXsrv も、LKL の中の
 * プログラムが listen したポートも出る) */
static int listening(int port)
{
	DWORD size = 0;
	GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_BASIC_LISTENER, 0);
	MIB_TCPTABLE *t = malloc(size + 1024);
	int found = 0;
	size += 1024;
	if (t && GetExtendedTcpTable(t, &size, FALSE, AF_INET, TCP_TABLE_BASIC_LISTENER, 0) == NO_ERROR)
		for (DWORD i = 0; i < t->dwNumEntries; i++) {
			DWORD p = t->table[i].dwLocalPort;
			DWORD addr = t->table[i].dwLocalAddr; /* ネットワークのバイト順 */
			if ((int)(((p & 0xff) << 8) | ((p >> 8) & 0xff)) == port && (addr == 0 || addr == 0x0100007f))
				found = 1;
		}
	free(t);
	return found;
}

static int wait_listening(int port, int ms)
{
	for (int t = 0; t < ms; t += 200) {
		if (listening(port))
			return 1;
		Sleep(200);
	}
	return 0;
}

static int spawn(const char *exe, char *cmd)
{
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	/* このコンソールやジョブから切り離す (ydk.exe が終わっても動き続ける) */
	if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si,
			    &pi) &&
	    !CreateProcessA(exe, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi))
		return -1;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return 0;
}

/* VcXsrv の場所: ydk.conf の vcxsrv、scoop、PATH、既定のインストール先の順 */
static int find_vcxsrv(const char *name, char *out, size_t n)
{
	if (ydkconf_path(name, "vcxsrv", out, n, 0))
		return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
	const char *home = getenv("USERPROFILE");
	if (home) {
		snprintf(out, n, "%s\\scoop\\apps\\vcxsrv\\current\\vcxsrv.exe", home);
		if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES)
			return 1;
	}
	if (SearchPathA(NULL, "vcxsrv.exe", NULL, (DWORD)n, out, NULL))
		return 1;
	snprintf(out, n, "C:\\Program Files\\VcXsrv\\vcxsrv.exe");
	return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
}

static void put16(FILE *f, unsigned v)
{
	fputc(v >> 8 & 0xff, f);
	fputc(v & 0xff, f);
}

/* Xauthority の形 (xauth add 127.0.0.1:N MIT-MAGIC-COOKIE-1 ... と同じ): family、アドレス、ディスプレイの番号、
 * 認証の名前、データ。長さは2バイトのビッグエンディアン。FamilyInternet (0) の 127.0.0.1 と、FamilyWild (65535。
 * どのホストにも当たる) の2つを書く。libxcb は 127.0.0.1 への TCP を「ローカル」とみなして FamilyLocal とホスト名で
 * 探すので、LKL の中のクライアントが同じファイルを XAUTHORITY で読むには Wild が要る */
static int write_xauth(const char *path, int display, const unsigned char *cookie)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	static const unsigned char addr[4] = {127, 0, 0, 1};
	char num[12]; /* int の符号と 10 桁 */
	snprintf(num, sizeof num, "%d", display);
	for (int wild = 0; wild < 2; wild++) {
		put16(f, wild ? 65535 : 0);
		put16(f, wild ? 0 : 4);
		if (!wild)
			fwrite(addr, 1, 4, f);
		put16(f, (unsigned)strlen(num));
		fputs(num, f);
		put16(f, 18);
		fputs("MIT-MAGIC-COOKIE-1", f);
		put16(f, 16);
		fwrite(cookie, 1, 16, f);
	}
	return fclose(f) ? -1 : 0;
}

static char *sdup(const char *s)
{
	char *p = malloc(strlen(s) + 1);
	strcpy(p, s);
	return p;
}

static int start_xfce(const char *name, const char *size, char **cmd)
{
	char vx[MAX_PATH];
	if (!find_vcxsrv(name, vx, sizeof vx)) {
		fprintf(stderr, "ydk: VcXsrv が見つかりません (scoop install vcxsrv で入れるか、別の場所にあるなら ydk.conf の vcxsrv = に書いてください)\n");
		return -1;
	}
	/* 空いているディスプレイ (VcXsrv は 6000 + 番号で待つ)。ydk.conf の desktop-display から */
	char v[16];
	int display = ydkconf_get(name, "desktop-display", v, sizeof v) ? atoi(v) : 1;
	if (display < 0)
		display = 1;
	while (listening(6000 + display) && display < 64)
		display++;
	unsigned char cookie[16];
	if (BCryptGenRandom(NULL, cookie, sizeof cookie, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
		fprintf(stderr, "ydk: 乱数を作れません\n");
		return -1;
	}
	char dir[MAX_PATH], auth[MAX_PATH + 32];
	const char *la = getenv("LOCALAPPDATA");
	snprintf(dir, sizeof dir, "%s\\ydk", la ? la : ".");
	CreateDirectoryA(dir, NULL);
	snprintf(auth, sizeof auth, "%s\\Xauthority-%d", dir, display);
	if (write_xauth(auth, display, cookie) < 0) {
		fprintf(stderr, "ydk: %s を書けません\n", auth);
		return -1;
	}
	char line[3 * MAX_PATH];
	snprintf(line, sizeof line, "\"%s\" :%d -screen 0 %s -clipboard -wgl -auth \"%s\" -listen tcp", vx, display, size,
		 auth);
	if (spawn(vx, line) < 0) {
		fprintf(stderr, "ydk: VcXsrv を起動できません (err %lu)\n", GetLastError());
		return -1;
	}
	if (!wait_listening(6000 + display, 10000)) {
		fprintf(stderr, "ydk: VcXsrv (:%d) が待ち受けを始めません\n", display);
		return -1;
	}
	char disp[32], hex[33];
	snprintf(disp, sizeof disp, "127.0.0.1:%d", display);
	for (int i = 0; i < 16; i++)
		sprintf(hex + 2 * i, "%02x", cookie[i]);
	cmd[0] = "xfce", cmd[1] = sdup(disp), cmd[2] = sdup(hex);
	fprintf(stderr, "ydk: XFCE を VcXsrv (:%d) に出します\n", display);
	return 3;
}

/*
 * apps: VcXsrv を -multiwindow で動かし、Linux の GUI のアプリを1つずつ Windows の窓に出す (WSLg に近い形)。
 * ディスプレイは ydk.conf の apps-display (既定 0) から空いているもの。認証のクッキーは
 * %LOCALAPPDATA%\ydk\Xauthority-apps-N に書き、LKL の中からは hostfs の /mnt/c/... で読む (XAUTHORITY)。
 * そのファイルがあって待ち受けているなら、もう動いているものを使う
 */
int desktop_apps_env(const char *name, char *disp, size_t dn, char *xauth, size_t xn)
{
	char v[16], dir[MAX_PATH], auth[MAX_PATH + 32];
	const char *la = getenv("LOCALAPPDATA");
	snprintf(dir, sizeof dir, "%s\\ydk", la ? la : ".");
	CreateDirectoryA(dir, NULL);
	int display = ydkconf_get(name, "apps-display", v, sizeof v) ? atoi(v) : 0;
	if (display < 0)
		display = 0;
	for (; display < 64; display++) {
		snprintf(auth, sizeof auth, "%s\\Xauthority-apps-%d", dir, display);
		int ours = GetFileAttributesA(auth) != INVALID_FILE_ATTRIBUTES;
		if (listening(6000 + display)) {
			if (ours)
				break; /* もう動いている */
			continue;  /* ほかの X サーバー */
		}
		char vx[MAX_PATH];
		if (!find_vcxsrv(name, vx, sizeof vx)) {
			fprintf(stderr, "ydk: VcXsrv が見つかりません (scoop install vcxsrv で入れるか、別の場所にあるなら ydk.conf の vcxsrv = に書いてください)\n");
			return -1;
		}
		unsigned char cookie[16];
		if (BCryptGenRandom(NULL, cookie, sizeof cookie, BCRYPT_USE_SYSTEM_PREFERRED_RNG) ||
		    write_xauth(auth, display, cookie) < 0) {
			fprintf(stderr, "ydk: %s を書けません\n", auth);
			return -1;
		}
		char line[3 * MAX_PATH];
		snprintf(line, sizeof line, "\"%s\" :%d -multiwindow -clipboard -wgl -auth \"%s\" -listen tcp", vx, display,
			 auth);
		if (spawn(vx, line) < 0 || !wait_listening(6000 + display, 10000)) {
			fprintf(stderr, "ydk: VcXsrv (:%d、-multiwindow) を起動できません\n", display);
			return -1;
		}
		break;
	}
	if (display == 64)
		return -1;
	snprintf(disp, dn, "DISPLAY=127.0.0.1:%d", display);
	/* C:\Users\x\... → /mnt/c/Users/x/... */
	int n = snprintf(xauth, xn, "XAUTHORITY=/mnt/%c%s", auth[0] | 0x20, auth + 2);
	for (int i = 0; i < n; i++)
		if (xauth[i] == '\\')
			xauth[i] = '/';
	return display;
}

/*
 * xfce で gui = win32-rail (win32-gpu-rail) のとき: ユーザーのディストリの Xwayland を、窓 1 枚の rootful の形
 * (-geometry、枠は libdecor) で Weston につなぎ、その中で XFCE のセッションを動かす。xfwm4 はこの Xwayland の中の
 * WM なので、Weston の XWM (:0) とはぶつからない。VcXsrv は要らない (internal/history/phase6.md の「Weston の中で XFCE」)。
 * 足りないものは出力を ydk に返して止まり、揃っていれば残りを setsid -f で切り離す ($1 は窓の大きさ、$2 は本体)
 */
static const char xfce_weston_launch[] =
	"for c in Xwayland startxfce4 dbus-launch xauth; do\n"
	"  command -v $c >/dev/null 2>&1 || { echo \"ydk: ディストリに $c がありません (sudo apt install xwayland xfce4 "
	"dbus-x11 xauth)\" >&2; exit 3; }\n"
	"done\n"
	"[ -n \"$WAYLAND_DISPLAY\" ] || { echo 'ydk: Weston の Wayland のソケットが見えません' >&2; exit 3; }\n"
	"mkdir -p \"$HOME/.cache\"\n"
	"exec setsid -f /bin/sh -c \"$2\" ydk-xfce \"$1\" </dev/null >>\"$HOME/.cache/ydk-desktop.log\" 2>&1\n";
/* 番号は lock とソケットの無いもの。GTK は WAYLAND_DISPLAY を外しても $XDG_RUNTIME_DIR/wayland-0 を見つけて
 * Wayland でつなぎ、xfce4-session がそのディスプレイ名を子に渡して xfwm4 などが落ちるので GDK_BACKEND=x11 */
static const char xfce_weston_body[] =
	"echo \"== $(date '+%F %T') XFCE を Weston の Xwayland のウィンドウに出します ($1)\"\n"
	"n=1\n"
	"while [ -e /tmp/.X$n-lock ] || [ -e /tmp/.X11-unix/X$n ]; do n=$((n+1)); done\n"
	"export XAUTHORITY=\"$HOME/.Xauthority\"\n"
	"xauth -f \"$XAUTHORITY\" add \":$n\" MIT-MAGIC-COOKIE-1 \"$(od -An -N16 -tx1 /dev/urandom | tr -d ' \\n')\"\n"
	"Xwayland \":$n\" -geometry \"$1\" -decorate -nolisten tcp -auth \"$XAUTHORITY\" &\n"
	"xw=$!\n"
	"i=0\n"
	"until [ -S \"/tmp/.X11-unix/X$n\" ]; do\n"
	"  if ! kill -0 $xw 2>/dev/null || [ $i -ge 100 ]; then echo \"Xwayland :$n が起動しません\"; kill $xw 2>/dev/null; "
	"exit 1; fi\n"
	"  i=$((i+1)); sleep 0.1\n"
	"done\n"
	"unset WAYLAND_DISPLAY\n"
	"export DISPLAY=\":$n\" GDK_BACKEND=x11 QT_QPA_PLATFORM=xcb\n"
	"dbus-launch --exit-with-session startxfce4\n"
	"kill $xw 2>/dev/null\n"
	"xauth -f \"$XAUTHORITY\" remove \":$n\"\n";

static int start_xfce_weston(const char *name, const char *gui, const char *size, char **v)
{
	if (desktop_win32rail_ensure(name, gui) != 0) {
		fprintf(stderr, "ydk: gui = %s の Weston を用意できません\n", gui);
		return -1;
	}
	v[0] = "/bin/sh", v[1] = "-c", v[2] = (char *)xfce_weston_launch, v[3] = "ydk-xfce", v[4] = sdup(size);
	v[5] = (char *)xfce_weston_body;
	fprintf(stderr, "ydk: XFCE を gui = %s の Weston に、Xwayland のウィンドウ 1 枚で出します (ログは ~/.cache/ydk-desktop.log)\n",
		gui);
	return 6;
}

int desktop_start(const char *name, const char *mode, const char **user, char ***cmdv, int *cmdc, int *system)
{
	*system = 0;
	if (!strcmp(mode, "apps")) {
		char d[64], x[MAX_PATH + 64];
		cur_mode = mode;
		int display = desktop_apps_env(name, d, sizeof d, x, sizeof x);
		if (display < 0)
			return -1;
		fprintf(stderr, "ydk: VcXsrv (:%d) でアプリを1つずつウィンドウに出します。ydk.conf に gui = apps と書けば、ydk のたびに "
				"DISPLAY が入ります (例: ydk mousepad)\n", display);
		return 1;
	}
	if (!strcmp(mode, "rail")) {
		/* ydkg-weston -r は Wayland と X の待ち受けができるまで待ってから終わる (setsid -f にしない) */
		static char *rv[] = {"/usr/local/sbin/ydkg-weston", "-r"};
		cur_mode = mode;
		*user = "";
		*cmdv = rv;
		*cmdc = 2;
		*system = 1;
		return 0;
	}
	char size[32];
	cur_mode = mode;
	if (!ydkconf_get(name, "desktop-size", size, sizeof size) || !*size)
		strcpy(size, "1600x900");
	strcpy(cur_size, size);
	static char *v[8];
	if (!strcmp(mode, "weston")) {
		snprintf(cur_name, sizeof cur_name, "%s", name ? name : "");
		char sc[16];
		if (ydkconf_get(name, "desktop-scale", sc, sizeof sc) && strcmp(sc, "auto")) {
			cur_scale = atoi(sc);
			if (cur_scale < 1 || cur_scale > 5) {
				fprintf(stderr, "ydk: ydk.conf の desktop-scale には auto か 1〜5 を書いてください (%s)\n", sc);
				return -1;
			}
		}
		/* システムディストリで root で動かす (ydkg-weston が ydkg に切り替え、Weston を別のセッションで動かす。もう
		 * 動いていれば何もしない)。-u は使わない。Windows の 127.0.0.1:3390 はいつも ydkd が待つ (src/ydkd/rdp.c)
		 * ので、待ち受けの有無では Weston が動いているかは分からない。rail の形が動いていれば ydkg-weston が 3 で
		 * 終わり、desktop_finish はつながない */
		*user = "";
		v[0] = "/usr/local/sbin/ydkg-weston", v[1] = sdup(size);
		*cmdv = v;
		*cmdc = 2;
		*system = 1;
		return 0;
	}
	if (!**user) {
		static char du[64];
		*user = ydkconf_get(name, "desktop-user", du, sizeof du) && *du ? du : "user";
	}
	char gui[16];
	if (ydkconf_get(name, "gui", gui, sizeof gui) && desktop_is_win32rail(gui)) {
		int n = start_xfce_weston(name, gui, size, v);
		if (n < 0)
			return -1;
		*cmdv = v;
		*cmdc = n;
		return 0;
	}
	char *args[3];
	int n = start_xfce(name, size, args);
	if (n < 0)
		return -1;
	v[0] = "/usr/bin/setsid", v[1] = "-f", v[2] = "/usr/local/bin/ydk-desktop";
	for (int i = 0; i < n; i++)
		v[3 + i] = args[i];
	*cmdv = v;
	*cmdc = 3 + n;
	return 0;
}

/* ydk-start-session (system.img の /opt/ydk/bin。tools/image/system-setup.sh) が窓 1 枚で動かすセッションのコマンド。
 * 最初の語の名前 (パスを除いたもの) で見る。Wayland か X かは ydk-start-session がセッションの .desktop から決める */
static const char *const session_cmds[] = {
	/* Wayland のコンポジタ */
	"Hyprland", "hyprland", "start-hyprland", "sway", "labwc", "niri", "niri-session", "river", "wayfire", "cage",
	"kwin_wayland", "startplasma-wayland", "weston", "hikari", "dwl", "mango",
	/* X のセッションとウィンドウマネージャ */
	"startxfce4", "xfce4-session", "startplasma-x11", "startlxde", "lxsession", "startlxqt", "lxqt-session",
	"mate-session", "cinnamon-session", "openbox-session", "i3", "awesome", "startfluxbox", "icewm-session", "jwm",
	"xmonad", "dwm", "bspwm", "herbstluftwm", "spectrwm", "fvwm3", "enlightenment_start",
};

#define YDK_SESSION "/mnt/ydkg/distro/opt/ydk/bin/ydk-start-session"

int desktop_session_wrap(const char *name, char ***cmdv, int *cmdc)
{
	if (*cmdc < 1)
		return 0;
	char v[16];
	if (ydkconf_get(name, "gui-session", v, sizeof v)) {
		if (!strcmp(v, "off"))
			return 0;
		if (strcmp(v, "auto"))
			fprintf(stderr, "ydk: ydk.conf の gui-session には auto か off を書いてください (%s)。auto にします\n", v);
	}
	const char *c = (*cmdv)[0], *b = strrchr(c, '/');
	b = b ? b + 1 : c;
	int hit = 0;
	for (size_t i = 0; i < sizeof session_cmds / sizeof session_cmds[0] && !hit; i++)
		hit = !strcmp(b, session_cmds[i]);
	if (!hit)
		return 0;
	char **nv = malloc((size_t)(*cmdc + 3) * sizeof *nv);
	if (!nv)
		return 0;
	nv[0] = YDK_SESSION, nv[1] = "--exec";
	for (int i = 0; i < *cmdc; i++)
		nv[2 + i] = (*cmdv)[i];
	nv[*cmdc + 2] = NULL;
	*cmdv = nv;
	*cmdc += 2;
	fprintf(stderr, "ydk: %s をデスクトップのセッションとして、Weston のウィンドウ 1 枚の中で動かします (ydk-start-session。"
			"やめるなら ydk.conf に gui-session = off)\n", b);
	return 1;
}

/* ydkrdp.exe -r は窓を出さず、Linux のアプリの窓を 1 枚ずつ出す。mstsc で RemoteApp の形にするには .rdp ファイルが
 * 要り、開くたびに確認が出るので、ydkrdp.exe が無ければ使えないことにする */
static int finish_rail(void)
{
	if (rail_connected())
		return 0;
	if (!wait_listening(RDP_PORT, 30000)) {
		fprintf(stderr, "ydk: ydkd が 127.0.0.1:%d で待っていません (ydkd のログを見てください)\n", RDP_PORT);
		return 1;
	}
	char exe[MAX_PATH], cmd[MAX_PATH + 32];
	if (beside_exe("ydkrdp.exe", exe, sizeof exe) || GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
		fprintf(stderr, "ydk: ydk.exe と同じフォルダに ydkrdp.exe がありません (rail は ydkrdp.exe で出します)\n");
		return 1;
	}
	snprintf(cmd, sizeof cmd, "\"%s\" -r -p %d", exe, RDP_PORT);
	if (spawn(exe, cmd) < 0) {
		fprintf(stderr, "ydk: ydkrdp.exe を起動できません (err %lu)\n", GetLastError());
		return 1;
	}
	/* つないでから Weston が窓を送るまでに出したアプリの窓も、つないだ時に送られる */
	for (int t = 0; t < 10000 && !rail_connected(); t += 100)
		Sleep(100);
	return 0;
}

int desktop_finish(int code)
{
	if (code)
		return code;
	if (!strcmp(cur_mode, "rail"))
		return finish_rail();
	if (!strcmp(cur_mode, "weston")) {
		/* 待っているのは ydkd (Weston が起動しきる前に mstsc がつないでも、ydkd が Weston を待って中継する) */
		if (!wait_listening(RDP_PORT, 30000)) {
			fprintf(stderr, "ydk: ydkd が 127.0.0.1:%d で待っていません (ydkd のログを見てください)\n", RDP_PORT);
			return 1;
		}
		int w = 1600, h = 900;
		sscanf(cur_size, "%dx%d", &w, &h);
		/* ydkrdp.exe (RDP の ActiveX の窓)。mstsc.exe はマウスの動きを 100 ms ためてから送り、Weston はカーソルを
		 * 自分で描くので、カーソルもウィンドウの移動も 1 秒に約 9 回しか進まない。ydkrdp.exe が無いときだけ使う */
		char exe[MAX_PATH], cmd[MAX_PATH + 160];
		const char *via = "ydkrdp";
		if (beside_exe("ydkrdp.exe", exe, sizeof exe) == 0 && GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES) {
			snprintf(cmd, sizeof cmd, "\"%s\" -p %d -s %dx%d -z %d -n \"%s\"", exe, RDP_PORT, w, h, cur_scale, cur_name);
			if (spawn(exe, cmd) < 0) {
				fprintf(stderr, "ydk: ydkrdp.exe を起動できません (err %lu)。mstsc を使います\n", GetLastError());
				via = NULL;
			}
		} else {
			fprintf(stderr, "ydk: ydk.exe と同じフォルダに ydkrdp.exe が無いので mstsc を使います (マウスの動きが 100 ms "
					"ごとになります)\n");
			via = NULL;
		}
		if (!via) {
			/* .rdp ファイルにすると、Windows が開くたびに確認を出す (署名の無い .rdp) ので、引数で渡す */
			snprintf(cmd, sizeof cmd, "mstsc.exe /v:127.0.0.1:%d /w:%d /h:%d", RDP_PORT, w, h);
			if (spawn(NULL, cmd) < 0) {
				fprintf(stderr, "ydk: mstsc を起動できません (err %lu)\n", GetLastError());
				return 1;
			}
			via = "mstsc";
		}
		fprintf(stderr, "ydk: %s で 127.0.0.1:%d に接続しました。証明書の警告は「今後確認しない」に印を付けて「はい」"
				"で進めると、次からは出ません\n",
			via, RDP_PORT);
	}
	return 0;
}
