/* tools/build/lkl-cc で作ったバイナリの型サイズと Win32 API 呼び出しを確認する */
#include <windows.h>
#include <stdio.h>

int main(void)
{
	char buf[200];
	DWORD w;
	int n = snprintf(buf, sizeof buf,
			 "long=%d ptr=%d LONG=%d DWORD=%d ULONG_PTR=%d SYSTEM_INFO=%d pid=%d\n",
			 (int)sizeof(long), (int)sizeof(void *), (int)sizeof(LONG),
			 (int)sizeof(DWORD), (int)sizeof(ULONG_PTR), (int)sizeof(SYSTEM_INFO),
			 (int)GetCurrentProcessId());
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, n, &w, NULL);
	return 0;
}
