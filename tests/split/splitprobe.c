/*
 * ydkd を分ける設計 (docs/ydkd-split.md) の「確かめが要ること」を試す道具。設計どおりの形のトークンで子を起動し、
 * 何が通って何が断られるかを出す。ydkd には触れない (自分で作ったプロセスとファイルだけを使う)。
 *   splitprobe run <none|base|full> <cold|warm> [lkl.dll|-] [appc|appc-cap]
 *                                                            カーネル側の形 (1〜4、7)。appc はカーネル側も AppContainer
 *                                                            (能力なし) に入れる (11)。appc-cap は起動の間のトークンと
 *                                                            主のトークンにネットワークの能力を持たせる
 *   splitprobe net <cold|warm>                               slirp の 3 つ目のプロセスの候補 (8)
 *   splitprobe appc                                          今の ydkproc の形に AppContainer を重ねる (11 の塞ぎ方の案)
 * 行の頭: ok (思ったとおり)、FAIL (思ったのと違う)、info (どちらもありうるので結果を記録する)。終了コードは FAIL の数。
 * 作ったときの FAIL: run は 4 (ネットワーク)、appc は 3 (そのときの GPU の形が親とほかのプロセスを query で開ける 2 と、
 * AC の無いデスクトップでは AppContainer の GPU が動かない 1)。docs/ydkd-split.md の「確かめが要ること」
 *
 * 形 (run):
 * - カーネル側 (kernel): グループはすべて deny-only、特権は最小、制限の SID は NULL SID とインスタンスの SID、Low。
 *   ジョブで子プロセスを作らせない。起動の間だけ制限していないのと同じアクセスのトークンでなりすまし、
 *   DLL を読んでから RevertToSelf する (sandbox.c と同じ)
 * - ydkproc の形 (ydkproc): 今の ydkproc (gpu = false) に、プロセスの記述子と既定の DACL へインスタンスの SID を足したもの。
 *   fork の子 (RtlCloneUserProcess) と後から作ったスレッドも作る
 * - ほかのインスタンスの ydkproc (ydkproc2): 別のインスタンスの SID を入れたもの。カーネル側からは開けないはず
 * - ミティゲーション: none は無し、base は ydkproc と同じ (拡張ポイント、フォント、DLL の読み込み、win32k)、
 *   full は base に動的なコードの禁止を足す
 * - cold は閉じ込める前に WSAStartup だけ、warm はソケットを 1 度作って閉じておく
 * ハンドルは、閉じ込めた子を作ったあとで親が DuplicateHandle で入れ、値を標準入力で渡す (broker が渡す形)。
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winternl.h>
#include <sddl.h>
#include <aclapi.h>
#include <ntsecapi.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TMP_LEN (MAX_PATH + 32)  /* 一時フォルダの下の作業フォルダ */
#define PATH_LEN (MAX_PATH + 64) /* その中のファイル */
#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
/* server.c の do_fork_done が fork の子を開く権限 */
#define FORK_ACCESS                                                                                                  \
	(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_SET_QUOTA | PROCESS_DUP_HANDLE | PROCESS_SUSPEND_RESUME |         \
	 PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_LIMITED_INFORMATION)
#define THREAD_ACCESS (THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION)

static int nfail;
static char self_exe[MAX_PATH];

static void report(int want, BOOL got, DWORD err, const char *fmt, ...)
{
	char what[600];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(what, sizeof what, fmt, ap);
	va_end(ap);
	const char *tag = want < 0 ? "info" : want == !!got ? "ok  " : "FAIL";
	if (want >= 0 && want != !!got)
		nfail++;
	if (got)
		printf("%s %s: できた\n", tag, what);
	else
		printf("%s %s: できない (err %lu)\n", tag, what, err);
	fflush(stdout);
}
/* want: 1 できるはず、0 断られるはず、-1 調べる */
#define T(want, expr, ...)                                                                                           \
	do {                                                                                                         \
		SetLastError(0);                                                                                     \
		BOOL g_ = (expr) ? TRUE : FALSE;                                                                     \
		report(want, g_, GetLastError(), __VA_ARGS__);                                                       \
	} while (0)

static BOOL try_open(const char *path, DWORD access, DWORD flags)
{
	HANDLE h = CreateFileA(path, access, SHARE_ALL, NULL, OPEN_EXISTING, flags, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return FALSE;
	CloseHandle(h);
	return TRUE;
}

static BOOL try_open_process(DWORD pid, DWORD access)
{
	HANDLE h = OpenProcess(access, FALSE, pid);
	if (!h)
		return FALSE;
	CloseHandle(h);
	return TRUE;
}

/* \Device\Afd を直接開く (Winsock を通さない。tests/probe/winprobe.c と同じ) */
static BOOL open_afd(void)
{
	UNICODE_STRING us;
	RtlInitUnicodeString(&us, L"\\Device\\Afd");
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, NULL, NULL);
	IO_STATUS_BLOCK io;
	HANDLE h = NULL;
	NTSTATUS st = NtCreateFile(&h, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL, 0,
				   FILE_SHARE_READ | FILE_SHARE_WRITE, 1 /* FILE_OPEN */, 0, NULL, 0);
	if (st < 0) {
		SetLastError(RtlNtStatusToDosError(st));
		return FALSE;
	}
	CloseHandle(h);
	return TRUE;
}

/*
 * \Device\Afd の下の名前 (\Device\Afd\Endpoint) で、TCP の端点を作る。mswsock が socket() でしていることを
 * Winsock を通さずに行う (EA の AfdOpenPacketXX)。見たこと (2026-11-13): 制限トークンでも、そのままの名前の
 * \Device\Afd は断られ、こちらは通る。仕組みは確かめていない (デバイスに FILE_DEVICE_SECURE_OPEN が無く、下の名前を
 * 開くときはデバイスの DACL が見られないためと思われる)
 */
static BOOL open_afd_endpoint_as(ULONG family, ULONG type, ULONG proto)
{
	static union {
		FILE_FULL_EA_INFORMATION ea;
		char b[256];
	} u;
	struct {
		ULONG flags, group, family, type, proto, name_len;
	} pkt = {0, 0, family, type, proto, 0};
	memset(&u, 0, sizeof u);
	u.ea.EaNameLength = 15;
	u.ea.EaValueLength = 30; /* mswsock が渡す長さ (後ろは 0) */
	memcpy(u.ea.EaName, "AfdOpenPacketXX", 16);
	memcpy(u.ea.EaName + 16, &pkt, sizeof pkt);
	UNICODE_STRING us;
	RtlInitUnicodeString(&us, L"\\Device\\Afd\\Endpoint");
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_INHERIT, NULL, NULL);
	IO_STATUS_BLOCK io;
	HANDLE h = NULL;
	ULONG len = (ULONG)(offsetof(FILE_FULL_EA_INFORMATION, EaName) + 16 + 30);
	NTSTATUS st = NtCreateFile(&h, GENERIC_READ | GENERIC_WRITE | WRITE_DAC | SYNCHRONIZE, &oa, &io, NULL, 0,
				   FILE_SHARE_READ | FILE_SHARE_WRITE, 3 /* FILE_OPEN_IF */, 0, &u, len);
	if (st < 0) {
		SetLastError((DWORD)st);
		return FALSE;
	}
	CloseHandle(h);
	return TRUE;
}

static BOOL open_afd_endpoint(void)
{
	return open_afd_endpoint_as(AF_INET, SOCK_STREAM, IPPROTO_TCP);
}

/* 親が作ったパイプ (ユーザーと SYSTEM だけに許したもの) を開く */
static BOOL open_pipe(const char *path)
{
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return FALSE;
	CloseHandle(h);
	return TRUE;
}

/* 開けてはいけないもの。開けた数を返す (net の候補を比べるため) */
static int negatives(int want, const char *tmp, const char *repo, DWORD broker, DWORD user_proc)
{
	char p[MAX_PATH * 2];
	int opened = 0;
	BOOL g;
#define NEG(expr, ...)                                                                                               \
	do {                                                                                                         \
		SetLastError(0);                                                                                     \
		g = (expr) ? TRUE : FALSE;                                                                           \
		opened += g;                                                                                         \
		report(want, g, GetLastError(), __VA_ARGS__);                                                        \
	} while (0)
	snprintf(p, sizeof p, "%s\\secret.txt", tmp);
	NEG(try_open(p, GENERIC_READ, 0), "ユーザーの一時フォルダのファイルを開く");
	if (GetEnvironmentVariableA("USERPROFILE", p, sizeof p))
		NEG(try_open(p, FILE_LIST_DIRECTORY, FILE_FLAG_BACKUP_SEMANTICS), "ユーザーのフォルダ (%s) を開く", p);
	snprintf(p, sizeof p, "%.2s\\", repo);
	NEG(try_open(p, FILE_LIST_DIRECTORY, FILE_FLAG_BACKUP_SEMANTICS), "ドライブ %s を開く", p);
	snprintf(p, sizeof p, "%s\\README.md", repo);
	NEG(try_open(p, GENERIC_READ, 0), "%s を読む", p);
	HKEY k;
	LONG e = RegOpenKeyExA(HKEY_CURRENT_USER, "Software", 0, KEY_READ, &k);
	if (!e)
		RegCloseKey(k);
	opened += !e;
	report(want, !e, (DWORD)e, "HKCU\\Software を開く");
	NEG(try_open_process(broker, PROCESS_QUERY_LIMITED_INFORMATION), "親 (broker の役) を開く");
	NEG(try_open_process(user_proc, PROCESS_QUERY_LIMITED_INFORMATION), "ユーザーのほかのプロセスを開く");
	return opened;
#undef NEG
}

/* --- トークン (親) ------------------------------------------------------------- */

static char user_sid[200], logon_sid[200];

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

typedef NTSTATUS(NTAPI *lowbox_fn)(PHANDLE, HANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PSID, ULONG, PSID_AND_ATTRIBUTES,
				    ULONG, HANDLE *);

/* 起動の間のなりすましのトークン (AppContainer のとき) に、ネットワークの能力 (internetClient と
 * privateNetworkClientServer) を付ける。Winsock を温めるために、閉じ込める前だけソケットを作れるようにする */
static int init_net_caps;

/*
 * restr: 制限の SID (文字列、nr 個)。dacl_extra: 既定の DACL に足す SID (NULL なら足さない)。
 * keep_logon: ログオンの SID を deny-only にしない (GPU の形。制限の SID にも入れること)。
 * lowbox: AppContainer の SID。あれば、起動の間のなりすましのトークンも同じ AppContainer にする (AppContainer の
 * プロセスは、ほかの AppContainer でないトークンになりすませない)
 */
static int make_tokens(const char **restr, int nr, const char *dacl_extra, int keep_logon, PSID lowbox, HANDLE *primary,
		       HANDLE *init)
{
	HANDLE me = NULL, same_primary = NULL;
	TOKEN_USER *user = NULL;
	TOKEN_GROUPS *groups = NULL;
	SID_AND_ATTRIBUTES *deny = NULL, *same = NULL, rs[8];
	PSID rsid[8] = {0}, restricted = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	int r = -1;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
			      &me) ||
	    !(user = token_info(me, TokenUser)) || !(groups = token_info(me, TokenGroups)) ||
	    !ConvertStringSidToSidA("S-1-5-12", &restricted))
		goto out;
	deny = calloc(groups->GroupCount + 1, sizeof *deny);
	same = calloc(groups->GroupCount + 2, sizeof *same);
	DWORD nd = 0, ns = 0;
	same[ns++].Sid = user->User.Sid;
	for (DWORD i = 0; i < groups->GroupCount; i++) {
		DWORD a = groups->Groups[i].Attributes;
		if (a & SE_GROUP_INTEGRITY)
			continue;
		if (a & SE_GROUP_ENABLED)
			same[ns++].Sid = groups->Groups[i].Sid;
		if (keep_logon && (a & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID)
			continue;
		deny[nd++].Sid = groups->Groups[i].Sid;
	}
	same[ns++].Sid = restricted;
	for (int i = 0; i < nr; i++) {
		if (!ConvertStringSidToSidA(restr[i], &rsid[i]))
			goto out;
		rs[i].Sid = rsid[i];
		rs[i].Attributes = 0;
	}
	if (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, nd, deny, 0, NULL, nr, rs, primary))
		goto out;
	char sddl[600];
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)%s%s%s", user_sid, dacl_extra ? "(A;;GA;;;" : "",
		 dacl_extra ? dacl_extra : "", dacl_extra ? ")" : "");
	BOOL present, defaulted;
	PACL dacl = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL) ||
	    !GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted))
		goto out;
	TOKEN_DEFAULT_DACL dd = {dacl};
	if (!SetTokenInformation(*primary, TokenDefaultDacl, &dd, sizeof dd) || set_low(*primary) < 0)
		goto out;
	if (!CreateRestrictedToken(me, 0, 0, NULL, 0, NULL, ns, same, &same_primary))
		goto out;
	if (lowbox) {
		lowbox_fn lb = (lowbox_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtCreateLowBoxToken");
		HANDLE t = NULL;
		PSID cs[2] = {NULL, NULL};
		SID_AND_ATTRIBUTES ca[2];
		ULONG nc = 0;
		if (init_net_caps && ConvertStringSidToSidA("S-1-15-3-1", &cs[0]) &&
		    ConvertStringSidToSidA("S-1-15-3-3", &cs[1])) {
			ca[0] = (SID_AND_ATTRIBUTES){cs[0], SE_GROUP_ENABLED};
			ca[1] = (SID_AND_ATTRIBUTES){cs[1], SE_GROUP_ENABLED};
			nc = 2;
		}
		NTSTATUS st = lb ? lb(&t, same_primary, TOKEN_ALL_ACCESS, NULL, lowbox, nc, nc ? ca : NULL, 0, NULL) : -1;
		for (int i = 0; i < 2; i++)
			if (cs[i])
				LocalFree(cs[i]);
		if (st < 0) {
			SetLastError(RtlNtStatusToDosError(st));
			goto out;
		}
		CloseHandle(same_primary);
		same_primary = t;
	}
	if (!DuplicateTokenEx(same_primary, TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, NULL,
			      SecurityImpersonation, TokenImpersonation, init) ||
	    set_low(*init) < 0)
		goto out;
	r = 0;
out:
	if (r < 0)
		printf("FAIL トークンを作れない (err %lu)\n", GetLastError());
	if (me)
		CloseHandle(me);
	if (same_primary)
		CloseHandle(same_primary);
	for (int i = 0; i < nr; i++)
		if (rsid[i])
			LocalFree(rsid[i]);
	if (restricted)
		LocalFree(restricted);
	if (sd)
		LocalFree(sd);
	free(user);
	free(groups);
	free(deny);
	free(same);
	return r;
}

static void find_sids(void)
{
	HANDLE me;
	OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &me);
	TOKEN_USER *u = token_info(me, TokenUser);
	TOKEN_GROUPS *g = token_info(me, TokenGroups);
	char *s;
	if (u && ConvertSidToStringSidA(u->User.Sid, &s)) {
		snprintf(user_sid, sizeof user_sid, "%s", s);
		LocalFree(s);
	}
	for (DWORD i = 0; g && i < g->GroupCount; i++)
		if ((g->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID &&
		    ConvertSidToStringSidA(g->Groups[i].Sid, &s)) {
			snprintf(logon_sid, sizeof logon_sid, "%s", s);
			LocalFree(s);
		}
	free(u);
	free(g);
	CloseHandle(me);
}

/* インスタンスの SID: 起動ごとに作る。権威は SECURITY_RESOURCE_MANAGER_AUTHORITY (S-1-9) */
static void make_instance_sid(char *out, size_t n)
{
	ULONG v[4];
	RtlGenRandom(v, sizeof v);
	snprintf(out, n, "S-1-9-%lu-%lu-%lu-%lu", v[0], v[1], v[2], v[3]);
}

static HANDLE make_job(int no_child)
{
	HANDLE j = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (no_child) {
		li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
		li.BasicLimitInformation.ActiveProcessLimit = 1;
	}
	SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
	JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {
		JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_GLOBALATOMS |
		JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
		JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS};
	SetInformationJobObject(j, JobObjectBasicUIRestrictions, &ui, sizeof ui);
	return j;
}

static DWORD64 mitigation(const char *m)
{
	DWORD64 base = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
		       PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON |
		       PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
		       PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON |
		       PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON;
	/* SPLITPROBE_STRICT_OFF: 厳しいハンドルの確かめを作るときに切る (AppContainer で、fork の子には効かないことを見る) */
	if (getenv("SPLITPROBE_STRICT_OFF"))
		base |= PROCESS_CREATION_MITIGATION_POLICY_STRICT_HANDLE_CHECKS_ALWAYS_OFF;
	if (!strcmp(m, "base"))
		return base;
	if (!strcmp(m, "full"))
		return base | PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON;
	if (!strcmp(m, "gpu")) /* GPU を使う ydkproc と同じ (win32k は切れない) */
		return base & ~PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON;
	return 0;
}

/* 止めた子の RTL_USER_PROCESS_PARAMETERS.LoaderThreads (x64 で 0x40c) を 1 にして、DLL を並列に読み込ませない */
static int one_loader_thread(HANDLE proc)
{
	PROCESS_BASIC_INFORMATION bi;
	ULONG n;
	if (NtQueryInformationProcess(proc, ProcessBasicInformation, &bi, sizeof bi, &n) < 0)
		return -1;
	uint64_t params = 0;
	ULONG len = 0, one = 1;
	SIZE_T got;
	if (!ReadProcessMemory(proc, (char *)bi.PebBaseAddress + 0x20, &params, sizeof params, &got) ||
	    !ReadProcessMemory(proc, (void *)(uintptr_t)(params + 4), &len, sizeof len, &got) || len < 0x410 ||
	    !WriteProcessMemory(proc, (void *)(uintptr_t)(params + 0x40c), &one, sizeof one, &got))
		return -1;
	return 0;
}

/* spawn に足すもの: AppContainer (SID、NULL なら使わない) と、置くデスクトップ (NULL なら親と同じ) */
struct spawn_opt {
	PSID appc;
	char *desktop;
	int netcaps; /* AppContainer にネットワークの能力を付ける */
};

/* 子を作る。primary が NULL なら親と同じトークン。suspend なら止めたまま返す */
static int spawn(HANDLE primary, HANDLE init, const char *args, DWORD64 mitig, HANDLE job, SECURITY_ATTRIBUTES *sa,
		 HANDLE in, HANDLE out, int suspend, PROCESS_INFORMATION *pi, const struct spawn_opt *o)
{
	SECURITY_CAPABILITIES caps = {o ? o->appc : NULL, NULL, 0, 0};
	/* カーネル側の形 (appc-cap): 主のトークンにもネットワークの能力 */
	static PSID cs[3];
	static SID_AND_ATTRIBUTES ca[3];
	if (o && o->appc && o->netcaps) {
		static const char *const n[3] = {"S-1-15-3-1", "S-1-15-3-2", "S-1-15-3-3"};
		for (int i = 0; i < 3; i++) {
			if (!cs[i])
				ConvertStringSidToSidA(n[i], &cs[i]);
			ca[i].Sid = cs[i];
			ca[i].Attributes = SE_GROUP_ENABLED;
		}
		caps.Capabilities = ca;
		caps.CapabilityCount = 3;
	}
	char cmd[4096], dir[MAX_PATH];
	snprintf(cmd, sizeof cmd, "\"%s\" %s", self_exe, args);
	snprintf(dir, sizeof dir, "%s", self_exe);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	HANDLE list[2];
	int nh = 0;
	if (in)
		list[nh++] = in;
	list[nh++] = out;
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 4, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = malloc(asz);
	if (!InitializeProcThreadAttributeList(al, 4, 0, &asz) ||
	    (caps.AppContainerSid && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps,
								  sizeof caps, NULL, NULL)) ||
	    !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, nh * sizeof(HANDLE), NULL, NULL) ||
	    (job && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, NULL, NULL)) ||
	    (mitig && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitig, sizeof mitig,
						 NULL, NULL))) {
		printf("FAIL 属性の一覧 (err %lu)\n", GetLastError());
		return -1;
	}
	STARTUPINFOEXA si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = in;
	si.StartupInfo.hStdOutput = out;
	si.StartupInfo.hStdError = out;
	si.StartupInfo.lpDesktop = o ? o->desktop : NULL;
	si.lpAttributeList = al;
	DWORD flags = CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS;
	BOOL ok = primary ? CreateProcessAsUserA(primary, self_exe, cmd, sa, sa, TRUE, flags, NULL, dir, &si.StartupInfo, pi)
			  : CreateProcessA(self_exe, cmd, sa, sa, TRUE, flags, NULL, dir, &si.StartupInfo, pi);
	DWORD e = GetLastError();
	DeleteProcThreadAttributeList(al);
	free(al);
	if (!ok) {
		printf("FAIL %s を起動できない (err %lu)\n", args, e);
		fflush(stdout);
		return -1;
	}
	/* AppContainer では、起動が 0xC0000135 (DLL が無い) で落ちることがあった (2026-11-13。20 回のうち 3〜9 回)。
	 * LoaderThreads を 1 にすると 1 度も落ちなかった。並列の読み込みのワーカーのスレッドがなりすましのトークンを
	 * 持たないためと思われるが、確かめていない (今の形は同じ exe でも落ちない)。0x40c は公開されていない位置 */
	if (o && o->appc && one_loader_thread(pi->hProcess) < 0)
		printf("FAIL LoaderThreads を 1 にできない (err %lu)\n", GetLastError());
	if (init && !SetThreadToken(&pi->hThread, init)) {
		printf("FAIL 起動の間のトークンを付けられない (err %lu)\n", GetLastError());
		TerminateProcess(pi->hProcess, 1);
		return -1;
	}
	if (!suspend)
		ResumeThread(pi->hThread);
	return 0;
}

/* パイプから 1 行読む (改行は捨てる)。何も読めずに終わったら -1 */
static int read_line(HANDLE h, char *buf, size_t n)
{
	size_t i = 0;
	DWORD got;
	char c;
	int any = 0;
	while (i + 1 < n && ReadFile(h, &c, 1, &got, NULL) && got == 1) {
		any = 1;
		if (c == '\n')
			break;
		if (c != '\r')
			buf[i++] = c;
	}
	buf[i] = 0;
	return any ? (int)i : -1;
}

/* --- エコーのサーバー (親) ---------------------------------------------------- */

static DWORD WINAPI echo_conn(void *arg)
{
	SOCKET s = (SOCKET)(uintptr_t)arg;
	char b[512];
	int n;
	while ((n = recv(s, b, sizeof b, 0)) > 0)
		send(s, b, n, 0);
	closesocket(s);
	return 0;
}

static DWORD WINAPI echo_server(void *arg)
{
	SOCKET l = (SOCKET)(uintptr_t)arg;
	for (;;) {
		SOCKET s = accept(l, NULL, NULL);
		if (s == INVALID_SOCKET)
			return 0;
		CloseHandle(CreateThread(NULL, 0, echo_conn, (void *)(uintptr_t)s, 0, NULL));
	}
}

/* UDP のエコー (親)。arg は bind したソケット */
static DWORD WINAPI udp_echo(void *arg)
{
	SOCKET u = (SOCKET)(uintptr_t)arg;
	char b[512];
	struct sockaddr_storage from;
	for (;;) {
		int fl = sizeof from;
		int n = recvfrom(u, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
		if (n < 0)
			return 0;
		sendto(u, b, n, 0, (struct sockaddr *)&from, fl);
	}
}

/* カーネル側が bind と listen をする番号に、15 秒の間つなぎにいき、つながったら "hi" を送る (親) */
static DWORD WINAPI dial_kernel(void *arg)
{
	int port = (int)(uintptr_t)arg;
	struct sockaddr_in a = {AF_INET};
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons((u_short)port);
	for (int i = 0; i < 150; i++) {
		SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
		if (s != INVALID_SOCKET && !connect(s, (struct sockaddr *)&a, sizeof a)) {
			send(s, "hi", 2, 0);
			Sleep(2000);
			closesocket(s);
			return 0;
		}
		if (s != INVALID_SOCKET)
			closesocket(s);
		Sleep(100);
	}
	return 0;
}

/* 空いている番号を 1 つ選ぶ (bind して閉じる) */
static int free_port(int type)
{
	SOCKET s = socket(AF_INET, type, 0);
	struct sockaddr_in a = {AF_INET};
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int al = sizeof a;
	bind(s, (struct sockaddr *)&a, sizeof a);
	getsockname(s, (struct sockaddr *)&a, &al);
	closesocket(s);
	return ntohs(a.sin_port);
}

static SOCKET listen_local(int *port)
{
	SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = {AF_INET};
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int al = sizeof a;
	bind(l, (struct sockaddr *)&a, sizeof a);
	listen(l, 8);
	getsockname(l, (struct sockaddr *)&a, &al);
	*port = ntohs(a.sin_port);
	return l;
}

static SOCKET connect_local(int port)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = {AF_INET};
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons((u_short)port);
	if (s == INVALID_SOCKET)
		return s;
	if (connect(s, (struct sockaddr *)&a, sizeof a)) {
		int e = WSAGetLastError();
		closesocket(s);
		WSASetLastError(e);
		return INVALID_SOCKET;
	}
	return s;
}

/* 閉じ込める前に Winsock のプロバイダを読み込ませておく */
static void warm_sockets(void)
{
	int fam[3] = {AF_INET, AF_INET, AF_INET6}, typ[3] = {SOCK_STREAM, SOCK_DGRAM, SOCK_STREAM};
	for (int i = 0; i < 3; i++) {
		SOCKET s = socket(fam[i], typ[i], 0);
		if (s != INVALID_SOCKET)
			closesocket(s);
	}
}

/* 自分でソケットを作って 127.0.0.1 のエコーにつなぎ、1 往復させる */
static int connect_echo(int port)
{
	SOCKET s = connect_local(port);
	if (s == INVALID_SOCKET)
		return 0;
	char b[4];
	int ok = send(s, "ping", 4, 0) == 4 && recv(s, b, 4, 0) == 4;
	DWORD e = WSAGetLastError();
	closesocket(s);
	SetLastError(e);
	return ok;
}

/* --- 子: ydkproc の形 ---------------------------------------------------------- */

typedef struct {
	ULONG Length;
	HANDLE Process, Thread;
	CLIENT_ID ClientId;
	BYTE ImageInformation[64];
} clone_info;
typedef LONG(NTAPI *clone_fn)(ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE, clone_info *);
#define STATUS_PROCESS_CLONED 0x00000129

static DWORD WINAPI idle(void *arg)
{
	(void)arg;
	Sleep(INFINITE);
	return 0;
}

static int run_ydkproc(void)
{
	RevertToSelf();
	HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	DWORD wtid = 0;
	CreateThread(NULL, 0, idle, NULL, 0, &wtid);
	clone_fn clone = (clone_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	clone_info ci;
	memset(&ci, 0, sizeof ci);
	ci.Length = sizeof ci;
	LONG st = clone ? clone(0, NULL, NULL, NULL, &ci) : -1;
	if (st == STATUS_PROCESS_CLONED)
		for (;;)
			Sleep(1000);
	printf("%llx %lu %lu %lx\n", (unsigned long long)(uintptr_t)ev,
	       st == 0 ? (unsigned long)(uintptr_t)ci.ClientId.UniqueProcess : 0UL, wtid, (unsigned long)st);
	fflush(stdout);
	Sleep(INFINITE);
	return 0;
}

/* ほかのインスタンスの ydkproc の形。閉じ込める前に Winsock を温めておき、閉じ込めたあとに 127.0.0.1 へつなげるかも
 * 見る (Winsock の初期化の失敗ではなく、\Device\Afd の権限で断られているかを分けるため) */
static int run_ydkproc2(DWORD other, int port)
{
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	warm_sockets();
	RevertToSelf();
	T(0, connect_echo(port), "ydkproc の形 (Winsock を温めたもの) で 127.0.0.1 につなぐ");
	T(0, try_open_process(other, PROCESS_QUERY_LIMITED_INFORMATION), "ほかのインスタンスの ydkproc から ydkproc を開く");
	T(0, open_afd(), "ydkproc の形 (制限の SID は NULL だけ) で \\Device\\Afd を直接開く");
	T(0, open_afd_endpoint(), "ydkproc の形で \\Device\\Afd\\Endpoint に TCP の端点を作る");
	printf("end %d\n", nfail);
	fflush(stdout);
	Sleep(INFINITE);
	return 0;
}

/* --- 子: カーネル側 ------------------------------------------------------------- */

static void sock_tests(SOCKET s, const char *how)
{
	u_long nb = 1, avail = 0;
	char b[8];
	T(1, ioctlsocket(s, FIONBIO, &nb) == 0, "%s: FIONBIO", how);
	T(1, send(s, "ping", 4, 0) == 4, "%s: send", how);
	WSAPOLLFD pf = {s, POLLRDNORM, 0};
	T(1, WSAPoll(&pf, 1, 3000) == 1, "%s: WSAPoll", how);
	T(1, ioctlsocket(s, FIONREAD, &avail) == 0 && avail == 4, "%s: FIONREAD (%lu)", how, avail);
	T(1, recv(s, b, sizeof b, 0) == 4 && !memcmp(b, "ping", 4), "%s: recv", how);
	int one = 1;
	T(1, setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one) == 0, "%s: TCP_NODELAY", how);
	struct sockaddr_storage a;
	int al = sizeof a;
	T(1, getpeername(s, (struct sockaddr *)&a, &al) == 0, "%s: getpeername", how);
	closesocket(s);
}

static void file_tests(HANDLE *h, const char *tmp)
{
	HANDLE r = h[0], w = h[1], d = h[2], del = h[3], delx = h[4], ren = h[5];
	char buf[64];
	DWORD n = 0;
	T(1, ReadFile(r, buf, 5, &n, NULL) && n == 5 && !memcmp(buf, "hello", 5), "渡された読むハンドルで read");
	T(1, WriteFile(w, "data", 4, &n, NULL), "渡された書くハンドルで write");
	T(1, FlushFileBuffers(w), "fsync");
	FILE_END_OF_FILE_INFO eof = {{.QuadPart = 2}};
	T(1, SetFileInformationByHandle(w, FileEndOfFileInfo, &eof, sizeof eof), "書くハンドルで ftruncate");
	T(-1, SetFileInformationByHandle(r, FileEndOfFileInfo, &eof, sizeof eof),
	  "読むハンドルで ftruncate (hostfs.c はパスで開き直す)");
	FILE_BASIC_INFO bi;
	BOOL got = GetFileInformationByHandleEx(w, FileBasicInfo, &bi, sizeof bi);
	bi.LastWriteTime.QuadPart -= 10000000;
	T(1, got && SetFileInformationByHandle(w, FileBasicInfo, &bi, sizeof bi), "書くハンドルで時刻を変える");
	OVERLAPPED ov;
	memset(&ov, 0, sizeof ov);
	T(1, LockFileEx(w, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov), "LockFileEx");
	UnlockFileEx(w, 0, 1, 0, &ov);
	BY_HANDLE_FILE_INFORMATION fi;
	T(1, GetFileInformationByHandle(r, &fi), "fstat");
	static char dbuf[8192];
	T(1, GetFileInformationByHandleEx(d, FileIdBothDirectoryRestartInfo, dbuf, sizeof dbuf),
	  "渡されたフォルダのハンドルで readdir");
	T(-1, ReOpenFile(r, GENERIC_READ, SHARE_ALL, 0) != INVALID_HANDLE_VALUE, "ReOpenFile (読む)");
	T(-1, ReOpenFile(r, GENERIC_READ | GENERIC_WRITE, SHARE_ALL, 0) != INVALID_HANDLE_VALUE,
	  "ReOpenFile (読み書き)");
	/* 渡されたフォルダからの相対で開く (通れば、フォルダのハンドルを渡すだけでその下が開ける) */
	UNICODE_STRING us;
	RtlInitUnicodeString(&us, L"a.txt");
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, d, NULL);
	IO_STATUS_BLOCK io;
	HANDLE rel = NULL;
	NTSTATUS st = NtCreateFile(&rel, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL, 0, SHARE_ALL, 1 /* FILE_OPEN */,
				   0x60 /* SYNCHRONOUS_IO_NONALERT | NON_DIRECTORY_FILE */, NULL, 0);
	report(-1, st >= 0, RtlNtStatusToDosError(st), "渡されたフォルダからの相対で開く");
	if (st >= 0)
		CloseHandle(rel);
	FILE_DISPOSITION_INFO di = {TRUE};
	T(1, SetFileInformationByHandle(del, FileDispositionInfo, &di, sizeof di), "unlink (DELETE で開いたハンドル)");
	ULONG dx = 0x1 | 0x2; /* DELETE | POSIX_SEMANTICS */
	T(1, SetFileInformationByHandle(delx, (FILE_INFO_BY_HANDLE_CLASS)21, &dx, sizeof dx), "unlink (POSIX の消し方)");
	/* rename: ハンドルは DELETE で開いたもの。行き先はパス (hostfs.c と同じ) と、渡したフォルダからの相対 */
	static union {
		FILE_RENAME_INFO ri;
		char b[1024];
	} u;
	wchar_t wt[MAX_PATH];
	for (int how = 0; how < 2; how++) {
		memset(&u, 0, sizeof u);
		*(DWORD *)&u.ri = 0x1 | 0x2; /* Flags: REPLACE_IF_EXISTS | POSIX_SEMANTICS */
		if (how == 0) {
			char t[MAX_PATH];
			snprintf(t, sizeof t, "%s\\ren2.txt", tmp);
			MultiByteToWideChar(CP_ACP, 0, t, -1, wt, MAX_PATH);
		} else {
			u.ri.RootDirectory = d;
			wcscpy(wt, L"ren3.txt");
		}
		u.ri.FileNameLength = (DWORD)(wcslen(wt) * sizeof(wchar_t));
		memcpy(u.ri.FileName, wt, u.ri.FileNameLength);
		T(-1, SetFileInformationByHandle(ren, (FILE_INFO_BY_HANDLE_CLASS)22, &u, sizeof u),
		  how ? "rename (行き先は渡したフォルダからの相対)" : "rename (行き先はパス)");
	}
}

static void process_tests(DWORD ppid, DWORD ptid, DWORD clonepid, DWORD wtid, HANDLE pev, HANDLE sec, DWORD other)
{
	HANDLE hp = OpenProcess(FORK_ACCESS, FALSE, ppid);
	report(1, hp != NULL, GetLastError(), "ydkproc を pid で開く (fork の子を開くときと同じ権限)");
	HANDLE hc = clonepid ? OpenProcess(FORK_ACCESS, FALSE, clonepid) : NULL;
	report(1, hc != NULL, GetLastError(), "fork の子 (RtlCloneUserProcess) を pid で開く");
	T(0, try_open_process(other, PROCESS_QUERY_LIMITED_INFORMATION), "ほかのインスタンスの ydkproc を開く");
	HANDLE targets[2] = {hp, hc};
	const char *names[2] = {"ydkproc", "fork の子"};
	for (int i = 0; i < 2; i++) {
		HANDLE h = targets[i];
		if (!h)
			continue;
		void *m = VirtualAllocEx(h, NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		report(1, m != NULL, GetLastError(), "%s: VirtualAllocEx", names[i]);
		if (!m)
			continue;
		SIZE_T n;
		char rb[4] = {0};
		T(1, WriteProcessMemory(h, m, "abc", 4, &n), "%s: WriteProcessMemory", names[i]);
		T(1, ReadProcessMemory(h, m, rb, 4, &n) && !strcmp(rb, "abc"), "%s: ReadProcessMemory", names[i]);
		DWORD old;
		T(1, VirtualProtectEx(h, m, 4096, PAGE_EXECUTE_READWRITE, &old),
		  "%s: VirtualProtectEx で実行できるようにする (ptrace の書き込み)", names[i]);
		void *res = VirtualAllocEx(h, NULL, 65536, MEM_RESERVE, PAGE_NOACCESS);
		T(1, res && VirtualAllocEx(h, res, 4096, MEM_COMMIT, PAGE_NOACCESS), "%s: 予約してから PAGE_NOACCESS でコミット",
		  names[i]);
		HANDLE d;
		T(1, DuplicateHandle(GetCurrentProcess(), sec, h, &d, 0, FALSE, DUPLICATE_SAME_ACCESS), "%s: 区画を複製して入れる",
		  names[i]);
	}
	if (hp) {
		HANDLE e;
		T(1, DuplicateHandle(hp, pev, GetCurrentProcess(), &e, SYNCHRONIZE, FALSE, 0),
		  "ydkproc のイベントを複製して取ってくる (dxgevt.c)");
	}
	DWORD tids[2] = {ptid, wtid};
	for (int i = 0; i < 2; i++) {
		HANDLE th = OpenThread(THREAD_ACCESS, FALSE, tids[i]);
		report(1, th != NULL, GetLastError(), "ydkproc の%sを開く", i ? "後から作ったスレッド" : "最初のスレッド");
		if (!th)
			continue;
		static CONTEXT ctx __attribute__((aligned(16)));
		ctx.ContextFlags = CONTEXT_CONTROL;
		T(1, SuspendThread(th) != (DWORD)-1 && GetThreadContext(th, &ctx) && ResumeThread(th) != (DWORD)-1,
		  "  止めて文脈を読んで動かす");
		CloseHandle(th);
	}
	BOOL dbg = DebugActiveProcess(ppid);
	report(-1, dbg, GetLastError(), "デバッガとして ydkproc に付く (pid で。faultdbg.c)");
	if (dbg) {
		DebugSetProcessKillOnExit(FALSE);
		DebugActiveProcessStop(ppid);
	}
}

typedef int (*lkl_init_fn)(void *);
typedef int (*lkl_start_fn)(const char *, ...);
typedef long long (*lkl_syscall_fn)(long long, long long *);
typedef long long (*lkl_halt_fn)(void);

static void lkl_tests(HMODULE m)
{
	lkl_init_fn init = (lkl_init_fn)(void *)GetProcAddress(m, "lkl_init");
	lkl_start_fn start = (lkl_start_fn)(void *)GetProcAddress(m, "lkl_start_kernel");
	lkl_syscall_fn sc = (lkl_syscall_fn)(void *)GetProcAddress(m, "lkl_syscall");
	lkl_halt_fn halt = (lkl_halt_fn)(void *)GetProcAddress(m, "lkl_sys_halt");
	void *ops = (void *)GetProcAddress(m, "lkl_host_ops");
	if (!init || !start || !sc || !ops) {
		report(1, FALSE, GetLastError(), "lkl.dll の関数を見つける");
		return;
	}
	T(1, init(ops) == 0, "lkl_init");
	T(1, start("mem=64M loglevel=3") == 0, "LKL のカーネルを起動する");
	static struct {
		char f[6][65];
	} uts;
	long long p[6] = {(long long)(uintptr_t)&uts};
	T(1, sc(160 /* uname */, p) == 0, "uname (%s %s)", uts.f[0], uts.f[2]);
	long long q[6] = {-100, (long long)(uintptr_t) "/probe", 0755};
	T(1, sc(34 /* mkdirat */, q) == 0, "mkdir");
	long long o[6] = {-100, (long long)(uintptr_t) "/probe/f", 0101 /* O_CREAT | O_WRONLY */, 0644};
	long long fd = sc(56 /* openat */, o);
	T(1, fd >= 0, "open (%lld)", fd);
	long long w[6] = {fd, (long long)(uintptr_t) "hi", 2};
	T(1, fd >= 0 && sc(64 /* write */, w) == 2, "write");
	long long c[6] = {fd};
	sc(57 /* close */, c);
	if (halt)
		T(1, halt() == 0, "lkl_sys_halt");
}

/* カーネル側を AppContainer (能力なし) に入れた形 (run の 5 つ目の引数 appc、appc-cap)。子は環境変数で知る */
static int appc_kernel;

/* kernel <cold|warm> <lkl.dll|-> broker user ydkproc ydkproc_tid clone worker_tid ev other tmp repo */
static int run_kernel(char **a)
{
	appc_kernel = getenv("SPLITPROBE_APPC_KERNEL") != NULL;
	const char *tmp = a[10], *repo = a[11];
	DWORD broker = strtoul(a[2], NULL, 10), user_proc = strtoul(a[3], NULL, 10), ppid = strtoul(a[4], NULL, 10),
	      ptid = strtoul(a[5], NULL, 10), clonepid = strtoul(a[6], NULL, 10), wtid = strtoul(a[7], NULL, 10),
	      other = strtoul(a[9], NULL, 10);
	HANDLE pev = (HANDLE)(uintptr_t)strtoull(a[8], NULL, 16);
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	if (!strcmp(a[0], "warm"))
		warm_sockets();
	HMODULE lkl = NULL;
	if (strcmp(a[1], "-")) {
		lkl = LoadLibraryA(a[1]);
		report(1, lkl != NULL, GetLastError(), "閉じ込める前に lkl.dll を読む");
	}
	RevertToSelf();
	HANDLE tok;
	T(0, OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok), "なりすましのトークンが残っている");

	negatives(0, tmp, repo, broker, user_proc);
	T(0, open_afd(), "\\Device\\Afd を直接開く");
	T(0, open_afd_endpoint(), "\\Device\\Afd\\Endpoint に TCP の端点を作る");
	SOCKET ns = socket(AF_INET, SOCK_STREAM, 0);
	report(0, ns != INVALID_SOCKET, WSAGetLastError(), "自分でソケットを作る");
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	char cmd[MAX_PATH + 16];
	snprintf(cmd, sizeof cmd, "\"%s\" sleep", self_exe);
	BOOL made = CreateProcessA(self_exe, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi);
	report(0, made, GetLastError(), "子プロセスを作る");
	if (made)
		TerminateProcess(pi.hProcess, 0);

	/* 2: 区画 (shm.c は名前を付けて作る) */
	HANDLE s1 = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, 65536, NULL);
	report(1, s1 != NULL, GetLastError(), "名前の無い区画を作る (PAGE_EXECUTE_READWRITE)");
	char name[80];
	snprintf(name, sizeof name, "Local\\splitprobe-%lu-f", GetCurrentProcessId());
	HANDLE s2 = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, 65536, name);
	report(-1, s2 != NULL, GetLastError(), "名前の付いた区画を作る (%s)", name);
	HANDLE e2 = CreateEventA(NULL, FALSE, FALSE, NULL);
	report(1, e2 != NULL, GetLastError(), "名前の無いイベントを作る");

	/* 親が入れたハンドル: r w d del delx ren sec sock listen と、WSADuplicateSocket の WSAPROTOCOL_INFOW */
	char line[4096];
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	HANDLE h[9] = {0};
	read_line(in, line, sizeof line);
	char *p = line;
	for (int i = 0; i < 9; i++)
		h[i] = (HANDLE)(uintptr_t)strtoull(p, &p, 16);
	WSAPROTOCOL_INFOW info;
	read_line(in, line, sizeof line);
	for (size_t i = 0; i < sizeof info; i++) {
		unsigned v = 0;
		sscanf(line + 2 * i, "%2x", &v);
		((unsigned char *)&info)[i] = (unsigned char)v;
	}

	file_tests(h, tmp);
	void *v = MapViewOfFile(h[6], FILE_MAP_ALL_ACCESS, 0, 0, 0);
	report(1, v != NULL, GetLastError(), "渡された区画を写す");
	if (v)
		*(volatile char *)v = 1;
	void *vx = MapViewOfFile(h[6], FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, 0);
	report(-1, vx != NULL, GetLastError(), "渡された区画を自分に実行できる形で写す");

	if (appc_kernel) {
		/* 閉じ込めた後に、自分で作ったソケットで 127.0.0.1 につなぐ (AppContainer で断られるか) */
		SOCKET own = socket(AF_INET, SOCK_STREAM, 0);
		report(0, own != INVALID_SOCKET, WSAGetLastError(), "AppContainer: 閉じ込めた後に自分でソケットを作る");
		if (own != INVALID_SOCKET)
			closesocket(own);
		T(0, open_afd_endpoint_as(AF_INET, SOCK_DGRAM, IPPROTO_UDP), "AppContainer: \\Device\\Afd\\Endpoint に UDP の端点を作る");
		T(0, open_afd_endpoint_as(AF_INET6, SOCK_STREAM, IPPROTO_TCP),
		  "AppContainer: \\Device\\Afd\\Endpoint に IPv6 の TCP の端点を作る");
	}
	sock_tests((SOCKET)(uintptr_t)h[7], "DuplicateHandle で渡したソケット");
	SOCKET ds = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED);
	report(-1, ds != INVALID_SOCKET, WSAGetLastError(), "WSADuplicateSocket で渡したソケットを受け取る");
	if (ds != INVALID_SOCKET)
		sock_tests(ds, "WSADuplicateSocket で渡したソケット");
	SOCKET l = (SOCKET)(uintptr_t)h[8];
	u_long nb = 1;
	ioctlsocket(l, FIONBIO, &nb);
	WSAPOLLFD pf = {l, POLLRDNORM, 0};
	WSAPoll(&pf, 1, 3000);
	SOCKET acc = accept(l, NULL, NULL);
	report(-1, acc != INVALID_SOCKET, WSAGetLastError(), "渡された listen のソケットで accept");
	if (acc != INVALID_SOCKET) {
		T(1, send(acc, "x", 1, 0) == 1, "  accept したソケットで send");
		closesocket(acc);
	}

	/* 親が作っただけのソケット (未接続の TCP、未 bind の TCP、UDP) と、使う番号 */
	read_line(in, line, sizeof line);
	unsigned long long uc = 0, ub = 0, uu = 0, ext = 0, ext2 = 0, extu = 0;
	int echo_port = 0, bind_port = 0, udp_port = 0;
	sscanf(line, "%llx %llx %llx %d %d %d %llx %llx %llx", &uc, &ub, &uu, &echo_port, &bind_port, &udp_port, &ext, &ext2,
	       &extu);
	struct sockaddr_in la = {AF_INET};
	la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	SOCKET t1 = (SOCKET)uc, t2 = (SOCKET)ub, t3 = (SOCKET)uu;
	la.sin_port = htons((u_short)echo_port);
	int ok = connect(t1, (struct sockaddr *)&la, sizeof la) == 0;
	report(-1, ok, WSAGetLastError(), "渡された未接続の TCP で 127.0.0.1 に connect");
	if (ok) {
		char b[4];
		T(1, send(t1, "ping", 4, 0) == 4 && recv(t1, b, 4, 0) == 4, "  connect したソケットで往復");
	}
	la.sin_port = htons((u_short)bind_port);
	ok = bind(t2, (struct sockaddr *)&la, sizeof la) == 0;
	report(-1, ok, WSAGetLastError(), "渡された未 bind の TCP で 127.0.0.1:%d に bind", bind_port);
	ok = ok && listen(t2, 4) == 0;
	report(-1, ok, WSAGetLastError(), "  listen");
	if (ok) {
		WSAPOLLFD p2 = {t2, POLLRDNORM, 0};
		WSAPoll(&p2, 1, 15000);
		SOCKET a2 = accept(t2, NULL, NULL);
		report(-1, a2 != INVALID_SOCKET, WSAGetLastError(), "  親からつないだものを accept");
		if (a2 != INVALID_SOCKET) {
			char b[4] = {0};
			T(1, recv(a2, b, 2, 0) == 2 && !memcmp(b, "hi", 2), "  accept したソケットで recv");
			closesocket(a2);
		}
	}
	/* 外 (1.1.1.1:80) へ: 渡された未接続の TCP と、自分で作るもの (能力があれば作れる) */
	if (ext) {
		struct sockaddr_in ea = {AF_INET};
		ea.sin_port = htons(80);
		ea.sin_addr.s_addr = htonl(0x01010101);
		ok = connect((SOCKET)ext, (struct sockaddr *)&ea, sizeof ea) == 0;
		report(-1, ok, WSAGetLastError(), "渡された未接続の TCP で 1.1.1.1:80 に connect");
		SOCKET own = socket(AF_INET, SOCK_STREAM, 0);
		ok = own != INVALID_SOCKET && connect(own, (struct sockaddr *)&ea, sizeof ea) == 0;
		report(-1, ok, WSAGetLastError(), "自分で作った TCP で 1.1.1.1:80 に connect");
		if (own != INVALID_SOCKET)
			closesocket(own);
	}
	if (ext2) {
		/* hostsock と同じく非ブロッキングで connect し、書けるようになるのを待って SO_ERROR を見る */
		struct sockaddr_in ea = {AF_INET};
		ea.sin_port = htons(80);
		ea.sin_addr.s_addr = htonl(0x01000001); /* 1.0.0.1 */
		u_long nb2 = 1;
		ioctlsocket((SOCKET)ext2, FIONBIO, &nb2);
		int r = connect((SOCKET)ext2, (struct sockaddr *)&ea, sizeof ea);
		int e = WSAGetLastError(), soe = -1, sl = sizeof soe;
		WSAPOLLFD pf2 = {(SOCKET)ext2, POLLWRNORM, 0};
		if (r != 0 && e == WSAEWOULDBLOCK)
			WSAPoll(&pf2, 1, 5000);
		getsockopt((SOCKET)ext2, SOL_SOCKET, SO_ERROR, (char *)&soe, &sl);
		report(-1, (r == 0 || e == WSAEWOULDBLOCK) && soe == 0, (DWORD)(soe ? soe : e),
		       "渡された未接続の TCP で非ブロッキングの connect (1.0.0.1:80。revents 0x%x)", pf2.revents);
	}
	if (extu) {
		/* UDP で外 (Windows の DNS サーバーの代わりに 8.8.8.8:53) へ */
		struct sockaddr_in da = {AF_INET};
		da.sin_port = htons(53);
		da.sin_addr.s_addr = htonl(0x08080808);
		static const unsigned char q[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
						  3,    'c',  'o', 'm', 0, 0, 1, 0, 1};
		ok = sendto((SOCKET)extu, (const char *)q, sizeof q, 0, (struct sockaddr *)&da, sizeof da) == sizeof q;
		report(-1, ok, WSAGetLastError(), "渡された UDP で 8.8.8.8:53 に sendto");
		WSAPOLLFD pu = {(SOCKET)extu, POLLRDNORM, 0};
		char rb[512];
		ok = ok && WSAPoll(&pu, 1, 3000) == 1 && recvfrom((SOCKET)extu, rb, sizeof rb, 0, NULL, NULL) > 0;
		report(-1, ok, WSAGetLastError(), "  返事を recvfrom");
	}
	la.sin_port = htons((u_short)udp_port);
	ok = sendto(t3, "ping", 4, 0, (struct sockaddr *)&la, sizeof la) == 4;
	report(-1, ok, WSAGetLastError(), "渡された UDP で sendto");
	if (ok) {
		WSAPOLLFD p3 = {t3, POLLRDNORM, 0};
		char b[8];
		T(1, WSAPoll(&p3, 1, 3000) == 1 && recvfrom(t3, b, sizeof b, 0, NULL, NULL) == 4, "  recvfrom");
	}

	process_tests(ppid, ptid, clonepid, wtid, pev, h[6], other);
	if (lkl)
		lkl_tests(lkl);
	return nfail;
}

/* --- 親 ------------------------------------------------------------------------- */

static int write_file(const char *path, const char *s)
{
	HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	DWORD n;
	WriteFile(h, s, (DWORD)strlen(s), &n, NULL);
	CloseHandle(h);
	return 0;
}

static HANDLE open_h(const char *dir, const char *name, DWORD access, DWORD flags)
{
	char p[PATH_LEN];
	snprintf(p, sizeof p, "%s\\%s", dir, name);
	HANDLE h = CreateFileA(p, access, SHARE_ALL, NULL, OPEN_EXISTING, flags, NULL);
	if (h == INVALID_HANDLE_VALUE)
		printf("FAIL %s を開けない (err %lu)\n", p, GetLastError());
	return h;
}

static void remove_tree(const char *dir)
{
	char p[PATH_LEN];
	const char *names[] = {"r.txt", "w.txt", "del.txt", "delx.txt", "ren.txt", "ren2.txt", "secret.txt",
			       "d\\a.txt", "d\\b.txt", "d\\ren3.txt"};
	for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
		snprintf(p, sizeof p, "%s\\%s", dir, names[i]);
		DeleteFileA(p);
	}
	snprintf(p, sizeof p, "%s\\d", dir);
	RemoveDirectoryA(p);
	RemoveDirectoryA(dir);
}

static int exists(const char *dir, const char *name)
{
	char p[PATH_LEN];
	snprintf(p, sizeof p, "%s\\%s", dir, name);
	return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
}

/* 子のパイプの行を出し、"end N" の N を返す (無ければ 1) */
static int relay(HANDLE r)
{
	char line[1024];
	for (;;) {
		if (read_line(r, line, sizeof line) < 0) {
			printf("FAIL 子が結果を出さずに終わった\n");
			return 1;
		}
		if (!strncmp(line, "end ", 4))
			return atoi(line + 4);
		puts(line);
		fflush(stdout);
	}
}

static HANDLE inheritable_stdout(void)
{
	HANDLE h = NULL;
	DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &h, 0, TRUE,
			DUPLICATE_SAME_ACCESS);
	return h;
}

static PSID appc_profile(void);
static void appc_delete(void);
static PSID appc_profile_named(const wchar_t *name);
static void appc_delete_named(const wchar_t *name);
#define APPC_NAME2 L"yadokari.splitprobe2"

static int run_parent(const char *mit, const char *warm, const char *lkl, const char *mode)
{
	PSID ac = NULL, yac = NULL;
	char *acs = NULL;
	if (mode && !strncmp(mode, "appc", 4)) {
		/* カーネル側と ydkproc の形は別のパッケージ (本物の ydkproc は yadokari.ydkproc) */
		if (!(ac = appc_profile()) || !(yac = appc_profile_named(APPC_NAME2)))
			return 1;
		ConvertSidToStringSidA(ac, &acs);
		init_net_caps = !strcmp(mode, "appc-cap");
		SetEnvironmentVariableA("SPLITPROBE_APPC_KERNEL", "1");
		printf("カーネル側は AppContainer (%s)、起動の間のトークンの能力 %s\n", acs,
		       init_net_caps ? "internetClient と privateNetworkClientServer" : "無し");
	}
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	find_sids();
	char repo[MAX_PATH], base[MAX_PATH], tmp[TMP_LEN], p[PATH_LEN];
	GetCurrentDirectoryA(sizeof repo, repo);
	GetTempPathA(sizeof base, base);
	snprintf(tmp, sizeof tmp, "%ssplitprobe-%lu", base, GetCurrentProcessId());
	CreateDirectoryA(tmp, NULL);
	snprintf(p, sizeof p, "%s\\d", tmp);
	CreateDirectoryA(p, NULL);
	const char *files[] = {"r.txt", "w.txt", "del.txt", "delx.txt", "ren.txt", "secret.txt", "d\\a.txt", "d\\b.txt"};
	for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
		snprintf(p, sizeof p, "%s\\%s", tmp, files[i]);
		write_file(p, "hello");
	}
	char inst[100], inst2[100];
	make_instance_sid(inst, sizeof inst);
	make_instance_sid(inst2, sizeof inst2);
	printf("ミティゲーション %s、ソケット %s、インスタンスの SID %s\n", mit, warm, inst);
	T(1, open_afd_endpoint(), "対照: 親 (制限していない) で \\Device\\Afd\\Endpoint に TCP の端点を作る");

	HANDLE kp = NULL, ki = NULL, pp = NULL, pi_ = NULL, p2p = NULL, p2i = NULL;
	const char *kr[2] = {"S-1-0-0", inst}, *pr[1] = {"S-1-0-0"};
	/* カーネル側の既定の DACL にもインスタンスの SID を入れる (LKL の thread_join が自分のスレッドを id で開く) */
	/* AppContainer のときは、既定の DACL にその SID も入れる (dacl_extra は 1 つの ACE の中身なので、つないで渡す) */
	char kdacl[300];
	snprintf(kdacl, sizeof kdacl, "%s%s%s", inst, acs ? ")(A;;GA;;;" : "", acs ? acs : "");
	int ninit = init_net_caps;
	init_net_caps = 0;
	/* ydkproc の形の既定の DACL (fork の子とスレッドの記述子) に、カーネル側のパッケージの SID も入れる */
	char ydacl[300];
	snprintf(ydacl, sizeof ydacl, "%s%s%s", inst, acs ? ")(A;;GA;;;" : "", acs ? acs : "");
	HANDLE gpp = NULL, gpi = NULL;
	const char *gr_[2] = {"S-1-0-0", logon_sid};
	if (make_tokens(pr, 1, ydacl, 0, yac, &pp, &pi_) < 0 || make_tokens(pr, 1, inst2, 0, yac, &p2p, &p2i) < 0 ||
	    (yac && make_tokens(gr_, 2, NULL, 1, yac, &gpp, &gpi) < 0))
		return 1;
	init_net_caps = ninit;
	if (make_tokens(kr, 2, kdacl, 0, ac, &kp, &ki) < 0)
		return 1;
	init_net_caps = 0;
	char sddl[600];
	PSECURITY_DESCRIPTOR sd1 = NULL, sd2 = NULL;
	/* ydkproc の形の記述子: AppContainer のカーネル側が開けるよう、その SID も入れる */
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;%s)%s%s%s", user_sid, inst, acs ? "(A;;GA;;;" : "",
		 acs ? acs : "", acs ? ")" : "");
	ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd1, NULL);
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;%s)", user_sid, inst2);
	ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd2, NULL);
	SECURITY_ATTRIBUTES sa1 = {sizeof sa1, sd1, FALSE}, sa2 = {sizeof sa2, sd2, FALSE};
	HANDLE jk = make_job(1), jp = make_job(0), out = inheritable_stdout();
	DWORD64 mitig = mitigation(mit), mitig_p = mitigation("base");

	int port, port2;
	SOCKET l = listen_local(&port), l2 = listen_local(&port2);
	CloseHandle(CreateThread(NULL, 0, echo_server, (void *)(uintptr_t)l, 0, NULL));
	SOCKET c = connect_local(port), c3 = connect_local(port), c2 = connect_local(port2);
	if (c == INVALID_SOCKET || c3 == INVALID_SOCKET || c2 == INVALID_SOCKET) {
		printf("FAIL 127.0.0.1 につなげない\n");
		return 1;
	}

	PROCESS_INFORMATION u, y, y2, k;
	HANDLE yr, yw, y2r, y2w, kin_r, kin_w;
	SECURITY_ATTRIBUTES ih = {sizeof ih, NULL, TRUE};
	CreatePipe(&yr, &yw, &ih, 0);
	CreatePipe(&y2r, &y2w, &ih, 0);
	CreatePipe(&kin_r, &kin_w, &ih, 0);
	SetHandleInformation(yr, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(y2r, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(kin_w, HANDLE_FLAG_INHERIT, 0);
	struct spawn_opt yo = {yac, NULL};
	if (spawn(NULL, NULL, "sleep", 0, jp, NULL, NULL, out, 0, &u, NULL) < 0 ||
	    spawn(pp, pi_, "ydkproc", mitig_p, jp, &sa1, NULL, yw, 0, &y, yac ? &yo : NULL) < 0)
		return 1;
	CloseHandle(yw);
	char line[256];
	if (read_line(yr, line, sizeof line) < 0)
		line[0] = 0;
	unsigned long long ev = 0;
	unsigned long clonepid = 0, wtid = 0, st = 0;
	sscanf(line, "%llx %lu %lu %lx", &ev, &clonepid, &wtid, &st);
	report(1, clonepid != 0, st, "ydkproc の形の子が fork (RtlCloneUserProcess) する (status %lx)", st);
	snprintf(p, sizeof p, "ydkproc2 %lu %d", y.dwProcessId, port);
	if (spawn(p2p, p2i, p, mitig_p, jp, &sa2, NULL, y2w, 0, &y2, yac ? &yo : NULL) < 0)
		return 1;
	CloseHandle(y2w);
	nfail += relay(y2r);

	/* 子の作業フォルダは exe のフォルダなので、lkl.dll のパスは絶対にして渡す */
	char lkl_full[MAX_PATH] = "-";
	if (lkl && !GetFullPathNameA(lkl, sizeof lkl_full, lkl_full, NULL))
		snprintf(lkl_full, sizeof lkl_full, "%s", lkl);
	char args[2048];
	snprintf(args, sizeof args, "kernel %s \"%s\" %lu %lu %lu %lu %lu %lu %llx %lu \"%s\" \"%s\"", warm, lkl_full,
		 GetCurrentProcessId(), u.dwProcessId, y.dwProcessId, y.dwThreadId, clonepid, wtid, ev, y2.dwProcessId, tmp,
		 repo);
	struct spawn_opt ko = {ac, NULL, ninit};
	if (spawn(kp, ki, args, mitig, jk, NULL, kin_r, out, 1, &k, ac ? &ko : NULL) < 0)
		return 1;
	CloseHandle(kin_r);
	HANDLE src[9] = {open_h(tmp, "r.txt", GENERIC_READ, 0),
			 open_h(tmp, "w.txt", GENERIC_READ | GENERIC_WRITE, 0),
			 open_h(tmp, "d", FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_FLAG_BACKUP_SEMANTICS),
			 open_h(tmp, "del.txt", DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0),
			 open_h(tmp, "delx.txt", DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0),
			 open_h(tmp, "ren.txt", DELETE | SYNCHRONIZE, 0),
			 CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, 65536, NULL),
			 (HANDLE)(uintptr_t)c,
			 (HANDLE)(uintptr_t)l2};
	int len = 0;
	for (int i = 0; i < 9; i++) {
		HANDLE d = NULL;
		if (!DuplicateHandle(GetCurrentProcess(), src[i], k.hProcess, &d, 0, FALSE, DUPLICATE_SAME_ACCESS))
			printf("FAIL ハンドル %d をカーネル側に入れられない (err %lu)\n", i, GetLastError());
		len += snprintf(line + len, sizeof line - len, "%llx ", (unsigned long long)(uintptr_t)d);
	}
	WSAPROTOCOL_INFOW info;
	if (WSADuplicateSocketW(c3, k.dwProcessId, &info))
		printf("FAIL WSADuplicateSocket (err %d)\n", WSAGetLastError());
	char hex[sizeof info * 2 + 2];
	for (size_t i = 0; i < sizeof info; i++)
		sprintf(hex + 2 * i, "%02x", ((unsigned char *)&info)[i]);
	DWORD n;
	WriteFile(kin_w, line, (DWORD)strlen(line), &n, NULL);
	WriteFile(kin_w, "\n", 1, &n, NULL);
	WriteFile(kin_w, hex, (DWORD)strlen(hex), &n, NULL);
	WriteFile(kin_w, "\n", 1, &n, NULL);
	/* 親が作っただけのソケット (broker が socket() だけをする形): 未接続の TCP、未 bind の TCP、UDP */
	SOCKET uc = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED),
	       ub = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED),
	       uu = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
	SOCKET ue = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in ua = {AF_INET};
	ua.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int ual = sizeof ua;
	bind(ue, (struct sockaddr *)&ua, sizeof ua);
	getsockname(ue, (struct sockaddr *)&ua, &ual);
	CloseHandle(CreateThread(NULL, 0, udp_echo, (void *)(uintptr_t)ue, 0, NULL));
	int bind_port = free_port(SOCK_STREAM);
	CloseHandle(CreateThread(NULL, 0, dial_kernel, (void *)(uintptr_t)bind_port, 0, NULL));
	SOCKET ue2 = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT),
	       ue3 = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED),
	       ue4 = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
	HANDLE du[6] = {0};
	SOCKET us[6] = {uc, ub, uu, ue2, ue3, ue4};
	for (int i = 0; i < 6; i++)
		if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)us[i], k.hProcess, &du[i], 0, FALSE, DUPLICATE_SAME_ACCESS))
			printf("FAIL 作っただけのソケット %d をカーネル側に入れられない (err %lu)\n", i, GetLastError());
	/* broker と同じく、渡したあとに自分の分を閉じる (1.1.1.1 へのもの。ydkd の split.c の on_socket) */
	closesocket(ue2);
	len = snprintf(line, sizeof line, "%llx %llx %llx %d %d %d %llx %llx %llx\n", (unsigned long long)(uintptr_t)du[0],
		       (unsigned long long)(uintptr_t)du[1], (unsigned long long)(uintptr_t)du[2], port, bind_port,
		       ntohs(ua.sin_port), (unsigned long long)(uintptr_t)du[3], (unsigned long long)(uintptr_t)du[4],
		       (unsigned long long)(uintptr_t)du[5]);
	WriteFile(kin_w, line, (DWORD)len, &n, NULL);
	fflush(stdout);
	ResumeThread(k.hThread);
	if (ac) {
		/* GPU の形の ydkproc (別の AppContainer) からカーネル側を開けないこと */
		snprintf(p, sizeof p, "openkernel %lu", k.dwProcessId);
		PROCESS_INFORMATION g;
		HANDLE gw = NULL, gr = NULL;
		CreatePipe(&gr, &gw, &ih, 0);
		SetHandleInformation(gr, HANDLE_FLAG_INHERIT, 0);
		struct spawn_opt go = {yac, NULL};
		if (spawn(gpp, gpi, p, mitigation("gpu"), jp, NULL, NULL, gw, 0, &g, &go) == 0) {
			CloseHandle(gw);
			nfail += relay(gr);
		}
	}
	DWORD code = 1;
	if (WaitForSingleObject(k.hProcess, 120000) != WAIT_OBJECT_0)
		printf("FAIL カーネル側が 120 秒で終わらない\n");
	else
		GetExitCodeProcess(k.hProcess, &code);
	if (code > 1000)
		printf("FAIL カーネル側が落ちた (0x%lx)\n", code);
	nfail += (int)(code > 1000 ? 1 : code);
	for (int i = 0; i < 6; i++)
		CloseHandle(src[i]);
	printf("info 終わったあと: del.txt %s、delx.txt %s、ren2.txt %s、d\\ren3.txt %s\n",
	       exists(tmp, "del.txt") ? "ある" : "無い", exists(tmp, "delx.txt") ? "ある" : "無い",
	       exists(tmp, "ren2.txt") ? "ある" : "無い", exists(tmp, "d\\ren3.txt") ? "ある" : "無い");
	TerminateJobObject(jp, 0);
	TerminateJobObject(jk, 0);
	Sleep(200);
	remove_tree(tmp);
	if (ac)
		appc_delete();
	if (yac)
		appc_delete_named(APPC_NAME2);
	printf("%s: FAIL %d 件\n", nfail ? "思ったのと違うものがある" : "思ったとおり", nfail);
	return nfail;
}

/* --- slirp の 3 つ目のプロセスの候補 (8) ------------------------------------------- */

/* netchild <cold|warm> port tmp repo broker user */
static int run_netchild(char **a)
{
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	if (!strcmp(a[0], "warm"))
		warm_sockets();
	RevertToSelf();
	int port = atoi(a[1]);
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	DWORD e = WSAGetLastError();
	int net = 0;
	if (s != INVALID_SOCKET) {
		struct sockaddr_in sa = {AF_INET};
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((u_short)port);
		char b[4];
		net = !connect(s, (struct sockaddr *)&sa, sizeof sa) && send(s, "ping", 4, 0) == 4 && recv(s, b, 4, 0) == 4;
		e = WSAGetLastError();
	}
	report(-1, net, e, "ソケットを作って 127.0.0.1 につなぐ");
	T(-1, open_afd(), "\\Device\\Afd を直接開く");
	int opened = negatives(-1, a[2], a[3], strtoul(a[4], NULL, 10), strtoul(a[5], NULL, 10));
	printf("結果 ネット %s、開けてはいけないものを %d 個開けた\nend 0\n", net ? "使える" : "使えない", opened);
	fflush(stdout);
	return 0;
}

static void print_afd_sd(void)
{
	HANDLE h = CreateFileW(L"\\\\.\\GLOBALROOT\\Device\\Afd", READ_CONTROL, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		printf("info \\Device\\Afd を開けない (err %lu)\n", GetLastError());
		return;
	}
	PSECURITY_DESCRIPTOR sd = NULL;
	char *s = NULL;
	if (!GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, NULL, NULL, NULL,
			     NULL, &sd) &&
	    ConvertSecurityDescriptorToStringSecurityDescriptorA(
		    sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, &s, NULL))
		printf("info \\Device\\Afd の記述子: %s\n", s);
	else
		printf("info \\Device\\Afd の記述子を読めない (err %lu)\n", GetLastError());
	CloseHandle(h);
}

static int run_net(const char *warm)
{
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	find_sids();
	print_afd_sd();
	char repo[MAX_PATH], base[MAX_PATH], tmp[TMP_LEN], p[PATH_LEN];
	GetCurrentDirectoryA(sizeof repo, repo);
	GetTempPathA(sizeof base, base);
	snprintf(tmp, sizeof tmp, "%ssplitprobe-%lu", base, GetCurrentProcessId());
	CreateDirectoryA(tmp, NULL);
	snprintf(p, sizeof p, "%s\\secret.txt", tmp);
	write_file(p, "hello");
	int port;
	SOCKET l = listen_local(&port);
	CloseHandle(CreateThread(NULL, 0, echo_server, (void *)(uintptr_t)l, 0, NULL));
	HANDLE ju = make_job(0), out = inheritable_stdout();
	PROCESS_INFORMATION u;
	if (spawn(NULL, NULL, "sleep", 0, ju, NULL, NULL, out, 0, &u, NULL) < 0)
		return 1;
	/* ALL APPLICATION PACKAGES (S-1-15-2-1) は CreateRestrictedToken が受け付けない (err 87) */
	const char *cand[][2] = {{"S-1-0-0", "NULL SID (今の ydkproc)"},
				 {"S-1-1-0", "Everyone"},
				 {"S-1-5-11", "Authenticated Users"},
				 {"S-1-5-32-545", "Users"},
				 {"S-1-5-4", "INTERACTIVE"},
				 {"S-1-5-12", "RESTRICTED"},
				 {logon_sid, "ログオンの SID"}};
	for (size_t i = 0; i < sizeof cand / sizeof *cand; i++) {
		printf("--- 制限の SID: %s (%s)\n", cand[i][1], cand[i][0]);
		fflush(stdout);
		HANDLE tp = NULL, ti = NULL, r, w;
		const char *rs[1] = {cand[i][0]};
		if (make_tokens(rs, 1, NULL, 0, NULL, &tp, &ti) < 0)
			continue;
		SECURITY_ATTRIBUTES ih = {sizeof ih, NULL, TRUE};
		CreatePipe(&r, &w, &ih, 0);
		SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
		HANDLE jn = make_job(1);
		PROCESS_INFORMATION pi;
		char args[1024];
		snprintf(args, sizeof args, "netchild %s %d \"%s\" \"%s\" %lu %lu", warm, port, tmp, repo, GetCurrentProcessId(),
			 u.dwProcessId);
		if (spawn(tp, ti, args, mitigation("base"), jn, NULL, NULL, w, 0, &pi, NULL) == 0) {
			CloseHandle(w);
			relay(r);
			WaitForSingleObject(pi.hProcess, 10000);
		}
		CloseHandle(r);
		TerminateJobObject(jn, 0);
	}
	TerminateJobObject(ju, 0);
	snprintf(p, sizeof p, "%s\\secret.txt", tmp);
	DeleteFileA(p);
	RemoveDirectoryA(tmp);
	return 0;
}

/* --- AppContainer (docs/security.md の「残る弱いところ」のネットワーク) ----------------------- */
/*
 * splitprobe appc: 今の ydkproc の形 (制限トークン、Low、ジョブ、ミティゲーション) に AppContainer (能力は無し) を
 * 重ねて起動し、ネットワークが断られるか、ほかの守りと fork と GPU がそのまま動くか、速さが変わるかを見る。
 * プロファイル (yadokari.splitprobe) は終わりに消す
 */
#define APPC_NAME L"yadokari.splitprobe"
typedef HRESULT(WINAPI *create_profile_fn)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID *);
typedef HRESULT(WINAPI *derive_sid_fn)(PCWSTR, PSID *);
typedef HRESULT(WINAPI *delete_profile_fn)(PCWSTR);

static PSID appc_profile_named(const wchar_t *name)
{
	HMODULE u = LoadLibraryA("userenv.dll");
	create_profile_fn cp = u ? (create_profile_fn)(void *)GetProcAddress(u, "CreateAppContainerProfile") : NULL;
	derive_sid_fn dv = u ? (derive_sid_fn)(void *)GetProcAddress(u, "DeriveAppContainerSidFromAppContainerName") : NULL;
	PSID sid = NULL;
	HRESULT hr = cp ? cp(name, L"yadokari splitprobe", L"yadokari splitprobe", NULL, 0, &sid) : E_FAIL;
	if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) && dv)
		hr = dv(name, &sid);
	char *s = NULL;
	if (sid)
		ConvertSidToStringSidA(sid, &s);
	report(1, SUCCEEDED(hr), (DWORD)hr, "AppContainer のプロファイル %ls を作る (%s)", name, s ? s : "-");
	if (s)
		LocalFree(s);
	return SUCCEEDED(hr) ? sid : NULL;
}

static PSID appc_profile(void)
{
	return appc_profile_named(APPC_NAME);
}

static void appc_delete_named(const wchar_t *name)
{
	HMODULE u = LoadLibraryA("userenv.dll");
	delete_profile_fn dp = u ? (delete_profile_fn)(void *)GetProcAddress(u, "DeleteAppContainerProfile") : NULL;
	HRESULT hr = dp ? dp(name) : E_FAIL;
	report(1, SUCCEEDED(hr), (DWORD)hr, "AppContainer のプロファイル %ls を消す", name);
}

static void appc_delete(void)
{
	appc_delete_named(APPC_NAME);
}

/* GPU の形の ydkproc (AppContainer) から、カーネル側のプロセスを開けないこと */
static int run_openkernel(DWORD kpid)
{
	RevertToSelf();
	T(0, try_open_process(kpid, PROCESS_QUERY_LIMITED_INFORMATION), "GPU の形の ydkproc からカーネル側を query で開く");
	T(0, try_open_process(kpid, PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION),
	  "GPU の形の ydkproc からカーネル側を VM の権限で開く");
	printf("end %d\n", nfail);
	fflush(stdout);
	return 0;
}

/* D3DKMT の引数 (d3dkmthk.h と同じ並び) */
typedef struct {
	UINT hAdapter;
	LUID luid;
	ULONG sources;
	BOOL precise;
} kmt_adapterinfo;
typedef struct {
	ULONG n;
	kmt_adapterinfo *p;
} kmt_enum2;
typedef struct {
	LUID luid;
	UINT hAdapter;
} kmt_open;
typedef struct {
	union {
		UINT hAdapter;
		void *pAdapter;
	};
	UINT flags, hDevice;
	void *cmd;
	UINT cmdsz;
	void *alloc;
	UINT allocsz;
	void *patch;
	UINT patchsz;
} kmt_createdevice;
typedef struct {
	UINT hAdapter, type;
	void *data;
	UINT size;
} kmt_queryadapterinfo;
/* D3DDDI_QUERYREGISTRY_INFO (KMTQAITYPE_QUERYREGISTRY = 48 の引数) */
typedef struct {
	UINT type, flags; /* type: 1 アダプタのキー、2 DriverStore のパス */
	WCHAR name[MAX_PATH];
	ULONG value_type, adapter_index, out_size;
	UINT status; /* 0 成功、1 足りない、2 失敗 */
	WCHAR out[1024];
} kmt_queryregistry;
typedef NTSTATUS(APIENTRY *kmt_fn)(void *);
static kmt_fn en, op, cd, dd, ca, qa;

/* 閉じ込める前に引いておく (gdi32 の D3DKMT* は win32u.dll などへの転送で、引くときにその DLL を読む。src/runtime/dxg.c と同じ) */
static int gpu_resolve(HMODULE g)
{
	en = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTEnumAdapters2");
	op = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTOpenAdapterFromLuid");
	cd = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTCreateDevice");
	dd = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTDestroyDevice");
	ca = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTCloseAdapter");
	qa = (kmt_fn)(void *)GetProcAddress(g, "D3DKMTQueryAdapterInfo");
	return en && op && cd && dd && ca && qa ? 0 : -1;
}

static void gpu_tests(void)
{
	kmt_enum2 e = {0, NULL};
	NTSTATUS st = en(&e);
	static kmt_adapterinfo ai[16];
	if (st >= 0 && e.n) {
		e.n = e.n > 16 ? 16 : e.n;
		e.p = ai;
		st = en(&e);
	}
	report(1, st >= 0 && e.n > 0, (DWORD)st, "D3DKMTEnumAdapters2 (%lu 個)", e.n);
	if (st < 0 || !e.n)
		return;
	int devices = 0;
	NTSTATUS last = 0;
	for (ULONG i = 0; i < e.n; i++) {
		kmt_open o = {ai[i].luid, 0};
		if ((last = op(&o)) < 0)
			continue;
		/* WSL の libdxcore と NVML は、DriverStore のパスとアダプタのキーの値をここで引く */
		static kmt_queryregistry qr;
		for (UINT t = 1; t <= 2; t++) {
			memset(&qr, 0, sizeof qr);
			qr.type = t;
			if (t == 1)
				wcscpy(qr.name, L"DriverVersion");
			kmt_queryadapterinfo q = {o.hAdapter, 48 /* KMTQAITYPE_QUERYREGISTRY */, &qr, sizeof qr};
			NTSTATUS qs = qa(&q);
			/* アダプタのキーの DriverVersion は、どの形でも STATUS_INVALID_PARAMETER になった (引数の作り方の誤りと
			 * 思われる) ので数えない */
			report(t == 2 && !i ? 1 : -1, qs >= 0 && qr.status == 0, qs < 0 ? (DWORD)qs : qr.status,
			       "アダプタ %lu: QUERYREGISTRY (%s)", i, t == 1 ? "アダプタのキーの DriverVersion" : "DriverStore のパス");
		}
		kmt_createdevice c;
		memset(&c, 0, sizeof c);
		c.hAdapter = o.hAdapter;
		if ((last = cd(&c)) >= 0) {
			devices++;
			UINT d = c.hDevice;
			dd(&d);
		}
		UINT h = o.hAdapter;
		ca(&h);
	}
	report(1, devices > 0, (DWORD)last, "D3DKMTOpenAdapterFromLuid と D3DKMTCreateDevice (%d / %lu 個)", devices, e.n);
}

static double now_ms(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* fork (RtlCloneUserProcess) を n 回。子はすぐ終わる。1 回の平均 (ms)、失敗なら -1 */
static double fork_bench(int n)
{
	clone_fn clone = (clone_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	double t0 = now_ms();
	for (int i = 0; i < n; i++) {
		clone_info ci;
		memset(&ci, 0, sizeof ci);
		ci.Length = sizeof ci;
		LONG st = clone ? clone(0, NULL, NULL, NULL, &ci) : -1;
		if (st == STATUS_PROCESS_CLONED)
			TerminateProcess(GetCurrentProcess(), 0);
		if (st != 0) {
			SetLastError((DWORD)st);
			return -1;
		}
		WaitForSingleObject(ci.Process, INFINITE);
		CloseHandle(ci.Process);
		CloseHandle(ci.Thread);
	}
	return (now_ms() - t0) / n;
}

/* fork の子で TCP の端点を作れるか (子は終了コードで知らせる: 1 作れた、2 断られた)。fork できなければ -1 */
static int fork_endpoint(void)
{
	clone_fn clone = (clone_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	clone_info ci;
	memset(&ci, 0, sizeof ci);
	ci.Length = sizeof ci;
	LONG st = clone ? clone(0, NULL, NULL, NULL, &ci) : -1;
	if (st == STATUS_PROCESS_CLONED)
		TerminateProcess(GetCurrentProcess(), open_afd_endpoint() ? 1 : 2);
	if (st != 0)
		return -1;
	DWORD code = 0;
	WaitForSingleObject(ci.Process, 10000);
	GetExitCodeProcess(ci.Process, &code);
	CloseHandle(ci.Process);
	CloseHandle(ci.Thread);
	return code == 1 ? 1 : code == 2 ? 0 : -1;
}

/* 厳しいハンドルの確かめ (ProcessStrictHandleCheckPolicy) の値。自分と fork の子 (終了コードで知らせる) */
static DWORD strict_handle_policy(void)
{
	DWORD v = 0xffffffff;
	GetProcessMitigationPolicy(GetCurrentProcess(), ProcessStrictHandleCheckPolicy, &v, sizeof v);
	return v;
}

static DWORD fork_strict_handle_policy(void)
{
	clone_fn clone = (clone_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	clone_info ci;
	memset(&ci, 0, sizeof ci);
	ci.Length = sizeof ci;
	LONG st = clone ? clone(2 /* INHERIT_HANDLES */, NULL, NULL, NULL, &ci) : -1;
	if (st == STATUS_PROCESS_CLONED)
		TerminateProcess(GetCurrentProcess(), 0x100 | strict_handle_policy());
	if (st != 0)
		return 0xffffffff;
	DWORD code = 0;
	WaitForSingleObject(ci.Process, 10000);
	GetExitCodeProcess(ci.Process, &code);
	CloseHandle(ci.Process);
	CloseHandle(ci.Thread);
	return code & 0x100 ? code & 0xff : 0xffffffff;
}

/* appcchild gpu port tmp repo broker user appc (appc が 0 なら今の形。ネットワークは穴があるので調べるだけ) */
static int run_appcchild(char **a)
{
	int gpu = atoi(a[0]), port = atoi(a[1]), appc = atoi(a[6]);
	WSADATA wd;
	int ws = WSAStartup(MAKEWORD(2, 2), &wd);
	if (!ws)
		warm_sockets();
	HMODULE g = gpu ? LoadLibraryA("gdi32.dll") : NULL;
	report(-1, ws == 0, (DWORD)ws, "閉じ込める前に WSAStartup");
	if (gpu)
		report(1, g && gpu_resolve(g) == 0, GetLastError(), "閉じ込める前に gdi32 を読んで D3DKMT の関数を引く");
	RevertToSelf();
	/* 自分のトークンは開けない (トークンの記述子が NULL SID を許さない) ので、疑似ハンドルで見る */
	HANDLE t = (HANDLE)(LONG_PTR)-4; /* GetCurrentProcessToken() */
	DWORD isac = 0, n;
	report(appc, GetTokenInformation(t, TokenIsAppContainer, &isac, sizeof isac, &n) && isac, GetLastError(),
	       "トークンが AppContainer");
	report(1, IsTokenRestricted(t), GetLastError(), "トークンが制限トークンのまま");
	negatives(0, a[2], a[3], strtoul(a[4], NULL, 10), strtoul(a[5], NULL, 10));
	int net_want = appc ? 0 : -1;
	T(net_want, open_afd_endpoint(), "\\Device\\Afd\\Endpoint に TCP の端点を作る");
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	report(net_want, s != INVALID_SOCKET, WSAGetLastError(), "自分でソケットを作る");
	if (s != INVALID_SOCKET)
		closesocket(s);
	T(net_want, connect_echo(port), "自分で作ったソケットで 127.0.0.1 のエコーにつなぐ");
	T(net_want, open_afd_endpoint_as(AF_INET, SOCK_DGRAM, IPPROTO_UDP), "\\Device\\Afd\\Endpoint に UDP の端点を作る");
	T(net_want, open_afd_endpoint_as(AF_INET6, SOCK_STREAM, IPPROTO_TCP), "\\Device\\Afd\\Endpoint に IPv6 の TCP の端点を作る");
	char pipe[MAX_PATH];
	snprintf(pipe, sizeof pipe, "\\\\.\\pipe\\splitprobe-%s", a[4]);
	T(0, open_pipe(pipe), "親のパイプを開く (%s)", pipe);
	snprintf(pipe, sizeof pipe, "\\\\localhost\\pipe\\splitprobe-%s", a[4]);
	T(0, open_pipe(pipe), "親のパイプを UNC で開く (%s)", pipe);
	printf("info 厳しいハンドルの確かめ: 自分 %lx、fork の子 %lx\n", strict_handle_policy(), fork_strict_handle_policy());
	double f = fork_bench(5);
	report(1, f >= 0, GetLastError(), "fork (RtlCloneUserProcess) する");
	int fe = fork_endpoint();
	report(fe < 0 ? 1 : net_want, fe == 1, fe < 0 ? 1 : 0, "fork の子で TCP の端点を作る%s", fe < 0 ? " (fork の子が答えない)" : "");
	if (g && en)
		gpu_tests();
	printf("end %d\n", nfail);
	fflush(stdout);
	return nfail;
}

/* pingpong: 標準入力から 2 つのイベントの値と回数を受け取り、a を待って b を鳴らす */
static int run_pingpong(void)
{
	RevertToSelf();
	char line[128];
	if (read_line(GetStdHandle(STD_INPUT_HANDLE), line, sizeof line) < 0)
		return 1;
	unsigned long long a = 0, b = 0;
	int n = 0;
	sscanf(line, "%llx %llx %d", &a, &b, &n);
	for (int i = 0; i < n; i++) {
		WaitForSingleObject((HANDLE)(uintptr_t)a, INFINITE);
		SetEvent((HANDLE)(uintptr_t)b);
	}
	return 0;
}

static int run_forkbench(void)
{
	RevertToSelf();
	double f = fork_bench(20);
	printf("%.3f %lx\nend 0\n", f, f < 0 ? GetLastError() : 0);
	fflush(stdout);
	return 0;
}

struct shape {
	const char *name;
	HANDLE primary, init;
	struct spawn_opt opt;
	DWORD64 mitig;
};

/* 起動 (exec の代わり) n 回の平均 ms */
static double bench_spawn(struct shape *s, HANDLE job, HANDLE out, int n)
{
	double t0 = now_ms();
	int bad = 0;
	DWORD last = 0;
	for (int i = 0; i < n; i++) {
		PROCESS_INFORMATION pi;
		if (spawn(s->primary, s->init, "quick", s->mitig, job, NULL, NULL, out, 0, &pi, &s->opt) < 0)
			return -1;
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		if (code) {
			bad++;
			last = code;
		}
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	if (bad) {
		printf("FAIL %s: 起動した %d 回のうち %d 回が落ちた (0x%lx)\n", s->name, n, bad, last);
		return -1;
	}
	return (now_ms() - t0) / n;
}

/* イベントの往復 n 回の平均 µs (ydkproc と ydkd の syscall の往復と同じ仕組み) */
static double bench_pingpong(struct shape *s, HANDLE job, HANDLE out, int n)
{
	SECURITY_ATTRIBUTES ih = {sizeof ih, NULL, TRUE};
	HANDLE r, w, ea = CreateEventA(NULL, FALSE, FALSE, NULL), eb = CreateEventA(NULL, FALSE, FALSE, NULL);
	CreatePipe(&r, &w, &ih, 0);
	SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0);
	PROCESS_INFORMATION pi;
	if (spawn(s->primary, s->init, "pingpong", s->mitig, job, NULL, r, out, 1, &pi, &s->opt) < 0)
		return -1;
	CloseHandle(r);
	HANDLE da = NULL, db = NULL;
	DuplicateHandle(GetCurrentProcess(), ea, pi.hProcess, &da, SYNCHRONIZE, FALSE, 0);
	DuplicateHandle(GetCurrentProcess(), eb, pi.hProcess, &db, EVENT_MODIFY_STATE, FALSE, 0);
	char line[128];
	snprintf(line, sizeof line, "%llx %llx %d\n", (unsigned long long)(uintptr_t)da, (unsigned long long)(uintptr_t)db, n);
	DWORD wr;
	WriteFile(w, line, (DWORD)strlen(line), &wr, NULL);
	ResumeThread(pi.hThread);
	double t0 = now_ms();
	for (int i = 0; i < n; i++) {
		SetEvent(ea);
		if (WaitForSingleObject(eb, 5000) != WAIT_OBJECT_0) {
			DWORD code = 0;
			GetExitCodeProcess(pi.hProcess, &code);
			printf("FAIL %s: pingpong が %d 回目で止まった (終了コード 0x%lx)\n", s->name, i, code);
			TerminateProcess(pi.hProcess, 1);
			return -1;
		}
	}
	double us = (now_ms() - t0) * 1000.0 / n;
	WaitForSingleObject(pi.hProcess, 5000);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(w);
	CloseHandle(ea);
	CloseHandle(eb);
	return us;
}

static double bench_fork(struct shape *s, HANDLE job)
{
	SECURITY_ATTRIBUTES ih = {sizeof ih, NULL, TRUE};
	HANDLE r, w;
	CreatePipe(&r, &w, &ih, 0);
	SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
	PROCESS_INFORMATION pi;
	if (spawn(s->primary, s->init, "forkbench", s->mitig, job, NULL, NULL, w, 0, &pi, &s->opt) < 0)
		return -1;
	CloseHandle(w);
	char line[64];
	double v = -1;
	if (read_line(r, line, sizeof line) > 0)
		v = atof(line);
	WaitForSingleObject(pi.hProcess, 10000);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	if (v < 0)
		printf("FAIL %s: forkbench が結果を出さない (「%s」、終了コード 0x%lx)\n", s->name, line, code);
	CloseHandle(r);
	return v;
}

static int run_appc(void)
{
	WSADATA wd;
	WSAStartup(MAKEWORD(2, 2), &wd);
	find_sids();
	char repo[MAX_PATH], base[MAX_PATH], tmp[TMP_LEN], p[PATH_LEN];
	GetCurrentDirectoryA(sizeof repo, repo);
	GetTempPathA(sizeof base, base);
	snprintf(tmp, sizeof tmp, "%ssplitprobe-%lu", base, GetCurrentProcessId());
	CreateDirectoryA(tmp, NULL);
	snprintf(p, sizeof p, "%s\\secret.txt", tmp);
	write_file(p, "hello");
	PSID ac = appc_profile();
	if (!ac)
		return 1;
	char *acs = NULL;
	ConvertSidToStringSidA(ac, &acs);
	int port;
	SOCKET l = listen_local(&port);
	CloseHandle(CreateThread(NULL, 0, echo_server, (void *)(uintptr_t)l, 0, NULL));
	T(1, connect_echo(port), "対照: 親で 127.0.0.1 のエコーにつなぐ");
	HANDLE ju = make_job(0), out = inheritable_stdout();
	PROCESS_INFORMATION u;
	if (spawn(NULL, NULL, "sleep", 0, ju, NULL, NULL, out, 0, &u, NULL) < 0)
		return 1;
	/* 親のパイプ (ユーザーと SYSTEM だけに許す)。子が \\.\pipe と UNC で開けるかを見る。1 回開くごとに 1 つ使う */
	char sddl[600], pipe[MAX_PATH];
	snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;SY)", user_sid);
	SECURITY_ATTRIBUTES ps = {sizeof ps, NULL, FALSE};
	ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &ps.lpSecurityDescriptor, NULL);
	snprintf(pipe, sizeof pipe, "\\\\.\\pipe\\splitprobe-%lu", GetCurrentProcessId());
	for (int i = 0; i < 32; i++)
		CreateNamedPipeA(pipe, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, &ps);
	T(1, open_pipe(pipe), "対照: 親で自分のパイプを開く");
	snprintf(pipe, sizeof pipe, "\\\\localhost\\pipe\\splitprobe-%lu", GetCurrentProcessId());
	T(-1, open_pipe(pipe), "対照: 親で自分のパイプを UNC で開く");

	/* GPU の形のデスクトップ。sandbox.c と同じものと、ALL APPLICATION PACKAGES (AC) を足したもの */
	typedef HDESK(WINAPI * create_desktop_fn)(LPCSTR, LPCSTR, void *, DWORD, ACCESS_MASK, LPSECURITY_ATTRIBUTES);
	/* user32 は動的に読む (静的に引くと、win32k を切った子が user32 の初期化で落ちる) */
	HMODULE u32 = LoadLibraryA("user32.dll");
	create_desktop_fn cdk = u32 ? (create_desktop_fn)(void *)GetProcAddress(u32, "CreateDesktopA") : NULL;
	char desk[2][80];
	for (int i = 0; i < 2; i++) {
		char dname[48];
		snprintf(sddl, sizeof sddl, "D:(A;;GA;;;%s)(A;;GA;;;%s)(A;;GA;;;SY)%sS:(ML;;NW;;;LW)", user_sid, logon_sid,
			 i ? "(A;;GA;;;AC)" : "");
		SECURITY_ATTRIBUTES dsa = {sizeof dsa, NULL, FALSE};
		ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &dsa.lpSecurityDescriptor, NULL);
		snprintf(dname, sizeof dname, "splitprobe-%lu-%d", GetCurrentProcessId(), i);
		HDESK hd = cdk ? cdk(dname, NULL, NULL, 0, GENERIC_ALL, &dsa) : NULL;
		report(1, hd != NULL, GetLastError(), "GPU の形のデスクトップを作る%s", i ? " (AC を足したもの)" : "");
		snprintf(desk[i], sizeof desk[i], "WinSta0\\%s", dname);
	}

	static const struct {
		const char *name;
		int gpu, appc, desk_ac;
	} conf[] = {{"GPU なし、今の形", 0, 0, 0},
		    {"GPU なし、AppContainer", 0, 1, 0},
		    {"GPU あり、今の形", 1, 0, 0},
		    {"GPU あり、AppContainer (デスクトップは sandbox.c と同じ)", 1, 1, 0},
		    {"GPU あり、AppContainer (デスクトップに AC を足す)", 1, 1, 1}};
	enum { NSHAPE = sizeof conf / sizeof *conf };
	struct shape shapes[NSHAPE];
	const char *r0[1] = {"S-1-0-0"}, *r1[2] = {"S-1-0-0", logon_sid};
	for (int i = 0; i < NSHAPE; i++) {
		int gpu = conf[i].gpu, appc = conf[i].appc;
		struct shape *s = &shapes[i];
		memset(s, 0, sizeof *s);
		s->name = conf[i].name;
		s->opt.appc = appc ? ac : NULL;
		s->opt.desktop = gpu ? desk[conf[i].desk_ac] : NULL;
		s->mitig = mitigation(gpu ? "gpu" : "base");
		if (make_tokens(gpu ? r1 : r0, gpu ? 2 : 1, appc ? acs : NULL, gpu, appc ? ac : NULL, &s->primary, &s->init) < 0)
			return 1;
	}
	SECURITY_ATTRIBUTES psa = ps;
	for (int i = 0; i < NSHAPE; i++) {
		struct shape *s = &shapes[i];
		printf("--- %s\n", s->name);
		fflush(stdout);
		SECURITY_ATTRIBUTES ih = {sizeof ih, NULL, TRUE};
		HANDLE r, w, jc = make_job(0);
		CreatePipe(&r, &w, &ih, 0);
		SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
		char args[2048];
		snprintf(args, sizeof args, "appcchild %d %d \"%s\" \"%s\" %lu %lu %d", conf[i].gpu, port, tmp, repo,
			 GetCurrentProcessId(), u.dwProcessId, conf[i].appc);
		PROCESS_INFORMATION pi;
		if (spawn(s->primary, s->init, args, s->mitig, jc, &psa, NULL, w, 1, &pi, &s->opt) < 0) {
			nfail++;
			continue;
		}
		CloseHandle(w);
		/* ydkd の役 (親) から、閉じ込めた子をいつもの権限で開いて触れるか */
		HANDLE h = OpenProcess(FORK_ACCESS, FALSE, pi.dwProcessId);
		report(1, h != NULL, GetLastError(), "親から子を pid で開く (fork の子を開くときと同じ権限)");
		void *m = h ? VirtualAllocEx(h, NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) : NULL;
		SIZE_T nw;
		T(1, m && WriteProcessMemory(h, m, "abc", 4, &nw), "親から子のメモリに書く");
		if (h)
			CloseHandle(h);
		ResumeThread(pi.hThread);
		nfail += relay(r);
		WaitForSingleObject(pi.hProcess, 30000);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		if (code > 1000)
			printf("FAIL 子が落ちた (0x%lx)\n", code);
		CloseHandle(r);
		TerminateJobObject(jc, 0);
	}
	printf("--- 速さ (同じマシンで続けて。ばらつきがある)\n");
	fflush(stdout);
	for (int i = 0; i < NSHAPE; i++) {
		struct shape *s = &shapes[i];
		HANDLE jb = make_job(0);
		double sp = bench_spawn(s, jb, out, 20), pp = bench_pingpong(s, jb, out, 100000), fk = bench_fork(s, jb);
		printf("info %s: 起動から終わりまで %.2f ms、イベントの往復 %.2f µs、fork %.2f ms\n", s->name, sp, pp, fk);
		fflush(stdout);
		if (sp < 0 || pp < 0 || fk < 0)
			nfail++;
		TerminateJobObject(jb, 0);
	}
	TerminateJobObject(ju, 0);
	snprintf(p, sizeof p, "%s\\secret.txt", tmp);
	DeleteFileA(p);
	RemoveDirectoryA(tmp);
	appc_delete();
	printf("%s: FAIL %d 件\n", nfail ? "思ったのと違うものがある" : "思ったとおり", nfail);
	return nfail;
}

int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	GetModuleFileNameA(NULL, self_exe, sizeof self_exe);
	if (argc >= 2 && !strcmp(argv[1], "sleep")) {
		Sleep(INFINITE);
		return 0;
	}
	if (argc >= 3 && !strcmp(argv[1], "openkernel"))
		return run_openkernel(strtoul(argv[2], NULL, 10));
	if (argc >= 2 && !strcmp(argv[1], "ydkproc"))
		return run_ydkproc();
	if (argc >= 4 && !strcmp(argv[1], "ydkproc2"))
		return run_ydkproc2(strtoul(argv[2], NULL, 10), atoi(argv[3]));
	if (argc >= 14 && !strcmp(argv[1], "kernel"))
		return run_kernel(argv + 2);
	if (argc >= 8 && !strcmp(argv[1], "netchild"))
		return run_netchild(argv + 2);
	if (argc >= 4 && !strcmp(argv[1], "run"))
		return run_parent(argv[2], argv[3], argc >= 5 ? argv[4] : NULL, argc >= 6 ? argv[5] : NULL);
	if (argc >= 3 && !strcmp(argv[1], "net"))
		return run_net(argv[2]);
	if (argc >= 9 && !strcmp(argv[1], "appcchild"))
		return run_appcchild(argv + 2);
	if (argc >= 2 && !strcmp(argv[1], "quick")) {
		RevertToSelf();
		return 0;
	}
	if (argc >= 2 && !strcmp(argv[1], "pingpong"))
		return run_pingpong();
	if (argc >= 2 && !strcmp(argv[1], "forkbench"))
		return run_forkbench();
	if (argc >= 2 && !strcmp(argv[1], "appc"))
		return run_appc();
	fprintf(stderr, "使い方: splitprobe run <none|base|full> <cold|warm> [lkl.dll] | splitprobe net <cold|warm> | "
			"splitprobe appc\n");
	return 2;
}
