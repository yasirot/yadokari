/*
 * ディストリを後から足す (wsl --import / --install に当たるもの。internal/usage.md の「ディストリを足す」)。
 *
 *   ydk --import 名前 置き場 元 [--size GB] [--vhdx | --dir]
 *   ydk --install ディストリ [--name 名前] [--location 置き場] [--size GB] [--vhdx | --dir]
 *   ydk --install --list
 *   ydk --new-disk ファイル [--size GB]   (ext4 の空のディスク。.vhdx なら容量可変の VHDX)
 *
 * 置き場に疎なイメージを作り、system.img を読み取り専用の / にした ydkd を1回動かして、システムディストリの
 * ydk-import (tools/image/system/ydk-import) に ext4 にして展開させる。できたらホストの ydk.conf に
 * [名前] image = ... を書き足す。失敗したら作ったものを消す。
 * 置き場が .img か .vhdx で終わるパスなら、そのファイルを作る (.vhdx は容量可変の VHDX。vhdxnew.c。ファイルは使った分の
 * 大きさになり、消すと ydkd が縮める。src/boot/vhdx.c)。フォルダなら、その中に 名前.img (--vhdx なら 名前.vhdx)。
 * --install で置き場を省くと %LOCALAPPDATA%\ydk\distros。
 * --dir なら、イメージの代わりに 置き場\rootfs のフォルダに展開する (hostfs を / にする rootfs。持ち主とモードは
 * NTFS の拡張属性に持つ)。
 */
#include <windows.h>
#include <winioctl.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../conf/conf.h"
#include "distro.h"
#include "vhdxnew.h"

#define DEFAULT_GB 64

/* --install で選べるもの。どれも Docker Hub の linux/amd64 (層は sha256 で確かめる) */
static const struct {
	const char *name, *src, *desc;
} catalog[] = {
	{"ubuntu", "docker://ubuntu:24.04", "Ubuntu 24.04 (ubuntu-base と同じ中身)"},
	{"debian", "docker://debian:stable-slim", "Debian stable (slim)"},
	{"alpine", "docker://alpine:latest", "Alpine Linux (musl)"},
	{"busybox", "docker://busybox:musl", "BusyBox だけ (musl の静的リンク)"},
};

/* ANSI のコードページ → UTF-8 (ydk.conf とメッセージ) */
static int to_utf8(const char *s, char *out, size_t n)
{
	wchar_t w[MAX_PATH * 2];
	return MultiByteToWideChar(CP_ACP, 0, s, -1, w, MAX_PATH * 2) &&
	       WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL) > 0;
}

int beside_exe(const char *file, char *out, size_t n)
{
	DWORD len = GetModuleFileNameA(NULL, out, (DWORD)n);
	char *slash = len ? strrchr(out, '\\') : NULL;
	if (!slash || (size_t)(slash + 1 - out) + strlen(file) >= n)
		return -1;
	strcpy(slash + 1, file);
	return 0;
}

/* 節の名前に使える文字 (ydk -n と、名前付きパイプの名前になる) */
static int valid_name(const char *s)
{
	if (!*s || strlen(s) > 64 || !_stricmp(s, "ydk"))
		return 0;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '-' ||
		      *s == '_' || *s == '.'))
			return 0;
	return 1;
}

/* Windows のファイルを LKL の中のパス (/mnt/c/...) にする。ASCII でない文字は 8.3 の短い名前で避ける
 * (ydkd の引数は ANSI のコードページで渡る) */
static int lkl_path(const char *win, char *out, size_t n)
{
	char full[MAX_PATH], shrt[MAX_PATH];
	if (!GetFullPathNameA(win, sizeof full, full, NULL))
		return -1;
	const char *p = full;
	for (const char *c = full; *c; c++)
		if ((unsigned char)*c >= 0x80) {
			if (!GetShortPathNameA(full, shrt, sizeof shrt))
				return -1;
			p = shrt;
			break;
		}
	if (!((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') || p[1] != ':')
		return -1; /* \\server\share などは hostfs に無い */
	size_t o = (size_t)snprintf(out, n, "/mnt/%c", p[0] | 0x20);
	for (p += 2; *p && o + 1 < n; p++)
		out[o++] = *p == '\\' ? '/' : *p;
	out[o] = 0;
	return *p ? -1 : 0;
}

static int make_sparse_file(const char *path, unsigned gb)
{
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	DWORD r;
	FILE_SET_SPARSE_BUFFER sb = {TRUE};
	DeviceIoControl(h, FSCTL_SET_SPARSE, &sb, sizeof sb, NULL, 0, &r, NULL);
	LARGE_INTEGER size;
	size.QuadPart = (LONGLONG)gb << 30;
	int ok = SetFilePointerEx(h, size, NULL, FILE_BEGIN) && SetEndOfFile(h);
	CloseHandle(h);
	if (!ok)
		DeleteFileA(path);
	return ok ? 0 : -1;
}

/* path が under と同じか、その下か (どちらも完全なパス。大文字と小文字は区別しない) */
static int path_under(const char *path, const char *under)
{
	size_t n = strlen(under);
	while (n && under[n - 1] == '\\')
		n--;
	return n && !_strnicmp(path, under, n) && (path[n] == 0 || path[n] == '\\');
}

/*
 * --dir の行き先を確かめる。ydkd は自分の置き場と %LOCALAPPDATA%\ydk を hostfs で断る (src/boot/boot.c の
 * boot_hostfs_rules) ので、その下には展開できない。YDK_HOSTFS_META は ';' で区切る
 */
static int check_dir_target(const char *full)
{
	char exe[MAX_PATH];
	if (strchr(full, ';')) {
		fprintf(stderr, "ydk: --dir の置き場のパスに ; は使えません: %s\n", full);
		return -1;
	}
	if (beside_exe("", exe, sizeof exe) < 0)
		return -1;
	const char *la = getenv("LOCALAPPDATA");
	char lydk[MAX_PATH];
	snprintf(lydk, sizeof lydk, "%s\\ydk", la ? la : "");
	if (path_under(full, exe) || (la && path_under(full, lydk))) {
		fprintf(stderr, "ydk: %s は yadokari の置き場か %s の下で、Linux の側から触れないため、フォルダの rootfs を"
				"置けません (--dir のときは別の置き場を指定してください)\n",
			full, lydk);
		return -1;
	}
	return 0;
}

/* フォルダに大文字と小文字の区別の印を付ける (FileCaseSensitiveInfo。空のときだけ。WSL の機能か管理者の権限が要る)。
 * 付けられなくても続け、ydk-import が名前のぶつかりを調べる */
static void set_case_sensitive(const char *dir)
{
	HANDLE h = CreateFileA(dir, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
			       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	ULONG cs = 1;
	SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)71, &cs, sizeof cs);
	CloseHandle(h);
}

/* ydk-import を動かす ydkd の終了コード。dir_lkl が NULL でなければフォルダに、でなければ img に展開する */
static DWORD run_import(const char *ydkd, const char *sys, const char *img, const char *dir_lkl, const char *lsrc,
			const char *name)
{
	/* ydk-import は #! のスクリプトなので sh で (1回だけ動かす ydkd は ELF しか読み込めない)。取り込む元は信用
	 * しないので、ydkproc は閉じ込める (--sandbox。docs/security.md) */
	char cmd[MAX_PATH * 7];
	if (dir_lkl)
		snprintf(cmd, sizeof cmd,
			 "\"%s\" --no-tty --no-gpu --sandbox --ro-root \"%s\" /bin/sh /usr/local/sbin/ydk-import --dir \"%s\" \"%s\" %s",
			 ydkd, sys, dir_lkl, lsrc, name);
	else
		snprintf(cmd, sizeof cmd,
			 "\"%s\" --no-tty --no-gpu --sandbox --ro-root --disk \"%s\" \"%s\" /bin/sh /usr/local/sbin/ydk-import \"%s\" %s",
			 ydkd, img, sys, lsrc, name);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	DWORD code = 1;
	if (CreateProcessA(ydkd, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	} else {
		fprintf(stderr, "ydk: %s を起動できません (err %lu)\n", ydkd, GetLastError());
	}
	return code;
}

int distro_import(const char *name, const char *dir, const char *src, unsigned gb, int form)
{
	int as_dir = form == DISTRO_DIR;
	char ydkd[MAX_PATH], sys[MAX_PATH], full[MAX_PATH], img[MAX_PATH + 16], lsrc[MAX_PATH * 2], u8[MAX_PATH * 3];
	if (!valid_name(name)) {
		fprintf(stderr, "ydk: 名前に使えるのは英数字と - _ . です (64 文字まで。ydk は使えません): %s\n", name);
		return 2;
	}
	if (ydkconf_has_section(name)) {
		fprintf(stderr, "ydk: [%s] はもう ydk.conf にあります (ydk --unregister %s で削除できます)\n", name, name);
		return 1;
	}
	if (beside_exe("ydkd.exe", ydkd, sizeof ydkd) < 0 || beside_exe("system.img", sys, sizeof sys) < 0)
		return 1;
	if (GetFileAttributesA(sys) == INVALID_FILE_ATTRIBUTES) {
		fprintf(stderr, "ydk: %s がありません (取り込みはシステムディストリの道具で行います。tools\\build.ps1 mksystem.sh で作れます)\n", sys);
		return 1;
	}
	/* 元: docker:// と http(s):// はそのまま、ほかは Windows のファイル */
	if (!strncmp(src, "docker://", 9) || !strncmp(src, "https://", 8) || !strncmp(src, "http://", 7)) {
		snprintf(lsrc, sizeof lsrc, "%s", src);
	} else if (GetFileAttributesA(src) == INVALID_FILE_ATTRIBUTES || lkl_path(src, lsrc, sizeof lsrc) < 0) {
		fprintf(stderr, "ydk: %s が無いか、LKL の中から読めない場所にあります\n", src);
		return 1;
	}
	if (!GetFullPathNameA(dir, sizeof full, full, NULL))
		return 1;
	/* 置き場が .img か .vhdx で終われば、そのファイルをイメージにする (形は拡張子で決まる)。ほかはフォルダで、
	 * その中に 名前.img (--vhdx なら 名前.vhdx) を作る */
	size_t fl = strlen(full);
	int file_vhdx = fl > 5 && !_stricmp(full + fl - 5, ".vhdx"), file_img = fl > 4 && !_stricmp(full + fl - 4, ".img");
	if (file_vhdx || file_img) {
		if (as_dir) {
			fprintf(stderr, "ydk: --dir (フォルダに展開) のときは、置き場にフォルダを指定してください: %s\n", full);
			return 2;
		}
		if (form == DISTRO_VHDX && !file_vhdx) {
			fprintf(stderr, "ydk: --vhdx と .img のファイル名は一緒に使えません (.vhdx で終わる名前にしてください): %s\n", full);
			return 2;
		}
		form = file_vhdx ? DISTRO_VHDX : DISTRO_IMG;
		snprintf(img, sizeof img, "%s", full);
		char *slash = strrchr(full, '\\');
		if (!slash)
			return 1;
		*slash = 0; /* full は入れるフォルダ */
	}
	if (as_dir && check_dir_target(full) < 0)
		return 1;
	/* 途中のフォルダも作る。失敗したときに消すのは最後のフォルダだけ */
	int r = SHCreateDirectoryExA(NULL, full, NULL), made_dir = r == ERROR_SUCCESS;
	if (!made_dir && r != ERROR_ALREADY_EXISTS) {
		fprintf(stderr, "ydk: %s を作れません (err %d)\n", full, r);
		return 1;
	}
	char dir_lkl[MAX_PATH * 2];
	DWORD code = 1;
	if (as_dir) {
		snprintf(img, sizeof img, "%s\\rootfs", full);
		if (!CreateDirectoryA(img, NULL)) {
			fprintf(stderr, "ydk: %s を作れません (もうあるか、書けない場所です。err %lu)\n", img, GetLastError());
			if (made_dir)
				RemoveDirectoryA(full);
			return 1;
		}
		set_case_sensitive(img);
		/* ydkd の引数は ANSI で渡るので、ASCII でない名前は 8.3 の短い名前で避ける (lkl_path と同じ)。YDK_HOSTFS_META も
		 * 同じ形にしないと一致しない。短い名前を作らないドライブでは避けられないので断る */
		char meta[MAX_PATH];
		const char *use = img;
		for (const char *c = img; *c; c++)
			if ((unsigned char)*c >= 0x80) {
				use = GetShortPathNameA(img, meta, sizeof meta) ? meta : NULL;
				break;
			}
		for (const char *c = use; c && *c; c++)
			if ((unsigned char)*c >= 0x80) {
				use = NULL;
				break;
			}
		if (!use || lkl_path(use, dir_lkl, sizeof dir_lkl) < 0) {
			fprintf(stderr, "ydk: --dir の置き場 %s は LKL の中から使えません (英数字だけのパスにしてください。ASCII でない名前は、"
					"ドライブが 8.3 の短い名前を作るときだけ使えます)\n",
				to_utf8(img, u8, sizeof u8) ? u8 : img);
		} else {
			SetEnvironmentVariableA("YDK_HOSTFS_META", use);
			code = run_import(ydkd, sys, NULL, dir_lkl, lsrc, name);
		}
	} else {
		if (!file_vhdx && !file_img)
			snprintf(img, sizeof img, "%s\\%s.%s", full, name, form == DISTRO_VHDX ? "vhdx" : "img");
		if ((form == DISTRO_VHDX ? vhdx_create(img, (uint64_t)gb << 30) : make_sparse_file(img, gb)) < 0) {
			fprintf(stderr, "ydk: %s を作れません (もうあるか、書けない場所です。err %lu)\n", img, GetLastError());
			if (made_dir)
				RemoveDirectoryA(full);
			return 1;
		}
		code = run_import(ydkd, sys, img, NULL, lsrc, name);
	}
	char body[MAX_PATH * 3 + 16];
	if (code || !to_utf8(img, u8, sizeof u8) ||
	    (snprintf(body, sizeof body, "image = %s\n", u8), ydkconf_add_section(name, body) < 0)) {
		if (!code)
			fprintf(stderr, "ydk: %s に [%s] を書けません\n", ydkconf_file(), name);
		if (as_dir) {
			/* 中身は ydk-import が消す。残っていれば (ydkd が途中で落ちたなど) 消さずに知らせる */
			fprintf(stderr, "ydk: 取り込めませんでした。作ったフォルダを削除します\n");
			if (!RemoveDirectoryA(img))
				fprintf(stderr, "ydk: %s に中身が残っています。要らなければ削除してください\n", img);
			else if (made_dir)
				RemoveDirectoryA(full);
		} else {
			fprintf(stderr, "ydk: 取り込めませんでした。作ったイメージを削除します\n");
			DeleteFileA(img);
			if (made_dir)
				RemoveDirectoryA(full);
		}
		return code ? (int)code : 1;
	}
	if (!to_utf8(ydkconf_file(), u8, sizeof u8))
		snprintf(u8, sizeof u8, "%s", ydkconf_file());
	printf("ydk: [%s] を %s に足しました。ydk -n %s で使えます\n", name, u8, name);
	return 0;
}

int distro_install(const char *distro, const char *name, const char *dir, unsigned gb, int form)
{
	for (size_t i = 0; i < sizeof catalog / sizeof catalog[0]; i++) {
		if (_stricmp(catalog[i].name, distro))
			continue;
		if (!name)
			name = catalog[i].name;
		char def[MAX_PATH];
		if (!dir && form == DISTRO_DIR) {
			fprintf(stderr, "ydk: --dir のときは --location で置き場を指定してください (既定の %%LOCALAPPDATA%%\\ydk の下は、Linux の"
					"側から触れないので使えません)\n");
			return 2;
		}
		if (!dir) {
			/* 既定の置き場: %LOCALAPPDATA%\ydk\distros (その中に 名前.img か 名前.vhdx) */
			const char *la = getenv("LOCALAPPDATA");
			if (!la)
				return 1;
			snprintf(def, sizeof def, "%s\\ydk\\distros", la);
			dir = def;
		}
		return distro_import(name, dir, catalog[i].src, gb, form);
	}
	fprintf(stderr, "ydk: %s は一覧にありません (ydk --install --list)\n", distro);
	return 2;
}

void distro_list_online(void)
{
	printf("ydk --install で入れられるもの:\n");
	for (size_t i = 0; i < sizeof catalog / sizeof catalog[0]; i++)
		printf("  %-10s %s  (%s)\n", catalog[i].name, catalog[i].desc, catalog[i].src);
}

unsigned distro_default_gb(void)
{
	return DEFAULT_GB;
}

/*
 * ext4 の空のディスクを作る (ydk --new-disk。ydk.conf の disk = に書くもの)。.vhdx なら容量可変の VHDX、ほかは
 * スパースの生のイメージ。mke2fs は system.img を読み取り専用の / にした ydkd で、--disk で付けた /dev/vdb に
 */
int distro_new_disk(const char *path, unsigned gb)
{
	char ydkd[MAX_PATH], sys[MAX_PATH], full[MAX_PATH];
	if (!GetFullPathNameA(path, sizeof full, full, NULL))
		return 1;
	if (beside_exe("ydkd.exe", ydkd, sizeof ydkd) < 0 || beside_exe("system.img", sys, sizeof sys) < 0)
		return 1;
	if (GetFileAttributesA(sys) == INVALID_FILE_ATTRIBUTES) {
		fprintf(stderr, "ydk: %s がありません (ext4 にするのにシステムディストリの mke2fs を使います)\n", sys);
		return 1;
	}
	size_t fl = strlen(full);
	int vhdx = fl > 5 && !_stricmp(full + fl - 5, ".vhdx");
	if (strchr(full + 2, ':') || (vhdx ? vhdx_create(full, (uint64_t)gb << 30) : make_sparse_file(full, gb)) < 0) {
		fprintf(stderr, "ydk: %s を作れません (もうあるか、書けない場所か、パスに : があります。err %lu)\n", full, GetLastError());
		return 1;
	}
	char cmd[MAX_PATH * 4];
	snprintf(cmd, sizeof cmd, "\"%s\" --no-tty --no-gpu --sandbox --ro-root --disk \"%s\" \"%s\" /sbin/mke2fs -q -F -t ext4 /dev/vdb",
		 ydkd, full, sys);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	DWORD code = 1;
	if (CreateProcessA(ydkd, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	} else {
		fprintf(stderr, "ydk: %s を起動できません (err %lu)\n", ydkd, GetLastError());
	}
	if (code) {
		fprintf(stderr, "ydk: ext4 にできませんでした。作ったファイルを削除します\n");
		DeleteFileA(full);
		return (int)(code ? code : 1);
	}
	printf("ydk: %s (%u GB、ext4%s) を作りました。ydk.conf の節に disk = %s:/マウント先 と書くと使えます\n", full, gb,
	       vhdx ? "、容量可変の VHDX" : "", full);
	return 0;
}