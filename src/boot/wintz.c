/*
 * Windows のタイムゾーンを Linux の形にする (wintz.h)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wintz.h"

/* 名前 "<+09>"、"<+0530>"、"<-03>" (UTC から東への分) */
static int fmt_name(char *o, size_t n, int east)
{
	int a = abs(east);
	char s = east < 0 ? '-' : '+';
	if (a % 60)
		return snprintf(o, n, "<%c%02d%02d>", s, a / 60, a % 60);
	return snprintf(o, n, "<%c%02d>", s, a / 60);
}

/* ずれ "-9"、"-5:30"、"8" (UTC から西への分) */
static int fmt_off(char *o, size_t n, int west)
{
	int a = abs(west);
	const char *s = west < 0 ? "-" : "";
	if (a % 60)
		return snprintf(o, n, "%s%d:%02d", s, a / 60, a % 60);
	return snprintf(o, n, "%s%d", s, a / 60);
}

/* 切り替わりの日と時刻 ",M3.2.0/2:00:00"。wYear が 0 なら「wMonth 月の第 wDay (5 は最後) の wDayOfWeek 曜日」で、
 * POSIX の M の形とそのまま同じ。0 でなければその年だけの日付で、POSIX には無いので閏日を数えない Jn にする */
static int fmt_rule(char *o, size_t n, const SYSTEMTIME *t)
{
	static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
	int len;
	if (t->wYear)
		len = snprintf(o, n, ",J%d", cum[t->wMonth - 1] + t->wDay);
	else
		len = snprintf(o, n, ",M%u.%u.%u", t->wMonth, t->wDay, t->wDayOfWeek);
	if (len < 0 || (size_t)len >= n)
		return -1;
	/* 23:59:59.999 で「その日の終わり」を表すゾーンがある。ミリ秒は秒に丸める (24:00:00 は POSIX の拡張で読める) */
	int sec = t->wHour * 3600 + t->wMinute * 60 + t->wSecond + (t->wMilliseconds >= 500);
	int k = snprintf(o + len, n - len, "/%d:%02d:%02d", sec / 3600, sec / 60 % 60, sec % 60);
	return k < 0 || (size_t)k >= n - len ? -1 : len + k;
}

static int rule_ok(const SYSTEMTIME *t)
{
	if (t->wMonth < 1 || t->wMonth > 12 || t->wHour > 23 || t->wMinute > 59 || t->wSecond > 59)
		return 0;
	if (t->wYear)
		return t->wDay >= 1 && t->wDay <= 31;
	return t->wDay >= 1 && t->wDay <= 5 && t->wDayOfWeek <= 6;
}

int wintz_posix(const DYNAMIC_TIME_ZONE_INFORMATION *d, char *out, size_t n)
{
	char buf[160];
	size_t len = 0;
	int stdw = (int)(d->Bias + d->StandardBias), dstw = (int)(d->Bias + d->DaylightBias);
	/* ずれは ±25 時間の中 (POSIX の上限は 24:59:59) */
	if (abs(stdw) >= 25 * 60 || abs(dstw) >= 25 * 60)
		return -1;
#define PUT(f, ...)                                                                                                  \
	do {                                                                                                         \
		int k_ = f(buf + len, sizeof buf - len, __VA_ARGS__);                                                \
		if (k_ < 0 || (size_t)k_ >= sizeof buf - len)                                                        \
			return -1;                                                                                   \
		len += (size_t)k_;                                                                                   \
	} while (0)
	PUT(fmt_name, -stdw);
	PUT(fmt_off, stdw);
	/* 夏時間: 「自動で調整する」を切っている、規則が無い、ずれが同じ、のどれかなら無し */
	if (!d->DynamicDaylightTimeDisabled && d->DaylightDate.wMonth && d->StandardDate.wMonth && stdw != dstw &&
	    rule_ok(&d->DaylightDate) && rule_ok(&d->StandardDate)) {
		PUT(fmt_name, -dstw);
		PUT(fmt_off, dstw);
		PUT(fmt_rule, &d->DaylightDate);
		PUT(fmt_rule, &d->StandardDate);
	}
#undef PUT
	if (len >= n)
		return -1;
	memcpy(out, buf, len + 1);
	return 0;
}

int wintz_query(char *iana, size_t in, char *posix, size_t pn)
{
	if (in)
		iana[0] = 0;
	DYNAMIC_TIME_ZONE_INFORMATION d;
	if (GetDynamicTimeZoneInformation(&d) == TIME_ZONE_ID_INVALID)
		return -1;
	if (wintz_posix(&d, posix, pn) < 0)
		return -1;
	/* icu.dll は Windows 10 1903 から System32 にある。無ければ名前なし (TZif を作る)。読み込みと 1 回目の引きで
	 * 約 0.8ms (2026-12-10。exp/tzprobe.c) で、起動のたびに払っても小さいので、前の結果を覚えて飛ばすことはしない */
	static HMODULE icu;
	static int (*win2iana)(const WCHAR *, int, const char *, WCHAR *, int, int *);
	if (!icu) {
		icu = LoadLibraryExW(L"icu.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (icu)
			win2iana = (void *)GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID");
	}
	if (!win2iana || !d.TimeZoneKeyName[0])
		return 0;
	WCHAR w[128];
	int status = 0; /* UErrorCode。0 より大きければ失敗 */
	int k = win2iana(d.TimeZoneKeyName, -1, NULL, w, 128, &status);
	if (status > 0 || k <= 0 || k >= 128)
		return 0;
	char a[128];
	int i;
	for (i = 0; i < k; i++) {
		if (w[i] >= 0x80)
			return 0;
		a[i] = (char)w[i];
	}
	a[i] = 0;
	if (wintz_name_ok(a))
		snprintf(iana, in, "%s", a);
	return 0;
}

int wintz_name_ok(const char *name)
{
	if (!name[0] || name[0] == '/' || strstr(name, ".."))
		return 0;
	for (const char *p = name; *p; p++)
		if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '/' ||
		      *p == '_' || *p == '-' || *p == '+'))
			return 0;
	return strlen(name) < 100;
}

const char *wintz_new_name(const char *name)
{
	/* CLDR の windowsZones が返す名前のうち、IANA で改名されたもの (古い名前は tzdata の backward にある) */
	static const char *const t[][2] = {
		{"Asia/Calcutta", "Asia/Kolkata"},
		{"Asia/Katmandu", "Asia/Kathmandu"},
		{"Asia/Rangoon", "Asia/Yangon"},
		{"Asia/Saigon", "Asia/Ho_Chi_Minh"},
		{"Europe/Kiev", "Europe/Kyiv"},
		{"America/Buenos_Aires", "America/Argentina/Buenos_Aires"},
		{"America/Indianapolis", "America/Indiana/Indianapolis"},
		{"America/Godthab", "America/Nuuk"},
		{"Atlantic/Faeroe", "Atlantic/Faroe"},
		{"Pacific/Enderbury", "Pacific/Kanton"},
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (!strcmp(name, t[i][0]))
			return t[i][1];
	return NULL;
}

/* --- TZif --------------------------------------------------------------------------- */

/* "<+09>" を読む。名前 (<> の中) を nm に入れ、次を返す */
static const char *parse_name(const char *p, char *nm, size_t n)
{
	if (*p != '<')
		return NULL;
	const char *e = strchr(p, '>');
	if (!e || (size_t)(e - p - 1) >= n || e - p - 1 < 3)
		return NULL;
	memcpy(nm, p + 1, e - p - 1);
	nm[e - p - 1] = 0;
	return e + 1;
}

/* "-5:30" を読む (UTC から西への秒) */
static const char *parse_off(const char *p, int *west)
{
	int s = 1;
	if (*p == '+' || *p == '-')
		s = *p++ == '-' ? -1 : 1;
	if (*p < '0' || *p > '9')
		return NULL;
	int h = (int)strtol(p, (char **)&p, 10), m = 0, sec = 0;
	if (*p == ':') {
		m = (int)strtol(p + 1, (char **)&p, 10);
		if (*p == ':')
			sec = (int)strtol(p + 1, (char **)&p, 10);
	}
	*west = s * (h * 3600 + m * 60 + sec);
	return p;
}

static void be32(unsigned char *p, long long v)
{
	for (int i = 0; i < 4; i++)
		p[i] = (unsigned char)(v >> (24 - 8 * i));
}

int wintz_tzif(const char *posix, unsigned char *out, size_t n)
{
	char sn[16], dn[16] = "";
	int sw, dw = 0;
	const char *p = parse_name(posix, sn, sizeof sn);
	if (!p || !(p = parse_off(p, &sw)))
		return -1;
	int dst = *p == '<';
	if (dst && (!(p = parse_name(p, dn, sizeof dn)) || !(p = parse_off(p, &dw))))
		return -1;
	int typecnt = dst ? 2 : 1;
	int charcnt = (int)strlen(sn) + 1 + (dst ? (int)strlen(dn) + 1 : 0);
	size_t plen = strlen(posix);
	/* 頭 44 バイトと中身 (遷移の時刻 1 つ、その型の番号 1 つ、型 6 バイトずつ、名前)。版 1 の部分 (時刻は 4 バイト) と
	 * 版 2 の部分 (8 バイト) を続け、最後に "\n" TZ 文字列 "\n" */
	size_t b1 = 44 + 4 + 1 + 6 * (size_t)typecnt + (size_t)charcnt, b2 = b1 + 4;
	size_t total = b1 + b2 + plen + 2;
	if (total > n)
		return -1;
	memset(out, 0, total);
	unsigned char *o = out;
	for (int v = 0; v < 2; v++) {
		memcpy(o, "TZif2", 5);
		/* isutcnt、isstdcnt、leapcnt は 0。timecnt、typecnt、charcnt */
		be32(o + 32, 1);
		be32(o + 36, typecnt);
		be32(o + 40, charcnt);
		o += 44;
		/* 1970-01-01 00:00 UTC に標準時へ (時刻は 0)。これより後の時刻は TZ 文字列で決まる。遷移が無くても glibc 2.43 は
		 * TZ 文字列を使った (2026-12-10) が、「最後の遷移より後は TZ 文字列」という読み方の libc に合わせて 1 つ置く */
		o += v ? 8 : 4;
		*o++ = 0;
		be32(o, -(long long)sw);
		o[4] = 0;
		o[5] = 0;
		o += 6;
		if (dst) {
			be32(o, -(long long)dw);
			o[4] = 1;
			o[5] = (unsigned char)(strlen(sn) + 1);
			o += 6;
		}
		memcpy(o, sn, strlen(sn) + 1);
		o += strlen(sn) + 1;
		if (dst) {
			memcpy(o, dn, strlen(dn) + 1);
			o += strlen(dn) + 1;
		}
	}
	*o++ = '\n';
	memcpy(o, posix, plen);
	o += plen;
	*o++ = '\n';
	return (int)(o - out);
}
