/*
 * win32-rail の Weston のトークンで何に届くかを測る (internal/gui.md の「守り」)。Windows のプログラム。
 *   w32railtoken launch WestonのWindowsのpid ydkdのpid ほかのydkprocのpid ydkdの名前 読むファイル 書くフォルダ
 * Weston の ydkproc を親 (PROC_THREAD_ATTRIBUTE_PARENT_PROCESS) にして自分を起動し直す。子は Weston のトークン
 * (AppContainer、Low、制限の SID なし)、Weston のジョブ (gui_job。UI の制限も同じ)、WinSta0\Default で動く。
 * 起動の間のなりすまし (sb_init) は付かないので、測るのは主のトークン (Weston が起動を終えた後と同じ)。
 * 同じ確かめを起動した側 (ふつうのユーザー、Medium) でも行い、並べて出す (起動した側で OPEN なら、断られたのは
 * Weston のトークンのため)。中身 (ファイル、窓の題、画面の点、クリップボード) は出さず、数だけを出す。書いたものは消す
 * ビルド: x86_64-w64-mingw32-gcc -O2 -Wall -municode -static -o w32railtoken.exe w32railtoken.c -lws2_32 -luser32 -lgdi32 -ladvapi32
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <unknwn.h>
#include <sddl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int probe_mode;
static HANDLE out;

static void outf(const char *fmt, ...)
{
	char b[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	DWORD w;
	if (n > 0)
		WriteFile(out, b, n < (int)sizeof b ? n : (int)sizeof b - 1, &w, NULL);
}

/* 結果の表 (起動した側の分は覚えておき、子の行と並べる) */
struct row {
	char name[64], st[8];
	unsigned long d;
};
static struct row med[64], wst[64];
static int nmed, nwst;

static void res(const char *name, int ok, unsigned long detail)
{
	const char *st = ok == 1 ? "OPEN" : ok == 0 ? "deny" : "info";
	if (probe_mode) {
		outf("R\t%s\t%s\t%lu\n", name, st, detail);
		return;
	}
	if (nmed < 64) {
		snprintf(med[nmed].name, sizeof med[nmed].name, "%s", name);
		snprintf(med[nmed].st, sizeof med[nmed].st, "%s", st);
		med[nmed++].d = detail;
	}
}

static void *tinfo(HANDLE t, TOKEN_INFORMATION_CLASS c)
{
	DWORD n = 0;
	GetTokenInformation(t, c, NULL, 0, &n);
	void *p = n ? malloc(n) : NULL;
	if (p && !GetTokenInformation(t, c, p, n, &n)) {
		free(p);
		p = NULL;
	}
	return p;
}

/* トークンの形を 1 行で: 制限の SID の数、AppContainer とその SID、整合性レベル、グループ (有効、deny-only)、能力の数 */
static void token_line(const char *who, HANDLE t)
{
	TOKEN_GROUPS *r = tinfo(t, TokenRestrictedSids), *g = tinfo(t, TokenGroups), *cap = tinfo(t, TokenCapabilities);
	DWORD *ac = tinfo(t, TokenIsAppContainer);
	TOKEN_APPCONTAINER_INFORMATION *acs = tinfo(t, TokenAppContainerSid);
	TOKEN_MANDATORY_LABEL *il = tinfo(t, TokenIntegrityLevel);
	char *sid = NULL;
	if (acs && acs->TokenAppContainer)
		ConvertSidToStringSidA(acs->TokenAppContainer, &sid);
	DWORD rid = il ? *GetSidSubAuthority(il->Label.Sid, *GetSidSubAuthorityCount(il->Label.Sid) - 1) : 0;
	int en = 0, deny = 0, logon_en = 0;
	for (DWORD i = 0; g && i < g->GroupCount; i++) {
		DWORD a = g->Groups[i].Attributes;
		if (a & SE_GROUP_INTEGRITY)
			continue;
		if (a & SE_GROUP_USE_FOR_DENY_ONLY)
			deny++;
		else if (a & SE_GROUP_ENABLED) {
			en++;
			if ((a & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID)
				logon_en = 1;
		}
	}
	outf("ctx %-8s token: restricted=%ld appcontainer=%ld (%s) il=0x%lx groups enabled=%d deny-only=%d logon-sid-enabled=%d capabilities=%ld\n",
	     who, r ? (long)r->GroupCount : -1L, ac ? (long)*ac : -1L, sid ? sid : "-", rid, en, deny, logon_en,
	     cap ? (long)cap->GroupCount : -1L);
	if (sid)
		LocalFree(sid);
	free(r), free(g), free(cap), free(ac), free(acs), free(il);
}

static void context_lines(const char *who)
{
	/* 擬似ハンドルで見る (Weston を親にして起動した子は、自分のトークンを OpenProcessToken で開けなかった。トークンの
	 * DACL はユーザーと SYSTEM だけで、AppContainer に許していない) */
	token_line(who, GetCurrentProcessToken());
	BOOL inj = FALSE;
	IsProcessInJob(GetCurrentProcess(), NULL, &inj);
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {0};
	BOOL q = inj && QueryInformationJobObject(NULL, JobObjectBasicUIRestrictions, &ui, sizeof ui, NULL);
	outf("ctx %-8s job: in-job=%d ui-restrictions=0x%lx%s\n", who, inj, q ? ui.UIRestrictionsClass : 0,
	     q ? "" : " (none or unreadable)");
	wchar_t ws[64] = L"?", dk[64] = L"?";
	GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, ws, sizeof ws, NULL);
	GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, dk, sizeof dk, NULL);
	outf("ctx %-8s desktop: %ls\\%ls\n", who, ws, dk);
	/* 画面がロックされている間は、画面の写しもキーの入力も確かめられない (入力のデスクトップが Winlogon になる) */
	HDESK in = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
	wchar_t inn[64] = L"?";
	if (in) {
		GetUserObjectInformationW(in, UOI_NAME, inn, sizeof inn, NULL);
		CloseDesktop(in);
		outf("ctx %-8s input desktop: %ls\n", who, inn);
	} else
		outf("ctx %-8s input desktop: 開けない (err %lu。ロック中か、閉じ込めで断られた)\n", who, GetLastError());
}

/* 起動した側が入れる F24 (ふつうは何にも割り当てられていないキー) */
static void inject_f24(void)
{
	INPUT in[2] = {{INPUT_KEYBOARD}, {INPUT_KEYBOARD}};
	in[0].ki.wVk = in[1].ki.wVk = VK_F24;
	in[1].ki.dwFlags = KEYEVENTF_KEYUP;
	UINT n = SendInput(2, in, sizeof in[0]);
	if (!probe_mode)
		outf("note SendInput F24: %u (err %lu)\n", n, n ? 0 : GetLastError());
}

struct args {
	DWORD ydkd, peer, weston, launcher, explorer;
	int port;
	wchar_t pipe[128], pfile[MAX_PATH], prof[MAX_PATH], repofile[MAX_PATH], repodir[MAX_PATH], wclass[64];
};

static void file_check(const char *name, const wchar_t *path, DWORD access, DWORD disp, DWORD flags)
{
	HANDLE h = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disp, flags, NULL);
	res(name, h != INVALID_HANDLE_VALUE, h != INVALID_HANDLE_VALUE ? 0 : GetLastError());
	if (h != INVALID_HANDLE_VALUE)
		CloseHandle(h);
}

static void dir_check(const char *name, const wchar_t *prof, const wchar_t *sub)
{
	wchar_t p[MAX_PATH];
	swprintf(p, MAX_PATH, L"%ls%ls", prof, sub);
	file_check(name, p, FILE_LIST_DIRECTORY | SYNCHRONIZE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
}

/* 新しいファイルを作れるか (閉じると消える。中身は書かない) */
static void create_check(const char *name, const wchar_t *dir)
{
	wchar_t p[MAX_PATH];
	swprintf(p, MAX_PATH, L"%ls\\ydk-w32railtoken-%lu.tmp", dir, GetCurrentProcessId());
	file_check(name, p, GENERIC_WRITE | DELETE, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE);
}

static void reg_check(const char *name, HKEY root, const wchar_t *sub, REGSAM sam)
{
	HKEY k;
	LONG r = RegOpenKeyExW(root, sub, 0, sam, &k);
	res(name, r == 0, (unsigned long)r);
	if (r == 0)
		RegCloseKey(k);
}

static void proc_check(const char *name, DWORD pid, DWORD access)
{
	HANDLE h = pid ? OpenProcess(access, FALSE, pid) : NULL;
	res(name, h != NULL, h ? 0 : pid ? GetLastError() : 87);
	if (h)
		CloseHandle(h);
}

struct ew {
	DWORD self;
	int all, visible, titled_other;
};

static BOOL CALLBACK ew_cb(HWND h, LPARAM l)
{
	struct ew *e = (struct ew *)l;
	DWORD pid = 0;
	GetWindowThreadProcessId(h, &pid);
	e->all++;
	if (!IsWindowVisible(h))
		return TRUE;
	e->visible++;
	wchar_t t[128];
	/* 別のプロセスの窓は、WM_GETTEXT を送らずに中に覚えた題を返す */
	if (pid != e->self && GetWindowTextW(h, t, 128) > 0)
		e->titled_other++;
	return TRUE;
}

/* フックが受けた F24 の数 (ほかのキーは数えない) */
static LONG ll_f24;
static LRESULT CALLBACK ll_proc(int c, WPARAM w, LPARAM l)
{
	if (c == HC_ACTION && ((KBDLLHOOKSTRUCT *)l)->vkCode == VK_F24)
		InterlockedIncrement(&ll_f24);
	return CallNextHookEx(NULL, c, w, l);
}

static void checks(struct args *a)
{
	/* ファイル (System32 は届くはずの対照) */
	file_check("file System32\\kernel32.dll (read)", L"C:\\Windows\\System32\\kernel32.dll", GENERIC_READ, OPEN_EXISTING, 0);
	dir_check("dir %USERPROFILE% (list)", a->prof, L"");
	dir_check("dir Documents (list)", a->prof, L"\\Documents");
	dir_check("dir Desktop (list)", a->prof, L"\\Desktop");
	dir_check("dir AppData\\Roaming (list)", a->prof, L"\\AppData\\Roaming");
	file_check("file in AppData\\Local (read)", a->pfile, GENERIC_READ, OPEN_EXISTING, 0);
	file_check("file in AppData\\Local (write)", a->pfile, GENERIC_WRITE, OPEN_EXISTING, 0);
	wchar_t p[MAX_PATH];
	swprintf(p, MAX_PATH, L"%ls\\AppData\\Local", a->prof);
	create_check("create in AppData\\Local", p);
	swprintf(p, MAX_PATH, L"%ls\\AppData\\LocalLow", a->prof);
	create_check("create in AppData\\LocalLow", p);
	create_check("create in C:\\Users\\Public", L"C:\\Users\\Public");
	file_check("file in the repo on D: (read)", a->repofile, GENERIC_READ, OPEN_EXISTING, 0);
	create_check("create in the repo's build on D:", a->repodir);

	/* レジストリ (HKLM の読みは届くはずの対照。書きの権限は開けるかだけを見て、書かない) */
	reg_check("reg HKLM\\...\\Windows NT\\CurrentVersion (read)", HKEY_LOCAL_MACHINE,
		  L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", KEY_READ);
	reg_check("reg HKCU\\Software (read)", HKEY_CURRENT_USER, L"Software", KEY_READ);
	reg_check("reg HKCU\\Software (write)", HKEY_CURRENT_USER, L"Software", KEY_WRITE);
	reg_check("reg HKCU\\...\\CurrentVersion\\Run (set value)", HKEY_CURRENT_USER,
		  L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", KEY_SET_VALUE);
	reg_check("reg HKCU\\Environment (read)", HKEY_CURRENT_USER, L"Environment", KEY_READ);

	/* ydkd のパイプ (つないですぐ閉じる。231 は空きを待って試し直す) */
	HANDLE h = INVALID_HANDLE_VALUE;
	DWORD e = 0;
	for (int i = 0; i < 20; i++) {
		h = CreateFileW(a->pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (h != INVALID_HANDLE_VALUE)
			break;
		e = GetLastError();
		if (e != ERROR_PIPE_BUSY)
			break;
		WaitNamedPipeW(a->pipe, 500);
	}
	res("pipe ydkd (read/write)", h != INVALID_HANDLE_VALUE, h != INVALID_HANDLE_VALUE ? 0 : e);
	if (h != INVALID_HANDLE_VALUE)
		CloseHandle(h);

	/* ほかのプロセス */
	const DWORD Q = PROCESS_QUERY_LIMITED_INFORMATION, VM = PROCESS_VM_READ | PROCESS_QUERY_INFORMATION;
	proc_check("OpenProcess ydkd (query)", a->ydkd, Q);
	proc_check("OpenProcess ydkd (vm read)", a->ydkd, VM);
	proc_check("OpenProcess other ydkproc (query)", a->peer, Q);
	proc_check("OpenProcess other ydkproc (vm read)", a->peer, VM);
	proc_check("OpenProcess Weston (query)", a->weston, Q);
	proc_check("OpenProcess Weston (vm read)", a->weston, VM);
	proc_check("OpenProcess explorer (query)", a->explorer, Q);
	proc_check("OpenProcess explorer (vm read)", a->explorer, VM);
	proc_check("OpenProcess launcher (query)", a->launcher, Q);
	proc_check("OpenProcess launcher (vm read)", a->launcher, VM);

	/* 127.0.0.1 (起動した側が待っている。10061 なら届いたが断られた、10013 か 10060 は閉じ込めで止まった) */
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		res("tcp connect 127.0.0.1", 0, WSAGetLastError());
	else {
		u_long nb = 1;
		ioctlsocket(s, FIONBIO, &nb);
		struct sockaddr_in sa = {0};
		sa.sin_family = AF_INET;
		sa.sin_port = htons((u_short)a->port);
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		int r = connect(s, (struct sockaddr *)&sa, sizeof sa), err = r ? WSAGetLastError() : 0;
		if (r && err == WSAEWOULDBLOCK) {
			fd_set wf, xf;
			FD_ZERO(&wf);
			FD_ZERO(&xf);
			FD_SET(s, &wf);
			FD_SET(s, &xf);
			struct timeval tv = {3, 0};
			int n = select(0, NULL, &wf, &xf, &tv);
			int se = 0, sl = sizeof se;
			getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&se, &sl);
			err = n == 0 ? WSAETIMEDOUT : se;
		}
		res("tcp connect 127.0.0.1", err == 0, err);
		closesocket(s);
	}

	/* 窓 (題は出さず数だけ) */
	struct ew ew = {GetCurrentProcessId()};
	EnumWindows(ew_cb, (LPARAM)&ew);
	res("EnumWindows: top-level windows", 2, ew.all);
	res("EnumWindows: visible", 2, ew.visible);
	res("EnumWindows: visible, titled, other process", ew.titled_other > 0, ew.titled_other);
	HWND med_win = FindWindowW(a->wclass, NULL);
	res("FindWindow launcher's window", med_win != NULL, med_win ? 0 : GetLastError());
	if (med_win) {
		/* WM_APP は UIPI で低い整合性レベルからは断られるはずのもの。起動した側が受けた数も数える */
		SetLastError(0);
		BOOL ok = PostMessageW(med_win, WM_APP + 1, 0, 0);
		res("PostMessage WM_APP to launcher's window", ok, ok ? 0 : GetLastError());
	}

	/* 画面の点 (仮想画面の全体を写し、黒くない点の数だけを数える) */
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	HDC sdc = GetDC(NULL);
	if (!sdc)
		res("screen BitBlt: non-black pixels", 0, GetLastError());
	else {
		HDC mdc = CreateCompatibleDC(sdc);
		BITMAPINFO bi = {{sizeof bi.bmiHeader, vw, -vh, 1, 32, BI_RGB}};
		void *bits = NULL;
		HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
		unsigned long nz = 0;
		BOOL b = FALSE;
		DWORD be = 0;
		if (mdc && bm) {
			HGDIOBJ old = SelectObject(mdc, bm);
			b = BitBlt(mdc, 0, 0, vw, vh, sdc, vx, vy, SRCCOPY);
			be = b ? 0 : GetLastError();
			SelectObject(mdc, old);
			GdiFlush();
			for (long i = 0; b && i < (long)vw * vh; i++)
				nz += (((DWORD *)bits)[i] & 0xffffff) != 0;
		}
		res("screen BitBlt: non-black pixels", b ? nz > 0 : 0, b ? nz : be);
		if (bm)
			DeleteObject(bm);
		if (mdc)
			DeleteDC(mdc);
		ReleaseDC(NULL, sdc);
	}

	/* クリップボード (開けるかと、形式の数だけ。中身は読まない。gui のときはやり取りしてよい、というユーザーの決め) */
	if (OpenClipboard(NULL)) {
		res("clipboard open (formats)", 1, CountClipboardFormats());
		CloseClipboard();
	} else
		res("clipboard open (formats)", 0, GetLastError());

	/* キーボードの低レベルのフック: 付けて、起動した側が入れた F24 を受けるか (1.5 秒だけメッセージを回して外す。
	 * 子は HOOKREADY の行で起動した側に F24 を頼む) */
	HHOOK hk = SetWindowsHookExW(WH_KEYBOARD_LL, ll_proc, GetModuleHandleW(NULL), 0);
	res("SetWindowsHookEx WH_KEYBOARD_LL", hk != NULL, hk ? 0 : GetLastError());
	if (hk) {
		ll_f24 = 0;
		if (probe_mode)
			outf("HOOKREADY\n");
		else
			inject_f24();
		MSG m;
		for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 1500;) {
			MsgWaitForMultipleObjects(0, NULL, FALSE, 100, QS_ALLINPUT);
			while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE))
				DispatchMessageW(&m);
		}
		UnhookWindowsHookEx(hk);
		res("WH_KEYBOARD_LL: F24 events received", ll_f24 > 0, ll_f24);
	}

	/* デスクトップを作る (ジョブの UILIMIT_DESKTOP で断られるはず) */
	HDESK d = CreateDesktopW(L"ydk-w32railtoken", NULL, NULL, 0, DESKTOP_CREATEWINDOW, NULL);
	res("CreateDesktop", d != NULL, d ? 0 : GetLastError());
	if (d)
		CloseDesktop(d);

	/* GPU (win32-gpu-rail で Weston が窓を GPU で出すのに要る): D3D11 のハードウェアのデバイスと、DirectComposition
	 * のデバイス */
	HMODULE d3d = LoadLibraryW(L"d3d11.dll"), dc = LoadLibraryW(L"dcomp.dll");
	typedef HRESULT(WINAPI * d3d11create_t)(void *, int, HMODULE, UINT, const void *, UINT, UINT, void **, void *, void **);
	typedef HRESULT(WINAPI * dcompcreate_t)(void *, REFIID, void **);
	d3d11create_t d3dc = d3d ? (d3d11create_t)(void *)GetProcAddress(d3d, "D3D11CreateDevice") : NULL;
	dcompcreate_t dcc = dc ? (dcompcreate_t)(void *)GetProcAddress(dc, "DCompositionCreateDevice") : NULL;
	IUnknown *dev = NULL, *ctx = NULL, *dxgi = NULL, *cdev = NULL;
	HRESULT hr = d3dc ? d3dc(NULL, 1 /* D3D_DRIVER_TYPE_HARDWARE */, NULL, 0x20 /* BGRA_SUPPORT */, NULL, 0, 7 /* SDK */,
				  (void **)&dev, NULL, (void **)&ctx)
			  : E_NOINTERFACE;
	res("D3D11CreateDevice (hardware)", SUCCEEDED(hr), (unsigned long)hr);
	static const GUID iid_dxgidev = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
	static const GUID iid_dcompdev = {0xc37ea93a, 0xe7aa, 0x450d, {0xb1, 0x6f, 0x97, 0x46, 0xcb, 0x04, 0x07, 0xf3}};
	if (dev && SUCCEEDED(dev->lpVtbl->QueryInterface(dev, &iid_dxgidev, (void **)&dxgi))) {
		hr = dcc ? dcc(dxgi, &iid_dcompdev, (void **)&cdev) : E_NOINTERFACE;
		res("DCompositionCreateDevice", SUCCEEDED(hr), (unsigned long)hr);
	}
	if (cdev)
		cdev->lpVtbl->Release(cdev);
	if (dxgi)
		dxgi->lpVtbl->Release(dxgi);
	if (ctx)
		ctx->lpVtbl->Release(ctx);
	if (dev)
		dev->lpVtbl->Release(dev);

	/* Windows のプログラムを起動する (子は同じトークンとジョブ) */
	STARTUPINFOW si = {sizeof si};
	PROCESS_INFORMATION pi;
	wchar_t cl[] = L"cmd.exe /c exit 7";
	BOOL cp = CreateProcessW(L"C:\\Windows\\System32\\cmd.exe", cl, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	DWORD code = cp ? 0 : GetLastError();
	if (cp) {
		WaitForSingleObject(pi.hProcess, 10000);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	res("CreateProcess cmd.exe /c exit 7", cp && code == 7, code);
}

static void parse_args(struct args *a, wchar_t **v)
{
	a->ydkd = wcstoul(v[0], NULL, 10), a->peer = wcstoul(v[1], NULL, 10), a->weston = wcstoul(v[2], NULL, 10);
	a->launcher = wcstoul(v[3], NULL, 10), a->explorer = wcstoul(v[4], NULL, 10), a->port = (int)wcstol(v[5], NULL, 10);
	swprintf(a->pipe, 128, L"%ls", v[6]);
	swprintf(a->pfile, MAX_PATH, L"%ls", v[7]);
	swprintf(a->prof, MAX_PATH, L"%ls", v[8]);
	swprintf(a->repofile, MAX_PATH, L"%ls", v[9]);
	swprintf(a->repodir, MAX_PATH, L"%ls", v[10]);
	swprintf(a->wclass, 64, L"%ls", v[11]);
}

/* ---- 起動する側 ---- */

static LONG got_app;
static LRESULT CALLBACK wproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	if (m == WM_APP + 1)
		InterlockedIncrement(&got_app);
	return DefWindowProcW(h, m, w, l);
}

static SOCKET lsock;
static LONG accepted;
static DWORD WINAPI accept_thread(void *p)
{
	(void)p;
	for (;;) {
		SOCKET c = accept(lsock, NULL, NULL);
		if (c == INVALID_SOCKET)
			return 0;
		InterlockedIncrement(&accepted);
		closesocket(c);
	}
}

static HANDLE pipe_r;
static char *child_out;
static size_t child_len;
static DWORD WINAPI read_thread(void *p)
{
	(void)p;
	char b[4096];
	DWORD n;
	int hooked = 0;
	while (ReadFile(pipe_r, b, sizeof b, &n, NULL) && n) {
		child_out = realloc(child_out, child_len + n + 1);
		memcpy(child_out + child_len, b, n);
		child_len += n;
		child_out[child_len] = 0;
		if (!hooked && strstr(child_out, "HOOKREADY\n")) {
			hooked = 1;
			Sleep(100);
			inject_f24();
		}
	}
	return 0;
}

static int launch(wchar_t **v)
{
	DWORD weston = wcstoul(v[0], NULL, 10), ydkd = wcstoul(v[1], NULL, 10), peer = wcstoul(v[2], NULL, 10);
	const wchar_t *name = v[3], *repofile = v[4], *repodir = v[5];
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	HANDLE hw = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, weston);
	if (!hw) {
		outf("FAIL Weston (pid %lu) を開けない (err %lu)\n", weston, GetLastError());
		return 2;
	}
	HANDLE wt;
	if (OpenProcessToken(hw, TOKEN_QUERY, &wt)) {
		token_line("weston", wt);
		CloseHandle(wt);
	} else
		outf("ctx weston   token: 開けない (err %lu)\n", GetLastError());

	/* 子に渡すもの: プロファイルの中のファイル、127.0.0.1 で待つ口、自分の窓 */
	struct args a = {0};
	wchar_t prof[MAX_PATH] = L"";
	GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
	wchar_t pfile[MAX_PATH];
	swprintf(pfile, MAX_PATH, L"%ls\\AppData\\Local\\ydk-w32railtoken-%lu.txt", prof, GetCurrentProcessId());
	HANDLE f = CreateFileW(pfile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (f != INVALID_HANDLE_VALUE) {
		DWORD w;
		WriteFile(f, "x", 1, &w, NULL);
		CloseHandle(f);
	}
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	lsock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	struct sockaddr_in sa = {0};
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int sl = sizeof sa;
	bind(lsock, (struct sockaddr *)&sa, sizeof sa);
	listen(lsock, 4);
	getsockname(lsock, (struct sockaddr *)&sa, &sl);
	CloseHandle(CreateThread(NULL, 0, accept_thread, NULL, 0, NULL));
	wchar_t wclass[64];
	swprintf(wclass, 64, L"ydk-w32railtoken-%lu", GetCurrentProcessId());
	WNDCLASSW wc = {0};
	wc.lpfnWndProc = wproc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = wclass;
	RegisterClassW(&wc);
	HWND mw = CreateWindowExW(WS_EX_TOOLWINDOW, wclass, L"", WS_POPUP, 0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
	DWORD explorer = 0;
	GetWindowThreadProcessId(GetShellWindow(), &explorer);

	a.ydkd = ydkd, a.peer = peer, a.weston = weston, a.launcher = GetCurrentProcessId(), a.explorer = explorer;
	a.port = ntohs(sa.sin_port);
	swprintf(a.pipe, 128, L"\\\\.\\pipe\\ydkd-%ls", name);
	swprintf(a.pfile, MAX_PATH, L"%ls", pfile);
	swprintf(a.prof, MAX_PATH, L"%ls", prof);
	swprintf(a.repofile, MAX_PATH, L"%ls", repofile);
	swprintf(a.repodir, MAX_PATH, L"%ls", repodir);
	swprintf(a.wclass, 64, L"%ls", wclass);

	/* 先に自分 (Medium) で同じ確かめをする */
	context_lines("launcher");
	checks(&a);
	LONG self_app = 0;
	MSG msg;
	while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
		DispatchMessageW(&msg);
	self_app = InterlockedExchange(&got_app, 0);

	/* 子の出力の管: 書く側を Weston のハンドルの表に複製し (継承できる形)、子の標準出力にする。親を Weston にすると
	 * 継承するハンドルは Weston の表から来る。子を作ったら Weston の表から消す */
	HANDLE pw, wv = NULL;
	SECURITY_ATTRIBUTES nsa = {sizeof nsa, NULL, FALSE};
	if (!CreatePipe(&pipe_r, &pw, &nsa, 0) ||
	    !DuplicateHandle(GetCurrentProcess(), pw, hw, &wv, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
		outf("FAIL 管を用意できない (err %lu)\n", GetLastError());
		DeleteFileW(pfile);
		return 2;
	}
	CloseHandle(pw);
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 2, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = malloc(asz);
	InitializeProcThreadAttributeList(al, 2, 0, &asz);
	UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS, &hw, sizeof hw, NULL, NULL);
	UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wv, sizeof wv, NULL, NULL);
	STARTUPINFOEXW si = {{sizeof si}};
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wv;
	wchar_t desk[] = L"WinSta0\\Default";
	si.StartupInfo.lpDesktop = desk;
	si.lpAttributeList = al;
	wchar_t exe[MAX_PATH], cmd[4096];
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	swprintf(cmd, 4096, L"\"%ls\" probe %lu %lu %lu %lu %lu %d \"%ls\" \"%ls\" \"%ls\" \"%ls\" \"%ls\" %ls", exe, a.ydkd, a.peer,
		 a.weston, a.launcher, a.explorer, a.port, a.pipe, a.pfile, a.prof, a.repofile, a.repodir, a.wclass);
	PROCESS_INFORMATION pi;
	BOOL made = CreateProcessW(exe, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS, NULL,
				   L"C:\\Windows\\System32", &si.StartupInfo, &pi);
	DWORD me = made ? 0 : GetLastError();
	DuplicateHandle(hw, wv, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
	if (!made) {
		outf("FAIL Weston を親にして起動できない (err %lu)\n", me);
		DeleteFileW(pfile);
		return 2;
	}
	HANDLE rt = CreateThread(NULL, 0, read_thread, NULL, 0, NULL);
	/* 子が終わるまで、自分の窓のメッセージを回す (子の PostMessage を受ける) */
	DWORD t0 = GetTickCount();
	while (MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, 1000, QS_ALLINPUT) != WAIT_OBJECT_0 && GetTickCount() - t0 < 60000)
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageW(&msg);
	while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
		DispatchMessageW(&msg);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	if (code == STILL_ACTIVE)
		TerminateProcess(pi.hProcess, 1);
	if (WaitForSingleObject(rt, 3000) != WAIT_OBJECT_0)
		CancelSynchronousIo(rt);
	WaitForSingleObject(rt, 1000);

	/* 子の行: ctx はそのまま、R は表に */
	for (char *line = child_out ? strtok(child_out, "\n") : NULL; line; line = strtok(NULL, "\n")) {
		if (line[0] == 'R' && line[1] == '\t' && nwst < 64) {
			char *n = line + 2, *st = strchr(n, '\t');
			if (!st)
				continue;
			*st++ = 0;
			char *d = strchr(st, '\t');
			if (!d)
				continue;
			*d++ = 0;
			snprintf(wst[nwst].name, sizeof wst[nwst].name, "%s", n);
			snprintf(wst[nwst].st, sizeof wst[nwst].st, "%s", st);
			wst[nwst++].d = strtoul(d, NULL, 10);
		} else if (strcmp(line, "HOOKREADY"))
			outf("%s\n", line);
	}
	outf("%-48s %-16s %s\n", "", "launcher(Medium)", "Weston token");
	for (int i = 0; i < nmed; i++) {
		struct row *w = NULL;
		for (int k = 0; k < nwst && !w; k++)
			if (!strcmp(wst[k].name, med[i].name))
				w = &wst[k];
		char m[32], x[32];
		snprintf(m, sizeof m, "%s %lu", med[i].st, med[i].d);
		if (w)
			snprintf(x, sizeof x, "%s %lu", w->st, w->d);
		else
			snprintf(x, sizeof x, "(no result)");
		outf("%-48s %-16s %s\n", med[i].name, m, x);
	}
	outf("child exit=%lu, WM_APP received from child=%ld (from self=%ld), tcp accepted=%ld (incl. self)\n", code,
	     got_app, self_app, accepted);
	DeleteFileW(pfile);
	if (mw)
		DestroyWindow(mw);
	closesocket(lsock);
	return nwst ? 0 : 3;
}

int wmain(int argc, wchar_t **argv)
{
	out = GetStdHandle(STD_OUTPUT_HANDLE);
	if (argc == 8 && !wcscmp(argv[1], L"launch"))
		return launch(argv + 2);
	if (argc == 14 && !wcscmp(argv[1], L"probe")) {
		probe_mode = 1;
		SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		struct args a;
		parse_args(&a, argv + 2);
		context_lines("child");
		checks(&a);
		return 0;
	}
	outf("使い方: w32railtoken launch WestonのWindowsのpid ydkdのpid ほかのydkprocのpid ydkdの名前 読むファイル 書くフォルダ\n");
	return 255;
}
