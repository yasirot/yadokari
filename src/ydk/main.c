/*
 * ydk.exe - 常駐の ydkd (ydkd serve) で Linux のコマンドを動かす (wsl.exe に当たる。Phase 3d)
 *
 * 使い方: ydk [-n 名前] [-u ユーザー] [--cd ディレクトリ] [-e 名前=値]... [--no-tty]
 *             [--image rootfs.img] [--] [コマンド [引数...]]
 *         ydk [-n 名前] --shutdown
 *         ydk [-n 名前] --reset-upper | --commit-upper [--yes]   (ydk.conf の upper。src/ydkd/upper.c)
 *         ydk --list
 *         ydk [-n 名前] [-u ユーザー] --desktop [xfce|weston|apps]   (desktop.c)
 *         ydk [-n 名前] --system [コマンド [引数...]]   (システムディストリで root として。wsl --system と同じ)
 *         ydk --import 名前 置き場 元 | --install ディストリ | --unregister 名前   (distro.c。wsl と同じ)
 *         ydk --new-disk ファイル [--size GB]   (ext4 の空のディスク。distro.c)
 *         ydk --setup [--force]   (システムディストリ system.img を組み立てる。sysimg.c)
 *
 * コマンドが無ければユーザーのシェルをログインシェルとして動かす。標準入出力がどちらもコンソールなら
 * LKL の pty を端末にし (行編集、ジョブ制御、全画面のプログラム)、そうでなければパイプで中継する。
 * 終了コードはそのコマンドのもの (シグナルで終われば 128 + 番号)。
 * 名前は -n、ホストの ydk.conf の [ydk] default、"default" の順。ydkd が動いていなければ `ydkd serve --name 名前`
 * を起動する。ydkd は ydk.conf の [名前] の設定 (image、net、disk など) で動く。--image (または環境変数 YDK_IMAGE)
 * があれば、イメージはそちら (src/conf/conf.h、internal/history/usability.md)。
 */
#include <windows.h>
#include <aclapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../lkc.h"
#include "../conf/conf.h"
#include "desktop.h"
#include "distro.h"

static HANDLE pipe_h, con_in, con_out;
static SRWLOCK wlock = SRWLOCK_INIT;
static int tty;
static DWORD saved_in_mode, saved_out_mode;
static UINT saved_cp, saved_out_cp;

static int pipe_io(void *buf, DWORD len, int write)
{
	char *p = buf;
	while (len) {
		OVERLAPPED ov;
		memset(&ov, 0, sizeof ov);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		DWORD done = 0;
		BOOL ok = write ? WriteFile(pipe_h, p, len, NULL, &ov) : ReadFile(pipe_h, p, len, NULL, &ov);
		if (ok || GetLastError() == ERROR_IO_PENDING)
			ok = GetOverlappedResult(pipe_h, &ov, &done, TRUE);
		CloseHandle(ov.hEvent);
		if (!ok || !done)
			return -1;
		p += done;
		len -= done;
	}
	return 0;
}

static int send_frame(uint32_t type, const void *data, uint32_t len)
{
	struct lkc_hdr hd = {type, len};
	AcquireSRWLockExclusive(&wlock);
	int r = pipe_io(&hd, sizeof hd, 1);
	if (!r && len)
		r = pipe_io((void *)data, len, 1);
	ReleaseSRWLockExclusive(&wlock);
	return r;
}

static void restore_console(void)
{
	if (!tty)
		return;
	SetConsoleMode(con_in, saved_in_mode);
	SetConsoleMode(con_out, saved_out_mode);
	SetConsoleCP(saved_cp);
	SetConsoleOutputCP(saved_out_cp);
}

static void win_size(uint16_t *rows, uint16_t *cols)
{
	CONSOLE_SCREEN_BUFFER_INFO bi;
	*rows = 25, *cols = 80;
	if (GetConsoleScreenBufferInfo(con_out, &bi)) {
		*rows = (uint16_t)(bi.srWindow.Bottom - bi.srWindow.Top + 1);
		*cols = (uint16_t)(bi.srWindow.Right - bi.srWindow.Left + 1);
	}
}

/* --- 入力 ------------------------------------------------------------------------ */
/* 端末: キー入力を UTF-8 にして送る (VT 入力モードなので矢印キーなどはエスケープシーケンス、Ctrl-C は 0x03) */
static DWORD WINAPI tty_input(void *arg)
{
	(void)arg;
	INPUT_RECORD rec[64];
	char buf[64 * 4 * 4];
	WCHAR hi = 0;
	for (;;) {
		DWORD n;
		if (!ReadConsoleInputW(con_in, rec, 64, &n))
			break;
		int len = 0, resized = 0;
		for (DWORD i = 0; i < n; i++) {
			if (rec[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
				resized = 1;
				continue;
			}
			if (rec[i].EventType != KEY_EVENT || !rec[i].Event.KeyEvent.bKeyDown)
				continue;
			WCHAR c = rec[i].Event.KeyEvent.uChar.UnicodeChar;
			if (!c)
				continue;
			unsigned cp = c;
			if (c >= 0xd800 && c < 0xdc00) {
				hi = c;
				continue;
			}
			if (c >= 0xdc00 && c < 0xe000) {
				if (!hi)
					continue;
				cp = 0x10000 + ((hi - 0xd800) << 10) + (c - 0xdc00);
				hi = 0;
			}
			for (WORD r = rec[i].Event.KeyEvent.wRepeatCount ? rec[i].Event.KeyEvent.wRepeatCount : 1;
			     r > 0 && len < (int)sizeof buf - 4; r--) {
				if (cp < 0x80) {
					buf[len++] = (char)cp;
				} else if (cp < 0x800) {
					buf[len++] = (char)(0xc0 | cp >> 6);
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				} else if (cp < 0x10000) {
					buf[len++] = (char)(0xe0 | cp >> 12);
					buf[len++] = (char)(0x80 | (cp >> 6 & 0x3f));
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				} else {
					buf[len++] = (char)(0xf0 | cp >> 18);
					buf[len++] = (char)(0x80 | (cp >> 12 & 0x3f));
					buf[len++] = (char)(0x80 | (cp >> 6 & 0x3f));
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				}
			}
		}
		if (resized) {
			uint16_t ws[2];
			win_size(&ws[0], &ws[1]);
			send_frame(LKC_RESIZE, ws, sizeof ws);
		}
		if (len && send_frame(LKC_STDIN, buf, len))
			break;
	}
	return 0;
}

/* パイプ: 標準入力をそのまま送る。コンソールから読むときは CRLF を LF にする */
static DWORD WINAPI pipe_input(void *arg)
{
	(void)arg;
	HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
	DWORD m;
	int console = GetConsoleMode(h, &m);
	char buf[16384];
	for (;;) {
		DWORD n;
		if (!ReadFile(h, buf, sizeof buf, &n, NULL) || n == 0)
			break;
		if (console) {
			DWORD j = 0;
			for (DWORD i = 0; i < n; i++)
				if (buf[i] != '\r')
					buf[j++] = buf[i];
			n = j;
		}
		if (n && send_frame(LKC_STDIN, buf, n))
			return 0;
	}
	send_frame(LKC_STDIN_EOF, NULL, 0);
	return 0;
}

static BOOL WINAPI on_ctrl(DWORD type)
{
	if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
		uint32_t sig = 2; /* SIGINT */
		send_frame(LKC_SIGNAL, &sig, 4);
		return TRUE;
	}
	return FALSE;
}

/* --- つなぐ ----------------------------------------------------------------------- */
/* ANSI のコードページのパス → 表示用の UTF-8 (メッセージは UTF-8。console_utf8)。1回の printf に1つだけ使う */
static const char *acp_to_utf8(const char *s)
{
	static char out[MAX_PATH * 3];
	wchar_t w[MAX_PATH * 2];
	if (!MultiByteToWideChar(CP_ACP, 0, s, -1, w, MAX_PATH * 2) ||
	    !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, sizeof out, NULL, NULL))
		return s;
	return out;
}

/* 起動した ydkd のログ (rootfs.img.log) の最後の数行を標準エラーに出す */
static void show_log_tail(const char *log)
{
	FILE *f = fopen(log, "rb");
	if (!f)
		return;
	char buf[2048];
	fseek(f, 0, SEEK_END);
	long size = ftell(f), off = size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0;
	fseek(f, off, SEEK_SET);
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	/* 最後の 5 行 */
	char *p = buf + n;
	for (int lines = 0; p > buf; p--)
		if (p[-1] == '\n' && p < buf + n && ++lines >= 5)
			break;
	fprintf(stderr, "%s", p);
}

static HANDLE server_proc;
static char server_log[MAX_PATH + 8];

/*
 * 起動のしかた: img (--image) があればそのイメージ、無ければ ydk.conf の [名前] の image。ログは ydk.conf の log か、
 * イメージと同じ場所の .log。どちらのイメージも無ければ起動できない (0 を返す)
 */
static char start_img[MAX_PATH], start_log[MAX_PATH + 8];
static int img_given;
int ydk_no_upper; /* --no-upper: ydk.conf の upper を重ねずに起動する (ydkd serve --no-upper。desktop.h) */

static int can_start(const char *name, const char *img)
{
	if (img) {
		if (!GetFullPathNameA(img, sizeof start_img, start_img, NULL))
			return 0;
		img_given = 1;
	} else if (!ydkconf_path(name, "image", start_img, sizeof start_img, 0))
		return 0;
	if (!ydkconf_path(name, "log", start_log, sizeof start_log, 0))
		snprintf(start_log, sizeof start_log, "%s.log", start_img);
	return 1;
}

static int start_server(const char *name)
{
	char exe[MAX_PATH], cmd[3 * MAX_PATH + 128];
	DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
	char *slash = strrchr(exe, '\\');
	if (!n || !slash)
		return -1;
	snprintf(server_log, sizeof server_log, "%s", start_log);
	sysimg_hint(name);
	strcpy(slash + 1, "ydkd.exe");
	/* ydk.conf の残り (net、disk、pipe、boot) は ydkd が読む */
	int len = snprintf(cmd, sizeof cmd, "\"%s\" serve --name %s --log \"%s\"", exe, name, start_log);
	if (ydk_no_upper)
		len += snprintf(cmd + len, sizeof cmd - len, " --no-upper");
	if (img_given)
		snprintf(cmd + len, sizeof cmd - len, " \"%s\"", start_img);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	/* このコンソールやジョブから切り離す (ydk.exe が終わっても動き続ける) */
	if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE,
			    DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si,
			    &pi) &&
	    !CreateProcessA(exe, cmd, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si,
			    &pi)) {
		fprintf(stderr, "ydk: ydkd を起動できません (err %lu)\n", GetLastError());
		return -1;
	}
	CloseHandle(pi.hThread);
	server_proc = pi.hProcess; /* すぐ終わったら (イメージを開けないなど) 待つのをやめる */
	return 0;
}

/* パイプの持ち主が自分か、Administrators か SYSTEM か (管理者として動かした ydkd の持ち主は Administrators。
 * ほかの一般のユーザーは、持ち主を自分以外にできない) */
static int pipe_owner_ok(HANDLE h)
{
	PSID owner = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	if (GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) != ERROR_SUCCESS)
		return 0;
	int ok = IsWellKnownSid(owner, WinBuiltinAdministratorsSid) || IsWellKnownSid(owner, WinLocalSystemSid);
	HANDLE tok;
	char tu[256];
	DWORD n;
	if (!ok && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		if (GetTokenInformation(tok, TokenUser, tu, sizeof tu, &n))
			ok = EqualSid(owner, ((TOKEN_USER *)tu)->User.Sid);
		CloseHandle(tok);
	}
	LocalFree(sd);
	return ok;
}

/*
 * ydkd のパイプを開く。ほかのユーザーが同じ名前のパイプを先に作っていると、コマンドや入力 (パスワードも) をそこへ
 * 送ってしまうので、持ち主を確かめる。相手に自分のなりすましも許さない (SECURITY_IDENTIFICATION)。
 * 持ち主が違えば ERROR_ACCESS_DENIED
 */
static HANDLE open_ydkd_pipe(const char *path)
{
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
			       FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
	if (h == INVALID_HANDLE_VALUE || pipe_owner_ok(h))
		return h;
	CloseHandle(h);
	fprintf(stderr, "ydk: %s の持ち主が自分のユーザーではないため、接続しません (ほかのユーザーが同じ名前のパイプを作っている可能性があります)\n",
		path);
	SetLastError(ERROR_ACCESS_DENIED);
	return INVALID_HANDLE_VALUE;
}

static HANDLE connect_pipe(const char *name, int start)
{
	char path[300];
	snprintf(path, sizeof path, LKC_PIPE_FMT, name);
	int started = 0;
	for (int i = 0; i < 300; i++) {
		HANDLE h = open_ydkd_pipe(path);
		if (h != INVALID_HANDLE_VALUE)
			return h;
		DWORD e = GetLastError();
		if (e == ERROR_PIPE_BUSY) {
			WaitNamedPipeA(path, 1000);
			continue;
		}
		if (e != ERROR_FILE_NOT_FOUND)
			break;
		if (!start)
			break;
		if (!started) {
			if (start_server(name) < 0)
				return INVALID_HANDLE_VALUE;
			started = 1;
		}
		if (server_proc && WaitForSingleObject(server_proc, 100) == WAIT_OBJECT_0) {
			/* パイプを作る前に終わった。もう一度だけ見てから (終わる直前に別の ydkd が作ったかもしれない) */
			h = open_ydkd_pipe(path);
			if (h != INVALID_HANDLE_VALUE)
				return h;
			fprintf(stderr, "ydk: ydkd (%s) が起動してすぐ終了しました。ログ %s:\n", name, acp_to_utf8(server_log));
			show_log_tail(server_log);
			fprintf(stderr, "(イメージを別の ydkd などが使っていると開けません: err 32)\n");
			return INVALID_HANDLE_VALUE;
		}
		if (!server_proc)
			Sleep(100);
	}
	if (!start)
		fprintf(stderr, "ydk: ydkd (%s) が動いていません。%s の [%s] に image = を書くか、--image rootfs.img を付けてください"
			" (ydkd serve で起動しても構いません)\n", name, acp_to_utf8(ydkconf_file()), name);
	else
		fprintf(stderr, "ydk: ydkd (%s) に接続できません (err %lu)\n", name, GetLastError());
	return INVALID_HANDLE_VALUE;
}

/* メッセージは UTF-8。標準エラーがコンソールなら、終わるまで出力のコードページを UTF-8 にする (CP932 のままだと
 * 文字化けする)。pty で使うときは下で入力も UTF-8 にして、restore_console が戻す */
static UINT orig_out_cp;

static void restore_out_cp(void)
{
	if (orig_out_cp)
		SetConsoleOutputCP(orig_out_cp);
}

static void console_utf8(void)
{
	DWORD m;
	if (!GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &m) && !GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &m))
		return;
	UINT cp = GetConsoleOutputCP();
	if (cp == CP_UTF8)
		return;
	orig_out_cp = cp;
	SetConsoleOutputCP(CP_UTF8);
	atexit(restore_out_cp);
}

static void usage(void)
{
	fprintf(stderr, "使い方: ydk [-n 名前] [-u ユーザー] [--cd ディレクトリ] [-e 名前=値]... [--no-tty]\n"
			"           [--image rootfs.img] [--] [コマンド [引数...]]\n"
			"       ydk [-n 名前] --shutdown\n"
			"       ydk [-n 名前] --no-upper [...]   (ydk.conf の upper を重ねずに、元の root で起動します)\n"
			"       ydk [-n 名前] --reset-upper [--yes]    (止まっているときに、上の層 (upper) を空にします)\n"
			"       ydk [-n 名前] --commit-upper [--yes]   (止まっているときに、上の層の中身を元の root に書き込みます)\n"
			"       ydk [-n 名前] --ps       (Linux のプロセスと ydkproc の Windows の pid の一覧)\n"
			"       ydk --list               (ydk.conf の名前と、動いている ydkd)\n"
			"       ydk [-n 名前] [-u ユーザー] --desktop [xfce|weston|apps]   (デスクトップを Windows に出します)\n"
			"       ydk [-n 名前] --system [コマンド [引数...]]   (システムディストリ system.img で root として)\n"
			"       ydk --import 名前 置き場 元 [--size GB] [--vhdx | --dir]   (元: Windows の tar、https://...、docker://イメージ:タグ。\n"
			"                 置き場は --install の --location と同じ)\n"
			"       ydk --install ディストリ [--name 名前] [--location 置き場] [--size GB] [--vhdx | --dir]   (ydk --install --list)\n"
			"                 (置き場: D:\\vm\\ubuntu.vhdx のように .img か .vhdx のファイル名ならそのファイルに、フォルダならその中の\n"
			"                  名前.img に作ります。省くと %%LOCALAPPDATA%%\\ydk\\distros。.vhdx は使った分の大きさになります。\n"
			"                  --vhdx: フォルダのときに 名前.vhdx に。--dir: 置き場\\rootfs のフォルダに展開します)\n"
			"       ydk --new-disk ファイル [--size GB]   (ext4 の空のディスク。.vhdx なら使った分の大きさ。ydk.conf の disk = に)\n"
			"       ydk --setup [--force]   (システムディストリ system.img を組み立てます。--install などは、無ければ自動で行います)\n"
			"       ydk --unregister 名前 [--yes]   (止めて、イメージと ydk.conf の節を削除します)\n"
			"設定: %s\n", acp_to_utf8(ydkconf_file()));
	exit(2);
}

/* --list: ydk.conf の節と、動いている ydkd (名前付きパイプ ydkd-<名前>)。既定の名前に * を付ける */
static int list(void)
{
	char running[64][MAX_PATH]; /* パイプの名前を切り詰めると、ydk.conf の名前と比べられない */
	int nrun = 0;
	WIN32_FIND_DATAA fd;
	HANDLE f = FindFirstFileA("\\\\.\\pipe\\*", &fd);
	if (f != INVALID_HANDLE_VALUE) {
		do
			if (!_strnicmp(fd.cFileName, "ydkd-", 5) && nrun < 64) {
				int dup = 0; /* 待ち受けのインスタンスが複数あっても1つに */
				for (int i = 0; i < nrun; i++)
					dup |= !_stricmp(running[i], fd.cFileName + 5);
				if (!dup && snprintf(running[nrun], sizeof running[0], "%s", fd.cFileName + 5) <
						    (int)sizeof running[0])
					nrun++;
			}
		while (FindNextFileA(f, &fd));
		FindClose(f);
	}
	const char *def = ydkconf_default_name(), *text = ydkconf_text(), *pos = text;
	char sec[128], img[MAX_PATH];
	int shown[64] = {0};
	printf("  %-16s %-8s %s\n", "NAME", "STATE", "IMAGE");
	while (pos && ini_next_section(&pos, sec, sizeof sec)) {
		if (!_stricmp(sec, "ydk"))
			continue;
		int run = 0;
		for (int i = 0; i < nrun; i++)
			if (!_stricmp(running[i], sec))
				run = 1, shown[i] = 1;
		if (!ydkconf_path(sec, "image", img, sizeof img, 0))
			strcpy(img, "-");
		printf("%c %-16s %-8s %s\n", _stricmp(sec, def) ? ' ' : '*', sec, run ? "Running" : "Stopped",
		       acp_to_utf8(img));
	}
	/* ydk.conf に無い名前で動いているもの (ydkd serve で起動したもの) */
	for (int i = 0; i < nrun; i++)
		if (!shown[i])
			printf("%c %-16s %-8s %s\n", _stricmp(running[i], def) ? ' ' : '*', running[i], "Running",
			       "(ydk.conf に無い)");
	if (!text)
		fprintf(stderr, "(%s がありません)\n", acp_to_utf8(ydkconf_file()));
	return 0;
}

/*
 * 引数を UTF-8 にする (Linux に渡すコマンドと -e、-u、--cd)。main の argv は ANSI のコードページ (CP932 など) なので、
 * 日本語の引数が化けていた。ワイド文字のコマンドラインから作る (数が合わなければ NULL)
 */
static char **utf8_argv(int argc)
{
	int n = 0;
	wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
	if (!w || n != argc)
		return NULL;
	char **v = calloc(argc + 1, sizeof *v);
	for (int i = 0; i < argc; i++) {
		int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
		v[i] = malloc(len > 0 ? len : 1);
		if (len <= 0 || !WideCharToMultiByte(CP_UTF8, 0, w[i], -1, v[i], len, NULL, NULL))
			v[i][0] = 0;
	}
	LocalFree(w);
	return v;
}

/* Windows のパス (X:\... か X:/...) を Linux のパス (/mnt/x/...) にして o[*ol] から足す。ほか (相対、UNC、X: だけ) は
 * 変換できない (WSL2 と同じ): -1 */
static int wslenv_path(char *o, size_t *ol, const char *w, size_t n)
{
	if (n < 3 || !((w[0] | 0x20) >= 'a' && (w[0] | 0x20) <= 'z') || w[1] != ':' || (w[2] != '\\' && w[2] != '/'))
		return -1;
	*ol += (size_t)sprintf(o + *ol, "/mnt/%c", w[0] | 0x20);
	for (size_t i = 2; i < n; i++)
		o[(*ol)++] = w[i] == '\\' ? '/' : w[i];
	return 0;
}

/* 変換できなかったパス: UNC のときだけ知らせる (WSL2 と同じ。相対パスと X: だけのものは黙って捨てる) */
static void wslenv_warn(const char *name, const char *w, size_t n)
{
	if (n >= 2 && w[0] == '\\' && w[1] == '\\')
		fprintf(stderr, "ydk: WSLENV: %s の %.*s を Linux のパスにできません\n", name, (int)n, w);
}

/*
 * WSLENV (WSL と同じ形): ':' で区切った「名前[/フラグ]」に挙がった Windows の環境変数を、Linux のコマンドに渡す。
 * フラグ: p は値を Linux のパスにする、l は ';' 区切りのパスの一覧を 1 つずつ Linux のパスにして ':' でつなぐ、
 * u は Windows から Linux へだけ、w は Linux から Windows へだけ (ここでは渡さない)。WSLENV そのものも渡す。
 * Windows に無い変数は空で渡す (WSL2 と同じ)。env の前に足す (-e のほうが後で勝つ)。足した後の数を返す
 */
static int wslenv_env(const char **env, int envc, int max)
{
	DWORD n = GetEnvironmentVariableW(L"WSLENV", NULL, 0);
	if (!n)
		return envc;
	const char *add[256];
	int na = 0;
	char *list = NULL;
	wchar_t *wl = malloc(n * sizeof *wl);
	if (wl && GetEnvironmentVariableW(L"WSLENV", wl, n) < n) {
		int ul = WideCharToMultiByte(CP_UTF8, 0, wl, -1, NULL, 0, NULL, NULL);
		list = ul > 0 ? malloc(ul) : NULL;
		if (list && WideCharToMultiByte(CP_UTF8, 0, wl, -1, list, ul, NULL, NULL) == ul) {
			char *kv = malloc(ul + 7);
			sprintf(kv, "WSLENV=%s", list);
			add[na++] = kv;
		} else {
			free(list);
			list = NULL;
		}
	}
	free(wl);
	for (char *q = list, *next; q && na < max - envc; q = next) {
		next = strchr(q, ':');
		if (next)
			*next++ = 0;
		char *f = strchr(q, '/');
		if (f)
			*f++ = 0;
		if (!*q || strchr(q, '=') || !_stricmp(q, "WSLENV") || (f && strchr(f, 'w')))
			continue;
		int path = f && strchr(f, 'p'), plist = f && strchr(f, 'l');
		int wn = MultiByteToWideChar(CP_UTF8, 0, q, -1, NULL, 0);
		wchar_t *wname = wn > 0 ? malloc(wn * sizeof *wname) : NULL;
		DWORD vn = 0;
		if (wname && MultiByteToWideChar(CP_UTF8, 0, q, -1, wname, wn) == wn)
			vn = GetEnvironmentVariableW(wname, NULL, 0);
		wchar_t *wv = vn ? malloc(vn * sizeof *wv) : NULL;
		char *v = NULL;
		if (wv && GetEnvironmentVariableW(wname, wv, vn) < vn) {
			int ul = WideCharToMultiByte(CP_UTF8, 0, wv, -1, NULL, 0, NULL, NULL);
			v = ul > 0 ? malloc(ul) : NULL;
			if (v && WideCharToMultiByte(CP_UTF8, 0, wv, -1, v, ul, NULL, NULL) != ul)
				free(v), v = NULL;
		}
		free(wname), free(wv);
		if (!v) {
			/* Windows に無い変数は空で渡す (WSL2 と同じ) */
			char *kv = malloc(strlen(q) + 2);
			sprintf(kv, "%s=", q);
			add[na++] = kv;
			continue;
		}
		/* パスは X: が /mnt/x になって、要素ごとに 4 バイト長くなる */
		size_t vl = strlen(v), ol = 0, start;
		char *kv = malloc(strlen(q) + 2 + vl * 5 + 8);
		ol = start = (size_t)sprintf(kv, "%s=", q);
		int keep = 1;
		if (plist) {
			/* 空の要素と変換できない要素は捨てる。1 つも残らなければ変数ごと渡さない (WSL2 と同じ) */
			for (char *s = v, *sn; s; s = sn) {
				sn = strchr(s, ';');
				size_t sl = sn ? (size_t)(sn - s) : strlen(s);
				if (sn)
					sn++;
				if (!sl)
					continue;
				size_t before = ol;
				if (ol > start)
					kv[ol++] = ':';
				if (wslenv_path(kv, &ol, s, sl) < 0) {
					ol = before;
					wslenv_warn(q, s, sl);
				}
			}
			keep = ol > start;
		} else if (path) {
			if (wslenv_path(kv, &ol, v, vl) < 0) {
				wslenv_warn(q, v, vl);
				keep = 0;
			}
		} else {
			memcpy(kv + ol, v, vl);
			ol += vl;
		}
		kv[ol] = 0;
		free(v);
		if (keep)
			add[na++] = kv;
		else
			free(kv);
	}
	free(list);
	if (!na)
		return envc;
	if (na > max - envc)
		na = max - envc;
	memmove(env + na, env, envc * sizeof *env);
	memcpy(env, add, na * sizeof *env);
	return envc + na;
}

/* --unregister: 動いていれば止め、イメージ (と既定の場所のログ) と ydk.conf の [名前] を消す */
static int unregister(const char *name, int yes)
{
	char img[MAX_PATH], path[300];
	if (!ydkconf_has_section(name)) {
		fprintf(stderr, "ydk: [%s] は %s にありません\n", name, acp_to_utf8(ydkconf_file()));
		return 1;
	}
	int has_img = ydkconf_path(name, "image", img, sizeof img, 0);
	DWORD at = has_img ? GetFileAttributesA(img) : INVALID_FILE_ATTRIBUTES;
	int is_dir = at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY);
	if (!yes) {
		if (at == INVALID_FILE_ATTRIBUTES)
			fprintf(stderr, "[%s] を ydk.conf から削除します (イメージはありません)。", name);
		else if (is_dir)
			fprintf(stderr, "[%s] を ydk.conf から削除します (ディレクトリの rootfs %s は削除しません)。", name, acp_to_utf8(img));
		else
			fprintf(stderr, "[%s] を ydk.conf から削除し、%s も削除します (元に戻せません)。", name, acp_to_utf8(img));
		fprintf(stderr, "続けますか [y/N]: ");
		char ans[16] = "";
		if (!fgets(ans, sizeof ans, stdin) || (_stricmp(ans, "y\n") && _stricmp(ans, "yes\n") && _stricmp(ans, "y\r\n") &&
						       _stricmp(ans, "yes\r\n"))) {
			fprintf(stderr, "中止しました\n");
			return 1;
		}
	}
	snprintf(path, sizeof path, LKC_PIPE_FMT, name);
	pipe_h = open_ydkd_pipe(path);
	if (pipe_h != INVALID_HANDLE_VALUE) {
		struct lkc_hdr hd;
		send_frame(LKC_SHUTDOWN, NULL, 0);
		pipe_io(&hd, sizeof hd, 0);
		CloseHandle(pipe_h);
		fprintf(stderr, "ydk: %s を止めました\n", name);
	}
	if (at != INVALID_FILE_ATTRIBUTES && !is_dir) {
		/* ydkd が終わってファイルを閉じるまで待つ (最大 15 秒) */
		int ok = 0;
		for (int i = 0; i < 150 && !(ok = DeleteFileA(img) || GetLastError() == ERROR_FILE_NOT_FOUND); i++)
			Sleep(100);
		if (!ok) {
			fprintf(stderr, "ydk: %s を削除できません (err %lu)。ydk.conf はそのままです\n", acp_to_utf8(img), GetLastError());
			return 1;
		}
		char log[MAX_PATH + 8];
		snprintf(log, sizeof log, "%s.log", img);
		DeleteFileA(log);
		/* 前の ydk --import は 置き場\rootfs.img (.vhdx) を作ったので、そのフォルダが空になれば消す。今は 名前.img を
		 * 使う人のフォルダに置くので、ほかの名前のときはフォルダを残す */
		char *slash = strrchr(img, '\\');
		if (slash && (!_stricmp(slash + 1, "rootfs.img") || !_stricmp(slash + 1, "rootfs.vhdx"))) {
			*slash = 0;
			RemoveDirectoryA(img);
		}
	}
	if (ydkconf_remove_section(name) < 0) {
		fprintf(stderr, "ydk: %s から [%s] を削除できません\n", acp_to_utf8(ydkconf_file()), name);
		return 1;
	}
	printf("ydk: [%s] を削除しました\n", name);
	return 0;
}

/* ydkd (名前) が動いているか (名前付きパイプ ydkd-<名前> があるか。つながずに調べる) */
static int ydkd_running(const char *name)
{
	WIN32_FIND_DATAA fd;
	HANDLE f = FindFirstFileA("\\\\.\\pipe\\*", &fd);
	int run = 0;
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	do
		run |= !_strnicmp(fd.cFileName, "ydkd-", 5) && !_stricmp(fd.cFileName + 5, name);
	while (!run && FindNextFileA(f, &fd));
	FindClose(f);
	return run;
}

/* y か yes なら 1 */
static int ask_yes(void)
{
	fprintf(stderr, "続けますか [y/N]: ");
	char ans[16] = "";
	if (fgets(ans, sizeof ans, stdin)) {
		ans[strcspn(ans, "\r\n")] = 0;
		if (!_stricmp(ans, "y") || !_stricmp(ans, "yes"))
			return 1;
	}
	fprintf(stderr, "中止しました (確かめずに進めるなら --yes)\n");
	return 0;
}

/*
 * --reset-upper / --commit-upper: ydk.conf の upper (/ に重ねる上の層) を空にする、上の層の中身を元の root (image) に
 * 書き込んで空にする。ydkd が止まっているときだけ。単発の ydkd (ydkd upper reset|commit。src/ydkd/upper.c) で行う
 */
static int upper_op(const char *name, const char *img_opt, int commit, int yes)
{
	char raw[MAX_PATH * 3], upper[MAX_PATH], img[MAX_PATH];
	if (!ydkconf_get(name, "upper", raw, sizeof raw) || !raw[0]) {
		fprintf(stderr, "ydk: %s の [%s] に upper がありません (上の層を重ねていません)\n", acp_to_utf8(ydkconf_file()), name);
		return 2;
	}
	if (!ydkconf_path(name, "upper", upper, sizeof upper, 0)) {
		fprintf(stderr, "ydk: [%s] の upper のパスを扱えません: %s\n", name, raw);
		return 2;
	}
	if (commit && !(img_opt ? GetFullPathNameA(img_opt, sizeof img, img, NULL) != 0
				: ydkconf_path(name, "image", img, sizeof img, 0) != 0)) {
		fprintf(stderr, "ydk: [%s] に image がありません\n", name);
		return 2;
	}
	if (GetFileAttributesA(upper) == INVALID_FILE_ATTRIBUTES) {
		fprintf(stderr, "ydk: 上の層のディスク %s がありません (ydk --new-disk で作れます)\n", acp_to_utf8(upper));
		return 1;
	}
	if (ydkd_running(name)) {
		fprintf(stderr, "ydk: ydkd (%s) が動いています。ydk -n %s --shutdown で止めてから、もう一度実行してください\n", name, name);
		return 1;
	}
	if (!yes) {
		if (commit) {
			/* acp_to_utf8 は同じ領域を返すので 1 つずつ */
			fprintf(stderr, "上の層 %s の中身を", acp_to_utf8(upper));
			fprintf(stderr, " %s に書き込み、上の層を空にします (元に戻せません)。", acp_to_utf8(img));
		} else
			fprintf(stderr, "上の層 %s の中身を消します (元に戻せません)。", acp_to_utf8(upper));
		if (!ask_yes())
			return 1;
	}
	char exe[MAX_PATH], cmd[3 * MAX_PATH + 64 + 8 * 270], direct[8 * 256 + 64] = "", skips[8 * 270] = "";
	/* upper-direct のパスは書き込まない (上の層の direct/ にあり、upper/ の同じパスは bind の下に隠れたもの) */
	if (commit && ydkconf_get(name, "upper-direct", direct, sizeof direct))
		for (char *t = strtok(direct, " \t,;"); t; t = strtok(NULL, " \t,;")) {
			size_t l = strlen(skips);
			snprintf(skips + l, sizeof skips - l, " --skip \"%s\"", t);
		}
	DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
	char *slash = strrchr(exe, '\\');
	if (!n || !slash)
		return 1;
	strcpy(slash + 1, "ydkd.exe");
	if (commit)
		snprintf(cmd, sizeof cmd, "\"%s\" upper commit%s \"%s\" \"%s\"", exe, skips, img, upper);
	else
		snprintf(cmd, sizeof cmd, "\"%s\" upper reset \"%s\"", exe, upper);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		fprintf(stderr, "ydk: %s を起動できません (err %lu)\n", acp_to_utf8(exe), GetLastError());
		return 1;
	}
	DWORD code = 1;
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return (int)code;
}

/* ydk --import / --install / --unregister (argv は UTF-8、ansi はパスに使う ANSI のもの) */
static int distro_command(int argc, char **argv, char **ansi)
{
	const char *cmd = argv[1], *name = NULL, *dir = NULL;
	const char *pos[3];
	int npos = 0, yes = 0, list = 0, form = DISTRO_IMG, sized = 0;
	unsigned gb = distro_default_gb();
	for (int ai = 2; ai < argc; ai++) {
		if (!strcmp(argv[ai], "--size") && ai + 1 < argc) {
			gb = (unsigned)strtoul(argv[++ai], NULL, 10);
			sized = 1;
			if (gb < 1 || gb > 4096) {
				fprintf(stderr, "ydk: --size は 1〜4096 (GB) で指定してください\n");
				return 2;
			}
		} else if (!strcmp(argv[ai], "--dir") || !strcmp(argv[ai], "--vhdx")) {
			if (form != DISTRO_IMG)
				usage();
			form = argv[ai][2] == 'd' ? DISTRO_DIR : DISTRO_VHDX;
		}
		else if (!strcmp(argv[ai], "--name") && ai + 1 < argc)
			name = argv[++ai];
		else if (!strcmp(argv[ai], "--location") && ai + 1 < argc)
			dir = ansi[++ai];
		else if (!strcmp(argv[ai], "--yes") || !strcmp(argv[ai], "-y"))
			yes = 1;
		else if (!strcmp(argv[ai], "--list"))
			list = 1;
		else if (argv[ai][0] != '-' && npos < 3) {
			/* 1つ目は名前 (UTF-8)、2つ目からは Windows のパス (ANSI。CreateFileA などに渡す)。--new-disk は 1つ目がパス */
			pos[npos] = npos || !strcmp(cmd, "--new-disk") ? ansi[ai] : argv[ai];
			npos++;
		} else
			usage();
	}
	if (form == DISTRO_DIR && sized) {
		fprintf(stderr, "ydk: --dir (フォルダに展開) と --size (イメージの大きさ) は一緒に使えません\n");
		return 2;
	}
	if (form != DISTRO_IMG && strcmp(cmd, "--import") && strcmp(cmd, "--install"))
		usage();
	if (!strcmp(cmd, "--new-disk") && npos == 1)
		return distro_new_disk(pos[0], gb);
	if (!strcmp(cmd, "--import") && npos == 3)
		return distro_import(pos[0], pos[1], pos[2], gb, form);
	if (!strcmp(cmd, "--install") && list && !npos) {
		distro_list_online();
		return 0;
	}
	if (!strcmp(cmd, "--install") && npos == 1)
		return distro_install(pos[0], name, dir, gb, form);
	if (!strcmp(cmd, "--unregister") && npos == 1)
		return unregister(pos[0], yes);
	usage();
	return 2;
}

int main(int argc, char **argv)
{
	const char *name = ydkconf_default_name(), *user = "", *cwd = "", *img = getenv("YDK_IMAGE");
	const char *env[256];
	int envc = 0, notty = 0, shutdown = 0, ps = 0, system = 0, ai = 1, upper_cmd = 0, yes = 0;
	const char *desktop = NULL;
	if (img && !*img)
		img = NULL;
	console_utf8();
	/* Windows のパス (--image) は ANSI のまま (CreateProcessA に渡す) */
	char **ansi = argv, **u8 = utf8_argv(argc);
	if (u8)
		argv = u8;
	if (argc > 1 && !strcmp(argv[1], "--setup")) {
		if (argc > 3 || (argc == 3 && strcmp(argv[2], "--force")))
			usage();
		return sysimg_setup(argc == 3);
	}
	if (argc > 1 && (!strcmp(argv[1], "--import") || !strcmp(argv[1], "--install") || !strcmp(argv[1], "--unregister") ||
			 !strcmp(argv[1], "--new-disk")))
		return distro_command(argc, argv, ansi);
	for (; ai < argc; ai++) {
		const char *a = argv[ai];
		if (!strcmp(a, "--")) {
			ai++;
			break;
		}
		if (a[0] != '-')
			break;
		if ((!strcmp(a, "-n") || !strcmp(a, "--name")) && ai + 1 < argc)
			name = argv[++ai];
		else if ((!strcmp(a, "-u") || !strcmp(a, "--user")) && ai + 1 < argc)
			user = argv[++ai];
		else if (!strcmp(a, "--cd") && ai + 1 < argc)
			cwd = argv[++ai];
		else if (!strcmp(a, "-e") && ai + 1 < argc && envc < 256)
			env[envc++] = argv[++ai];
		else if (!strcmp(a, "--image") && ai + 1 < argc)
			img = ansi[++ai];
		else if (!strcmp(a, "--no-tty"))
			notty = 1;
		else if (!strcmp(a, "--no-upper"))
			ydk_no_upper = 1;
		else if (!strcmp(a, "--reset-upper"))
			upper_cmd = 1;
		else if (!strcmp(a, "--commit-upper"))
			upper_cmd = 2;
		else if (!strcmp(a, "--yes") || !strcmp(a, "-y"))
			yes = 1;
		else if (!strcmp(a, "--shutdown"))
			shutdown = 1;
		else if (!strcmp(a, "--ps"))
			ps = 1;
		else if (!strcmp(a, "--system"))
			system = 1;
		else if (!strcmp(a, "--list") || !strcmp(a, "-l"))
			return list();
		else if (!strcmp(a, "--desktop")) {
			/* モードは次の引数 (省けば ydk.conf の desktop、なければ xfce。-n が後ろにあってもよいよう、ループの後で決める) */
			desktop = ai + 1 < argc && argv[ai + 1][0] != '-' ? argv[++ai] : "";
		} else
			usage();
	}
	if (desktop) {
		static char m[32];
		if (!*desktop)
			desktop = ydkconf_get(name, "desktop", m, sizeof m) && *m ? m : "xfce";
		if (!desktop_mode_ok(desktop)) {
			fprintf(stderr, "ydk: --desktop には xfce、weston、apps、rail、win32-rail、win32-gpu-rail のどれかを指定してください (%s)\n",
				desktop);
			return 2;
		}
		/* --desktop の後ろにコマンドは書けない */
		if (ai < argc)
			usage();
	}
	if (upper_cmd) {
		if (ai < argc || desktop || shutdown || ps)
			usage();
		return upper_op(name, img, upper_cmd == 2, yes);
	}
	/* --shutdown と --ps は ydkd を起動しない */
	pipe_h = connect_pipe(name, !shutdown && !ps && can_start(name, img));
	if (pipe_h == INVALID_HANDLE_VALUE)
		return 255;
	if (ps) {
		send_frame(LKC_PS, NULL, 0);
		HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
		char *buf = malloc(LKC_MAX_PAYLOAD);
		for (;;) {
			struct lkc_hdr hd;
			DWORD w;
			if (pipe_io(&hd, sizeof hd, 0) || hd.len > LKC_MAX_PAYLOAD || (hd.len && pipe_io(buf, hd.len, 0)))
				return 255;
			if (hd.type == LKC_STDOUT)
				WriteFile(out, buf, hd.len, &w, NULL);
			else if (hd.type == LKC_ERROR)
				WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, hd.len, &w, NULL);
			else if (hd.type == LKC_EXIT)
				return hd.len >= 4 ? (int)*(uint32_t *)buf : 0;
		}
	}
	if (shutdown) {
		send_frame(LKC_SHUTDOWN, NULL, 0);
		struct lkc_hdr hd;
		pipe_io(&hd, sizeof hd, 0);
		return 0;
	}
	/* win32-rail: Weston は ydkd が決まった形で起動する (internal/gui.md)。起動と待ち受けを頼むだけ。
	 * win32-gpu-rail は中身に "gpu" を付ける */
	if (desktop && desktop_is_win32rail(desktop)) {
		int gpu = !strcmp(desktop, "win32-gpu-rail");
		send_frame(LKC_WIN32RAIL, gpu ? "gpu" : NULL, gpu ? 3 : 0);
		char *buf = malloc(LKC_MAX_PAYLOAD + 1);
		for (;;) {
			struct lkc_hdr hd;
			if (pipe_io(&hd, sizeof hd, 0) || hd.len > LKC_MAX_PAYLOAD || (hd.len && pipe_io(buf, hd.len, 0)))
				return 255;
			if (hd.type == LKC_ERROR) {
				buf[hd.len] = 0;
				fprintf(stderr, "ydk: %s\n", buf);
			} else if (hd.type == LKC_EXIT) {
				return hd.len >= 4 ? (int)*(uint32_t *)buf : 0;
			}
		}
	}

	/* 動かすコマンド (--desktop なら desktop.c が作る) */
	char **cmdv = argv + ai;
	int cmdc = argc - ai;
	if (desktop) {
		int r = desktop_start(name, desktop, &user, &cmdv, &cmdc, &system);
		if (r)
			return r < 0 ? 1 : desktop_finish(0);
		notty = 1;
	}
	if (system && *user) {
		fprintf(stderr, "ydk: --system は root で動かします (-u は使えません)\n");
		return 2;
	}

	/* WSLENV に挙がった Windows の環境変数 (-e が後で勝つ) */
	envc = wslenv_env(env, envc, 256);

	/* ydk.conf の gui = apps: GUI のアプリを VcXsrv (-multiwindow) の窓に出す。DISPLAY と XAUTHORITY を足す
	 * (-e DISPLAY=... があればそれを使う)。gui = rail: RAIL の Weston と ydkrdp.exe -r を用意する (DISPLAY と
	 * WAYLAND_DISPLAY は、ソケットがあれば ydkd が付ける)。--system は root の道具を動かすだけなので付けない */
	static char gui_d[64], gui_x[MAX_PATH + 64];
	char gui[16];
	int has_display = 0;
	for (int i = 0; i < envc; i++)
		has_display |= !strncmp(env[i], "DISPLAY=", 8);
	if (!desktop && !system && !has_display && ydkconf_get(name, "gui", gui, sizeof gui)) {
		if (!strcmp(gui, "apps") && envc + 2 <= 256 &&
		    desktop_apps_env(name, gui_d, sizeof gui_d, gui_x, sizeof gui_x) >= 0) {
			env[envc++] = gui_d;
			env[envc++] = gui_x;
		} else if (!strcmp(gui, "rail")) {
			if (desktop_rail_ensure(name) != 0)
				fprintf(stderr, "ydk: gui = rail の Weston を用意できません。GUI のアプリはウィンドウに出ません\n");
			else
				envc = desktop_rail_scale_env(name, env, envc, 256);
		} else if (desktop_is_win32rail(gui)) {
			/* HiDPI は Weston がアプリに倍率 (wl_output と wp_fractional_scale_v1) を知らせるので、rail のように GTK と
			 * Qt の倍率を足さない (足すと 2 重に大きくなる) */
			if (desktop_win32rail_ensure(name, gui) != 0)
				fprintf(stderr, "ydk: gui = %s の Weston を用意できません。GUI のアプリはウィンドウに出ません\n", gui);
			else {
				envc = desktop_scale_env(name, env, envc, 256);
				desktop_session_wrap(name, &cmdv, &cmdc);
			}
		}
	}

	con_in = GetStdHandle(STD_INPUT_HANDLE);
	con_out = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD m;
	tty = !notty && GetConsoleMode(con_in, &m) && GetConsoleMode(con_out, &m);

	/* 開始の要求 */
	size_t len = sizeof(struct lkc_start) + strlen(user) + strlen(cwd) + 2;
	for (int i = 0; i < cmdc; i++)
		len += strlen(cmdv[i]) + 1;
	for (int i = 0; i < envc; i++)
		len += strlen(env[i]) + 1;
	if (len > LKC_MAX_PAYLOAD) {
		fprintf(stderr, "ydk: 引数が長すぎます\n");
		return 255;
	}
	struct lkc_start *st = calloc(1, len);
	st->flags = (tty ? LKC_F_TTY : 0) | (cmdc == 0 ? LKC_F_LOGIN : 0) | (system ? LKC_F_SYSTEM : 0) |
		    (ydk_no_upper ? LKC_F_NOUPPER : 0);
	st->argc = cmdc;
	st->envc = envc;
	if (tty)
		win_size(&st->rows, &st->cols);
	char *p = st->strings;
	p += sprintf(p, "%s", user) + 1;
	p += sprintf(p, "%s", cwd) + 1;
	for (int i = 0; i < cmdc; i++)
		p += sprintf(p, "%s", cmdv[i]) + 1;
	for (int i = 0; i < envc; i++)
		p += sprintf(p, "%s", env[i]) + 1;
	if (send_frame(LKC_START, st, (uint32_t)len)) {
		fprintf(stderr, "ydk: ydkd に送れません\n");
		return 255;
	}

	if (tty) {
		GetConsoleMode(con_in, &saved_in_mode);
		GetConsoleMode(con_out, &saved_out_mode);
		saved_cp = GetConsoleCP();
		saved_out_cp = GetConsoleOutputCP();
		SetConsoleCP(CP_UTF8);
		SetConsoleOutputCP(CP_UTF8);
		SetConsoleMode(con_in, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT);
		/* ENABLE_WRAP_AT_EOL_OUTPUT: 右端で折り返す (Linux の端末の既定の DECAWM。無いと、右端まで書いて折り返しに
		 * 任せるプログラム (interop の edit.exe など) の 2 行目からが 1 行目に重なって消えた) */
		SetConsoleMode(con_out, ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
						DISABLE_NEWLINE_AUTO_RETURN);
		CreateThread(NULL, 0, tty_input, NULL, 0, NULL);
	} else if (!desktop) { /* --desktop は入力を送らない (すぐ終わる) */
		SetConsoleCtrlHandler(NULL, FALSE);
		SetConsoleCtrlHandler(on_ctrl, TRUE);
		CreateThread(NULL, 0, pipe_input, NULL, 0, NULL);
	}

	/* 出力と終了コード */
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
	char *buf = malloc(LKC_MAX_PAYLOAD);
	int code = 255;
	for (;;) {
		struct lkc_hdr hd;
		if (pipe_io(&hd, sizeof hd, 0) || hd.len > LKC_MAX_PAYLOAD || (hd.len && pipe_io(buf, hd.len, 0))) {
			fprintf(stderr, "ydk: ydkd との接続が切れました\n");
			break;
		}
		DWORD w;
		if (hd.type == LKC_STDOUT)
			WriteFile(out, buf, hd.len, &w, NULL);
		else if (hd.type == LKC_STDERR || hd.type == LKC_ERROR)
			WriteFile(hd.type == LKC_ERROR ? err : err, buf, hd.len, &w, NULL);
		else if (hd.type == LKC_EXIT && hd.len >= 4) {
			code = (int)*(uint32_t *)buf;
			break;
		}
	}
	restore_console();
	if (desktop)
		code = desktop_finish(code);
	/* 入力のスレッドは ReadFile / ReadConsoleInput で止まっているので待たずに終わる */
	ExitProcess((UINT)code);
}
