/*
 * ydkrdp.exe: Weston の RDP (ydk --desktop weston) を、Windows の RDP の ActiveX (mstscax.dll) を載せた窓に出す。
 *   ydkrdp [-p ポート] [-s 幅x高さ] [-z 倍率] [-n 名前] [ホスト]      (既定は 127.0.0.1、3390、1600x900、0)
 *   (-n は ydk.exe の名前。倍率が上がったときにパネルを並べ直すのに ydk -n 名前 --system を使う)
 *   ydkrdp -r [-p ポート] [ホスト]
 *   (RemoteApp の形。rdprail-shell の Weston につなぎ、Linux のアプリの窓を 1 枚ずつ Windows の窓に出す。窓は ActiveX
 *   が作り、ydkrdp の窓は出さない。全部のモニターと倍率は ActiveX が送る。同じポートには 1 つだけつなぎ、
 *   Weston が止まって切れたら終わる。internal/gui.md)
 *
 * 幅x高さは Windows の表示倍率を当てる前の大きさ (ほかのアプリの窓と同じ見た目の大きさになる)。RDP の画面は窓の中の
 * 画素数にし、Weston には整数の倍率 (-z。0 は表示倍率に近いもの。150% は 2) を desktopScaleFactor で知らせる。
 * Weston 13 は整数の倍率しか持てないため、150% などでは Weston の中の文字が Windows のアプリより少し大きく
 * (または小さく) なる。窓の大きさを変えたときと、表示倍率の違うモニターに移ったときは、つないだまま Weston の
 * 画面の大きさと倍率を変える (UpdateSessionDisplaySettings)
 *
 * mstsc.exe はマウスの動きを既定で 100 ms ためてから送る (レジストリの Min Send Interval)。Weston はカーソルを
 * 自分で描くので、カーソルもウィンドウの移動も 1 秒に約 9 回しか進まない。ActiveX なら接続ごとに
 * MinInputSendInterval を決められ、ユーザーのレジストリを書き換えなくてよい。
 * mstscax.dll と atl.dll は Windows のものを呼ぶだけで配らない。SDK のヘッダーを使わず、IDispatch で名前で呼ぶ。
 * サーバーの証明書の確かめは mstsc と同じ (警告を出す)。ydkd が待つ 127.0.0.1:3390 を、ほかのプロセスが先に
 * 取っていた場合に気づけるように
 */
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <ocidl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define INPUT_INTERVAL_MS 10
#define WM_FORWARDMSG 0x037F /* ATL: 窓のキーの入力を ActiveX に先に渡す */
#define CLOSE_TIMER 1
#define RESIZE_TIMER 2
#define SHELL_TIMER 3
#define FULLSCREEN_TIMER 4
#define SHELL_WAIT_MS 32000 /* Weston の起動から desktop-shell を止めてよくなるまで (30 秒) と余裕 */
#define RESIZE_DELAY_MS 500 /* 窓を引っ張っている間はつなぎ直さず、止まってから */
#define RDP_MIN 200
#define RDP_MAX 8192

typedef BOOL(WINAPI *AtlAxWinInit_t)(void);
typedef HRESULT(WINAPI *AtlAxAttachControl_t)(IUnknown *, HWND, IUnknown **);

static HWND top, ax;
static IDispatch *rdp;
static int closing;
static int fixed_scale; /* -z。0 は窓のあるモニターの表示倍率から */
static int connected, reconnecting, sent_w, sent_h, sent_scale;
static int shell_scale;       /* weston-desktop-shell が並べた倍率。0 はまだつないでいない */
static DWORD first_connect_tick;
static const wchar_t *distro; /* -n。ydk --system に渡す */
static int rail;              /* -r。RemoteApp の形 (アプリの窓は ActiveX が作る。この窓は出さない) */

/* 環境変数 YDKRDP_LOG があれば、そのファイルに経過を書く (窓だけの exe なので、ほかに出す先が無い) */
static void dbg(const wchar_t *fmt, ...)
{
	static FILE *f;
	static int tried;
	if (!tried) {
		wchar_t p[MAX_PATH];
		tried = 1;
		if (GetEnvironmentVariableW(L"YDKRDP_LOG", p, MAX_PATH))
			f = _wfopen(p, L"a, ccs=UTF-8");
	}
	if (!f)
		return;
	va_list ap;
	va_start(ap, fmt);
	fwprintf(f, L"%lu ", GetTickCount());
	vfwprintf(f, fmt, ap);
	fputwc(L'\n', f);
	fflush(f);
	va_end(ap);
}

static void msg(UINT icon, const wchar_t *fmt, ...)
{
	wchar_t m[512];
	va_list ap;
	va_start(ap, fmt);
	_vsnwprintf(m, 511, fmt, ap);
	va_end(ap);
	m[511] = 0;
	MessageBoxW(top, m, L"ydkrdp", icon);
}

static HRESULT call(IDispatch *d, const wchar_t *name, WORD flags, VARIANT *arg, VARIANT *ret)
{
	DISPID id, put = DISPID_PROPERTYPUT;
	LPOLESTR n = (LPOLESTR)name;
	if (ret)
		VariantInit(ret);
	HRESULT hr = d->lpVtbl->GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
	if (FAILED(hr))
		return hr;
	int is_put = (flags & DISPATCH_PROPERTYPUT) != 0;
	DISPPARAMS p = {arg, is_put ? &put : NULL, arg ? 1u : 0u, is_put ? 1u : 0u};
	EXCEPINFO ei;
	memset(&ei, 0, sizeof ei);
	UINT ae = 0;
	hr = d->lpVtbl->Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, flags, &p, ret, &ei, &ae);
	SysFreeString(ei.bstrSource);
	SysFreeString(ei.bstrDescription);
	SysFreeString(ei.bstrHelpFile);
	return hr;
}

/* 設定に失敗したら名前を出す (名前で呼ぶので、間違いはここでしか分からない) */
static int put(IDispatch *d, const wchar_t *name, VARIANT v)
{
	HRESULT hr = call(d, name, DISPATCH_PROPERTYPUT, &v, NULL);
	VariantClear(&v);
	dbg(L"put %ls: 0x%08lx", name, (unsigned long)hr);
	if (FAILED(hr)) {
		msg(MB_ICONWARNING, L"%ls を設定できません (0x%08lx)", name, (unsigned long)hr);
		return -1;
	}
	return 0;
}

static VARIANT v_int(int x)
{
	VARIANT v;
	VariantInit(&v);
	v.vt = VT_I4;
	v.lVal = x;
	return v;
}

static VARIANT v_str(const wchar_t *s)
{
	VARIANT v;
	VariantInit(&v);
	v.vt = VT_BSTR;
	v.bstrVal = SysAllocString(s);
	return v;
}

static int get_int(IDispatch *d, const wchar_t *name, int def)
{
	VARIANT r;
	if (FAILED(call(d, name, DISPATCH_PROPERTYGET, NULL, &r)))
		return def;
	int x = def;
	if (SUCCEEDED(VariantChangeType(&r, &r, 0, VT_I4)))
		x = r.lVal;
	VariantClear(&r);
	return x;
}

/* いちばん新しい AdvancedSettingsN (古い版の設定も全部持つ) */
static IDispatch *advanced(IDispatch *d)
{
	for (int n = 9; n >= 2; n--) {
		wchar_t name[32];
		swprintf(name, 32, L"AdvancedSettings%d", n);
		VARIANT r;
		if (SUCCEEDED(call(d, name, DISPATCH_PROPERTYGET, NULL, &r)) && r.vt == VT_DISPATCH && r.pdispVal)
			return r.pdispVal;
		VariantClear(&r);
	}
	return NULL;
}

/* 部品の既定のインターフェース (source が 0: IMsRdpClientN、1: イベントの IMsTscAxEvents) の IID を型情報から */
static int default_iid(IUnknown *unk, int source, IID *iid)
{
	IProvideClassInfo *pci = NULL;
	ITypeInfo *ci = NULL, *ti = NULL;
	TYPEATTR *ca = NULL, *ta = NULL;
	int found = 0;
	if (FAILED(unk->lpVtbl->QueryInterface(unk, &IID_IProvideClassInfo, (void **)&pci)) ||
	    FAILED(pci->lpVtbl->GetClassInfo(pci, &ci)) || FAILED(ci->lpVtbl->GetTypeAttr(ci, &ca)))
		goto out;
	for (UINT i = 0; i < ca->cImplTypes && !found; i++) {
		INT flags = 0;
		HREFTYPE ref;
		if (FAILED(ci->lpVtbl->GetImplTypeFlags(ci, i, &flags)) || !(flags & IMPLTYPEFLAG_FDEFAULT) ||
		    !(flags & IMPLTYPEFLAG_FSOURCE) != !source || FAILED(ci->lpVtbl->GetRefTypeOfImplType(ci, i, &ref)) ||
		    FAILED(ci->lpVtbl->GetRefTypeInfo(ci, ref, &ti)))
			continue;
		if (SUCCEEDED(ti->lpVtbl->GetTypeAttr(ti, &ta))) {
			*iid = ta->guid;
			found = 1;
			ti->lpVtbl->ReleaseTypeAttr(ti, ta);
		}
		ti->lpVtbl->Release(ti);
	}
out:
	if (ca)
		ci->lpVtbl->ReleaseTypeAttr(ci, ca);
	if (ci)
		ci->lpVtbl->Release(ci);
	if (pci)
		pci->lpVtbl->Release(pci);
	return found;
}

/* IID_IDispatch で問い合わせると Server などの名前を知らない IDispatch が返る (DISP_E_UNKNOWNNAME) ので、既定の
 * インターフェース (dual) で受ける */
static IDispatch *default_dispatch(IUnknown *unk)
{
	IID iid;
	IDispatch *d = NULL;
	if (default_iid(unk, 0, &iid))
		unk->lpVtbl->QueryInterface(unk, &iid, (void **)&d);
	return d;
}

/* --- イベント (IMsTscAxEvents)。切れたこと (と理由) はこれでしか分からない --- */
#define WM_RDP_DISCONNECTED (WM_APP + 1)
#define WM_RDP_CONNECT (WM_APP + 2)
#define WM_RDP_CONNECTED (WM_APP + 3)
#define WM_RDP_FULLSCREEN (WM_APP + 4)
enum {
	EV_CONNECTING = 1,
	EV_CONNECTED = 2,
	EV_LOGIN_COMPLETE = 3,
	EV_DISCONNECTED = 4,
	EV_ENTER_FULLSCREEN = 5,
	EV_CONFIRM_CLOSE = 15
};

static IID events_iid;

static HRESULT STDMETHODCALLTYPE sink_qi(IDispatch *s, REFIID riid, void **out)
{
	if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDispatch) || IsEqualIID(riid, &events_iid)) {
		*out = s;
		return S_OK;
	}
	*out = NULL;
	return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE sink_ref(IDispatch *s) { return 1; } /* 静的なので数えない */
static HRESULT STDMETHODCALLTYPE sink_tic(IDispatch *s, UINT *n)
{
	*n = 0;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_ti(IDispatch *s, UINT i, LCID l, ITypeInfo **t) { return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE sink_ids(IDispatch *s, REFIID r, LPOLESTR *n, UINT c, LCID l, DISPID *id)
{
	return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE sink_invoke(IDispatch *s, DISPID id, REFIID r, LCID l, WORD f, DISPPARAMS *p, VARIANT *ret,
					     EXCEPINFO *ei, UINT *ae)
{
	dbg(L"event %ld (%u args)", (long)id, p ? p->cArgs : 0);
	if (id == EV_CONNECTED)
		PostMessageW(top, WM_RDP_CONNECTED, 0, 0);
	else if (id == EV_ENTER_FULLSCREEN)
		PostMessageW(top, WM_RDP_FULLSCREEN, 0, 0);
	else if (id == EV_DISCONNECTED && p && p->cArgs >= 1) {
		VARIANT v;
		VariantInit(&v);
		long reason = SUCCEEDED(VariantChangeType(&v, &p->rgvarg[0], 0, VT_I4)) ? v.lVal : -1;
		PostMessageW(top, WM_RDP_DISCONNECTED, (WPARAM)reason, 0);
	} else if (id == EV_CONFIRM_CLOSE && p && p->cArgs >= 1 && (p->rgvarg[0].vt & VT_BYREF))
		*p->rgvarg[0].pboolVal = VARIANT_TRUE; /* 閉じてよい (Weston にはログオフが無い) */
	return S_OK;
}
static IDispatchVtbl sink_vtbl = {sink_qi, sink_ref, sink_ref, sink_tic, sink_ti, sink_ids, sink_invoke};
static IDispatch sink = {&sink_vtbl};

static void advise_events(IUnknown *unk)
{
	IConnectionPointContainer *cpc = NULL;
	IConnectionPoint *cp = NULL;
	DWORD cookie;
	HRESULT hr = E_FAIL;
	if (default_iid(unk, 1, &events_iid) &&
	    SUCCEEDED(unk->lpVtbl->QueryInterface(unk, &IID_IConnectionPointContainer, (void **)&cpc)) &&
	    SUCCEEDED(cpc->lpVtbl->FindConnectionPoint(cpc, &events_iid, &cp)))
		hr = cp->lpVtbl->Advise(cp, (IUnknown *)&sink, &cookie);
	dbg(L"advise 0x%08lx", (unsigned long)hr);
	if (cp)
		cp->lpVtbl->Release(cp);
	if (cpc)
		cpc->lpVtbl->Release(cpc);
}

/* 新しい版から。安全でない版 (MsRDP.MsRDP.N、NotSafeForScripting) は、つなぐ前に認証の警告を出してすぐ取り消し、
 * 理由 1 (こちらから切った) で終わった。ProgID があっても作れない版がある (このマシンの 13 は
 * CLASS_E_CLASSNOTAVAILABLE) ので、自分で作ってから載せる。AtlAxWin の窓の文字で渡すと、作れないときに URL と
 * みなして IE の部品を載せてしまう */
static IDispatch *create_control(HINSTANCE hi, int w, int h)
{
	HMODULE atl = LoadLibraryExW(L"atl.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	AtlAxWinInit_t init = atl ? (AtlAxWinInit_t)(void *)GetProcAddress(atl, "AtlAxWinInit") : NULL;
	AtlAxAttachControl_t attach = atl ? (AtlAxAttachControl_t)(void *)GetProcAddress(atl, "AtlAxAttachControl") : NULL;
	if (!init || !attach || !init()) {
		msg(MB_ICONERROR, L"System32 の atl.dll を使えません (%lu)", GetLastError());
		return NULL;
	}
	for (int n = 13; n >= 7; n--) {
		wchar_t progid[32];
		CLSID clsid;
		IUnknown *unk = NULL;
		swprintf(progid, 32, L"MsTscAx.MsTscAx.%d", n);
		if (FAILED(CLSIDFromProgID(progid, &clsid)) ||
		    FAILED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, (void **)&unk)))
			continue;
		IDispatch *d = default_dispatch(unk);
		HWND hw = d ? CreateWindowExW(0, L"AtlAxWin", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
					      0, 0, w, h, top, NULL, hi, NULL)
			    : NULL;
		HRESULT hr = hw ? attach(unk, hw, NULL) : E_FAIL;
		if (SUCCEEDED(hr))
			advise_events(unk);
		unk->lpVtbl->Release(unk);
		dbg(L"%ls: attach 0x%08lx", progid, (unsigned long)hr);
		if (SUCCEEDED(hr)) {
			ax = hw;
			return d;
		}
		if (hw)
			DestroyWindow(hw);
		if (d)
			d->lpVtbl->Release(d);
	}
	msg(MB_ICONERROR, L"RDP の ActiveX (MsTscAx.MsTscAx.7〜13) を作れません");
	return NULL;
}

/* IMsRdpExtendedSettings (IUnknown を継ぐだけで IDispatch ではないので、表を自分で書く) */
static const IID IID_ExtSettings = {0x302D8188, 0x0052, 0x4807, {0x80, 0x6A, 0x36, 0x2B, 0x62, 0x8F, 0x9A, 0xC5}};
typedef struct ext_settings ext_settings;
struct ext_settings {
	struct {
		HRESULT(STDMETHODCALLTYPE *QueryInterface)(ext_settings *, REFIID, void **);
		ULONG(STDMETHODCALLTYPE *AddRef)(ext_settings *);
		ULONG(STDMETHODCALLTYPE *Release)(ext_settings *);
		HRESULT(STDMETHODCALLTYPE *put_Property)(ext_settings *, BSTR, VARIANT *);
		HRESULT(STDMETHODCALLTYPE *get_Property)(ext_settings *, BSTR, VARIANT *);
	} *lpVtbl;
};

static int put_ext(ext_settings *e, const wchar_t *name, unsigned value)
{
	VARIANT v;
	VariantInit(&v);
	v.vt = VT_UI4;
	v.ulVal = value;
	BSTR n = SysAllocString(name);
	HRESULT hr = e->lpVtbl->put_Property(e, n, &v);
	SysFreeString(n);
	dbg(L"ext %ls=%u: 0x%08lx", name, value, (unsigned long)hr);
	return SUCCEEDED(hr) ? 0 : -1;
}

/* 150% は 2 (Weston 13 は整数の倍率しか持てない) */
static int scale_for(UINT dpi)
{
	if (fixed_scale)
		return fixed_scale;
	int s = (int)(dpi + USER_DEFAULT_SCREEN_DPI / 2) / USER_DEFAULT_SCREEN_DPI;
	return s < 1 ? 1 : s;
}

/* DeviceScaleFactor は 100、140、180 のどれか (Microsoft の説明。ほかの値は試していない) */
static int device_scale(int scale)
{
	return scale >= 2 ? 180 : 100;
}

/* Weston は desktopScaleFactor / 100 を出力の倍率にする。つないでいる間は変えられない (E_FAIL) */
static int set_scale(int scale)
{
	ext_settings *e = NULL;
	if (FAILED(rdp->lpVtbl->QueryInterface(rdp, &IID_ExtSettings, (void **)&e)) || !e)
		return -1;
	int r = put_ext(e, L"DesktopScaleFactor", scale * 100) < 0 || put_ext(e, L"DeviceScaleFactor", device_scale(scale)) < 0
			? -1
			: 0;
	e->lpVtbl->Release(e);
	return r;
}

/* RDP の画面の大きさは窓の中の画素数。幅は偶数でないと DisplayControl に断られる */
static void desktop_size(int *w, int *h)
{
	RECT rc;
	GetClientRect(top, &rc);
	*w = rc.right & ~1;
	*h = rc.bottom;
	*w = *w < RDP_MIN ? RDP_MIN : *w > RDP_MAX ? RDP_MAX : *w;
	*h = *h < RDP_MIN ? RDP_MIN : *h > RDP_MAX ? RDP_MAX : *h;
}

/* 窓の大きさかモニターの DPI が変わったら、Weston の画面の大きさと倍率を変える。Weston 13 の RDP には DisplayControl
 * (つないだまま変える。mstsc の動的な解像度) が無く、UpdateSessionDisplaySettings は E_UNEXPECTED になる。倍率は
 * つないでいる間は設定できない。つなぎ直すと Weston は新しい大きさと倍率に合わせる (アプリは動いたまま) ので、
 * 切ってから (WM_RDP_DISCONNECTED の reconnect) 新しい大きさと倍率でつなぐ */
static void update_display(void)
{
	/* つないでいる途中に変わった分は、つながってから見る (WM_RDP_CONNECTED) */
	if (!connected || closing)
		return;
	int w, h;
	desktop_size(&w, &h);
	int scale = scale_for(GetDpiForWindow(top));
	if (w == sent_w && h == sent_h && scale == sent_scale)
		return;
	HRESULT hr = call(rdp, L"Disconnect", DISPATCH_METHOD, NULL, NULL);
	dbg(L"resize to %dx%d scale %d: Disconnect 0x%08lx", w, h, scale, (unsigned long)hr);
	if (SUCCEEDED(hr)) {
		connected = 0;
		reconnecting = 1;
	}
}

/* Weston 13 の weston-desktop-shell は、出力の倍率が上がるとパネルを並べ直さない (時計が右端で切れるか消える。
 * 倍率が同じなら大きさを変えても追いつく)。止めれば Weston がすぐ起動し直し、新しい倍率で並べる (ほかのアプリは
 * そのまま)。Weston はシステムディストリにあるので、隣の ydk.exe の --system で止める。
 * Weston は起動から 30 秒以内に desktop-shell が死ぬと、動かないとみなして終わる
 * (desktop-shell/shell.c の check_desktop_shell_crash_too_early)。LKL の中では ps の etimes が 0 のままで Weston の
 * 起動からの時間が分からないが、Weston はこちらがつなぐより前に起動しているので、最初につないでから
 * SHELL_WAIT_MS たつまで待つ (schedule_restart_shell) */
static void restart_shell(void)
{
	/* 名前が無いと、ほかのディストリの ydkd を起動しかねないので何もしない */
	if (!distro)
		return;
	wchar_t exe[MAX_PATH], cmd[MAX_PATH + 160];
	DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
	wchar_t *slash = n && n < MAX_PATH ? wcsrchr(exe, L'\\') : NULL;
	if (!slash)
		return;
	wcscpy(slash + 1, L"ydk.exe");
	/* -f (コマンドライン) で探すと、これを動かす sh まで止めてしまう。プロセスの名前は 15 文字で切れる */
	swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" -n \"%ls\" --system pkill -x weston-desktop-", exe, distro);
	STARTUPINFOW si = {sizeof si};
	PROCESS_INFORMATION pi;
	BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	dbg(L"restart shell: %ls (%lu)", ok ? L"ok" : L"failed", ok ? 0 : GetLastError());
	if (ok) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

static void schedule_restart_shell(void)
{
	DWORD since = GetTickCount() - first_connect_tick;
	if (since >= SHELL_WAIT_MS) {
		restart_shell();
		return;
	}
	dbg(L"restart shell in %lu ms", SHELL_WAIT_MS - since);
	SetTimer(top, SHELL_TIMER, SHELL_WAIT_MS - since, NULL);
}

/* 切れた後に、いまの窓の大きさと倍率でつなぎ直す */
static int reconnect(void)
{
	desktop_size(&sent_w, &sent_h);
	sent_scale = scale_for(GetDpiForWindow(top));
	if (set_scale(sent_scale) < 0)
		dbg(L"scale %d を設定できません", sent_scale);
	if (put(rdp, L"DesktopWidth", v_int(sent_w)) < 0 || put(rdp, L"DesktopHeight", v_int(sent_h)) < 0)
		return -1;
	HRESULT hr = call(rdp, L"Connect", DISPATCH_METHOD, NULL, NULL);
	dbg(L"reconnect %dx%d scale %d: 0x%08lx", sent_w, sent_h, sent_scale, (unsigned long)hr);
	return SUCCEEDED(hr) ? 0 : -1;
}

static VARIANT v_bool(int x)
{
	VARIANT v;
	VariantInit(&v);
	v.vt = VT_BOOL;
	v.boolVal = x ? VARIANT_TRUE : VARIANT_FALSE;
	return v;
}

/* 型情報で interface を名前から探す */
static ITypeInfo *find_iface(ITypeLib *tl, const wchar_t *name)
{
	for (UINT i = 0, n = tl->lpVtbl->GetTypeInfoCount(tl); i < n; i++) {
		BSTR b = NULL;
		ITypeInfo *ti = NULL;
		if (FAILED(tl->lpVtbl->GetDocumentation(tl, (INT)i, &b, NULL, NULL, NULL)))
			continue;
		int hit = b && !wcscmp(b, name);
		SysFreeString(b);
		if (hit && SUCCEEDED(tl->lpVtbl->GetTypeInfo(tl, i, &ti)))
			return ti;
	}
	return NULL;
}

/* ti (と継いだ interface) の中のプロパティの put の vtable の位置 (バイト)。無ければ -1 */
static int put_offset(ITypeInfo *ti, const wchar_t *prop)
{
	TYPEATTR *ta = NULL;
	int off = -1;
	if (FAILED(ti->lpVtbl->GetTypeAttr(ti, &ta)))
		return -1;
	for (UINT i = 0; i < ta->cFuncs && off < 0; i++) {
		FUNCDESC *fd = NULL;
		BSTR b = NULL;
		if (FAILED(ti->lpVtbl->GetFuncDesc(ti, i, &fd)))
			continue;
		if (fd->invkind == INVOKE_PROPERTYPUT &&
		    SUCCEEDED(ti->lpVtbl->GetDocumentation(ti, fd->memid, &b, NULL, NULL, NULL)) && b && !wcscmp(b, prop))
			off = fd->oVft;
		SysFreeString(b);
		ti->lpVtbl->ReleaseFuncDesc(ti, fd);
	}
	if (off < 0 && ta->cImplTypes > 0) {
		HREFTYPE ref;
		ITypeInfo *base = NULL;
		if (SUCCEEDED(ti->lpVtbl->GetRefTypeOfImplType(ti, 0, &ref)) && SUCCEEDED(ti->lpVtbl->GetRefTypeInfo(ti, ref, &base))) {
			off = put_offset(base, prop);
			base->lpVtbl->Release(base);
		}
	}
	ti->lpVtbl->ReleaseTypeAttr(ti, ta);
	return off;
}

/* IMsRdpClientNonScriptableN は IDispatch でないので、型情報から vtable の位置を引いて呼ぶ (手で数えない) */
static int put_nonscriptable_bool(const wchar_t *iface, const wchar_t *prop, int x)
{
	ITypeInfo *ci = NULL, *ti = NULL;
	ITypeLib *tl = NULL;
	TYPEATTR *ta = NULL;
	IUnknown *p = NULL;
	UINT idx;
	HRESULT hr = E_FAIL;
	int off = -1;
	if (SUCCEEDED(rdp->lpVtbl->GetTypeInfo(rdp, 0, LOCALE_USER_DEFAULT, &ci)) &&
	    SUCCEEDED(ci->lpVtbl->GetContainingTypeLib(ci, &tl, &idx)) && (ti = find_iface(tl, iface)) &&
	    SUCCEEDED(ti->lpVtbl->GetTypeAttr(ti, &ta)) && (off = put_offset(ti, prop)) >= 0 &&
	    SUCCEEDED(rdp->lpVtbl->QueryInterface(rdp, &ta->guid, (void **)&p)) && p) {
		typedef HRESULT(STDMETHODCALLTYPE * put_bool_t)(IUnknown *, VARIANT_BOOL);
		put_bool_t f = (put_bool_t)((void **)*(void **)p)[off / sizeof(void *)];
		hr = f(p, x ? VARIANT_TRUE : VARIANT_FALSE);
		p->lpVtbl->Release(p);
	}
	if (ta)
		ti->lpVtbl->ReleaseTypeAttr(ti, ta);
	if (ti)
		ti->lpVtbl->Release(ti);
	if (tl)
		tl->lpVtbl->Release(tl);
	if (ci)
		ci->lpVtbl->Release(ci);
	dbg(L"%ls.%ls=%d (vtable %d): 0x%08lx", iface, prop, x, off, (unsigned long)hr);
	return SUCCEEDED(hr) ? 0 : -1;
}

/* RemoteApp の形はつなぐ前に決める。モニターの並びと倍率は ActiveX が自分で送る (UseMultimon で全部のモニター。
 * 無いと隠したこの窓の大きさの画面が 1 枚になり、その外にあるアプリの窓は出ない) */
static int setup_rail(const wchar_t *host, int port)
{
	if (put_nonscriptable_bool(L"IMsRdpClientNonScriptable5", L"UseMultimon", 1) < 0)
		msg(MB_ICONWARNING, L"UseMultimon を設定できないので、Linux のウィンドウは主モニターの一部にしか出ません");
	VARIANT r;
	if (FAILED(call(rdp, L"RemoteProgram2", DISPATCH_PROPERTYGET, NULL, &r)) || r.vt != VT_DISPATCH || !r.pdispVal) {
		VariantClear(&r);
		msg(MB_ICONERROR, L"RemoteProgram2 を取れません (RemoteApp の形にできません)");
		return -1;
	}
	int ret = put(r.pdispVal, L"RemoteProgramMode", v_bool(1));
	VariantClear(&r);
	if (ret < 0 || put(rdp, L"Server", v_str(host)) < 0)
		return -1;
	/* ActiveX は画面の大きさ (既定は載せた窓の大きさ) を主モニターの作業領域として送り、Weston はそれを最大化の
	 * 大きさに使う。主モニターの大きさにする (隠した窓も合わせる) */
	MONITORINFO mi = {sizeof mi};
	POINT origin = {0, 0};
	if (GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &mi)) {
		int w = (mi.rcMonitor.right - mi.rcMonitor.left) & ~1, h = mi.rcMonitor.bottom - mi.rcMonitor.top;
		SetWindowPos(top, NULL, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
		MoveWindow(ax, 0, 0, w, h, FALSE);
		put(rdp, L"DesktopWidth", v_int(w));
		put(rdp, L"DesktopHeight", v_int(h));
	}
	put(rdp, L"ColorDepth", v_int(32));
	IDispatch *a = advanced(rdp);
	if (!a) {
		msg(MB_ICONERROR, L"AdvancedSettings を取れません");
		return -1;
	}
	ret = put(a, L"RDPPort", v_int(port));
	put(a, L"MinInputSendInterval", v_int(INPUT_INTERVAL_MS));
	put(a, L"AuthenticationLevel", v_int(2));
	a->lpVtbl->Release(a);
	return ret;
}

static int setup(const wchar_t *host, int port, int w, int h, int scale)
{
	if (rail)
		return setup_rail(host, port);
	if (set_scale(scale) < 0 && scale > 1)
		msg(MB_ICONWARNING, L"倍率 %d を設定できないので、Weston の倍率は 1 のままです", scale);
	if (put(rdp, L"Server", v_str(host)) < 0 || put(rdp, L"DesktopWidth", v_int(w)) < 0 ||
	    put(rdp, L"DesktopHeight", v_int(h)) < 0)
		return -1;
	put(rdp, L"ColorDepth", v_int(32));
	IDispatch *a = advanced(rdp);
	if (!a) {
		msg(MB_ICONERROR, L"AdvancedSettings を取れません");
		return -1;
	}
	int r = put(a, L"RDPPort", v_int(port));
	if (r == 0 && put(a, L"MinInputSendInterval", v_int(INPUT_INTERVAL_MS)) < 0)
		msg(MB_ICONWARNING, L"マウスの動きは mstsc と同じく 100 ms ごとにまとめて送られます");
	/* 2: 証明書を確かめられなければ警告する (mstsc の既定) */
	put(a, L"AuthenticationLevel", v_int(2));
	a->lpVtbl->Release(a);
	/* Windows キーの組み合わせを Weston に渡す (1。既定の 2 は全画面のときだけ)。Weston の窓の操作は Super が
	 * 修飾キーで、Super+ドラッグで窓のどこをつかんでも動かせる。X のアプリが (0,0) を頼むと、タイトルバーが
	 * パネルの下に隠れてつかめない (glxgears)。修飾キーを Alt に変えると Alt+K が窓のアプリの強制終了になるので
	 * Weston の設定は変えない */
	VARIANT s;
	if (SUCCEEDED(call(rdp, L"SecuredSettings2", DISPATCH_PROPERTYGET, NULL, &s)) && s.vt == VT_DISPATCH && s.pdispVal)
		put(s.pdispVal, L"KeyboardHookMode", v_int(1));
	else
		msg(MB_ICONWARNING, L"SecuredSettings2 を取れないので、Windows キーは Weston に届きません");
	VariantClear(&s);
	return r;
}

/* RemoteApp の形で UseMultimon を付けると、ActiveX は全画面の形に入り、全画面の入れ物の窓 (UIMainClass) を
 * 主モニターいっぱいに黒く出す (アプリの窓は別の RAIL_WINDOW なので要らない)。このプロセスのものを隠す */
static BOOL CALLBACK hide_fullscreen_window(HWND hw, LPARAM lp)
{
	DWORD pid = 0;
	wchar_t cls[32];
	GetWindowThreadProcessId(hw, &pid);
	if (pid == GetCurrentProcessId() && GetClassNameW(hw, cls, 32) && !wcscmp(cls, L"UIMainClass") &&
	    IsWindowVisible(hw)) {
		ShowWindow(hw, SW_HIDE);
		dbg(L"hid UIMainClass %p", (void *)hw);
	}
	return TRUE;
}

static void focus_control(void)
{
	HWND c = GetWindow(ax, GW_CHILD);
	SetFocus(c ? c : ax);
}

static LRESULT CALLBACK wndproc(HWND hw, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_SIZE:
		if (ax)
			MoveWindow(ax, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
		if (wp != SIZE_MINIMIZED && !rail)
			SetTimer(hw, RESIZE_TIMER, RESIZE_DELAY_MS, NULL);
		return 0;
	case WM_DPICHANGED: {
		/* 表示倍率の違うモニターに移ったら、Windows の勧める大きさにして見た目の大きさを保つ */
		const RECT *r = (const RECT *)lp;
		SetWindowPos(hw, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
		return 0;
	}
	case WM_GETMINMAXINFO: {
		MINMAXINFO *mm = (MINMAXINFO *)lp;
		mm->ptMinTrackSize.x = mm->ptMinTrackSize.y = RDP_MIN;
		return 0;
	}
	case WM_RDP_CONNECTED:
		connected = 1;
		reconnecting = 0;
		if (rail)
			return 0;
		/* ydkg-weston は倍率 1 で起動する。動いていた Weston の倍率は分からないので、最初の接続でも並べ直す */
		if (!shell_scale)
			first_connect_tick = GetTickCount();
		if (sent_scale > 1 && sent_scale != shell_scale)
			schedule_restart_shell();
		shell_scale = sent_scale;
		update_display(); /* つなぐまでに窓の大きさやモニターが変わっていたとき */
		return 0;
	case WM_RDP_FULLSCREEN:
		if (rail) {
			EnumWindows(hide_fullscreen_window, 0);
			/* 知らせの後で出ることもあるので、少し後でもう一度見る */
			SetTimer(hw, FULLSCREEN_TIMER, 500, NULL);
		}
		return 0;
	case WM_SETFOCUS:
		if (ax)
			focus_control();
		return 0;
	case WM_RDP_DISCONNECTED: {
		/* 1〜3 はこちらか相手が切ったもの。それ以外はエラーなので、部品の説明を出す */
		int reason = (int)wp, ext = get_int(rdp, L"ExtendedDisconnectReason", 0);
		dbg(L"disconnected %d ext %d%ls", reason, ext, reconnecting ? L" (reconnecting)" : L"");
		if (reconnecting && !closing && reason >= 1 && reason <= 3) {
			/* 大きさを変えるために切ったもの。つなぎ直した後に相手から切れたら、ふつうに閉じる */
			reconnecting = 0;
			if (reconnect() == 0)
				return 0;
			msg(MB_ICONERROR, L"再接続できません");
			DestroyWindow(hw);
			return 0;
		}
		/* RemoteApp の形はメッセージを出さずに終わる (ydkd を止めると切れる。出したままだと mutex を持ち続け、ydk が
		 * つないでいるとみなして Weston を起動しない) */
		if (!closing && !rail && (reason < 1 || reason > 3)) {
			VARIANT args[2], r;
			args[0] = v_int(ext); /* 後ろの引数から */
			args[1] = v_int(reason);
			DISPID id;
			LPOLESTR n = L"GetErrorDescription";
			DISPPARAMS p = {args, NULL, 2, 0};
			VariantInit(&r);
			if (SUCCEEDED(rdp->lpVtbl->GetIDsOfNames(rdp, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id)))
				rdp->lpVtbl->Invoke(rdp, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &p, &r, NULL, NULL);
			msg(MB_ICONERROR, L"切れました (理由 %d、%d): %ls\nydk --system cat /run/ydkg/weston.log", reason, ext,
			    r.vt == VT_BSTR && r.bstrVal ? r.bstrVal : L"");
			VariantClear(&r);
		}
		DestroyWindow(hw);
		return 0;
	}
	case WM_RDP_CONNECT: {
		/* 窓が出てメッセージが回ってから。部品はつなぐ前に警告の窓を出すことがある */
		HRESULT hr = call(rdp, L"Connect", DISPATCH_METHOD, NULL, NULL);
		dbg(L"Connect 0x%08lx", (unsigned long)hr);
		if (FAILED(hr)) {
			msg(MB_ICONERROR, L"Connect が失敗しました (0x%08lx)", (unsigned long)hr);
			DestroyWindow(hw);
		} else
			focus_control();
		return 0;
	}
	case WM_CLOSE:
		if (rdp && get_int(rdp, L"Connected", 0) && !closing) {
			closing = 1;
			call(rdp, L"Disconnect", DISPATCH_METHOD, NULL, NULL);
			SetTimer(hw, CLOSE_TIMER, 3000, NULL); /* 切れた知らせが来なくても閉じる */
			return 0;
		}
		DestroyWindow(hw);
		return 0;
	case WM_TIMER:
		if (wp == CLOSE_TIMER)
			DestroyWindow(hw);
		else if (wp == RESIZE_TIMER) {
			KillTimer(hw, RESIZE_TIMER);
			update_display();
		} else if (wp == SHELL_TIMER) {
			KillTimer(hw, SHELL_TIMER);
			restart_shell();
		} else if (wp == FULLSCREEN_TIMER) {
			KillTimer(hw, FULLSCREEN_TIMER);
			EnumWindows(hide_fullscreen_window, 0);
		}
		return 0;
	case WM_NCDESTROY:
		/* WM_DESTROY で出すと、その後に壊れる RDP の部品の中のメッセージループが WM_QUIT を受け取ってしまい、
		 * 窓が消えてもプロセスが終わらなかった。子の窓がすべて壊れた後のここで出す */
		PostQuitMessage(0);
		break;
	}
	return DefWindowProcW(hw, m, wp, lp);
}

static void dpi_aware(void)
{
	typedef BOOL(WINAPI * set_t)(HANDLE);
	set_t f = (set_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
	if (f)
		f((HANDLE)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE prev, PWSTR cmdline, int show)
{
	const wchar_t *host = L"127.0.0.1";
	int port = 3390, w = 1600, h = 900, argc;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	for (int i = 1; argv && i < argc; i++) {
		if (!wcscmp(argv[i], L"-p") && i + 1 < argc)
			port = _wtoi(argv[++i]);
		else if (!wcscmp(argv[i], L"-s") && i + 1 < argc)
			swscanf(argv[++i], L"%dx%d", &w, &h);
		else if (!wcscmp(argv[i], L"-z") && i + 1 < argc)
			fixed_scale = _wtoi(argv[++i]);
		else if (!wcscmp(argv[i], L"-r"))
			rail = 1;
		else if (!wcscmp(argv[i], L"-n") && i + 1 < argc) {
			distro = argv[++i];
			if (!*distro)
				distro = NULL;
		}
		else
			host = argv[i];
	}
	if (port <= 0 || port > 65535 || w < RDP_MIN || h < RDP_MIN || w > RDP_MAX || h > RDP_MAX || fixed_scale < 0 ||
	    fixed_scale > 5) {
		msg(MB_ICONERROR, L"使い方: ydkrdp [-p ポート] [-s 幅x高さ] [-z 倍率 (1〜5。0 は表示スケールから)] [-n 名前] [ホスト]");
		return 2;
	}
	if (rail) {
		/* 窓が無いので、2 つ目は何もせずに終わる (Weston は新しくつないだ方に窓を送り直す) */
		wchar_t mutex[64];
		swprintf(mutex, 64, L"Local\\ydkrdp-rail-%d", port);
		HANDLE mx = CreateMutexW(NULL, FALSE, mutex);
		if (mx && GetLastError() == ERROR_ALREADY_EXISTS) {
			dbg(L"%ls: もう接続しています", mutex);
			return 0;
		}
	}
	dpi_aware();
	if (FAILED(OleInitialize(NULL)))
		return 1;
	WNDCLASSW wc = {0};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = hi;
	wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
	wc.lpszClassName = L"ydkrdp";
	RegisterClassW(&wc);
	DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
	wchar_t title[128];
	swprintf(title, 128, L"Weston (%ls:%d) - ydk", host, port);
	/* 窓が出るモニターの DPI は窓を作るまで分からないので、作ってから大きさを決める */
	top = CreateWindowExW(0, L"ydkrdp", title, style, CW_USEDEFAULT, CW_USEDEFAULT, w, h, NULL, NULL, hi, NULL);
	if (!top)
		return 1;
	UINT dpi = GetDpiForWindow(top);
	RECT rc = {0, 0, MulDiv(w, dpi, USER_DEFAULT_SCREEN_DPI), MulDiv(h, dpi, USER_DEFAULT_SCREEN_DPI)};
	AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
	/* モニターの作業領域に収める */
	MONITORINFO mi = {sizeof mi};
	GetMonitorInfoW(MonitorFromWindow(top, MONITOR_DEFAULTTONEAREST), &mi);
	int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
	int aw = mi.rcWork.right - mi.rcWork.left, ah = mi.rcWork.bottom - mi.rcWork.top;
	SetWindowPos(top, NULL, mi.rcWork.left + (aw > ww ? (aw - ww) / 2 : 0), mi.rcWork.top + (ah > wh ? (ah - wh) / 2 : 0),
		     ww < aw ? ww : aw, wh < ah ? wh : ah, SWP_NOZORDER | SWP_NOACTIVATE);
	desktop_size(&sent_w, &sent_h);
	sent_scale = scale_for(dpi);
	dbg(L"dpi %u: %dx%d, scale %d", dpi, sent_w, sent_h, sent_scale);
	rdp = create_control(hi, sent_w, sent_h);
	if (!rdp || setup(host, port, sent_w, sent_h, sent_scale) < 0) {
		DestroyWindow(top);
		return 1;
	}
	if (!rail) {
		ShowWindow(top, show);
		UpdateWindow(top);
	}
	PostMessageW(top, WM_RDP_CONNECT, 0, 0);
	MSG m;
	while (GetMessageW(&m, NULL, 0, 0) > 0) {
		if (m.message >= WM_KEYFIRST && m.message <= WM_KEYLAST && ax && (m.hwnd == ax || IsChild(ax, m.hwnd)) &&
		    SendMessageW(ax, WM_FORWARDMSG, 0, (LPARAM)&m))
			continue;
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
	rdp->lpVtbl->Release(rdp);
	OleUninitialize();
	return 0;
}
