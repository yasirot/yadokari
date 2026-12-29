/*
 * システムディストリ (ydk.exe と同じフォルダの system.img) を組み立てる (ydk --setup)。
 *
 * system.img の中身の大部分は Debian のパッケージなので、配布物には入れない。代わりに system フォルダ (mksystem.ps1、
 * 自前の Weston と Mesa、中で動かすスクリプト。tools/mkdist.ps1 が入れる) を入れ、使う人の PC で Docker Hub と Debian の
 * サーバーから取ってきて組み立てる。ydk --import / --install / --new-disk は、無ければ先にこれを動かす。
 * 配布物の版は system\version.txt。組み立てると mksystem.ps1 が system.version.txt に写すので、違えば古い
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../conf/conf.h"
#include "distro.h"

#define SCRIPT "system\\mksystem.ps1"

/* ydk.exe の隣の file があるか。パスは out に */
static int have(const char *file, char *out, size_t n)
{
	return beside_exe(file, out, n) == 0 && GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
}

static int first_line(const char *file, char *out, size_t n)
{
	char path[MAX_PATH];
	FILE *f = have(file, path, sizeof path) ? fopen(path, "rb") : NULL;
	if (!f)
		return 0;
	int ok = fgets(out, (int)n, f) != NULL;
	fclose(f);
	if (ok)
		out[strcspn(out, "\r\n")] = 0;
	return ok && out[0];
}

/* system.img が、この配布物の system フォルダより前のものから作られているか (ビルドのフォルダには version.txt が無い) */
static int outdated(void)
{
	char want[128], got[128];
	return first_line("system\\version.txt", want, sizeof want) &&
	       (!first_line("system.version.txt", got, sizeof got) || strcmp(want, got));
}

/* mksystem.ps1 を Windows PowerShell で動かす。終了コード */
static int build(int force)
{
	char script[MAX_PATH], ps[MAX_PATH], cmd[MAX_PATH * 3];
	if (!have(SCRIPT, script, sizeof script)) {
		fprintf(stderr, "ydk: system.img も、それを組み立てる " SCRIPT " もありません (配布物を全部展開してください。"
				"ソースからビルドしたときは tools\\build.ps1 mksystem.sh で作れます)\n");
		return 1;
	}
	UINT n = GetSystemDirectoryA(ps, sizeof ps);
	if (!n || n + 48 > sizeof ps)
		return 1;
	strcat(ps, "\\WindowsPowerShell\\v1.0\\powershell.exe");
	snprintf(cmd, sizeof cmd, "\"%s\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"%s\"%s", ps, script,
		 force ? " -Force" : "");
	fprintf(stderr, "ydk: システムディストリ (system.img) を組み立て%s。数分かかります (Docker Hub と Debian のサーバーから"
			"取ってきます)\n", force ? "直します" : "ます (最初の 1 回だけ)");
	/* PowerShell 7 から起動されると、その PSModulePath を引き継いだ Windows PowerShell が標準のコマンドを読めない */
	char *old = NULL;
	DWORD len = GetEnvironmentVariableA("PSModulePath", NULL, 0);
	if (len && (old = malloc(len)))
		GetEnvironmentVariableA("PSModulePath", old, len);
	SetEnvironmentVariableA("PSModulePath", NULL);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	DWORD code = 1;
	if (CreateProcessA(ps, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	} else {
		fprintf(stderr, "ydk: %s を起動できません (err %lu)\n", ps, GetLastError());
	}
	SetEnvironmentVariableA("PSModulePath", old);
	free(old);
	if (code)
		fprintf(stderr, "ydk: system.img を組み立てられませんでした。上の理由を直してから、ydk --setup でやり直せます\n");
	return code ? 1 : 0;
}

int sysimg_ensure(char *sys, size_t n)
{
	if (have("system.img", sys, n))
		return 0;
	if (build(0))
		return -1;
	return have("system.img", sys, n) ? 0 : -1;
}

int sysimg_setup(int force)
{
	char sys[MAX_PATH];
	int exists = have("system.img", sys, sizeof sys);
	if (exists && !force && !outdated()) {
		printf("ydk: system.img はもうあります (作り直すなら ydk --setup --force)\n");
		return 0;
	}
	int r = build(exists);
	if (!r)
		printf("ydk: 動いているディストリは、ydk -n 名前 --shutdown で止めて起動し直すと、新しい system.img を使います\n");
	return r;
}

void sysimg_hint(const char *name)
{
	char path[MAX_PATH], v[MAX_PATH];
	/* 配布物でだけ。ydk.conf に system = があれば、そちらを使う (か、使わない) ので言わない */
	if (!have(SCRIPT, path, sizeof path) || (ydkconf_get(name, "system", v, sizeof v) && v[0]))
		return;
	if (!have("system.img", path, sizeof path))
		fprintf(stderr, "ydk: system.img がまだないので、音と GUI は使えません (ydk --setup で組み立てます)\n");
	else if (outdated())
		fprintf(stderr, "ydk: system.img が前の版のものです (ydk --setup で組み立て直せます)\n");
}
