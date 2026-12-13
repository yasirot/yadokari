/*
 * src/boot/wintz.c の試験。作った Windows の規則 (夏時間のあり・なし、南半球、30 分のずれ、その年だけの日付) を POSIX の
 * TZ 文字列にして、期待の文字列と比べ、TZif のファイルを出力先に書く。TZif が Linux の libc で正しく読めるかは
 * tests/tz/tzcheck.sh (glibc と musl で、1 月と 7 月の時刻を date で見る)。Windows のタイムゾーンは変えない。
 *   x86_64-w64-mingw32-gcc -O2 -Wall -o build/tests/tzcheck.exe tests/tz/tzcheck.c src/boot/wintz.c
 *   build\tests\tzcheck.exe build\tests\tz
 */
#include <stdio.h>
#include <string.h>
#include "../../src/boot/wintz.h"

static SYSTEMTIME rel(int month, int week, int dow, int hour)
{
	SYSTEMTIME t = {0};
	t.wMonth = (WORD)month;
	t.wDay = (WORD)week;
	t.wDayOfWeek = (WORD)dow;
	t.wHour = (WORD)hour;
	return t;
}

struct tcase {
	const char *file;
	long bias, stdb, dstb;
	SYSTEMTIME dst, std; /* 夏時間の始まり (DaylightDate) と終わり (StandardDate) */
	int dyn_off;
	const char *want;
};

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	SYSTEMTIME none = {0}, end_day = rel(10, 5, 6, 23), abs_start = {0}, abs_end = {0};
	end_day.wMinute = 59;
	end_day.wSecond = 59;
	end_day.wMilliseconds = 999;
	abs_start.wYear = 2026, abs_start.wMonth = 3, abs_start.wDay = 20, abs_start.wHour = 2;
	abs_end.wYear = 2026, abs_end.wMonth = 10, abs_end.wDay = 25, abs_end.wHour = 3;
	const struct tcase cs[] = {
		{"tokyo", -540, 0, -60, none, none, 0, "<+09>-9"},
		{"india", -330, 0, -60, none, none, 0, "<+0530>-5:30"},
		{"nepal", -345, 0, 0, none, none, 0, "<+0545>-5:45"},
		{"newfoundland", 210, 0, -60, rel(3, 2, 0, 2), rel(11, 1, 0, 2), 0,
		 "<-0330>3:30<-0230>2:30,M3.2.0/2:00:00,M11.1.0/2:00:00"},
		{"pacific", 480, 0, -60, rel(3, 2, 0, 2), rel(11, 1, 0, 2), 0, "<-08>8<-07>7,M3.2.0/2:00:00,M11.1.0/2:00:00"},
		{"pacific-nodst", 480, 0, -60, rel(3, 2, 0, 2), rel(11, 1, 0, 2), 1, "<-08>8"},
		{"berlin", -60, 0, -60, rel(3, 5, 0, 2), rel(10, 5, 0, 3), 0,
		 "<+01>-1<+02>-2,M3.5.0/2:00:00,M10.5.0/3:00:00"},
		{"sydney", -600, 0, -60, rel(10, 1, 0, 2), rel(4, 1, 0, 3), 0,
		 "<+10>-10<+11>-11,M10.1.0/2:00:00,M4.1.0/3:00:00"},
		{"endofday", 0, 0, -60, rel(3, 5, 0, 1), end_day, 0, "<+00>0<+01>-1,M3.5.0/1:00:00,M10.5.6/24:00:00"},
		{"absolute", -120, 0, -60, abs_start, abs_end, 0, "<+02>-2<+03>-3,J79/2:00:00,J298/3:00:00"},
		{"utc", 0, 0, 0, none, none, 0, "<+00>0"},
	};
	int bad = 0;
	for (size_t i = 0; i < sizeof cs / sizeof cs[0]; i++) {
		DYNAMIC_TIME_ZONE_INFORMATION d = {0};
		d.Bias = cs[i].bias;
		d.StandardBias = cs[i].stdb;
		d.DaylightBias = cs[i].dstb;
		d.DaylightDate = cs[i].dst;
		d.StandardDate = cs[i].std;
		d.DynamicDaylightTimeDisabled = (BOOLEAN)cs[i].dyn_off;
		char p[160];
		if (wintz_posix(&d, p, sizeof p) < 0 || strcmp(p, cs[i].want)) {
			printf("NG %s: %s (期待 %s)\n", cs[i].file, p, cs[i].want);
			bad++;
			continue;
		}
		unsigned char f[512];
		int n = wintz_tzif(p, f, sizeof f);
		char path[512];
		snprintf(path, sizeof path, "%s/%s", dir, cs[i].file);
		FILE *fp = n > 0 ? fopen(path, "wb") : NULL;
		if (!fp || fwrite(f, 1, (size_t)n, fp) != (size_t)n) {
			printf("NG %s: TZif を書けません (%d)\n", cs[i].file, n);
			bad++;
		} else
			printf("ok %s: %s\n", cs[i].file, p);
		if (fp)
			fclose(fp);
	}
	/* 名前の確かめ */
	static const char *const okn[] = {"Asia/Tokyo", "America/Argentina/Buenos_Aires", "Etc/GMT+5"};
	static const char *const ngn[] = {"", "/etc/passwd", "../x", "Asia/../../x", "a b", "Asia/Tokyo\n"};
	for (size_t i = 0; i < sizeof okn / sizeof okn[0]; i++)
		if (!wintz_name_ok(okn[i]))
			printf("NG 名前 %s を断った\n", okn[i]), bad++;
	for (size_t i = 0; i < sizeof ngn / sizeof ngn[0]; i++)
		if (wintz_name_ok(ngn[i]))
			printf("NG 名前 \"%s\" を通した\n", ngn[i]), bad++;
	if (!wintz_new_name("Asia/Calcutta") || strcmp(wintz_new_name("Asia/Calcutta"), "Asia/Kolkata") ||
	    wintz_new_name("Asia/Tokyo"))
		printf("NG wintz_new_name\n"), bad++;
	/* この PC の値 (見るだけ) */
	char iana[128], posix[160];
	int r = wintz_query(iana, sizeof iana, posix, sizeof posix);
	printf("この PC: %d iana=%s posix=%s\n", r, iana, posix);
	printf(bad ? "失敗 %d\n" : "全部 ok\n", bad);
	return bad != 0;
}
