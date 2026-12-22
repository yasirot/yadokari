/*
 * ydkproc を閉じ込めて起動する (docs/security.md の「3 の手当て」)。既定で入り、ホストの ydk.conf の sandbox = false か
 * ydkd の --no-sandbox で切る (Linux 側の /etc/ydk.conf からは変えられない)。
 *
 * - 主のトークンは制限トークン: グループはすべて deny-only、特権は最小 (DISABLE_MAX_PRIVILEGE)、制限の SID は
 *   NULL SID (S-1-0-0)。アクセスの判定はユーザーの SID と制限の SID の両方で通らないといけないので、それを許して
 *   いないもの (ユーザーのファイル、レジストリ、ydkd、ほかの ydkproc、\Device\Afd) は開けない
 * - GPU を使うとき (gpu = true) は win32k を切らない (D3DKMT は win32k を通る)。win32k を使うプロセスはウィンドウ
 *   ステーションに入らないといけないので、ydkd が作る別のウィンドウステーション (ユーザーの画面のある WinSta0 では
 *   ない) と、その中のデスクトップに置く。その DACL は NULL SID と AppContainer に許すので、制限の SID はほかと同じ
 *   NULL SID だけでよい。前は制限の SID にログオンの SID を入れて WinSta0 の中の別のデスクトップに置いていたので、
 *   WinSta0 の Default (ユーザーの画面) にも移れた。クリップボード (ウィンドウステーションごと) もジョブの UI の
 *   制限で塞ぐ
 * - 整合性レベルは Low (Untrusted では GPU が動かず、得るものも少ない)
 * - 既定の DACL とプロセスとスレッドの記述子はユーザーと SYSTEM だけ (NULL SID もログオンの SID も入れない)。
 *   ydkproc が作るスレッドや fork の子のプロセス (RtlCloneUserProcess) もこれを使うので、ほかの ydkproc からは
 *   開けない。ydkd (制限していない) は開ける
 * - 起動の間だけ、最初のスレッドを「同じアクセスの制限トークン」でなりすまさせる (DLL の読み込み)。主のトークンが
 *   制限トークンだと、なりすますトークンも制限トークンでないと受け付けられない (STATUS_BAD_IMPERSONATION_LEVEL で
 *   落ちた)。ydkproc は初期化の最初に RevertToSelf で捨てる (ydkproc の main.c)
 * - さらに AppContainer (yadokari.ydkproc。能力は渡さない) に入れる。制限トークンでは \Device\Afd\Endpoint から
 *   ソケットを作れてしまうため (docs/security.md の「残る弱いところ」)。AppContainer のプロセスは AppContainer で
 *   ないトークンになりすませないので、起動の間のトークンも同じ AppContainer にする。別のデスクトップには
 *   AppContainer の SID を足す (無いと gdi32 の初期化が失敗する)。プロファイルは消さない (ほかの ydkd も使う)
 */
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ydkd.h"
#include "../runtime/runtime.h"

static int sb_on, sb_gpu, sb_native, sb_kvm, sb_ready = -1;
static HANDLE sb_primary, sb_init;
/* native_gpu (ydk.conf。Linux のプログラムが Windows の d3d12.dll を直接呼ぶ。internal/android.md) の ydkproc の主の
 * トークン: UWP のアプリと同じく、ユーザーのグループは有効のまま (管理者系とログオンの SID は deny-only)、制限の SID は
 * 付けない。d3d12.dll と UMD (DriverStore) は使い始めたときに読み込まれ、Users と ALL APPLICATION PACKAGES に読みを
 * 許したファイルを読むため (制限の SID が NULL SID の sb_primary では、起動の後に DLL を開けない)。AppContainer、Low、
 * 別のウィンドウステーションのデスクトップ、ジョブの制限は sb_primary と同じ。届くのは、ユーザーかグループに許し、かつ
 * AppContainer (ALL APPLICATION PACKAGES か yadokari.ydkproc) にも許したものだけ */
static HANDLE sb_native_primary;
/* win32-rail の GUI の ydkproc (Weston だけ) の主のトークン: 制限の SID は無く、グループは管理者系のほかは有効
 * (IME のため。build_tokens)。ログオンの SID も有効 (WinSta0 と Default のデスクトップの DACL はログオンの SID に許して
 * いる)。ほかは sb_primary と同じ (Low、特権は最小、既定の DACL)。AppContainer も同じ。internal/gui.md */
static HANDLE sb_gui_primary;
static char sb_inst[100], sb_kpkg[200]; /* 分けたとき: インスタンスの SID とカーネル側の AppContainer の SID */
static SECURITY_ATTRIBUTES sb_sa;
static char sb_user[200], sb_logon[200]; /* SID の文字列 (ログオンの SID は無ければ空) */
static char sb_desktop[120];             /* ウィンドウステーション\デスクトップ。作れなければ空 */
static HDESK sb_hdesk;
static HWINSTA sb_hwinsta;               /* GPU の段階の別のウィンドウステーション */
static PSID sb_appc;                     /* AppContainer の SID */
static char sb_appc_str[200];
static SECURITY_CAPABILITIES sb_caps;
/* kvm のときのふつうの ydkproc の AppContainer: sb_caps に能力 hypervisorPlatform を足したもの。WHP が開く \\.\VidExo の
 * DACL はこの能力の SID に許している (tests/kvm/whplaunch.c)。win32-rail の Weston には付けない (sb_caps) */
static SECURITY_CAPABILITIES sb_proc_caps;
static SID_AND_ATTRIBUTES sb_kvm_cap;

#define APPC_NAME L"yadokari.ydkproc"

/*
 * AppContainer のプロファイルを作る (あれば同じ名前から SID を引く)。管理者の権限は要らない。SID を名前から引く
 * (DeriveAppContainerSidFromAppContainerName) だけで登録しないと、CreateProcessAsUser が ERROR_FILE_NOT_FOUND で
 * ydkproc を作らなかった (2026-11-13)。登録 (%LOCALAPPDATA%\Packages と HKCU) は残る
 */
static int make_appcontainer(void)
{
	typedef HRESULT(WINAPI * create_fn)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID *);
	typedef HRESULT(WINAPI * derive_fn)(PCWSTR, PSID *);
	HMODULE u = LoadLibraryExA("userenv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	create_fn cp = u ? (create_fn)(void *)GetProcAddress(u, "CreateAppContainerProfile") : NULL;
	derive_fn dv = u ? (derive_fn)(void *)GetProcAddress(u, "DeriveAppContainerSidFromAppContainerName") : NULL;
	HRESULT hr = cp ? cp(APPC_NAME, L"yadokari ydkproc", L"yadokari: Linux のプログラムを動かすプロセス", NULL, 0, &sb_appc)
			: E_FAIL;
	if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
		hr = dv ? dv(APPC_NAME, &sb_appc) : E_FAIL;
	char *s = NULL;
	if (FAILED(hr) || !ConvertSidToStringSidA(sb_appc, &s)) {
		lkr_log("サンドボックスの AppContainer を作れません (hr %lx)", (unsigned long)hr);
		return -1;
	}
	snprintf(sb_appc_str, sizeof sb_appc_str, "%s", s);
	LocalFree(s);
	sb_caps.AppContainerSid = sb_appc;
	sb_proc_caps = sb_caps;
	if (sb_kvm) {
		/* 能力の名前から SID を作る (kernelbase の DeriveCapabilitySidsFromName。グループの SID は使わない) */
		typedef BOOL(WINAPI * derive_cap_fn)(LPCWSTR, PSID **, DWORD *, PSID **, DWORD *);
		derive_cap_fn dc = (derive_cap_fn)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"),
									 "DeriveCapabilitySidsFromName");
		PSID *gs = NULL, *cs = NULL;
		DWORD ng = 0, nc = 0;
		if (!dc || !dc(L"hypervisorPlatform", &gs, &ng, &cs, &nc) || !nc) {
			lkr_log("能力 hypervisorPlatform の SID を作れません (err %lu)", GetLastError());
			return -1;
		}
		sb_kvm_cap.Sid = cs[0];
		sb_kvm_cap.Attributes = SE_GROUP_ENABLED;
		sb_proc_caps.Capabilities = &sb_kvm_cap;
		sb_proc_caps.CapabilityCount = 1;
	}
	return 0;
}

/* *t を同じ AppContainer のトークンに置き換える */
static int to_appcontainer(HANDLE *t)
{
	typedef LONG(NTAPI * lowbox_fn)(PHANDLE, HANDLE, ACCESS_MASK, void *, PSID, ULONG, PSID_AND_ATTRIBUTES, ULONG,
					HANDLE *);
	lowbox_fn f = (lowbox_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateLowBoxToken");
	HANDLE lb = NULL;
	LONG st = f ? f(&lb, *t, TOKEN_ALL_ACCESS, NULL, sb_appc, 0, NULL, 0, NULL) : -1;
	if (st < 0) {
		lkr_log("起動の間のトークンを AppContainer にできません (status %lx)", (unsigned long)st);
		return -1;
	}
	CloseHandle(*t);
	*t = lb;
	return 0;
}

void sandbox_set(int on, int gpu)
{
	sb_on = on;
	sb_gpu = gpu;
}

/* Linux のプログラムに Windows の d3d12.dll を直接呼ばせる (ydk.conf の native_gpu)。gpu = true のときだけ効く。
 * ydkproc には YDK_NATIVE_GPU で知らせる (/dev/dxg の ioctl が関数を渡すか。Linux のプログラムからは変えられない) */
void sandbox_set_native_gpu(int on)
{
	sb_native = on;
}

static void native_gpu_env(void)
{
	SetEnvironmentVariableA("YDK_NATIVE_GPU", sb_native && sb_gpu ? "1" : "0");
	/* /dev/kvm (runtime/kvm.c)。Linux のプログラムからは変えられない */
	SetEnvironmentVariableA("YDK_KVM", sb_kvm ? "1" : "0");
}

/* /dev/kvm を見せて、ydkproc に WHP を使わせる (ydk.conf の kvm。serve.c が WHP を確かめてから) */
void sandbox_set_kvm(int on)
{
	sb_kvm = on;
}

/*
 * WHP が使えるか (Windows の機能「Windows ハイパーバイザー プラットフォーム」が有効で、ハイパーバイザーが動いている)。
 * DLL は System32 から、ydkproc と同じ順に読む (runtime/kvm.c の whp_load。WinHvPlatform.dll だけをその形で読むと
 * 失敗したことがある)。ydkd は閉じ込めていないので、能力なしで確かめられる
 */
int sandbox_whp_present(void)
{
	static const char *const dlls[] = {"cfgmgr32.dll", "devobj.dll", "vid.dll", "winhvplatform.dll"};
	HMODULE m = NULL;
	for (unsigned i = 0; i < sizeof dlls / sizeof dlls[0]; i++)
		if (!(m = LoadLibraryExA(dlls[i], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)))
			return 0;
	typedef HRESULT(WINAPI * getcap_fn)(UINT32, void *, UINT32, UINT32 *);
	getcap_fn gc = (getcap_fn)(void *)GetProcAddress(m, "WHvGetCapability");
	UINT64 cap[8] = {0}; /* WHV_CAPABILITY。0 (WHvCapabilityCodeHypervisorPresent) は BOOL */
	UINT32 n = 0;
	return gc && SUCCEEDED(gc(0, cap, sizeof cap, &n)) && (UINT32)cap[0] != 0;
}

static void *token_info(HANDLE t, TOKEN_INFORMATION_CLASS c)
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

static int set_low(HANDLE t)
{
	PSID s = NULL;
	if (!ConvertStringSidToSidA("S-1-16-4096", &s))
		return -1;
	TOKEN_MANDATORY_LABEL l = {{s, SE_GROUP_INTEGRITY}};
	BOOL ok = SetTokenInformation(t, TokenIntegrityLevel, &l, sizeof l + GetLengthSid(s));
	LocalFree(s);
	return ok ? 0 : -1;
}

static int build_tokens(void)
{
	HANDLE me = NULL, init_primary = NULL;
	TOKEN_USER *user = NULL;
	TOKEN_GROUPS *groups = NULL;
	SID_AND_ATTRIBUTES *deny = NULL, *same = NULL, *deny_gui = NULL, *deny_native = NULL;
	char *usid = NULL, sddl[640];
	PSECURITY_DESCRIPTOR sd = NULL;
	PSID null_sid = NULL, restricted = NULL, logon = NULL;
	int r = -1;

	if (!OpenProcessToken(GetCurrentProcess(),
			      TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &me) ||
	    !(user = token_info(me, TokenUser)) || !(groups = token_info(me, TokenGroups)) ||
	    !ConvertSidToStringSidA(user->User.Sid, &usid) || !ConvertStringSidToSidA("S-1-0-0", &null_sid) ||
	    !ConvertStringSidToSidA("S-1-5-12", &restricted))
		goto out;
	snprintf(sb_user, sizeof sb_user, "%s", usid);
	deny = calloc(groups->GroupCount + 1, sizeof *deny);
	deny_gui = calloc(groups->GroupCount + 1, sizeof *deny_gui);
	deny_native = calloc(groups->GroupCount + 1, sizeof *deny_native);
	same = calloc(groups->GroupCount + 2, sizeof *same);
	DWORD nd = 0, ns = 0, ndg = 0, ndn = 0;
	same[ns++].Sid = user->User.Sid;
	for (DWORD i = 0; i < groups->GroupCount; i++) {
		DWORD a = groups->Groups[i].Attributes;
		if (a & SE_GROUP_INTEGRITY)
			continue;
		if ((a & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
			char *ls;
			logon = groups->Groups[i].Sid;
			if (ConvertSidToStringSidA(logon, &ls)) {
				snprintf(sb_logon, sizeof sb_logon, "%s", ls);
				LocalFree(ls);
			}
			/* native_gpu の ydkproc はログオンの SID を使わない (WinSta0 とユーザーの画面を開けないように) */
			deny_native[ndn++].Sid = groups->Groups[i].Sid;
		} else if (IsWellKnownSid(groups->Groups[i].Sid, WinBuiltinAdministratorsSid) ||
			   IsWellKnownSid(groups->Groups[i].Sid, WinBuiltinPowerUsersSid) ||
			   IsWellKnownSid(groups->Groups[i].Sid, WinBuiltinBackupOperatorsSid) ||
			   IsWellKnownSid(groups->Groups[i].Sid, WinLocalAccountAndAdministratorSid)) {
			/* win32-rail の Weston は管理者系のグループだけ deny-only にする (下の sb_gui_primary) */
			deny_gui[ndg++].Sid = groups->Groups[i].Sid;
			deny_native[ndn++].Sid = groups->Groups[i].Sid;
		}
		deny[nd++].Sid = groups->Groups[i].Sid;
		if (a & SE_GROUP_ENABLED)
			same[ns++].Sid = groups->Groups[i].Sid;
	}
	same[ns++].Sid = restricted;
	/* GPU の段階もログオンの SID は deny-only にし、制限の SID に入れない (別のウィンドウステーションに置くので要らない。
	 * 入れると WinSta0 と Default のデスクトップを開ける) */
	SID_AND_ATTRIBUTES restr[1] = {{null_sid, 0}};
	if (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, nd, deny, 0, NULL, 1, restr, &sb_primary))
		goto out;
	/* 分けたとき (split.c) は、カーネル側 (インスタンスの SID と、カーネル側の AppContainer の SID を持つ) も開けるように
	 * する。ほかの ydkproc はインスタンスの SID を持たないので、今までどおり開けない */
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)%s%s%s%s%s%s", usid, sb_inst[0] ? "(A;;GA;;;" : "", sb_inst,
		 sb_inst[0] ? ")" : "", sb_kpkg[0] ? "(A;;GA;;;" : "", sb_kpkg, sb_kpkg[0] ? ")" : "");
	BOOL present, defaulted;
	PACL dacl = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL) ||
	    !GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
		goto out;
	TOKEN_DEFAULT_DACL dd = {dacl};
	if (!SetTokenInformation(sb_primary, TokenDefaultDacl, &dd, sizeof dd) || set_low(sb_primary) < 0)
		goto out;
	/* win32-rail の GUI の ydkproc の主のトークン (ログオンの SID が無ければ作らない。そのときは win32-rail を断る)。
	 * Windows の IME は使い始めたときに TIP と辞書を System32 から読む。IMJPTIP.DLL の DACL は Users と ALL APPLICATION
	 * PACKAGES にしか読みを許していないので、グループをみな deny-only にしたトークンでは読めなかった (err 5。制限の SID
	 * を外しただけでも同じ)。UWP のアプリと同じく、ユーザーのグループは有効のまま (管理者系だけ deny-only)、制限の
	 * SID は付けない。AppContainer と Low はそのままなので、届くのはユーザーかグループに許し、かつ AppContainer
	 * (ALL APPLICATION PACKAGES か yadokari.ydkproc) にも許したものだけ */
	if (logon) {
		if (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, ndg, deny_gui, 0, NULL, 0, NULL, &sb_gui_primary) ||
		    !SetTokenInformation(sb_gui_primary, TokenDefaultDacl, &dd, sizeof dd) || set_low(sb_gui_primary) < 0)
			goto out;
	}
	/* native_gpu の ydkproc の主のトークン (上の sb_native_primary の注釈)。kvm も同じ形にする: WHP の \\.\VidExo は
	 * 制限の SID が NULL SID の sb_primary では、能力を足しても開けなかった (internal/backlog.md の「/dev/kvm（WHP）」) */
	if (((sb_native && sb_gpu) || sb_kvm) &&
	    (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, ndn, deny_native, 0, NULL, 0, NULL, &sb_native_primary) ||
	     !SetTokenInformation(sb_native_primary, TokenDefaultDacl, &dd, sizeof dd) || set_low(sb_native_primary) < 0))
		goto out;
	/* 起動の間のなりすまし: 制限の SID にユーザーと有効なグループと RESTRICTED を入れて、アクセスは制限していない
	 * ものと同じにする (Chromium の USER_RESTRICTED_SAME_ACCESS)。整合性レベルは主と同じ Low */
	if (!CreateRestrictedToken(me, 0, 0, NULL, 0, NULL, ns, same, &init_primary) || to_appcontainer(&init_primary) < 0 ||
	    !DuplicateTokenEx(init_primary, TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, NULL,
			      SecurityImpersonation, TokenImpersonation, &sb_init) ||
	    set_low(sb_init) < 0)
		goto out;
	sb_sa.nLength = sizeof sb_sa;
	sb_sa.lpSecurityDescriptor = sd;
	sb_sa.bInheritHandle = FALSE;
	sd = NULL;
	r = 0;
out:
	if (r < 0)
		lkr_log("サンドボックスのトークンを作れません (err %lu)", GetLastError());
	if (me)
		CloseHandle(me);
	if (init_primary)
		CloseHandle(init_primary);
	free(user);
	free(groups);
	free(deny);
	free(deny_gui);
	free(deny_native);
	free(same);
	if (usid)
		LocalFree(usid);
	if (sd)
		LocalFree(sd);
	if (null_sid)
		LocalFree(null_sid);
	if (restricted)
		LocalFree(restricted);
	return r;
}

/*
 * 画面に出ない別のデスクトップ。ydkproc が GetDC(NULL) で取れるのは、ユーザーの画面ではなくこの空のデスクトップに
 * なる。整合性レベルは Low (Medium のままだと Low のプロセスが使えない)。
 * GPU を使わない段階 (win32k を切ってある) は WinSta0 の中に作る。入れるのはユーザー、ログオンの SID、SYSTEM、
 * AppContainer の SID。
 * GPU の段階は、別のウィンドウステーション (WinSta0 ではないので、ユーザーの画面もクリップボードも無い) を作って、
 * その中に作る (CreateDesktop は呼んだプロセスのウィンドウステーションに作るので、作る間だけ移る。Chromium の
 * sandbox と同じ)。入れるのはユーザー、SYSTEM、AppContainer の SID と NULL SID (ydkproc の制限の SID)。ログオンの
 * SID は入れない
 */
static int make_desktop(void)
{
	char sddl[800], name[48];
	if (sb_gpu)
		snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;%s)(A;;GA;;;S-1-0-0)S:(ML;;NW;;;LW)", sb_user,
			 sb_appc_str);
	else
		snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)%s%s%s(A;;GA;;;SY)(A;;GA;;;%s)S:(ML;;NW;;;LW)", sb_user,
			 sb_logon[0] ? "(A;;GA;;;" : "", sb_logon, sb_logon[0] ? ")" : "", sb_appc_str);
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, FALSE};
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL))
		return -1;
	snprintf(name, sizeof name, "ydk-sandbox-%lu", GetCurrentProcessId());
	HWINSTA prev = NULL;
	char wsname[64] = "WinSta0";
	int r = -1;
	if (sb_gpu) {
		/* 名前を付けたウィンドウステーションは一般のユーザーには作れない (err 5)。名前を省くとシステムが付ける */
		prev = GetProcessWindowStation();
		sb_hwinsta = CreateWindowStationA(NULL, 0, GENERIC_ALL, &sa);
		if (!sb_hwinsta || !prev || !GetUserObjectInformationA(sb_hwinsta, UOI_NAME, wsname, sizeof wsname, NULL) ||
		    !SetProcessWindowStation(sb_hwinsta)) {
			lkr_log("サンドボックスのウィンドウステーションを作れません (err %lu)", GetLastError());
			goto out;
		}
	}
	sb_hdesk = CreateDesktopA(name, NULL, NULL, 0, GENERIC_ALL, &sa);
	if (sb_gpu && !SetProcessWindowStation(prev))
		lkr_log("ydkd のウィンドウステーションを戻せません (err %lu)", GetLastError());
	if (!sb_hdesk)
		goto out;
	snprintf(sb_desktop, sizeof sb_desktop, "%s\\%s", wsname, name);
	r = 0;
out:
	LocalFree(sa.lpSecurityDescriptor);
	return r;
}

/* ジョブ (ydkproc がみな入る) の UI の制限: クリップボード、グローバルアトム、ほかのプロセスの USER ハンドル、
 * デスクトップの切り替えと作成、システムの設定、画面の設定、ログオフ */
static int limit_job(HANDLE job)
{
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {
		JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_GLOBALATOMS |
		JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
		JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS};
	return job && SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui) ? 0 : -1;
}

/* win32-rail の Weston のジョブ (server.c の gui_job): クリップボードのほかは ydkproc のジョブと同じ UI の制限。
 * gui が有効なら Windows のクリップボードとやり取りしてよい (ユーザーの決め。internal/gui.md)。ほかの ydkproc は
 * 今までどおり触れない */
int sandbox_limit_gui_job(HANDLE job)
{
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_DESKTOP |
					      JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
					      JOB_OBJECT_UILIMIT_EXITWINDOWS};
	return job && SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui) ? 0 : -1;
}

/* server_init から 1 度だけ (予備を作るスレッドより先に)。作れなければ ydkproc を起動しない (閉じ込めずに
 * 動かすことはしない) */
/*
 * 32 ビットの Vulkan のブリッジ (internal/vk32.md): ydkproc32 が使い始めたときに読み込む ydkd.exe のフォルダの waydroid\vk32\*.dll
 * (Mesa の dzn と依存する DLL) に、ydkproc の AppContainer の読むことと実行を許す (無いときだけ足す)。native_gpu の
 * トークン (制限の SID が無い) でないと、どのみち起動の後に DLL を開けない
 */
static void grant_vk32(void)
{
	char dir[MAX_PATH], pat[MAX_PATH + 16], path[MAX_PATH * 2 + 16];
	DWORD n = GetModuleFileNameA(NULL, dir, sizeof dir);
	char *sl = n && n < sizeof dir ? strrchr(dir, '\\') : NULL;
	if (!sl)
		return;
	*sl = 0;
	snprintf(pat, sizeof pat, "%s\\waydroid\\vk32\\*.dll", dir);
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	const DWORD want = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
	do {
		snprintf(path, sizeof path, "%s\\waydroid\\vk32\\%s", dir, fd.cFileName);
		PACL dacl = NULL;
		PSECURITY_DESCRIPTOR sd = NULL;
		if (GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd))
			continue;
		int have = 0;
		for (DWORD k = 0; dacl && k < dacl->AceCount && !have; k++) {
			ACCESS_ALLOWED_ACE *ace;
			if (GetAce(dacl, k, (void **)&ace) && ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
			    EqualSid((PSID)&ace->SidStart, sb_appc) && (ace->Mask & want) == want)
				have = 1;
		}
		if (!have) {
			EXPLICIT_ACCESS_A ea;
			memset(&ea, 0, sizeof ea);
			ea.grfAccessPermissions = want;
			ea.grfAccessMode = GRANT_ACCESS;
			ea.grfInheritance = NO_INHERITANCE;
			ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
			ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
			ea.Trustee.ptstrName = (LPSTR)sb_appc;
			PACL nd = NULL;
			DWORD e = SetEntriesInAclA(1, &ea, dacl, &nd);
			if (!e)
				e = SetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, nd, NULL);
			if (nd)
				LocalFree(nd);
			if (e)
				lkr_log("サンドボックス: %s に ydkproc の読む権限を足せません (err %lu)", path, e);
		}
		LocalFree(sd);
	} while (FindNextFileA(h, &fd));
	FindClose(h);
}

int sandbox_start(HANDLE job)
{
	native_gpu_env();
	if (!sb_on) {
		sb_ready = 0;
		return 0;
	}
	sb_ready = -1;
	if (make_appcontainer() < 0 || build_tokens() < 0)
		return -1;
	if (make_desktop() < 0) {
		lkr_log("サンドボックスのデスクトップを作れません (err %lu)", GetLastError());
		return -1;
	}
	if (limit_job(job) < 0) {
		lkr_log("ジョブに UI の制限を付けられません (err %lu)", GetLastError());
		return -1;
	}
	/* ydkproc に GPU の段階かを知らせる (1: gdi32 を先に読み込む、0: win32k を切ってあるので /dev/dxg は使わせない)。
	 * Linux のプログラムからは変えられない */
	SetEnvironmentVariableA("YDK_SANDBOX_GPU", sb_gpu ? "1" : "0");
	sb_ready = 1;
	lkr_log("サンドボックス: ydkproc を制限トークン (Low、制限の SID は NULL%s) と AppContainer (%s) で、デスクトップ %s に置いて動かします",
		sb_gpu ? "。GPU を使うので win32k は切らず、別のウィンドウステーションに置きます" : "", sb_appc_str, sb_desktop);
	if (sb_native_primary && sb_native && sb_gpu) {
		lkr_log("サンドボックス: native_gpu なので、ydkproc のトークンは UWP のアプリと同じ形 (グループは有効、制限の SID は無し) "
			"にし、Windows の d3d12.dll を Linux のプログラムに渡します");
		grant_vk32();
	}
	if (sb_kvm)
		lkr_log("サンドボックス: kvm なので、ydkproc のトークンは UWP のアプリと同じ形 (グループは有効、制限の SID は無し) にし、"
			"能力 hypervisorPlatform を足して /dev/kvm を WHP で動かします");
	return 0;
}

/* --- 分けたときのカーネル側 (split.c。docs/ydkd-split.md) ---------------------------------------- */
#define KERNEL_APPC_NAME L"yadokari.ydkk"

void sandbox_split_sids(const char *inst, const char *kpkg)
{
	snprintf(sb_inst, sizeof sb_inst, "%s", inst ? inst : "");
	snprintf(sb_kpkg, sizeof sb_kpkg, "%s", kpkg ? kpkg : "");
}

/*
 * カーネル側のトークンを作る。主のトークン: グループはすべて deny-only、特権は最小、制限の SID は NULL SID と
 * インスタンスの SID、Low。既定の DACL はユーザー、SYSTEM、インスタンスの SID、カーネル側の AppContainer の SID
 * (LKL の thread_join が自分のスレッドを id で開く)。起動の間のなりすましのトークンは、ydkproc と同じく「同じアクセス
 * の制限トークン」を同じ AppContainer にしたもの (DLL を読み、Winsock を温めてから RevertToSelf で捨てる)。
 * AppContainer (yadokari.ydkk。能力は渡さない) の SID を *pkg と pkgstr に返す (プロセスを作るときに付ける)
 */
int sandbox_kernel_tokens(const char *inst, HANDLE *primary, HANDLE *init, PSID *pkg, char *pkgstr, size_t n,
			  SID_AND_ATTRIBUTES *caps, DWORD ncaps)
{
	typedef HRESULT(WINAPI * create_fn)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID *);
	typedef HRESULT(WINAPI * derive_fn)(PCWSTR, PSID *);
	typedef LONG(NTAPI * lowbox_fn)(PHANDLE, HANDLE, ACCESS_MASK, void *, PSID, ULONG, PSID_AND_ATTRIBUTES, ULONG,
					HANDLE *);
	HMODULE u = LoadLibraryExA("userenv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	create_fn cp = u ? (create_fn)(void *)GetProcAddress(u, "CreateAppContainerProfile") : NULL;
	derive_fn dv = u ? (derive_fn)(void *)GetProcAddress(u, "DeriveAppContainerSidFromAppContainerName") : NULL;
	HRESULT hr = cp ? cp(KERNEL_APPC_NAME, L"yadokari kernel", L"yadokari: LKL (Linux のカーネル) を動かすプロセス", NULL,
			     0, pkg)
			: E_FAIL;
	if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
		hr = dv ? dv(KERNEL_APPC_NAME, pkg) : E_FAIL;
	char *ps = NULL;
	if (FAILED(hr) || !ConvertSidToStringSidA(*pkg, &ps)) {
		lkr_log("カーネル側の AppContainer を作れません (hr %lx)", (unsigned long)hr);
		return -1;
	}
	snprintf(pkgstr, n, "%s", ps);
	LocalFree(ps);

	HANDLE me = NULL, same = NULL;
	TOKEN_USER *user = NULL;
	TOKEN_GROUPS *groups = NULL;
	SID_AND_ATTRIBUTES *deny = NULL, *keep = NULL;
	PSID null_sid = NULL, inst_sid = NULL, restricted = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	char *usid = NULL, sddl[640];
	int r = -1;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
			      &me) ||
	    !(user = token_info(me, TokenUser)) || !(groups = token_info(me, TokenGroups)) ||
	    !ConvertSidToStringSidA(user->User.Sid, &usid) || !ConvertStringSidToSidA("S-1-0-0", &null_sid) ||
	    !ConvertStringSidToSidA(inst, &inst_sid) || !ConvertStringSidToSidA("S-1-5-12", &restricted))
		goto out;
	deny = calloc(groups->GroupCount + 1, sizeof *deny);
	keep = calloc(groups->GroupCount + 2, sizeof *keep);
	DWORD nd = 0, nk = 0;
	keep[nk++].Sid = user->User.Sid;
	for (DWORD i = 0; i < groups->GroupCount; i++) {
		DWORD a = groups->Groups[i].Attributes;
		if (a & SE_GROUP_INTEGRITY)
			continue;
		deny[nd++].Sid = groups->Groups[i].Sid;
		if (a & SE_GROUP_ENABLED)
			keep[nk++].Sid = groups->Groups[i].Sid;
	}
	keep[nk++].Sid = restricted;
	SID_AND_ATTRIBUTES restr[2] = {{null_sid, 0}, {inst_sid, 0}};
	if (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, nd, deny, 0, NULL, 2, restr, primary))
		goto out;
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;%s)(A;;GA;;;%s)", usid, inst, pkgstr);
	BOOL present, defaulted;
	PACL dacl = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL) ||
	    !GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
		goto out;
	TOKEN_DEFAULT_DACL dd = {dacl};
	if (!SetTokenInformation(*primary, TokenDefaultDacl, &dd, sizeof dd) || set_low(*primary) < 0)
		goto out;
	/* 起動の間: 同じアクセスの制限トークンを同じ AppContainer に (AppContainer のプロセスはそうでないトークンになり
	 * すませない) */
	lowbox_fn lb = (lowbox_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateLowBoxToken");
	HANDLE lbt = NULL;
	if (!CreateRestrictedToken(me, 0, 0, NULL, 0, NULL, nk, keep, &same) || !lb ||
	    lb(&lbt, same, TOKEN_ALL_ACCESS, NULL, *pkg, ncaps, ncaps ? caps : NULL, 0, NULL) < 0 ||
	    !DuplicateTokenEx(lbt, TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, NULL, SecurityImpersonation,
			      TokenImpersonation, init) ||
	    set_low(*init) < 0) {
		if (lbt)
			CloseHandle(lbt);
		goto out;
	}
	CloseHandle(lbt);
	r = 0;
out:
	if (r < 0)
		lkr_log("カーネル側のトークンを作れません (err %lu)", GetLastError());
	if (me)
		CloseHandle(me);
	if (same)
		CloseHandle(same);
	free(user);
	free(groups);
	free(deny);
	free(keep);
	if (usid)
		LocalFree(usid);
	if (sd)
		LocalFree(sd);
	if (null_sid)
		LocalFree(null_sid);
	if (inst_sid)
		LocalFree(inst_sid);
	if (restricted)
		LocalFree(restricted);
	return r;
}

/* プロセスを作るときに付ける AppContainer。閉じ込めが有効でなければ NULL */
const SECURITY_CAPABILITIES *sandbox_caps(void)
{
	return sb_ready == 1 ? &sb_caps : NULL;
}

const SECURITY_CAPABILITIES *sandbox_proc_caps(void)
{
	return sb_ready == 1 ? &sb_proc_caps : NULL;
}

/*
 * プロセスを作るときに付けるミティゲーション (戻せない)。閉じ込めが有効でなければ 0。
 * 拡張ポイント (AppInit_DLLs など)、システム以外のフォント、リモートと Low のファイルからの DLL の読み込みを切る。
 * GPU を使わない段階は win32k の syscall も切る (D3DKMT は win32k を通るので、GPU の段階では切れない)。
 * ASLR の強制、厳しいハンドルの確かめ、CFG、動的なコードの禁止は付けない (スロットの番地が決まっている、Linux の
 * コードは書き換えのできる実行可能メモリを使う)
 */
DWORD64 sandbox_mitigation(void)
{
	if (sb_ready != 1)
		return 0;
	DWORD64 m = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
		    PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON |
		    PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
		    PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
	if (!sb_gpu)
		m |= PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON;
	/* 厳しいハンドルの確かめ (StrictHandleCheck) は AppContainer で既定で入り、fork の子には切っても必ず入るので、
	 * そのままにする (無効なハンドルを使うと 0xC0000008 で落ちる。runtime/trap.c が手がかりをログに出す) */
	return m;
}

/*
 * win32-rail の GUI の ydkproc: win32k を切らない (GPU の段階と同じ)。拡張ポイントの禁止も付けない: 付けると Windows の
 * IME の TIP (Google 日本語入力の GoogleIMEJaTIP64.dll など) がプロセスに読み込まれず、入力欄に IME を付けても日本語の
 * 入力に切り替わらなかった (AppContainer、Low、ジョブの制限はそのままでよかった。internal/gui.md の「守り」)
 */
DWORD64 sandbox_mitigation_gui(void)
{
	return sandbox_mitigation() & ~(DWORD64)(PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON |
						 PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON);
}

static BOOL create_as(HANDLE primary, char *desktop, const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si,
		      PROCESS_INFORMATION *pi);

/* CreateProcessA と同じ形。閉じ込めが有効なら閉じ込めて起動し、最初のスレッドを起動の間のトークンでなりすまさせる
 * (flags に CREATE_SUSPENDED が要る)。閉じ込めの用意ができなかったら起動しない */
BOOL sandbox_create_process(const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si, PROCESS_INFORMATION *pi)
{
	if (sb_ready == 0)
		return CreateProcessA(exe, cmd, NULL, NULL, TRUE, flags, NULL, NULL, si, pi);
	if (sb_ready < 0) {
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return create_as(sb_native_primary ? sb_native_primary : sb_primary, sb_desktop, exe, cmd, flags, si, pi);
}

/* win32-rail の GUI の ydkproc を起動する。閉じ込めないときは ydkd と同じデスクトップ */
BOOL sandbox_create_process_gui(const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si, PROCESS_INFORMATION *pi)
{
	static char user_desktop[] = "WinSta0\\Default";
	if (sb_ready == 0)
		return CreateProcessA(exe, cmd, NULL, NULL, TRUE, flags, NULL, NULL, si, pi);
	if (sb_ready < 0 || !sb_gui_primary) {
		lkr_log("win32-rail: GUI の ydkproc のトークンがありません (ログオンの SID がありません)");
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return create_as(sb_gui_primary, user_desktop, exe, cmd, flags, si, pi);
}

static BOOL create_as(HANDLE primary, char *desktop, const char *exe, char *cmd, DWORD flags, STARTUPINFOA *si,
		      PROCESS_INFORMATION *pi)
{
	si->lpDesktop = desktop;
	/* 作業フォルダは ydkproc.exe のあるフォルダにする (ydkd のものを受け継ぐと、起動の間にユーザーのフォルダを開いた
	 * ハンドルが残る) */
	char dir[MAX_PATH];
	snprintf(dir, sizeof dir, "%s", exe);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	if (!CreateProcessAsUserA(primary, exe, cmd, &sb_sa, &sb_sa, TRUE, flags, NULL, slash ? dir : NULL, si, pi))
		return FALSE;
	if (!SetThreadToken(&pi->hThread, sb_init)) {
		DWORD e = GetLastError();
		lkr_log("サンドボックス: 起動の間のなりすましを付けられません (err %lu)", e);
		TerminateProcess(pi->hProcess, 1);
		CloseHandle(pi->hThread);
		CloseHandle(pi->hProcess);
		SetLastError(e);
		return FALSE;
	}
	return TRUE;
}
