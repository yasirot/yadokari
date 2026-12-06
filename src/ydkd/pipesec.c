/*
 * ydkd が作る名前付きパイプ (ydk.exe とつなぐ ydkd-<名前>、relay.c の中継) のセキュリティ記述子。
 *
 * パイプにつなげる人は LKL の root になれる (LKL の中のプロセスは ydkd の Windows の権限をそのまま持つ) ので、
 * ydkd を動かしているユーザー、SYSTEM、Administrators だけに許す。D:P で継承もしない。
 * 作れなければ NULL を返す (既定の DACL は Everyone に読みを許すので、呼ぶ側はパイプを作らずに止める)
 */
#include <windows.h>
#include <sddl.h>
#include <stdio.h>
#include "ydkd.h"
#include "../runtime/runtime.h"

SECURITY_ATTRIBUTES *pipe_user_sa(void)
{
	static SECURITY_ATTRIBUTES sa;
	static int done;
	if (done)
		return sa.lpSecurityDescriptor ? &sa : NULL;
	done = 1;
	HANDLE tok;
	char tu[256], *sid = NULL, sddl[256];
	DWORD n;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		if (GetTokenInformation(tok, TokenUser, tu, sizeof tu, &n))
			ConvertSidToStringSidA(((TOKEN_USER *)tu)->User.Sid, &sid);
		CloseHandle(tok);
	}
	if (!sid) {
		lkr_log("パイプの権限を作れません: 自分のユーザーの SID が取れません (err %lu)", GetLastError());
		return NULL;
	}
	snprintf(sddl, sizeof sddl, "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%s)", sid);
	LocalFree(sid);
	sa.nLength = sizeof sa;
	sa.bInheritHandle = FALSE;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) {
		lkr_log("パイプの権限を作れません (%s。err %lu)", sddl, GetLastError());
		sa.lpSecurityDescriptor = NULL;
		return NULL;
	}
	return &sa;
}
