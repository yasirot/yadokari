/*
 * Windows のタイムゾーンを Linux の形にする (boot.c の boot_timezone が /etc/localtime を作る)。
 * LKL を使わないので、試験 (tests/tz/tzcheck.c) からもそのまま使える。
 */
#pragma once
#include <windows.h>
#include <stddef.h>

/*
 * Windows の今のタイムゾーンを調べる。iana は IANA の名前 (icu.dll の ucal_getTimeZoneIDForWindowsID。CLDR の名前なので
 * Asia/Calcutta のような古い名前のこともある。分からなければ "")、posix は POSIX の TZ 文字列 (wintz_posix)。
 * posix が作れれば 0、作れなければ負
 */
int wintz_query(char *iana, size_t in, char *posix, size_t pn);

/*
 * Windows の規則を POSIX の TZ 文字列にする。名前は Windows に略号が無いので、数字の形 ("<+09>") にする。
 *   夏時間なし: "<+09>-9"、"<+0530>-5:30"
 *   夏時間あり: "<-08>8<-07>7,M3.2.0/2:00:00,M11.1.0/2:00:00" (始まりは DaylightDate、終わりは StandardDate)
 * Windows の Bias と POSIX のずれは、どちらも UTC から西へ正 (日本は Bias が -540 で "-9")。成功で 0
 */
int wintz_posix(const DYNAMIC_TIME_ZONE_INFORMATION *d, char *out, size_t n);

/*
 * wintz_posix の形の TZ 文字列から、TZif (RFC 8536 の版 2) を作る。中身は 1970 年の遷移 1 つと、末尾の TZ 文字列
 * (それより後の時刻は TZ 文字列の規則で決まる)。tzdata の無いイメージの /etc/localtime にする。長さか負
 */
int wintz_tzif(const char *posix, unsigned char *out, size_t n);

/* ICU が返す CLDR の古い名前を、IANA の今の名前にする (Debian の tzdata は古い名前を tzdata-legacy に分けた)。
 * 表に無ければ NULL */
const char *wintz_new_name(const char *name);

/* IANA の名前として使える文字だけか (/usr/share/zoneinfo/ の後ろに付けるので、".." や先頭の / を断る) */
int wintz_name_ok(const char *name);
