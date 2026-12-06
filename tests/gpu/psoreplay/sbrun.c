/* 試しのプログラムを、ydkproc と同じ AppContainer (yadokari.ydkproc。能力なし) と、選んだミティゲーションで起動する。
 *   sbrun.exe <m> <コマンドライン>   m: 0 = AppContainer だけ、1 = ydkproc と同じミティゲーションも
 * 終わるまで待ち、終了コードを返す */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <userenv.h>
#include <stdio.h>
#include <stdlib.h>
#ifndef PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON
#define PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON (1ull << 32)
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON
#define PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON (1ull << 48)
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON
#define PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON (1ull << 52)
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON
#define PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON (1ull << 56)
#endif
HRESULT WINAPI DeriveAppContainerSidFromAppContainerName(PCWSTR, PSID *);

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	PSID appc = NULL;
	HRESULT hr = DeriveAppContainerSidFromAppContainerName(L"yadokari.ydkproc", &appc);
	if (FAILED(hr)) {
		fprintf(stderr, "AppContainer の SID 0x%lx\n", hr);
		return 3;
	}
	SECURITY_CAPABILITIES caps = {appc, NULL, 0, 0};
	DWORD64 mit = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
		      PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON |
		      PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
		      PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
	int nattr = atoi(argv[1]) ? 2 : 1;
	SIZE_T sz = 0;
	InitializeProcThreadAttributeList(NULL, nattr, 0, &sz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = HeapAlloc(GetProcessHeap(), 0, sz);
	InitializeProcThreadAttributeList(al, nattr, 0, &sz);
	UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof caps, NULL, NULL);
	if (nattr == 2)
		UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mit, sizeof mit, NULL, NULL);
	STARTUPINFOEXA si = {0};
	si.StartupInfo.cb = sizeof si;
	si.lpAttributeList = al;
	/* コマンドライン: argv[2] 以降をそのまま */
	char *cmd = strstr(GetCommandLineA(), argv[2]);
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi)) {
		fprintf(stderr, "CreateProcess err %lu\n", GetLastError());
		return 4;
	}
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	return (int)code;
}
