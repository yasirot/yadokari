/*
 * 実験: コマンドをデバッガーとして起動し、OutputDebugString の文字列 (D3D12 のデバッグレイヤーのメッセージなど) を
 * 標準出力に出す。
 *   dbgrun.exe <コマンドライン>
 */
#include <windows.h>
#include <stdio.h>

int main(void)
{
	char *cmd = GetCommandLineA();
	/* 自分の名前を飛ばす */
	if (*cmd == '"') {
		cmd = strchr(cmd + 1, '"');
		cmd = cmd ? cmd + 1 : "";
	} else {
		while (*cmd && *cmd != ' ')
			cmd++;
	}
	while (*cmd == ' ')
		cmd++;
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
		printf("起動できない: %lu\n", GetLastError());
		return 1;
	}
	DWORD code = 0;
	for (;;) {
		DEBUG_EVENT ev;
		if (!WaitForDebugEvent(&ev, INFINITE))
			break;
		DWORD cont = DBG_CONTINUE;
		if (ev.dwDebugEventCode == OUTPUT_DEBUG_STRING_EVENT) {
			OUTPUT_DEBUG_STRING_INFO *o = &ev.u.DebugString;
			char buf[4096];
			SIZE_T got = 0, n = o->nDebugStringLength < sizeof buf ? o->nDebugStringLength : sizeof buf - 2;
			if (o->fUnicode) {
				WCHAR w[4096];
				n = o->nDebugStringLength < 4096 ? o->nDebugStringLength : 4095;
				ReadProcessMemory(pi.hProcess, o->lpDebugStringData, w, n * 2, &got);
				w[got / 2] = 0;
				WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof buf, NULL, NULL);
			} else {
				ReadProcessMemory(pi.hProcess, o->lpDebugStringData, buf, n, &got);
				buf[got] = 0;
			}
			printf("[dbg] %s", buf);
			if (got && buf[strlen(buf) - 1] != '\n')
				printf("\n");
		} else if (ev.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
			if (!ev.u.Exception.dwFirstChance || ev.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT)
				cont = DBG_EXCEPTION_NOT_HANDLED;
		} else if (ev.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT) {
			CloseHandle(ev.u.CreateProcessInfo.hFile);
		} else if (ev.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
			CloseHandle(ev.u.LoadDll.hFile);
		} else if (ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
			code = ev.u.ExitProcess.dwExitCode;
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			break;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
	}
	return (int)code;
}
