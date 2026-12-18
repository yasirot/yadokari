/*
 * ydkproc - Linux のプロセス1つを動かす (ydkd が起動する)
 *
 * 使い方 (ydkd が渡す): ydkproc.exe スロットの番地 スロット reqイベント respイベント sigイベント ydkdのプロセス
 * (番地以外は継承したハンドルの値。すべて16進)
 *
 * スロットを ydkd と同じ番地に写し、開始情報 (ファイル、argv、envp) を読んでから、ELF を読み込んで実行する。
 * execve のときも ydkd が新しい ydkproc をこの形で起動する (fork した子は RtlCloneUserProcess で
 * できるので main を通らない)。
 * ELF の読み込みも含め、LKL への syscall はすべてスロットを通して ydkd に送る。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkproc.h"
#include "../tt.h"

/*
 * 調査用: 環境変数 YDK_DBG にデバッガ (src/ydkdbg) のパスがあれば、付くまで待つ。開始時は自分で起動する。
 * fork の子 (rpc.c。forked = 1) は RtlCloneUserProcess の複製で Win32 の初期化が無く CreateProcess で落ちるので、
 * ydkd が起動する (do_fork_done)。デバッガが付いていれば (fork の子が引き継いだときも) 何もしない
 */
void dbg_attach_self(int forked)
{
	/* 環境変数は起動時に1度だけ読む (fork の子は引き継ぐ。util.c の lkr_log_init と同じ理由) */
	static char path[MAX_PATH];
	static int want = -1;
	char cmd[MAX_PATH + 32];
	if (want < 0) {
		DWORD n = GetEnvironmentVariableA("YDK_DBG", path, sizeof path);
		want = n && n < sizeof path;
	}
	BOOL on = FALSE;
	if (!want || (CheckRemoteDebuggerPresent(GetCurrentProcess(), &on) && on))
		return;
	if (!forked) {
		snprintf(cmd, sizeof cmd, "\"%s\" %lu", path, GetCurrentProcessId());
		STARTUPINFOA si = {sizeof si};
		PROCESS_INFORMATION pi;
		if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
			return;
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	for (int i = 0; i < 5000; i++) {
		if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &on) && on)
			break;
		Sleep(1);
	}
}

/*
 * Windows から見えるコマンドライン (PEB の ProcessParameters->CommandLine) を Linux の argv にする。
 * タスクマネージャーの「詳細」の「コマンドライン」列や Process Explorer に `apt install vim` のように出る
 * (名前の列は ydkproc.exe のまま)。fork の子は親のものを引き継ぐ (Linux の /proc/<pid>/cmdline と同じ)。
 * 先に起動しておく予備の ydkproc も、開始情報を受け取ったここで書き換わる
 */
static void set_cmdline(int argc, char **argv)
{
	size_t len = 1;
	for (int i = 0; i < argc; i++)
		len += strlen(argv[i]) + 1;
	char *s = malloc(len), *p = s;
	if (!s)
		return;
	for (int i = 0; i < argc; i++) {
		if (i)
			*p++ = ' ';
		size_t n = strlen(argv[i]);
		memcpy(p, argv[i], n);
		p += n;
	}
	*p = 0;
	int wn = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	if (wn <= 0 || wn > 32767) {
		free(s);
		return;
	}
	WCHAR *w = HeapAlloc(GetProcessHeap(), 0, wn * sizeof(WCHAR)); /* 解放しない (PEB から指したまま) */
	if (w) {
		MultiByteToWideChar(CP_UTF8, 0, s, -1, w, wn);
		u8 *peb;
		__asm__("mov %%gs:0x60, %0" : "=r"(peb));
		u8 *params = *(u8 **)(peb + 0x20); /* RTL_USER_PROCESS_PARAMETERS */
		struct {
			USHORT Length, MaximumLength;
			WCHAR *Buffer;
		} *cl = (void *)(params + 0x70); /* CommandLine (UNICODE_STRING) */
		cl->Buffer = w;
		cl->Length = (USHORT)((wn - 1) * sizeof(WCHAR));
		cl->MaximumLength = (USHORT)(wn * sizeof(WCHAR));
	}
	free(s);
}

/*
 * win32-rail の GUI の ydkproc (ydkd が "gui" を付けて起動する。internal/gui.md): Weston の win32-backend.so が
 * 窓を作るときに読み込む DLL を、起動の間のトークンでなりすましている間に読み込んでおく (閉じ込めた ydkproc は、
 * なりすましを捨てた後は System32 の DLL を読めない)。一覧は tests/probe/win32hello.c の layered で、窓を作ったときに
 * 増えたもの (IME の msctf と textinputframework を含む)
 */
static void gui_preload(void)
{
	/* advapi32: ydkproc.exe は取り込まない (kernelbase から取り込む。tools/build/build-progs.sh) が、窓まわりの DLL が後から
	 * 遅延読み込みで頼むかもしれないので、GUI の ydkproc では前と同じく読んでおく */
	static const char *const dlls[] = {"advapi32.dll", "user32.dll", "gdi32.dll", "imm32.dll", "uxtheme.dll",
					   "combase.dll", "ole32.dll", "oleaut32.dll", "msctf.dll", "textinputframework.dll",
					   "coremessaging.dll", "oleacc.dll", "kernel.appcore.dll", "dwmapi.dll", "shcore.dll"};
	for (unsigned i = 0; i < sizeof dlls / sizeof dlls[0]; i++)
		if (!LoadLibraryA(dlls[i]))
			lkr_log("win32-rail: %s を読み込めません (err %lu)", dlls[i], GetLastError());
}

int main(int argc, char **argv)
{
	lkr_progname = "ydkproc";
	tt_init("proc");
	lkr_log_init();
	dbg_attach_self(0);
	lkr_no_throttle();
	/* HKEY_LOCAL_MACHINE などのハンドルを kernelbase に覚えさせない。覚えたハンドルの値は fork の子
	 * (RtlCloneUserProcess) に写るがハンドルは写らず、子がレジストリを読むと無効なハンドルになり、厳しいハンドルの
	 * 確かめで落ちていた (/proc/cpuinfo の ~MHz、/dev/dxg の UMD の表。親が /proc/cpuinfo を読んだ後の fork の子) */
	RegDisablePredefinedCacheEx();
	int gui = argc >= 2 && !strcmp(argv[1], "gui");
	if (gui) {
		argv++;
		argc--;
	}
	/* 閉じ込め (ydkd の sandbox.c): 最初のスレッドは起動の間だけ同じアクセスのトークンでなりすましている。
	 * GPU の段階なら後から読み込むもの (/dev/dxg の gdi32) を先に読み、なりすましを捨てる。Linux のコードは
	 * この後にしか動かない。捨てたことは、スレッドの実効のトークン (擬似ハンドル。アクセスの判定が無い) が
	 * 主のトークンであることで確かめる (OpenThreadToken は制限トークンの判定で失敗し、なりすまし中かを
	 * 見誤っていた) */
	char gpu[4] = "";
	if (GetEnvironmentVariableA("YDK_SANDBOX_GPU", gpu, sizeof gpu) == 1 && (gpu[0] == '0' || gpu[0] == '1'))
		rpc_sandboxed = 1;
	if (gui) {
		gui_preload();
		dxg_disable(); /* win32-rail の Weston には /dev/dxg を渡さない */
	} else if (gpu[0] == '1') {
		dxg_preload();
	} else if (gpu[0] == '0') {
		dxg_disable(); /* GPU を使わない段階は win32k を切ってあり、gdi32 を読み込めない */
	}
	TOKEN_TYPE tt = 0;
	DWORD tl;
	if (!RevertToSelf() ||
	    !GetTokenInformation((HANDLE)(LONG_PTR)-6 /* GetCurrentThreadEffectiveToken */, TokenType, &tt, sizeof tt, &tl) ||
	    tt != TokenPrimary) {
		lkr_log("起動の間のトークンを捨てられません (err %lu)", GetLastError());
		return 1;
	}
	u64 v[6];
	int spare = argc == 5 && !strcmp(argv[1], "spare");
	HANDLE ctl = NULL, go = NULL, srv = NULL;
	if (spare) {
		ctl = (HANDLE)(uintptr_t)strtoull(argv[2], NULL, 16);
		go = (HANDLE)(uintptr_t)strtoull(argv[3], NULL, 16);
		srv = (HANDLE)(uintptr_t)strtoull(argv[4], NULL, 16);
	} else if (argc == 6 && !strcmp(argv[1], "template")) {
		/* 予備のひな形 (src/lkp.h の struct lkp_tmpl): 頼まれるたびに複製し、複製した子だけがここから予備として続ける */
		srv = (HANDLE)(uintptr_t)strtoull(argv[5], NULL, 16);
		if (tmpl_serve((HANDLE)(uintptr_t)strtoull(argv[2], NULL, 16), (HANDLE)(uintptr_t)strtoull(argv[3], NULL, 16),
			       (HANDLE)(uintptr_t)strtoull(argv[4], NULL, 16), srv, &ctl, &go) < 0)
			return 0; /* ydkd が終わった */
		spare = 1;
	}
	if (spare) {
		/* 予備 (src/lkp.h の struct lkp_spare): スロットが決まるまで待つ */
		struct lkp_spare *c = MapViewOfFile(ctl, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
		HANDLE hs[2] = {go, srv};
		if (c)
			c->ready = 1;
		if (!c || WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0)
			return 0; /* ydkd が終わった */
		v[0] = c->slot;
		v[1] = c->section;
		v[2] = c->req;
		v[3] = c->resp;
		v[4] = c->sig;
		v[5] = (u64)(uintptr_t)srv;
		UnmapViewOfFile(c);
		CloseHandle(ctl);
		CloseHandle(go);
	} else if (argc == 7) {
		for (int i = 0; i < 6; i++)
			v[i] = strtoull(argv[1 + i], NULL, 16);
	} else {
		fprintf(stderr, "ydkproc は ydkd から起動します\n");
		return 2;
	}
	struct lkp_slot *sh = MapViewOfFileEx((HANDLE)(uintptr_t)v[1], FILE_MAP_ALL_ACCESS, 0, 0, 0,
					      (void *)v[0]);
	if (!sh) {
		lkr_log("スロットを 0x%llx にマップできません (err %lu)", (unsigned long long)v[0], GetLastError());
		return 1;
	}
	void *rpc = rpc_init(sh, (HANDLE)(uintptr_t)v[1], (HANDLE)(uintptr_t)v[2], (HANDLE)(uintptr_t)v[3],
			     (HANDLE)(uintptr_t)v[4], (HANDLE)(uintptr_t)v[5]);
	/* Ctrl-C は ydkd が受けて SIGINT にする。このプロセスは Windows の既定の動作で終わらないように無視する */
	SetConsoleCtrlHandler(NULL, TRUE);
	lkr_sig_mirror = 1;
	lkr_verbose = (sh->flags & LKP_F_VERBOSE2) ? 2 : (sh->flags & LKP_F_VERBOSE1) ? 1 : 0;
	lkr_nofast = !!(sh->flags & LKP_F_NOFAST);
	if (lkr_verbose)
		lkr_log("開始");

	/* 開始情報はスロットのデータ部にあり、最初の syscall で上書きされるので先にコピーする */
	struct lkp_start *st = lkp_data(sh);
	char *strings = malloc(sh->start_len);
	memcpy(strings, st, sh->start_len);
	/* execve の前のプログラムの seccomp のフィルタ (開始情報の後ろ)。最初のスレッドが受け継ぐ (thread_init_main)。読めない
	 * ものはフィルタ無しで動かさない */
	if (sh->sc_len) {
		u64 off = ((u64)sh->start_len + 7) & ~7ull;
		if (off + sh->sc_len > LKP_DATA_SIZE || sc_exec_get((const u8 *)st + off, sh->sc_len) < 0) {
			lkr_log("execve で受け取った seccomp のフィルタが壊れています (%u バイト)", sh->sc_len);
			lk_exit(127);
		}
	}
	st = (struct lkp_start *)strings;
	char **largv = calloc(st->argc + 1, sizeof(char *));
	char **lenvp = calloc(st->envc + 1, sizeof(char *));
	char *p = st->strings;
	lkr_exe = p; /* 実行するファイルの絶対パス */
	p += strlen(p) + 1;
	const char *execfn = p; /* execve に渡された名前 (AT_EXECFN) */
	p += strlen(p) + 1;
	for (u32 i = 0; i < st->argc + st->envc; i++) {
		if (i < st->argc)
			largv[i] = p;
		else
			lenvp[i - st->argc] = p;
		p += strlen(p) + 1;
	}
	if (lkr_verbose)
		lkr_log("スロット %p、LKL のタスク %d、%s", (void *)sh, sh->tid, lkr_exe);
	set_cmdline((int)st->argc, largv);

	static struct linux_image img;
	sys_early_init();
	/* 実行ファイルは、LKL が execve で開いて持つもの (patches/lkl/0026) を ydkd が fd にして渡す。そこから読み込み、
	 * プログラムを動かす前に閉じる (/proc をたどらない。実行だけ許されたファイルも読める。Linux では新しいプログラムに
	 * 見えない)。lkr_exe は /proc/self/exe と同じ名前 (memfd なら "/memfd:名前 (deleted)")。ELF のインタプリタも同じく
	 * LKL が実行の権限だけで開いたもの (patches/lkl/0026) */
	int xfd = sh->exec_fd ? (int)sh->exec_fd - 1 : -1, ifd = sh->interp_fd ? (int)sh->interp_fd - 1 : -1;
	int loaded = elf_load_fd(lkr_exe, xfd, ifd, &img);
	if (xfd >= 0)
		LK1(__lkl__NR_close, xfd);
	if (ifd >= 0)
		LK1(__lkl__NR_close, ifd);
	if (loaded == -2) {
		/* i386 の ELF を 64 ビット用の ydkproc で受けた (セッションの最初のプロセスなど。execve なら ydkd が
		 * ydkproc32.exe を選ぶ): 同じ引数で execve し直し、ydkd に ydkproc32.exe で起動させる (internal/ia32.md) */
		if (lkr_verbose)
			lkr_log("i386 の ELF なので ydkproc32 で起動し直します (TEB %p)", (void *)NtCurrentTeb());
		i64 r = lk_execveat(LKL_AT_FDCWD, lkr_exe, largv, lenvp, 0);
		lkr_log("i386 の %s を ydkproc32 で起動し直せません (%lld)", lkr_exe, (long long)r);
		lk_exit(127);
	}
	if (loaded < 0)
		lk_exit(127);
	trap_init(&img);
	sys_init(&img);
	/* ptrace: execve の停止と出口は、64 ビットのプログラムなら最初のスタックを積んでから報告する (start.c)。i386 はここで
	 * (レジスタは入口の番地だけ) */
	if (lkr_ia32 && lk_ptrace_exec_pending()) {
		static CONTEXT c;
		memset(&c, 0, sizeof c);
		c.Rip = img.entry;
		c.EFlags = 0x202;
		lk_ptrace_exec(&c);
	}
	if (lkr_ia32 && (lk_ptrace_flags() & LKL_PTRACE_SYSCALL)) {
		/* ptrace: execve の出口 (戻り値 0) は新しいプログラムで報告する (Linux と同じ順) */
		u64 regs[27];
		i64 none[6] = {0};
		sys_ptrace_regs(regs, 59 /* execve */, none);
		regs[10] = 0;   /* rax */
		regs[16] = img.entry; /* rip */
		lk_ptrace_report(LKL_PTRACE_REPORT_EXIT, regs);
	}
	/* 最初の Linux のスレッド。この通信路はそのスレッドのものになる (このスレッドはもう使わない) */
	HANDLE th = linux_start(&img, execfn, st->argc, largv, lenvp, rpc);
	WaitForSingleObject(th, INFINITE);
	if (thread_leader_exited()) {
		/* 最初のスレッドが exit で終わり、ほかのスレッドが続いている。プロセスの終了は最後の
		 * スレッドの exit か exit_group で行われる (TerminateProcess) */
		for (;;)
			Sleep(INFINITE);
	}
	/* Linux のスレッドが exit を呼ばずに終わることは無いはず */
	DWORD code = 0;
	GetExitCodeThread(th, &code);
	lk_exit((int)code);
}
