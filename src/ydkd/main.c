/*
 * ydkd - LKL を動かし、Linux のプログラムを別プロセス (ydkproc.exe) で実行する
 *
 * 使い方: ydkd.exe [-v|-vv] [--no-fast] rootfs.img /bin/プログラム [引数...]
 *         ydkd.exe --ram-root [--disk イメージ] /mnt/c/.../プログラム [引数...]  (rootfs のイメージを作るとき)
 *
 * 1. LKL を起動して rootfs をマウントし、標準入出力の中継を用意する (src/boot)
 * 2. スロット (受け渡し領域) を作り、ydkproc.exe を止めた状態で起動して、スロットとイベントを引き継ぐ
 * 3. サーバースレッドが host_task_clone(main のタスク, SIGCHLD) で Linux のプロセスを作り、
 *    CLOEXEC の fd を閉じる (fork + execve 相当)。ydkproc を動かし、syscall を受けて LKL に渡す。
 *    fork と execve もサーバースレッドが処理する (server.c)
 * 4. 最初のプロセスが終わったら wait4 で終了状態を受け取り、それを終了コードにする
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"
#include "../tt.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))

static HANDLE make_job(void)
{
	/* ydkd が終わったら ydkproc もすべて終わるようにする */
	HANDLE job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
	return job;
}

int host0_drain_signals(void)
{
	static unsigned long long all = ~0ull; /* sigset (64 ビット) */
	struct lkl_timespec zero = {0, 0};
	char info[128];
	int n = 0;
	while (n < 64 && L(__lkl__NR_rt_sigtimedwait, &all, info, &zero, sizeof all) > 0)
		n++;
	if (lkr_verbose)
		lkr_log("host0 の保留中のシグナルを %d 個取り除きました", n);
	if (!n)
		Sleep(10); /* 取り除けないもの (SIGKILL など) なら回り続けないように */
	return n;
}

/* Ctrl-C / Ctrl-Break: 最初のプロセスのプロセスグループに SIGINT を送る。pty のときは Ctrl-C は文字として
 * pty に入る (LKL の端末の処理が前面のプロセスグループに SIGINT を送る) ので、ここに来るのは Ctrl-Break だけ */
static volatile long first_tid;

static BOOL WINAPI on_ctrl(DWORD type)
{
	if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT)
		return FALSE;
	if (lkr_verbose)
		lkr_log("Ctrl-%s", type == CTRL_C_EVENT ? "C" : "Break");
	if (first_tid > 0) {
		long long pg = L(__lkl__NR_getpgid, first_tid, 0, 0, 0);
		if (pg > 0)
			L(__lkl__NR_kill, -pg, 2 /* SIGINT */, 0, 0);
		server_broadcast(NULL);
		/* このスレッドは Windows が作り、戻ると終わる */
		boot_thread_done();
	}
	return TRUE;
}

/*
 * GPU の部品 (/usr/lib/wsl/lib) を ld.so のキャッシュに入れる (boot_gpu_needs_ldconfig のときだけ)。標準入出力を
 * 用意する前に動かして終わるまで待つ。fd 0/1/2 は /dev/null にしておく (無いと ldconfig が開いたファイルが
 * fd 2 になり、警告がそこに書かれる)
 */
static void run_ldconfig(long me)
{
	/* Ubuntu の /sbin/ldconfig はシェルスクリプト (ldconfig.real を呼ぶ) なので sh を通す */
	static char *args[] = {"/bin/sh", "-c", "exec /sbin/ldconfig", NULL};
	static char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL};
	struct server *srv = server_new();
	if (!srv)
		return;
	for (int fd = 0; fd < 3; fd++) {
		long long n = L(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/null", LKL_O_RDWR, 0);
		if (n >= 0 && n != fd) {
			L(__lkl__NR_dup3, n, fd, 0, 0);
			L(__lkl__NR_close, n, 0, 0, 0);
		}
	}
	snprintf(srv->exe, sizeof srv->exe, "%s", args[0]);
	comm_of(srv->comm, srv->exe);
	PROCESS_INFORMATION pi;
	long tid = -1;
	if (server_put_start(srv, srv->exe, NULL, 3, args, envp) == 0 && server_spawn(srv, &pi) == 0) {
		tid = server_start(srv, me, LKL_SIGCHLD, 1);
		if (tid < 0) {
			TerminateProcess(pi.hProcess, 1);
		} else {
			server_go(srv, pi.hProcess);
			server_resume(&pi);
		}
	}
	for (long long w = 0; tid > 0;) {
		int status = 0;
		w = L(__lkl__NR_wait4, tid, &status, 0x40000000 /* __WALL */, 0);
		if (w == -512 || w == -4) {
			host0_drain_signals();
			continue;
		}
		if (w == tid && status)
			lkr_log("ldconfig が失敗しました (status 0x%x)", status);
		break;
	}
	if (tid < 0)
		lkr_log("ldconfig を動かせません");
	for (int fd = 0; fd < 3; fd++)
		L(__lkl__NR_close, fd, 0, 0, 0);
}

/*
 * スロットの予約だけのページに触った (LKL の copy_to_user など): その区切りをコミットして続ける (lkp.h の lkp_slot_commit)。
 * ほかの例外は今まで通り (受けない)。コミットが足りずに失敗したら、少し待ってやり直す (LKL の中のコピーは途中で
 * 戻せないので、諦めると ydkd ごと落ちる。前はスロットを作るときに全部コミットし、足りなければスレッドの作成が失敗した)
 */
static LONG CALLBACK slot_veh(EXCEPTION_POINTERS *ep)
{
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2)
		return EXCEPTION_CONTINUE_SEARCH;
	u64 a = (u64)er->ExceptionInformation[1];
	if (a < LKP_SLOT_BASE || a >= LKP_SLOT_END) {
		/* 予約だけの共有の区画 (shm.c の new_section の lazy) の ydkd のビュー: 書く前にコミットする道 (view_commit) が
		 * 漏れている。中身は 0 のままなので、コミットして続け、場所が分かるようにログに出す */
		MEMORY_BASIC_INFORMATION mi;
		if (VirtualQuery((void *)a, &mi, sizeof mi) && mi.State == MEM_RESERVE && mi.Type == MEM_MAPPED &&
		    VirtualAlloc((void *)(a & ~0xfffull), 0x1000, MEM_COMMIT, PAGE_READWRITE)) {
			static volatile LONG n;
			if (InterlockedIncrement(&n) <= 10)
				lkr_log("共有のセクションの予約だけのページ 0x%llx に触りました (rip 0x%llx)。コミットして続けます",
					(unsigned long long)a, (unsigned long long)ep->ContextRecord->Rip);
			return EXCEPTION_CONTINUE_EXECUTION;
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}
	for (int i = 0; i < 300; i++) {
		if (lkp_slot_fault(a))
			return EXCEPTION_CONTINUE_EXECUTION;
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)a, &mi, sizeof mi) || mi.State != MEM_RESERVE)
			break; /* 予約だけではない (外れた写像など): 今まで通り */
		if (i == 0)
			lkr_log("スロットの 0x%llx をコミットできません (err %lu)。待ってやり直します", (unsigned long long)a,
				GetLastError());
		Sleep(100);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/*
 * Linux に渡す引数 (argv[from] から後ろ) を UTF-8 にする。main の argv は ANSI のコードページ (CP932 など) なので、日本語の
 * 引数やパスが化けていた (src/ydk/main.c の utf8_argv と同じ)。前のオプション (--disk など) は Win32 の A の関数に渡すので
 * ANSI のまま残す。数が合わないか、変換できなければ ANSI のものをそのまま使う
 */
static void linux_args_utf8(int argc, char **argv, int from)
{
	int n = 0;
	wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
	if (!w)
		return;
	for (int i = from; n == argc && i < argc; i++) {
		int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
		char *u = len > 0 ? malloc((size_t)len) : NULL;
		if (u && WideCharToMultiByte(CP_UTF8, 0, w[i], -1, u, len, NULL, NULL) > 0)
			argv[i] = u; /* 終わるまで使うので解放しない */
		else
			free(u);
	}
	LocalFree(w);
}

int main(int argc, char **argv)
{
	AddVectoredExceptionHandler(1, slot_veh);
	lkr_progname = "ydkd";
	tt_init("ydkd");
	lkr_console_utf8();
	lkr_no_throttle();
	/* /proc/cpuinfo の cpu MHz (ydkproc の procmaps.c)。閉じ込めた ydkproc はレジストリの ~MHz を読めないので、ここで読んで
	 * 環境変数で渡す (ydkproc は ydkd の環境を受け継ぐ。Linux のプログラムからは変えられない) */
	{
		DWORD mhz = 0, sz = sizeof mhz;
		char v[16];
		if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz",
				 RRF_RT_REG_DWORD, NULL, &mhz, &sz) == ERROR_SUCCESS && mhz) {
			snprintf(v, sizeof v, "%lu", (unsigned long)mhz);
			SetEnvironmentVariableA("YDK_CPU_MHZ", v);
		}
	}
	/* 常駐 (ydkd serve) と Windows のサービス (serve.c) */
	if (argc > 1 && (!strcmp(argv[1], "serve") || !strncmp(argv[1], "service", 7)))
		return serve_command(argc, argv);
	/* 上の層の片付け (ydk --reset-upper、--commit-upper。upper.c) */
	if (argc > 1 && !strcmp(argv[1], "upper"))
		return upper_command(argc, argv);
	int ai = 1, nofast = 0, notty = 0, ramroot = 0, gpu = 1, sandbox = 1, kvm = 0;
	if (ai < argc && !strcmp(argv[ai], "-v")) {
		lkr_verbose = 1;
		ai++;
	} else if (ai < argc && !strcmp(argv[ai], "-vv")) {
		lkr_verbose = 2; /* syscall を1つずつ表示する */
		ai++;
	}
	for (; ai < argc && argv[ai][0] == '-' && argv[ai][1] == '-'; ai++) {
		if (!strcmp(argv[ai], "--no-fast"))
			nofast = 1; /* 速い経路を使わず、すべて int3 で受ける (比較用) */
		else if (!strcmp(argv[ai], "--no-tty"))
			notty = 1; /* コンソールでも pty を使わず、パイプでつなぐ */
		else if (!strcmp(argv[ai], "--net"))
			boot_enable_net(); /* eth0 を libslirp につなぐ (Docker の bridge ネットワーク) */
		else if (!strcmp(argv[ai], "--no-gpu"))
			boot_set_gpu(gpu = 0); /* GPU の部品を /usr/lib/wsl に見せない */
		else if (!strcmp(argv[ai], "--sandbox"))
			sandbox = 1; /* ydkproc を閉じ込める (sandbox.c。既定) */
		else if (!strcmp(argv[ai], "--no-sandbox"))
			sandbox = 0;
		else if (!strcmp(argv[ai], "--kvm"))
			kvm = 1; /* /dev/kvm を作り、ydkproc に WHP を使わせる (serve の --kvm と同じ) */
		else if (!strcmp(argv[ai], "--interop"))
			interop_set(1); /* Linux から Windows の .exe を動かす (serve の --interop と同じ。interop.c) */
		else if (!strcmp(argv[ai], "--no-interop-path"))
			interop_set_path(0); /* interop のとき Windows の PATH を足さない (serve と同じ) */
		else if (!strcmp(argv[ai], "--no-open"))
			open_set(0); /* ydkopen (URL とファイルを Windows で開く) を受け付けない (serve と同じ。open.c) */
		else if (!strcmp(argv[ai], "--ro-root"))
			boot_set_root_ro(1); /* rootfs.img を読み取り専用で使う (ydk --import が system.img で) */
		else if (!strcmp(argv[ai], "--ram-root"))
			ramroot = 1; /* rootfs.img を使わず、空の ramfs を / にする (プログラムは hostfs の /mnt/c などから) */
		else if (!strcmp(argv[ai], "--disk")) {
			/* もう1つのディスク (イメージ:マウント先[:ro]。マウント先が無ければ /dev/vdb などを作るだけ) */
			if (ai + 1 >= argc || boot_add_disk(argv[ai + 1]) < 0) {
				fprintf(stderr, "ydkd: --disk は rootfs.img より前に、イメージ:マウント先 の形で書いてください (例: --disk "
						"D:\\x\\docker.img:/var/lib/docker)\n");
				return 2;
			}
			ai++;
		} else
			break;
	}
	if (argc - ai < (ramroot ? 1 : 2)) {
		fprintf(stderr, "使い方: ydkd [-v|-vv] [--no-fast] [--no-tty] [--net] [--no-gpu] [--no-sandbox] [--kvm] [--interop [--no-interop-path]] [--no-open] [--ro-root] [--disk イメージ[:マウント先][:ro]]... rootfs.img "
				"/bin/プログラム [引数...]\n"
				"        ydkd [オプション]... --ram-root /mnt/c/.../プログラム [引数...]\n"
				"        ydkd serve [オプション]... [rootfs.img]   (オプションは ydkd serve --help)\n"
				"        ydkd service uninstall [--name 名前]   (前の版で登録したサービスを削除します)\n");
		return 2;
	}
	const char *img = NULL;
	if (!ramroot) {
		/* ydkd rootfs.img --disk ... のように、オプションを rootfs.img の後ろに書いた */
		if (!strcmp(argv[ai + 1], "--disk") || !strcmp(argv[ai + 1], "--no-tty") ||
		    !strcmp(argv[ai + 1], "--no-fast") || !strcmp(argv[ai + 1], "--ram-root") ||
			    !strcmp(argv[ai + 1], "--net") || !strcmp(argv[ai + 1], "--no-gpu") ||
			    !strcmp(argv[ai + 1], "--ro-root") || !strcmp(argv[ai + 1], "--sandbox") ||
			    !strcmp(argv[ai + 1], "--no-sandbox") || !strcmp(argv[ai + 1], "--kvm") ||
			    !strcmp(argv[ai + 1], "--interop") || !strcmp(argv[ai + 1], "--no-interop-path") ||
			    !strcmp(argv[ai + 1], "--no-open")) {
			fprintf(stderr, "ydkd: %s などのオプションは rootfs.img より前に置いてください (後ろは Linux で動かすコマンドです)\n",
				argv[ai + 1]);
			return 2;
		}
		img = argv[ai++];
	}
	linux_args_utf8(argc, argv, ai);
	if (kvm && !sandbox_whp_present()) {
		lkr_log("--kvm ですが、Windows ハイパーバイザー プラットフォームを使えません。/dev/kvm は作りません");
		kvm = 0;
	}
	boot_set_kvm(kvm);
	sandbox_set_kvm(kvm);
	if (boot_kernel(img, lkr_verbose) < 0)
		return 1;

	/* host0 は SIGCHLD を無視していて、子が終わるとすぐ回収されてしまう。wait4 で終了状態を
	 * 受け取るために既定の動作に戻す (Linux のプロセスもこれを受け継ぐ) */
	struct lkl_sigaction act;
	memset(&act, 0, sizeof act);
	act.lkl_sa_handler = LKL_SIG_DFL;
	L(__lkl__NR_rt_sigaction, LKL_SIGCHLD, &act, 0, sizeof(lkl_sigset_t));
	long me = (long)L(__lkl__NR_getpid, 0, 0, 0, 0);

	sandbox_set(sandbox, gpu);
	server_init(make_job());
	if (boot_gpu_needs_ldconfig())
		run_ldconfig(me);
	/* 標準入出力がどちらもコンソールなら pty (端末) にする */
	int tty = !notty && console_is_tty();
	if (console_setup(tty) < 0) {
		lkr_log("標準入出力を用意できません");
		return 1;
	}
	interop_start();
	open_start();

	struct server *srv = server_new();
	if (!srv)
		return 1;
	srv->ctty = tty;
	static char *envp[] = {
		"PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/lib/wsl/lib", "HOME=/root", "TERM=dumb", "USER=root",
		"SHELL=/bin/sh", NULL,
	};
	if (tty)
		envp[2] = "TERM=xterm-256color"; /* Windows のコンソールの VT は xterm 相当 */
	/* interop を入れたときは Windows の PATH を最後に足す (interop.c。WSL の appendWindowsPath) */
	const char *wp = interop_winpath();
	char *wpath = wp ? malloc(strlen(envp[0]) + strlen(wp) + 2) : NULL;
	if (wpath) {
		sprintf(wpath, "%s:%s", envp[0], wp);
		envp[0] = wpath;
	}
	const char *prog = argv[ai];
	snprintf(srv->exe, sizeof srv->exe, "%s%s", prog[0] == '/' ? "" : "/", prog);
	comm_of(srv->comm, srv->exe);
	srv->sh->flags = (lkr_verbose >= 1 ? LKP_F_VERBOSE1 : 0) | (lkr_verbose >= 2 ? LKP_F_VERBOSE2 : 0) |
			 (nofast ? LKP_F_NOFAST : 0);
	if (server_put_start(srv, srv->exe, NULL, argc - ai, argv + ai, envp) < 0) {
		lkr_log("引数が長すぎます");
		return 1;
	}

	PROCESS_INFORMATION pi;
	if (server_spawn(srv, &pi) < 0)
		return 1;
	long tid = server_start(srv, me, LKL_SIGCHLD, 1);
	if (tid < 0) {
		TerminateProcess(pi.hProcess, 1);
		return 1;
	}
	if (lkr_verbose)
		lkr_log("Linux プロセス %ld (ydkproc pid %lu)", tid, pi.dwProcessId);
	/* fd 0/1/2 は Linux のプロセスが持つ。こちらは閉じて、Linux 側が全部閉じたら中継が終わるようにする */
	for (int fd = 0; fd < 3; fd++)
		L(__lkl__NR_close, fd, 0, 0, 0);
	first_tid = tid;
	/* 親から「Ctrl-C を無視する」設定を受け継いでいることがあるので、受け付けるように戻す */
	SetConsoleCtrlHandler(NULL, FALSE);
	SetConsoleCtrlHandler(on_ctrl, TRUE);
	server_go(srv, pi.hProcess); /* 以後 srv はサーバースレッドのもの (終わると解放される) */
	server_resume(&pi);

	/* main のタスクは host0 のスレッド。最初のプロセスは host0 の子なので、ここで wait4 できる。
	 * 親が先に終わったプロセスも host0 に引き取られる (patches/lkl/0003) ので、一緒に回収する */
	int status = 0;
	long long w;
	for (;;) {
		status = 0;
		w = L(__lkl__NR_wait4, -1, &status, 0x40000000 /* __WALL */ | 2 /* WUNTRACED */, 0);
		if (lkr_verbose)
			lkr_log("wait4 = %lld (status 0x%x)", w, status);
		if (w > 0 && (status & 0xff) == 0x7f) {
			/* 止まった (SIGSTOP)。host0 はジョブ制御をしないので、すぐ続けさせる (Ctrl-Z などの
			 * SIGTSTP は、親が別のセッションにいる孤児のプロセスグループなのでカーネルが捨てる) */
			L(__lkl__NR_kill, w, 18 /* SIGCONT */, 0, 0);
			continue;
		}
		if (w == -512 /* ERESTARTSYS */ || w == -4 /* EINTR */) {
			/* host0 にシグナルが保留されている (トレースされていた子が死んで引き取られたときなど)。
			 * host0 はシグナルを処理しないので、取り除いて待ち直す */
			host0_drain_signals();
			continue;
		}
		if (w <= 0 || w == tid)
			break;
	}
	int code;
	if (w != tid)
		code = 255;
	else if (status & 0x7f)
		code = 128 + (status & 0x7f);
	else
		code = (status >> 8) & 0xff;
	console_finish();
	if (lkr_verbose)
		lkr_log("中継を終えました");
	shm_file_cache_flush(); /* 残した区画がファイルを開いたまま持っていると外せない */
	boot_unmount_disks();
	vhdx_flush_all();
	if (lkr_verbose)
		lkr_log("終了コード %d (wait4 %lld, status 0x%x)", code, w, status);
	tt_dump();
	/* LKL のスレッドがロックを持ったまま止まると DLL の後始末が待ち続けるので、後始末なしで終わる */
	TerminateProcess(GetCurrentProcess(), code);
	return code;
}
