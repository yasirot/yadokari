/*
 * interop: Linux から Windows の .exe を動かす (WSL の interop に当たるもの。既定は切り、ydk.conf の interop = true で
 * 入れる。docs/security.md の「interop と hostfs」)。
 *
 * - Linux 側: ydkd は MZ で始まるファイルの execve を、#! と同じ形で中継 (IX_TOOL。src/lx/interop.c) に替える
 *   (server.c の do_execve)。中継は IX_SOCK につなぎ、.exe と作業フォルダーの Windows のパス、引数、標準入出力の
 *   通り道 (socketpair の片方を 3 つ) を渡す (形は src/interop.h)
 * - Windows のプロセスを作るのは ydkd (分けたときは broker。閉じ込めたカーネル側は作れない)。ここの ix_spawn など
 *   (「作る側」) が、プロセスと、標準入出力のパイプか疑似コンソール (ConPTY) とジョブを作り、番号で覚える。分けた
 *   ときのカーネル側は、broker に BK_INTEROP で頼んで、プロセスとパイプのハンドルを受け取る。interop を入れたかは
 *   broker が自分の読んだ ydk.conf で決める (カーネル側の言うことは信じない)
 * - LKL の側 (カーネル側): つないできたもの 1 つにスレッドを 4 つ (受け付けと終わりの待ち、標準入力、標準出力、
 *   制御) と、パイプのときは標準エラーにもう 1 つ。Windows のプロセスが終わったら、それまでに書かれた出力を全部
 *   送ってから IX_EXIT を送る (パイプに残っている分は PeekNamedPipe で読み切る。孫が持ち続けるパイプの終わりは
 *   待たない)。標準入力はそこで読むのをやめる (後の入力をシェルに残す)
 * - 環境: ydkd の環境に、中継が送る WSLENV の変数を重ねる (make_env。WSL の WSLENV と同じ形)
 * - シグナル: SIGINT と SIGQUIT は、疑似コンソールなら Ctrl-C の文字を入れ (コンソールが Ctrl-C を送る)、パイプなら
 *   ジョブごと終わらせる。SIGTERM と SIGHUP は、ジョブのプロセスの窓に WM_CLOSE を送り (保存の確かめなどを出せる)、
 *   窓が無ければジョブごと終わらせる。Store のパッケージのアプリはジョブに入れられないので、ジョブ無しで作り、
 *   シグナルはそのプロセスだけに送る。終わらせたときは中継が同じシグナルで終わる。中継が SIGKILL などで先に
 *   いなくなったときは、Windows のプロセスはそのまま (WSL と同じく、ydkd を止めても残る。ただし疑似コンソールは閉じる
 *   ので、そこにつないだコンソールのプログラムは終わる)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../interop.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define BUFSZ (64 << 10)
#define LX_EPERM 1
#define LX_E2BIG 7
#define LX_EINVAL 22
#define LX_ENOMEM 12
#define L_SIGHUP 1
#define L_SIGINT 2
#define L_SIGQUIT 3
#define L_SIGTERM 15

static int ix_on;
static int ix_path_on = 1; /* Windows の PATH を Linux の PATH に足す (ydk.conf の interop_path) */
static char *ix_winpath;   /* Windows の PATH を Linux のパスにしたもの (':' 区切り。interop_start が作る) */

void interop_set(int on)
{
	ix_on = on;
}

void interop_set_path(int on)
{
	ix_path_on = on;
}

int interop_enabled(void)
{
	return ix_on;
}

const char *interop_winpath(void)
{
	return ix_on ? ix_winpath : NULL;
}

/* --- 作る側 (ydkd か、分けたときの broker) --------------------------------------------- */
typedef void *HPCON_;
typedef HRESULT(WINAPI *create_pc_t)(COORD, HANDLE, HANDLE, DWORD, HPCON_ *);
typedef HRESULT(WINAPI *resize_pc_t)(HPCON_, COORD);
typedef void(WINAPI *close_pc_t)(HPCON_);
static create_pc_t create_pc;
static resize_pc_t resize_pc;
static close_pc_t close_pc;
#define ATTR_PSEUDOCONSOLE 0x00020016
#define ATTR_JOB_LIST 0x0002000D
#ifndef PSEUDOCONSOLE_INHERIT_CURSOR
#define PSEUDOCONSOLE_INHERIT_CURSOR 1
#endif

struct ixent {
	int used;
	HANDLE job;
	HPCON_ pc;
	/* ジョブに入れられなかったもの (パッケージのアプリ。interop_spawn): シグナルはこのプロセスだけに */
	HANDLE proc;
	DWORD pid;
};
static struct ixent *ents;
static int nents;
static SRWLOCK ents_lock = SRWLOCK_INIT;

static BOOL CALLBACK load_pc(INIT_ONCE *o, void *p, void **c)
{
	(void)o, (void)p, (void)c;
	HMODULE k = GetModuleHandleA("kernel32.dll");
	create_pc = (create_pc_t)(void *)GetProcAddress(k, "CreatePseudoConsole");
	resize_pc = (resize_pc_t)(void *)GetProcAddress(k, "ResizePseudoConsole");
	close_pc = (close_pc_t)(void *)GetProcAddress(k, "ClosePseudoConsole");
	return TRUE;
}

/* 番号を取る (1 から)。足りなければ広げる */
static int ent_new(HANDLE job, HPCON_ pc, HANDLE proc, DWORD pid)
{
	AcquireSRWLockExclusive(&ents_lock);
	int i = 0;
	while (i < nents && ents[i].used)
		i++;
	if (i == nents) {
		int n = nents ? nents * 2 : 16;
		struct ixent *e = realloc(ents, n * sizeof *e);
		if (!e) {
			ReleaseSRWLockExclusive(&ents_lock);
			return 0;
		}
		memset(e + nents, 0, (n - nents) * sizeof *e);
		ents = e, nents = n;
	}
	ents[i].used = 1, ents[i].job = job, ents[i].pc = pc, ents[i].proc = proc, ents[i].pid = pid;
	ReleaseSRWLockExclusive(&ents_lock);
	return i + 1;
}

/* パイプの組。親の側 (overlapped) と子の側 (継承できる、同期)。child_reads は子が読む (標準入力) */
static int make_pipe(HANDLE *parent, HANDLE *child, int child_reads)
{
	static volatile LONG seq;
	wchar_t name[96];
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	swprintf(name, sizeof name / sizeof name[0], L"\\\\.\\pipe\\ydk-interop-%lu-%ld-%llx", GetCurrentProcessId(),
		 InterlockedIncrement(&seq), (unsigned long long)t.QuadPart);
	*parent = CreateNamedPipeW(name,
				   (child_reads ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED |
					   FILE_FLAG_FIRST_PIPE_INSTANCE,
				   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, BUFSZ, BUFSZ, 0,
				   pipe_user_sa());
	if (*parent == INVALID_HANDLE_VALUE)
		return -1;
	SECURITY_ATTRIBUTES inh = {sizeof inh, NULL, TRUE};
	/* CreatePipe と同じアクセス (子が SetNamedPipeHandleState などを呼べるように) */
	*child = CreateFileW(name, child_reads ? GENERIC_READ | FILE_WRITE_ATTRIBUTES : GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0,
			     &inh, OPEN_EXISTING, 0, NULL);
	if (*child == INVALID_HANDLE_VALUE) {
		CloseHandle(*parent);
		return -1;
	}
	return 0;
}

/* コマンド行に引数を 1 つ足す。空白、タブ、" を含むか空なら囲む (CommandLineToArgvW と C の実行時ライブラリが同じ値に
 * 戻せる形。Python の list2cmdline と同じ) */
static int put_arg(char **buf, size_t *cap, size_t *len, const char *a)
{
	size_t need = *len + strlen(a) * 2 + 4;
	if (need > *cap) {
		size_t n = need * 2;
		char *b = realloc(*buf, n);
		if (!b)
			return -1;
		*buf = b, *cap = n;
	}
	char *o = *buf + *len;
	if (*len)
		*o++ = ' ';
	int q = !*a || strpbrk(a, " \t\n\v\"");
	if (!q) {
		size_t n = strlen(a);
		memcpy(o, a, n);
		o += n;
	} else {
		*o++ = '"';
		for (const char *p = a;; p++) {
			size_t bs = 0;
			while (*p == '\\')
				p++, bs++;
			if (!*p) {
				for (size_t i = 0; i < bs * 2; i++)
					*o++ = '\\';
				break;
			}
			for (size_t i = 0; i < (*p == '"' ? bs * 2 + 1 : bs); i++)
				*o++ = '\\';
			*o++ = *p;
		}
		*o++ = '"';
	}
	*o = 0;
	*len = (size_t)(o - *buf);
	return 0;
}

static wchar_t *wide(const char *s)
{
	int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	wchar_t *w = n > 0 ? malloc(n * sizeof *w) : NULL;
	if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
		free(w);
		w = NULL;
	}
	return w;
}

/* CreateProcessW に渡す属性: ジョブ (job が NULL なら入れない) と、疑似コンソールか、継承させるハンドル (標準入出力の
 * 3 つ) */
static LPPROC_THREAD_ATTRIBUTE_LIST make_attrs(HANDLE *job, HPCON_ pc, HANDLE list[3])
{
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 2, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = asz ? HeapAlloc(GetProcessHeap(), 0, asz) : NULL;
	if (!al || !InitializeProcThreadAttributeList(al, 2, 0, &asz)) {
		HeapFree(GetProcessHeap(), 0, al);
		return NULL;
	}
	if ((job && !UpdateProcThreadAttribute(al, 0, ATTR_JOB_LIST, job, sizeof *job, NULL, NULL)) ||
	    (pc ? !UpdateProcThreadAttribute(al, 0, ATTR_PSEUDOCONSOLE, pc, sizeof pc, NULL, NULL)
		: !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, 3 * sizeof list[0], NULL, NULL))) {
		DWORD e = GetLastError();
		DeleteProcThreadAttributeList(al);
		HeapFree(GetProcessHeap(), 0, al);
		SetLastError(e);
		return NULL;
	}
	return al;
}

static void free_attrs(LPPROC_THREAD_ATTRIBUTE_LIST al)
{
	if (al) {
		DeleteProcThreadAttributeList(al);
		HeapFree(GetProcessHeap(), 0, al);
	}
}

/*
 * Windows のプログラムの環境: ydkd の環境に、中継が送った "名前=値" (WSLENV に挙がったもの。p から end まで) を
 * 重ねる。同じ名前 (大文字小文字を区別しない) は置き換え、無いものは後ろに足す。UTF-8 でない値と、名前が空か
 * '=' で始まるものは捨てる。足すものが無ければ NULL (ydkd の環境をそのまま受け継ぐ)。失敗も NULL で、*err に入れる
 */
static wchar_t *make_env(const char *p, const char *end, int *err)
{
	unsigned nadd = 0;
	for (const char *q = p; q < end; q += strlen(q) + 1)
		nadd++;
	if (!nadd)
		return NULL;
	wchar_t **add = calloc(nadd, sizeof *add);
	wchar_t *cur = GetEnvironmentStringsW(), *blk = NULL;
	if (!add || !cur) {
		*err = -LX_ENOMEM;
		goto out;
	}
	unsigned na = 0;
	for (const char *q = p; q < end; q += strlen(q) + 1) {
		const char *eq = strchr(q, '=');
		if (!eq || eq == q)
			continue;
		wchar_t *w = wide(q);
		if (w)
			add[na++] = w;
	}
	/* 大きさ: 今の環境 + 足すもの + 終わりの NUL */
	size_t total = 1;
	for (const wchar_t *e = cur; *e; e += wcslen(e) + 1)
		total += wcslen(e) + 1;
	for (unsigned i = 0; i < na; i++)
		total += wcslen(add[i]) + 1;
	wchar_t *o = blk = malloc(total * sizeof *blk);
	if (!blk) {
		*err = -LX_ENOMEM;
		goto out;
	}
	for (const wchar_t *e = cur; *e; e += wcslen(e) + 1) {
		/* "=C:=C:\..." のようにドライブの作業フォルダーを持つものは '=' で始まる。名前は 2 つ目の '=' まで */
		const wchar_t *eq = wcschr(e + 1, L'=');
		size_t nl = eq ? (size_t)(eq - e) : wcslen(e);
		int replaced = 0;
		for (unsigned i = 0; i < na && !replaced; i++)
			replaced = !_wcsnicmp(add[i], e, nl) && add[i][nl] == L'='; /* 一致したら add[i][nl] まである */
		if (replaced)
			continue;
		size_t l = wcslen(e) + 1;
		memcpy(o, e, l * sizeof *o);
		o += l;
	}
	for (unsigned i = 0; i < na; i++) {
		/* 同じ名前が後ろにもあれば、後のものが勝つ */
		size_t nl = wcschr(add[i], L'=') - add[i];
		int later = 0;
		for (unsigned j = i + 1; j < na && !later; j++)
			later = !_wcsnicmp(add[i], add[j], nl) && add[j][nl] == L'=';
		if (later)
			continue;
		size_t l = wcslen(add[i]) + 1;
		memcpy(o, add[i], l * sizeof *o);
		o += l;
	}
	*o = 0;
out:
	if (add)
		for (unsigned i = 0; i < nadd; i++)
			free(add[i]);
	free(add);
	if (cur)
		FreeEnvironmentStringsW(cur);
	return blk;
}

/* X:\ で始まる (lxpath.c が作る形) */
static int drive_path(const char *p)
{
	return ((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':' && p[2] == '\\';
}

/*
 * Windows のプロセスを作る。data は ix_req の後ろの文字列 (信用しない。分けたときはカーネル側から来る)。成功なら番号
 * (1 から) を返し、h[0] にプロセス、h[1] に標準入力 (書く側)、h[2] に標準出力、h[3] に標準エラー (読む側。疑似
 * コンソールなら h[3] は NULL で、h[2] がコンソールの出力) を入れる。失敗なら 0 を返し、*err に Windows のエラー (正)
 * か Linux のエラー (負) を入れる
 */
long long interop_spawn(unsigned flags, unsigned cols, unsigned rows, unsigned argc, const char *data, unsigned dlen,
			HANDLE h[4], unsigned *pid, int *err)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	InitOnceExecuteOnce(&once, load_pc, NULL, NULL);
	memset(h, 0, 4 * sizeof h[0]);
	*pid = 0;
	*err = -LX_EINVAL;
	int pty = !!(flags & IX_F_PTY);
	if (pty && (!create_pc || !cols || !rows || cols > 32767 || rows > 32767)) {
		if (!create_pc)
			*err = 120; /* ERROR_CALL_NOT_IMPLEMENTED */
		return 0;
	}
	/* 文字列: .exe、作業フォルダー、argc 個の引数。どれも data の中で終わること */
	const char *s[3];
	const char *p = data, *end = data + dlen;
	if (argc > 65536)
		return 0;
	for (int i = 0; i < 2; i++) {
		const char *z = memchr(p, 0, end - p);
		if (!z)
			return 0;
		s[i] = p;
		p = z + 1;
	}
	const char *args = p;
	for (unsigned i = 0; i < argc; i++) {
		const char *z = memchr(p, 0, end - p);
		if (!z)
			return 0;
		p = z + 1;
	}
	/* 残りは足す環境変数。どれも NUL で終わること */
	const char *envs = p;
	if (p < end && end[-1])
		return 0;
	if (!drive_path(s[0]) || (s[1][0] && !drive_path(s[1])))
		return 0;
	/* コマンド行: argv[0] は .exe の Windows のパス */
	char *cl = NULL;
	size_t cap = 0, len = 0;
	if (put_arg(&cl, &cap, &len, s[0]) < 0) {
		*err = -LX_ENOMEM;
		return 0;
	}
	p = args;
	for (unsigned i = 0; i < argc; i++, p += strlen(p) + 1)
		if (put_arg(&cl, &cap, &len, p) < 0) {
			free(cl);
			*err = -LX_ENOMEM;
			return 0;
		}
	wchar_t *wexe = wide(s[0]), *wcl = wide(cl), *wcwd = s[1][0] ? wide(s[1]) : NULL;
	free(cl);
	int env_err = 0;
	wchar_t *wenv = make_env(envs, end, &env_err);
	long long id = 0;
	HANDLE job = NULL, cin = NULL, cout = NULL, cerr = NULL, alone = NULL;
	HPCON_ pc = NULL;
	LPPROC_THREAD_ATTRIBUTE_LIST al = NULL;
	if (!wexe || !wcl) {
		*err = 1113; /* ERROR_NO_UNICODE_TRANSLATION */
		goto out;
	}
	if (env_err) {
		*err = env_err;
		goto out;
	}
	if (wcslen(wcl) >= 32767) {
		*err = -LX_E2BIG;
		goto out;
	}
	if (make_pipe(&h[1], &cin, 1) < 0 || make_pipe(&h[2], &cout, 0) < 0 || (!pty && make_pipe(&h[3], &cerr, 0) < 0)) {
		*err = (int)GetLastError();
		goto out;
	}
	if (pty) {
		COORD sz = {(SHORT)cols, (SHORT)rows};
		HRESULT hr = create_pc(sz, cin, cout, flags & IX_F_CURSOR ? PSEUDOCONSOLE_INHERIT_CURSOR : 0, &pc);
		/* 疑似コンソールは自分で複製して持つ */
		CloseHandle(cin), CloseHandle(cout);
		cin = cout = NULL;
		if (FAILED(hr)) {
			pc = NULL;
			*err = (int)(hr & 0xffff);
			goto out;
		}
	}
	/* ジョブ: シグナルで Windows のプロセスを孫ごと終わらせる。閉じても終わらせない (ydkd が終わっても残す)。
	 * 自分でジョブから抜けるプログラム (CREATE_BREAKAWAY_FROM_JOB) は抜けさせる */
	job = CreateJobObjectW(NULL, NULL);
	if (!job) {
		*err = (int)GetLastError();
		goto out;
	}
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
	HANDLE list[3] = {cin, cout, cerr};
	STARTUPINFOEXW si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	/* 疑似コンソールのときも標準入出力を指定する (NULL)。指定しないと、ydkd の標準出力 (ログのファイル) を受け継ぐ
	 * ことがある。NULL なら疑似コンソールのものになる */
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = cin;
	si.StartupInfo.hStdOutput = cout;
	si.StartupInfo.hStdError = cerr;
	DWORD cf = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | (pty ? 0 : CREATE_NO_WINDOW);
	/* 作業フォルダー: Windows から見えなければ (空)、ユーザーのフォルダー */
	wchar_t home[MAX_PATH];
	DWORD hl = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
	const wchar_t *fallback = hl && hl < MAX_PATH ? home : NULL;
	PROCESS_INFORMATION pi;
	BOOL ok = FALSE;
	/* 1 回目はジョブに入れて作る。パッケージのアプリ (アプリ実行エイリアスの先。Store の pwsh.exe など) はほかの
	 * ジョブに入れられず (ジョブの指定があると ERROR_ACCESS_DENIED。後から AssignProcessToJobObject しても同じ)、
	 * 2 回目はジョブ無しで作る。そのときシグナルはそのプロセスだけに届く (孫は残る) */
	for (int use_job = 1; use_job >= 0 && !ok; use_job--) {
		if (!(al = make_attrs(use_job ? &job : NULL, pc, list))) {
			*err = (int)GetLastError();
			goto out;
		}
		si.lpAttributeList = al;
		ok = CreateProcessW(wexe, wcl, NULL, NULL, !pty, cf, wenv, wcwd ? wcwd : fallback, &si.StartupInfo, &pi);
		if (!ok && wcwd && GetLastError() == ERROR_DIRECTORY)
			ok = CreateProcessW(wexe, wcl, NULL, NULL, !pty, cf, wenv, fallback, &si.StartupInfo, &pi);
		DWORD e = ok ? 0 : GetLastError();
		free_attrs(al);
		al = NULL;
		if (!ok && (!use_job || e != ERROR_ACCESS_DENIED)) {
			*err = (int)e;
			goto out;
		}
		if (ok && !use_job) {
			/* ジョブ無し: シグナルのためにプロセスを覚える */
			if (!DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &alone, 0, FALSE,
					     DUPLICATE_SAME_ACCESS))
				alone = NULL;
			if (lkr_verbose)
				lkr_log("interop: ジョブに入れられないので、ジョブ無しで動かします (パッケージのアプリ。pid %lu)",
					pi.dwProcessId);
		}
	}
	CloseHandle(pi.hThread);
	h[0] = pi.hProcess;
	*pid = pi.dwProcessId;
	id = ent_new(job, pc, alone, alone ? pi.dwProcessId : 0);
	if (!id) {
		if (alone)
			TerminateProcess(alone, 1);
		else
			TerminateJobObject(job, 1);
		*err = -LX_ENOMEM;
		goto out;
	}
	job = NULL, pc = NULL, alone = NULL;
	*err = 0;
out:
	free_attrs(al);
	if (cin)
		CloseHandle(cin);
	if (cout)
		CloseHandle(cout);
	if (cerr)
		CloseHandle(cerr);
	if (pc)
		close_pc(pc);
	if (job)
		CloseHandle(job);
	if (alone)
		CloseHandle(alone);
	if (!id)
		for (int i = 0; i < 4; i++)
			if (h[i] && h[i] != INVALID_HANDLE_VALUE)
				CloseHandle(h[i]), h[i] = NULL;
	free(wexe), free(wcl), free(wcwd), free(wenv);
	return id;
}

/* 番号の中身を取る (無ければ NULL)。ロックを持ったまま返す (呼んだ側が外す) */
static struct ixent *ent_get(long long id)
{
	AcquireSRWLockShared(&ents_lock);
	if (id >= 1 && id <= nents && ents[id - 1].used)
		return &ents[id - 1];
	ReleaseSRWLockShared(&ents_lock);
	return NULL;
}

void interop_resize(long long id, unsigned cols, unsigned rows)
{
	struct ixent *e = ent_get(id);
	if (!e)
		return;
	if (e->pc && resize_pc && cols && rows && cols <= 32767 && rows <= 32767) {
		COORD sz = {(SHORT)cols, (SHORT)rows};
		resize_pc(e->pc, sz);
	}
	ReleaseSRWLockShared(&ents_lock);
}

struct close_ctx {
	DWORD *pids;
	DWORD n;
	int posted;
};

static BOOL CALLBACK close_one(HWND w, LPARAM lp)
{
	struct close_ctx *c = (struct close_ctx *)lp;
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	for (DWORD i = 0; i < c->n; i++)
		if (c->pids[i] == pid) {
			if (IsWindowVisible(w) && !GetWindow(w, GW_OWNER) && PostMessageW(w, WM_CLOSE, 0, 0))
				c->posted++;
			break;
		}
	return TRUE;
}

/* ジョブのプロセス (ジョブ無しで作ったものは pid のプロセス) の見える窓に WM_CLOSE を送る。送った数 */
static int close_windows(HANDLE job, DWORD pid)
{
	if (pid) {
		struct close_ctx c = {&pid, 1, 0};
		EnumWindows(close_one, (LPARAM)&c);
		return c.posted;
	}
	DWORD cap = 64;
	JOBOBJECT_BASIC_PROCESS_ID_LIST *l = NULL;
	for (;;) {
		DWORD sz = sizeof *l + cap * sizeof(ULONG_PTR);
		free(l);
		l = malloc(sz);
		if (!l)
			return 0;
		if (QueryInformationJobObject(job, JobObjectBasicProcessIdList, l, sz, NULL))
			break;
		if (GetLastError() != ERROR_MORE_DATA) {
			free(l);
			return 0;
		}
		cap *= 2;
	}
	struct close_ctx c = {malloc(l->NumberOfProcessIdsInList * sizeof(DWORD) + 1), 0, 0};
	if (c.pids) {
		for (DWORD i = 0; i < l->NumberOfProcessIdsInList; i++)
			c.pids[c.n++] = (DWORD)l->ProcessIdList[i];
		if (c.n)
			EnumWindows(close_one, (LPARAM)&c);
	}
	free(c.pids);
	free(l);
	return c.posted;
}

/* シグナル (疑似コンソールの SIGINT と SIGQUIT は呼ぶ側が Ctrl-C を入れる)。ジョブ (ジョブ無しで作ったものはその\n * プロセス) を終わらせたら 1 */
int interop_signal(long long id, int sig)
{
	struct ixent *e = ent_get(id);
	if (!e)
		return 0;
	HANDLE job = e->job;
	int killed = 0;
	if ((sig == L_SIGTERM || sig == L_SIGHUP) && close_windows(job, e->pid) > 0) {
		/* 閉じるかどうかはプログラムに任せる */
	} else if (sig == L_SIGINT || sig == L_SIGQUIT || sig == L_SIGTERM || sig == L_SIGHUP) {
		killed = (e->proc ? TerminateProcess(e->proc, (UINT)STATUS_CONTROL_C_EXIT)
				  : TerminateJobObject(job, (UINT)STATUS_CONTROL_C_EXIT)) != 0;
	}
	ReleaseSRWLockShared(&ents_lock);
	return killed;
}

static void CALLBACK close_pc_cb(PTP_CALLBACK_INSTANCE inst, void *pc)
{
	(void)inst;
	close_pc(pc);
}

/* 使い終えた (疑似コンソールを閉じる。ジョブは閉じるだけで、中のプロセスは終わらせない) */
void interop_release(long long id)
{
	AcquireSRWLockExclusive(&ents_lock);
	struct ixent e = {0};
	if (id >= 1 && id <= nents && ents[id - 1].used) {
		e = ents[id - 1];
		memset(&ents[id - 1], 0, sizeof ents[0]);
	}
	ReleaseSRWLockExclusive(&ents_lock);
	/* ClosePseudoConsole は、出力が読まれるまでや、疑似コンソールが終わるまで待つことがある (分けたときは、出力を
	 * 読むのはカーネル側)。呼んだ側 (broker の受け付けのスレッドなど) を止めないよう、スレッドプールで閉じる */
	if (e.pc && !TrySubmitThreadpoolCallback(close_pc_cb, e.pc, NULL))
		close_pc(e.pc);
	if (e.job)
		CloseHandle(e.job);
	if (e.proc)
		CloseHandle(e.proc);
}

/* 分けたときの broker: カーネル側の頼み (BK_INTEROP*)。interop を入れたかは broker が決める */
void interop_on_broker(struct bk_slot *c)
{
	unsigned len = c->len;
	c->len = 0;
	if (!ix_on) {
		c->r = -LX_EPERM;
		return;
	}
	switch (c->op) {
	case BK_INTEROP: {
		HANDLE h[4];
		unsigned pid = 0;
		int err = 0;
		long long id = interop_spawn((unsigned)c->a[0], (unsigned)c->a[1], (unsigned)c->a[2], (unsigned)c->a[3],
					     (const char *)c->data, len, h, &pid, &err);
		if (id) {
			/* カーネル側は、プロセスは終わりを待って終了コードを読むだけ、パイプは読み書きだけ */
			c->h[0] = bk_give(h[0], SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION);
			for (int i = 1; i < 4; i++)
				c->h[i] = h[i] ? bk_give(h[i], 0) : 0;
			if (!c->h[0] || !c->h[1] || !c->h[2]) {
				interop_signal(id, L_SIGINT);
				interop_release(id);
				id = 0, err = -LX_ENOMEM;
			}
		}
		memcpy(c->data, &err, 4);
		memcpy(c->data + 4, &pid, 4);
		c->len = 8;
		c->r = id;
		break;
	}
	case BK_INTEROP_RESIZE:
		interop_resize(c->a[0], (unsigned)c->a[1], (unsigned)c->a[2]);
		c->r = 0;
		break;
	case BK_INTEROP_SIGNAL:
		c->r = interop_signal(c->a[0], (int)c->a[1]);
		break;
	case BK_INTEROP_RELEASE:
		interop_release(c->a[0]);
		c->r = 0;
		break;
	default:
		c->r = -LX_EINVAL;
	}
}

/* カーネル側からは、分けたときは broker に頼み、ほかは自分で */
static long long do_spawn(const struct ix_req *rq, const char *data, unsigned dlen, HANDLE h[4], unsigned *pid, int *err)
{
	if (!split_is_kernel())
		return interop_spawn(rq->flags, rq->cols, rq->rows, rq->argc, data, dlen, h, pid, err);
	long long a[4] = {rq->flags, rq->cols, rq->rows, rq->argc}, hv[4] = {0};
	char out[8] = {0};
	unsigned ol = 0;
	long long id = bk_call(BK_INTEROP, a, 4, data, dlen, out, sizeof out, &ol, hv);
	memcpy(err, out, 4);
	memcpy(pid, out + 4, 4);
	if (id <= 0) {
		if (id < 0)
			*err = (int)id;
		return 0;
	}
	for (int i = 0; i < 4; i++)
		h[i] = (HANDLE)(uintptr_t)hv[i];
	return id;
}

static void do_resize(long long id, unsigned cols, unsigned rows)
{
	if (!split_is_kernel()) {
		interop_resize(id, cols, rows);
		return;
	}
	long long a[3] = {id, cols, rows};
	bk_call(BK_INTEROP_RESIZE, a, 3, NULL, 0, NULL, 0, NULL, NULL);
}

static int do_signal(long long id, int sig)
{
	if (!split_is_kernel())
		return interop_signal(id, sig);
	long long a[2] = {id, sig};
	return bk_call(BK_INTEROP_SIGNAL, a, 2, NULL, 0, NULL, 0, NULL, NULL) > 0;
}

static void do_release(long long id)
{
	if (!split_is_kernel()) {
		interop_release(id);
		return;
	}
	long long a[1] = {id};
	bk_call(BK_INTEROP_RELEASE, a, 1, NULL, 0, NULL, 0, NULL, NULL);
}

/* --- LKL の側 (カーネル側) ------------------------------------------------------------- */
struct sess {
	long long ctrl, fin, fout, ferr; /* LKL の fd (ydkd のホストのタスクの表) */
	HANDLE proc, hin, hout, herr;    /* Windows の側 (親の側。overlapped) */
	long long id;
	int pty;
	HANDLE exited;                   /* Windows のプロセスが終わった (手動リセット) */
	HANDLE gone;                     /* 中継がいなくなった (制御の接続が切れた) */
	HANDLE out_done, err_done;       /* 出力を送り終えた */
	CRITICAL_SECTION in_lock;        /* hin を閉じるのと、Ctrl-C を入れるのを分ける */
	volatile LONG out_reads;         /* 標準出力を読めた回数 (疑似コンソールが閉じるのを待つ間、進んでいるか) */
	volatile LONG killsig;           /* ジョブを終わらせたシグナル */
};

/* MSG_NOSIGNAL で送る (中継がいなくなっても host0 に SIGPIPE を残さない)。全部送れたら 0 */
static int lsend(long long fd, const void *b, size_t n)
{
	const char *p = b;
	while (n) {
		long long a[6] = {fd, (long long)(uintptr_t)p, (long long)n, 0x4000 /* MSG_NOSIGNAL */, 0, 0};
		long long w = lkl_syscall(__lkl__NR_sendto, a);
		if (boot_interrupted(w)) {
			boot_host0_drain();
			continue;
		}
		if (w <= 0)
			return -1;
		p += w, n -= (size_t)w;
	}
	return 0;
}

/* overlapped の書き込みを終わりまで。stop が鳴ったらやめる。全部書けたら 0 */
static int win_write(HANDLE h, const char *b, DWORD n, HANDLE stop)
{
	OVERLAPPED ov;
	HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
	int r = -1;
	while (n) {
		memset(&ov, 0, sizeof ov);
		ov.hEvent = ev;
		DWORD done = 0;
		if (!WriteFile(h, b, n, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
			goto out;
		HANDLE w[2] = {ev, stop};
		if (WaitForMultipleObjects(stop ? 2 : 1, w, FALSE, INFINITE) != WAIT_OBJECT_0) {
			CancelIoEx(h, &ov);
			GetOverlappedResult(h, &ov, &done, TRUE);
			goto out;
		}
		if (!GetOverlappedResult(h, &ov, &done, FALSE))
			goto out;
		b += done, n -= done;
	}
	r = 0;
out:
	CloseHandle(ev);
	return r;
}

/* 中継の標準入力 → Windows */
static DWORD WINAPI in_thread(void *arg)
{
	struct sess *s = arg;
	char *buf = malloc(BUFSZ);
	for (;;) {
		long long n = buf ? L(__lkl__NR_read, s->fin, buf, BUFSZ, 0) : -1;
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0 || WaitForSingleObject(s->exited, 0) == WAIT_OBJECT_0 ||
		    win_write(s->hin, buf, (DWORD)n, s->exited) < 0)
			break;
	}
	free(buf);
	/* パイプなら閉じて、Windows のプロセスに標準入力の終わりを知らせる。疑似コンソールの入力は終わりまで持つ */
	if (!s->pty) {
		EnterCriticalSection(&s->in_lock);
		HANDLE h = s->hin;
		s->hin = NULL;
		LeaveCriticalSection(&s->in_lock);
		if (h)
			CloseHandle(h);
	}
	boot_thread_done();
	return 0;
}

/* Windows の標準出力 (k = 0) か標準エラー (1) → 中継 */
static DWORD out_thread(void *arg, int k)
{
	struct sess *s = arg;
	HANDLE h = k ? s->herr : s->hout;
	long long fd = k ? s->ferr : s->fout;
	char *buf = malloc(BUFSZ);
	HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
	OVERLAPPED ov;
	DWORD n = 0;
	int pending = 0, dead = 0;
	while (buf && ev) {
		if (!pending) {
			memset(&ov, 0, sizeof ov);
			ov.hEvent = ev;
			if (!ReadFile(h, buf, BUFSZ, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
				break; /* 書く側がみな閉じた */
			pending = 1;
		}
		/* 疑似コンソールは閉じるまで (終わりまで) 読む (中継がいなくなっても捨てながら読む。読まないと
		 * ClosePseudoConsole が終わらないことがある)。パイプは、プロセスが終わったら残りを読み切って終える */
		HANDLE w[2] = {ev, s->exited};
		DWORD r = WaitForMultipleObjects(s->pty ? 1 : 2, w, FALSE, INFINITE);
		if (r == WAIT_OBJECT_0) {
			pending = 0;
			if (!GetOverlappedResult(h, &ov, &n, FALSE))
				break;
			InterlockedIncrement(&s->out_reads);
			if (n && !dead && lsend(fd, buf, n) < 0) {
				if (!s->pty)
					break;
				dead = 1;
			}
			continue;
		}
		/* 終わった: 待っている読みを取り消し (届いていた分は受け取る)、パイプに残っている分を読む */
		CancelIoEx(h, &ov);
		if (GetOverlappedResult(h, &ov, &n, TRUE) && n && lsend(fd, buf, n) < 0)
			break;
		for (;;) {
			DWORD avail = 0;
			if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL) || !avail)
				break;
			memset(&ov, 0, sizeof ov);
			ov.hEvent = ev;
			if ((!ReadFile(h, buf, BUFSZ, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) ||
			    !GetOverlappedResult(h, &ov, &n, TRUE) || (n && lsend(fd, buf, n) < 0))
				break;
		}
		break;
	}
	if (ev)
		CloseHandle(ev);
	free(buf);
	SetEvent(k ? s->err_done : s->out_done);
	boot_thread_done();
	return 0;
}

static DWORD WINAPI stdout_thread(void *arg)
{
	return out_thread(arg, 0);
}

static DWORD WINAPI stderr_thread(void *arg)
{
	return out_thread(arg, 1);
}

/* 制御: 中継からの IX_RESIZE と IX_SIGNAL */
static DWORD WINAPI ctrl_thread(void *arg)
{
	struct sess *s = arg;
	struct ix_msg m;
	size_t got = 0;
	for (;;) {
		long long n = L(__lkl__NR_read, s->ctrl, (char *)&m + got, sizeof m - got, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		got += (size_t)n;
		if (got < sizeof m)
			continue;
		got = 0;
		if (m.type == IX_RESIZE) {
			do_resize(s->id, m.a, m.b);
		} else if (m.type == IX_SIGNAL) {
			if (s->pty && (m.a == L_SIGINT || m.a == L_SIGQUIT)) {
				/* コンソールに Ctrl-C を入れる (コンソールが前面のプログラムに Ctrl-C を送る) */
				EnterCriticalSection(&s->in_lock);
				if (s->hin)
					win_write(s->hin, "\x03", 1, s->exited);
				LeaveCriticalSection(&s->in_lock);
			} else if (do_signal(s->id, (int)m.a)) {
				InterlockedCompareExchange(&s->killsig, (LONG)m.a, 0);
			}
		}
	}
	SetEvent(s->gone);
	boot_thread_done();
	return 0;
}

static long long recv_req(long long fd, char *buf, size_t cap, long long fds[3])
{
	/* LKL の struct user_msghdr と cmsghdr (64 ビットの long) */
	struct {
		unsigned long long name;
		int namelen, pad;
		unsigned long long iov, iovlen, control, controllen;
		unsigned flags, pad2;
	} m;
	struct {
		unsigned long long base, len;
	} iov = {(unsigned long long)(uintptr_t)buf, cap};
	union {
		struct {
			unsigned long long len;
			int level, type;
			int fds[3];
		} h;
		char space[64];
	} cm;
	memset(&m, 0, sizeof m);
	memset(&cm, 0, sizeof cm);
	m.iov = (unsigned long long)(uintptr_t)&iov, m.iovlen = 1;
	m.control = (unsigned long long)(uintptr_t)&cm, m.controllen = sizeof cm.space;
	long long n;
	do
		n = L(__lkl__NR_recvmsg, fd, &m, 0x40000000 /* MSG_CMSG_CLOEXEC */, 0);
	while (boot_interrupted(n) && (boot_host0_drain(), 1));
	if (n > 0 && m.controllen >= 16 + 3 * sizeof(int) && cm.h.level == 1 /* SOL_SOCKET */ && cm.h.type == 1 /* SCM_RIGHTS */ &&
	    cm.h.len == 16 + 3 * sizeof(int)) {
		for (int i = 0; i < 3; i++)
			fds[i] = boot_hi_fd(cm.h.fds[i]);
	} else if (n > 0 && m.controllen >= 16 && cm.h.level == 1 && cm.h.type == 1) {
		/* 数が違う: 受け取ったものは閉じる */
		for (unsigned i = 0; i < (cm.h.len - 16) / sizeof(int) && i < 3; i++)
			L(__lkl__NR_close, cm.h.fds[i], 0, 0, 0);
	}
	return n;
}

/* 疑似コンソールを閉じ、標準出力のスレッドが読み終えるのを待つ。疑似コンソールが固まって 5 秒出力が無ければ (前は、
 * 端末がカーソルの位置の問い合わせに答えず固まった)、待っている読みを取り消して先へ進む */
static void pty_close(struct sess *s, unsigned pid)
{
	do_release(s->id);
	s->id = 0;
	for (;;) {
		LONG before = s->out_reads;
		if (WaitForSingleObject(s->out_done, 5000) != WAIT_TIMEOUT)
			return;
		if (s->out_reads == before)
			break;
	}
	lkr_log("interop: pid %u の疑似コンソールが閉じません。出力を待つのをやめます", pid);
	/* 読みと読みの間に取り消すと効かないので、終わるまで */
	do
		CancelIoEx(s->hout, NULL);
	while (WaitForSingleObject(s->out_done, 100) == WAIT_TIMEOUT);
}

static DWORD WINAPI sess_thread(void *arg)
{
	struct sess *s = arg;
	char *buf = malloc(IX_REQ_MAX);
	long long fds[3] = {-1, -1, -1};
	struct ix_reply rep = {-LX_EINVAL, 0};
	struct ix_req rq;
	HANDLE th[4] = {0};
	int nth = 0;
	long long n = buf ? recv_req(s->ctrl, buf, IX_REQ_MAX, fds) : -1;
	size_t got = n > 0 ? (size_t)n : 0;
	if (got >= sizeof rq) {
		memcpy(&rq, buf, sizeof rq);
		if (rq.magic != IX_MAGIC || rq.len < sizeof rq || rq.len > IX_REQ_MAX)
			got = 0;
		while (got && got < rq.len) {
			n = L(__lkl__NR_read, s->ctrl, buf + got, rq.len - got, 0);
			if (boot_interrupted(n)) {
				boot_host0_drain();
				continue;
			}
			if (n <= 0)
				got = 0;
			else
				got += (size_t)n;
		}
	}
	if (got < sizeof rq || got != rq.len || fds[0] < 0 || fds[1] < 0 || fds[2] < 0)
		goto done;
	s->fin = fds[0], s->fout = fds[1], s->ferr = fds[2];
	fds[0] = fds[1] = fds[2] = -1;
	HANDLE h[4];
	int err = 0;
	s->id = do_spawn(&rq, buf + sizeof rq, rq.len - sizeof rq, h, &rep.pid, &err);
	rep.err = s->id ? 0 : err ? err : -LX_EINVAL;
	if (!s->id)
		lkr_log(err < 0 && err > -4096 ? "interop: %s を動かせません (エラー %d)" : "interop: %s を動かせません (Windows のエラー %#x)",
			buf + sizeof rq, err < 0 && err > -4096 ? -err : err);
	else if (lkr_verbose)
		lkr_log("interop: %s を動かしました (pid %u)", buf + sizeof rq, rep.pid);
	if (s->id)
		s->proc = h[0], s->hin = h[1], s->hout = h[2], s->herr = h[3];
	s->pty = s->id && !h[3];
	if (lsend(s->ctrl, &rep, sizeof rep) < 0 || !s->id)
		goto done;
	/* 疑似コンソールでは標準エラーを使わない (中継には終わりとして見える) */
	if (s->pty) {
		L(__lkl__NR_close, s->ferr, 0, 0, 0);
		s->ferr = -1;
		SetEvent(s->err_done);
	}
	LPTHREAD_START_ROUTINE fn[4] = {in_thread, stdout_thread, ctrl_thread, s->pty ? NULL : stderr_thread};
	for (int i = 0; i < 4; i++)
		if (fn[i]) {
			th[nth] = CreateThread(NULL, 0, fn[i], s, 0, NULL);
			if (th[nth])
				nth++;
			else if (i == 1 || i == 3)
				SetEvent(i == 1 ? s->out_done : s->err_done);
		}
	HANDLE w[2] = {s->proc, s->gone};
	if (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0) {
		SetEvent(s->exited);
		/* 疑似コンソールは閉じると出力が終わる (最後の描画も届く) */
		if (s->pty)
			pty_close(s, rep.pid);
		HANDLE d[2] = {s->out_done, s->err_done};
		WaitForMultipleObjects(2, d, TRUE, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(s->proc, &code);
		struct ix_msg m = {IX_EXIT, code, (unsigned)s->killsig};
		lsend(s->ctrl, &m, sizeof m);
		if (lkr_verbose)
			lkr_log("interop: pid %u が終わりました (0x%lx)", rep.pid, (unsigned long)code);
	} else {
		/* 中継がいなくなった: Windows のプロセスは残し、中継をやめる */
		SetEvent(s->exited);
		if (lkr_verbose)
			lkr_log("interop: pid %u の中継がいなくなりました", rep.pid);
	}
	/* 疑似コンソールを閉じる (中継がいなくなったときも。標準出力のスレッドは終わりまで読む) */
	if (s->pty && s->id)
		pty_close(s, rep.pid);
	if (s->id) {
		do_release(s->id);
		s->id = 0;
	}
	/* 待っているスレッドを起こす (標準入力と制御の read を 0 で戻す) */
	L(__lkl__NR_shutdown, s->fin, 2 /* SHUT_RDWR */, 0, 0);
	L(__lkl__NR_shutdown, s->ctrl, 2, 0, 0);
	if (s->fout >= 0)
		L(__lkl__NR_shutdown, s->fout, 2, 0, 0);
	if (s->ferr >= 0)
		L(__lkl__NR_shutdown, s->ferr, 2, 0, 0);
	WaitForMultipleObjects(nth, th, TRUE, INFINITE);
done:
	for (int i = 0; i < nth; i++)
		CloseHandle(th[i]);
	if (s->id)
		do_release(s->id);
	for (int i = 0; i < 3; i++)
		if (fds[i] >= 0)
			L(__lkl__NR_close, fds[i], 0, 0, 0);
	long long lf[4] = {s->ctrl, s->fin, s->fout, s->ferr};
	for (int i = 0; i < 4; i++)
		if (lf[i] >= 0)
			L(__lkl__NR_close, lf[i], 0, 0, 0);
	HANDLE wh[8] = {s->proc, s->hin, s->hout, s->herr, s->exited, s->gone, s->out_done, s->err_done};
	for (int i = 0; i < 8; i++)
		if (wh[i])
			CloseHandle(wh[i]);
	DeleteCriticalSection(&s->in_lock);
	free(s);
	free(buf);
	boot_thread_done();
	return 0;
}

static DWORD WINAPI listen_thread(void *arg)
{
	long long l = (long long)(intptr_t)arg;
	for (;;) {
		long long c = L(__lkl__NR_accept4, l, 0, 0, 02000000 /* SOCK_CLOEXEC */);
		if (boot_interrupted(c)) {
			boot_host0_drain();
			continue;
		}
		if (c < 0) {
			Sleep(10);
			continue;
		}
		c = boot_hi_fd(c);
		struct sess *s = calloc(1, sizeof *s);
		if (!s || c < 0) {
			free(s);
			if (c >= 0)
				L(__lkl__NR_close, c, 0, 0, 0);
			continue;
		}
		s->ctrl = c, s->fin = s->fout = s->ferr = -1;
		InitializeCriticalSection(&s->in_lock);
		s->exited = CreateEventA(NULL, TRUE, FALSE, NULL);
		s->gone = CreateEventA(NULL, TRUE, FALSE, NULL);
		s->out_done = CreateEventA(NULL, TRUE, FALSE, NULL);
		s->err_done = CreateEventA(NULL, TRUE, FALSE, NULL);
		HANDLE t = CreateThread(NULL, 0, sess_thread, s, 0, NULL);
		if (t) {
			CloseHandle(t);
		} else {
			L(__lkl__NR_close, c, 0, 0, 0);
			CloseHandle(s->exited), CloseHandle(s->gone), CloseHandle(s->out_done), CloseHandle(s->err_done);
			DeleteCriticalSection(&s->in_lock);
			free(s);
		}
	}
	return 0;
}

/* --- Windows の PATH (WSL の appendWindowsPath) ------------------------------------------ */
#define IX_WINPATH "/usr/lib/ydk/winpath"
#define IX_PROFILE "/etc/profile.d/ydk-wsl-path.sh"

static int lkl_write_file(const char *path, const char *s)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	size_t n = strlen(s);
	long long w = L(__lkl__NR_write, fd, s, n, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	return w == (long long)n ? 0 : -1;
}

/*
 * Windows の PATH を Linux のパス (/mnt/c/...) の ':' 区切りにする。ドライブで始まるものだけ (UNC と、展開されていない
 * %...% は捨てる)。LKL の中でディレクトリとして見えるものだけ残す (無いもの、共有 (share) の外は捨てる)。同じものは 1 つ
 */
static char *build_winpath(void)
{
	DWORD wn = GetEnvironmentVariableW(L"PATH", NULL, 0);
	wchar_t *w = wn ? malloc(wn * sizeof *w) : NULL;
	if (!w || GetEnvironmentVariableW(L"PATH", w, wn) >= wn) {
		free(w);
		return NULL;
	}
	size_t cap = (size_t)wn * 4 + 16, ol = 0;
	char *out = malloc(cap), *one = malloc(cap), *lin = malloc(cap + 8);
	if (!out || !one || !lin)
		goto fail;
	out[0] = 0;
	for (wchar_t *p = w, *next; p; p = next) {
		next = wcschr(p, L';');
		if (next)
			*next++ = 0;
		/* 前後の空白と、全体を囲む " */
		while (*p == L' ')
			p++;
		size_t l = wcslen(p);
		while (l && p[l - 1] == L' ')
			p[--l] = 0;
		if (l >= 2 && p[0] == L'"' && p[l - 1] == L'"')
			p[l - 1] = 0, p++;
		if (!*p || wcschr(p, L'%') || WideCharToMultiByte(CP_UTF8, 0, p, -1, one, (int)cap, NULL, NULL) <= 0)
			continue;
		if (!((one[0] | 0x20) >= 'a' && (one[0] | 0x20) <= 'z') || one[1] != ':' || (one[2] != '\\' && one[2] != '/'))
			continue;
		size_t o = (size_t)sprintf(lin, "/mnt/%c", one[0] | 0x20);
		for (const char *s = one + 2; *s; s++)
			lin[o++] = *s == '\\' ? '/' : *s;
		while (o > 7 && lin[o - 1] == '/')
			o--;
		lin[o] = 0;
		/* ':' と改行は PATH とプロファイルの 1 行に入れられない */
		if (strpbrk(lin + 6, ":\n"))
			continue;
		struct lkl_stat st;
		if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, lin, &st, 0) < 0 || (st.st_mode & 0170000) != 0040000)
			continue;
		/* 同じものは足さない (Windows のパスは大文字小文字を区別しないので、そうして比べる) */
		int dup = 0;
		for (const char *q = out; *q && !dup; q += strcspn(q, ":"), q += *q == ':') {
			size_t ql = strcspn(q, ":");
			dup = ql == o && !_strnicmp(q, lin, o);
		}
		if (dup || ol + o + 2 > cap)
			continue;
		if (ol)
			out[ol++] = ':';
		memcpy(out + ol, lin, o + 1);
		ol += o;
	}
	free(w), free(one), free(lin);
	if (!ol) {
		free(out);
		return NULL;
	}
	return out;
fail:
	free(w), free(out), free(one), free(lin);
	return NULL;
}

/* Windows の PATH を用意する: ydk のセッションの PATH には session.c が足す。ログインシェル (Debian の /etc/profile は
 * PATH を作り直す) のために、tmpfs の IX_WINPATH に書き、/etc/profile.d から足す (ydk-wsl-lib.sh の後) */
static void start_winpath(void)
{
	ix_winpath = ix_path_on ? build_winpath() : NULL;
	if (!ix_winpath) {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, IX_WINPATH, 0, 0);
		return;
	}
	char *line = malloc(strlen(ix_winpath) + 2);
	if (!line || (sprintf(line, "%s\n", ix_winpath), lkl_write_file(IX_WINPATH, line) < 0))
		lkr_log("interop: %s を書けません", IX_WINPATH);
	free(line);
	static const char prof[] =
		"# yadokari: interop を入れたとき、Windows の PATH を PATH の最後に足す (ydkd が書く。WSL の appendWindowsPath。\n"
		"# 足すものは ydkd が起動のたびに " IX_WINPATH " に書く。ydk.conf の interop_path = false で足さない)\n"
		"if [ -r " IX_WINPATH " ]; then\n"
		"\tIFS= read -r ydk_wp < " IX_WINPATH "\n"
		"\tcase \":$PATH:\" in\n"
		"\t*\":$ydk_wp:\"*) ;;\n"
		"\t*) [ -n \"$ydk_wp\" ] && PATH=\"$PATH:$ydk_wp\" ;;\n"
		"\tesac\n"
		"\tunset ydk_wp\n"
		"fi\n";
	char cur[sizeof prof + 16];
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, IX_PROFILE, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	long long n = fd >= 0 ? L(__lkl__NR_read, fd, cur, sizeof cur - 1, 0) : -1;
	if (fd >= 0)
		L(__lkl__NR_close, fd, 0, 0, 0);
	if (n >= 0)
		cur[n] = 0;
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/etc/profile.d", 0, 0) == 0 && (n < 0 || strcmp(cur, prof)))
		lkl_write_file(IX_PROFILE, prof);
}

/* LKL の中で IX_SOCK を待ち始める (boot_kernel の後。/usr/lib/ydk に中継が置いてあること)。待てなければ interop を
 * 切る (MZ の execve は今まで通り ENOEXEC) */
int interop_start(void)
{
	if (!ix_on)
		return 0;
	struct lkl_stat st;
	if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, IX_TOOL, &st, 0) < 0) {
		lkr_log("interop: %s がありません (読み取り専用の / では使えません)。Windows のプログラムは動かせません", IX_TOOL);
		ix_on = 0;
		return -1;
	}
	long long l = boot_hi_fd(L(__lkl__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */ | 02000000 /* CLOEXEC */, 0, 0));
	struct {
		unsigned short family;
		char path[108];
	} sa;
	memset(&sa, 0, sizeof sa);
	sa.family = 1;
	strcpy(sa.path, IX_SOCK);
	L(__lkl__NR_unlinkat, LKL_AT_FDCWD, IX_SOCK, 0, 0);
	long long r = l < 0 ? l : L(__lkl__NR_bind, l, &sa, sizeof sa, 0);
	if (r >= 0)
		r = L(__lkl__NR_fchmodat, LKL_AT_FDCWD, IX_SOCK, 0666, 0);
	if (r >= 0)
		r = L(__lkl__NR_listen, l, 64, 0, 0);
	HANDLE t = r >= 0 ? CreateThread(NULL, 0, listen_thread, (void *)(intptr_t)l, 0, NULL) : NULL;
	if (!t) {
		lkr_log("interop: %s で待てません (%lld)。Windows のプログラムは動かせません", IX_SOCK, r);
		if (l >= 0)
			L(__lkl__NR_close, l, 0, 0, 0);
		ix_on = 0;
		return -1;
	}
	CloseHandle(t);
	start_winpath();
	lkr_log("interop: Linux から Windows のプログラム (.exe) を動かせます%s",
		ix_winpath ? " (Windows の PATH を PATH の最後に足します)" : "");
	return 0;
}
