/*
 * whpprobe を、閉じ込めの要素を 1 つずつ付けて起動する (どれで WHP がアクセス拒否になるかを見る)。
 *   whplaunch whpprobe.exe low|restricted|appc|appc-low|appc-cap
 * restricted は ydkproc の主のトークンと同じ形 (グループは deny-only、特権は最小、制限の SID は NULL SID)。
 * appc は AppContainer (yadokari.whpprobe。能力なし)。DLL は親が読み込みを済ませないので、whpprobe は System32 から読む。
 */
#include <windows.h>
#include <sddl.h>
#include <userenv.h>
#include <stdio.h>
#include <string.h>

static int set_low(HANDLE t)
{
	PSID low;
	ConvertStringSidToSidA("S-1-16-4096", &low);
	TOKEN_MANDATORY_LABEL tml = {{low, SE_GROUP_INTEGRITY}};
	BOOL ok = SetTokenInformation(t, TokenIntegrityLevel, &tml, sizeof tml + GetLengthSid(low));
	LocalFree(low);
	return ok;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "使い方: whplaunch whpprobe.exe low|restricted|appc|appc-low\n");
		return 2;
	}
	const char *mode = argv[2];
	HANDLE me, tok = NULL;
	OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &me);
	if (!strcmp(mode, "restricted")) {
		DWORD n;
		GetTokenInformation(me, TokenGroups, NULL, 0, &n);
		TOKEN_GROUPS *g = malloc(n);
		GetTokenInformation(me, TokenGroups, g, n, &n);
		SID_AND_ATTRIBUTES *deny = calloc(g->GroupCount, sizeof *deny);
		DWORD nd = 0;
		for (DWORD i = 0; i < g->GroupCount; i++)
			if (!(g->Groups[i].Attributes & SE_GROUP_INTEGRITY))
				deny[nd++].Sid = g->Groups[i].Sid;
		PSID null_sid;
		ConvertStringSidToSidA("S-1-0-0", &null_sid);
		SID_AND_ATTRIBUTES restr[1] = {{null_sid, 0}};
		if (!CreateRestrictedToken(me, DISABLE_MAX_PRIVILEGE, nd, deny, 0, NULL, 1, restr, &tok)) {
			fprintf(stderr, "制限トークンを作れません (err %lu)\n", GetLastError());
			return 1;
		}
	} else if (!strcmp(mode, "low") || !strcmp(mode, "appc-low")) {
		DuplicateTokenEx(me, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &tok);
		set_low(tok);
	}

	STARTUPINFOEXA si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	SECURITY_CAPABILITIES caps;
	memset(&caps, 0, sizeof caps);
	LPPROC_THREAD_ATTRIBUTE_LIST al = NULL;
	if (!strncmp(mode, "appc", 4)) {
		PSID sid;
		HRESULT hr = CreateAppContainerProfile(L"yadokari.whpprobe", L"whpprobe", L"whpprobe", NULL, 0, &sid);
		if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
			hr = DeriveAppContainerSidFromAppContainerName(L"yadokari.whpprobe", &sid);
		if (FAILED(hr)) {
			fprintf(stderr, "AppContainer を作れません (0x%lx)\n", (unsigned long)hr);
			return 1;
		}
		caps.AppContainerSid = sid;
		/* appc-cap: \\.\VidExo の DACL が許している能力 hypervisorPlatform を渡す */
		static SID_AND_ATTRIBUTES cap;
		if (strstr(mode, "cap")) {
			typedef BOOL(WINAPI * derive_t)(LPCWSTR, PSID **, DWORD *, PSID **, DWORD *);
			derive_t derive = (derive_t)GetProcAddress(GetModuleHandleA("kernelbase.dll"),
								   "DeriveCapabilitySidsFromName");
			PSID *g, *c;
			DWORD ng, nc;
			if (!derive || !derive(L"hypervisorPlatform", &g, &ng, &c, &nc) || !nc) {
				fprintf(stderr, "能力の SID を作れません (err %lu)\n", GetLastError());
				return 1;
			}
			cap.Sid = c[0];
			cap.Attributes = SE_GROUP_ENABLED;
			caps.Capabilities = &cap;
			caps.CapabilityCount = 1;
		}
		SIZE_T sz = 0;
		InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
		al = malloc(sz);
		InitializeProcThreadAttributeList(al, 1, 0, &sz);
		UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof caps, NULL, NULL);
		si.lpAttributeList = al;
	}
	PROCESS_INFORMATION pi;
	char cmd[MAX_PATH + 8];
	snprintf(cmd, sizeof cmd, "\"%s\"", argv[1]);
	DWORD flags = al ? EXTENDED_STARTUPINFO_PRESENT : 0;
	BOOL ok = tok ? CreateProcessAsUserA(tok, argv[1], cmd, NULL, NULL, TRUE, flags, NULL, NULL, &si.StartupInfo, &pi)
		      : CreateProcessA(argv[1], cmd, NULL, NULL, TRUE, flags, NULL, NULL, &si.StartupInfo, &pi);
	if (!ok) {
		fprintf(stderr, "起動できません (err %lu)\n", GetLastError());
		return 1;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code;
	GetExitCodeProcess(pi.hProcess, &code);
	fprintf(stderr, "whplaunch %s: 終了コード 0x%lx\n", mode, code);
	return 0;
}
