/*
 * Windows のタイムゾーンを調べる (ydkd が /etc/localtime を作るときの下調べ)。
 * GetDynamicTimeZoneInformation の名前と規則、icu.dll の ucal_getTimeZoneIDForWindowsID で IANA の名前に変えられるか。
 *   x86_64-w64-mingw32-gcc -O2 -o tzprobe.exe exp/tzprobe.c
 */
#include <windows.h>
#include <stdio.h>

typedef int (*win2iana_fn)(const WCHAR *winid, int len, const char *region, WCHAR *id, int cap, int *status);

int main(void)
{
	DYNAMIC_TIME_ZONE_INFORMATION d;
	DWORD r = GetDynamicTimeZoneInformation(&d);
	printf("ret=%lu key=%ls bias=%ld std=%ld dst=%ld dyn_off=%d\n", r, d.TimeZoneKeyName, d.Bias, d.StandardBias,
	       d.DaylightBias, d.DynamicDaylightTimeDisabled);
	printf("std: y=%u m=%u dow=%u d=%u %u:%u  dst: y=%u m=%u dow=%u d=%u %u:%u\n", d.StandardDate.wYear,
	       d.StandardDate.wMonth, d.StandardDate.wDayOfWeek, d.StandardDate.wDay, d.StandardDate.wHour,
	       d.StandardDate.wMinute, d.DaylightDate.wYear, d.DaylightDate.wMonth, d.DaylightDate.wDayOfWeek,
	       d.DaylightDate.wDay, d.DaylightDate.wHour, d.DaylightDate.wMinute);
	/* ydkd の起動のたびに払う分: icu.dll の読み込みと 1 回目の引き (ICU のデータの初期化を含む) */
	LARGE_INTEGER fq, t0, t1, t2;
	QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&t0);
	HMODULE icu = LoadLibraryExW(L"icu.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!icu) {
		printf("icu.dll: %lu\n", GetLastError());
		return 1;
	}
	win2iana_fn f = (win2iana_fn)GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID");
	if (!f) {
		printf("ucal_getTimeZoneIDForWindowsID がありません\n");
		return 1;
	}
	QueryPerformanceCounter(&t1);
	{
		WCHAR o[128];
		int st = 0;
		f(d.TimeZoneKeyName, -1, NULL, o, 128, &st);
	}
	QueryPerformanceCounter(&t2);
	printf("読み込み %.2f ms、1 回目の引き %.2f ms\n", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart,
	       (t2.QuadPart - t1.QuadPart) * 1000.0 / fq.QuadPart);
	const WCHAR *const ids[] = {d.TimeZoneKeyName, L"Pacific Standard Time", L"W. Europe Standard Time",
					    L"AUS Eastern Standard Time", L"India Standard Time", L"UTC", L"Nope Time"};
	/* ICU 74 から: CLDR の名前 (Asia/Calcutta) を IANA の今の名前 (Asia/Kolkata) にする */
	typedef int (*iana_fn)(const WCHAR *id, int len, WCHAR *out, int cap, int *status);
	iana_fn g = (iana_fn)GetProcAddress(icu, "ucal_getIanaTimeZoneID");
	printf("ucal_getIanaTimeZoneID: %s\n", g ? "あり" : "なし");
	for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		WCHAR out[128], out2[128];
		int st = 0, st2 = 0, n2 = 0;
		int n = f(ids[i], -1, NULL, out, 128, &st);
		if (g && n > 0)
			n2 = g(out, n, out2, 128, &st2);
		printf("%ls -> %.*ls -> %.*ls (n=%d status=%d/%d)\n", ids[i], n > 0 ? n : 0, out, n2 > 0 ? n2 : 0, out2, n,
		       st, st2);
	}
	return 0;
}
