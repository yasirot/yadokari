/*
 * ydkdbg <pid>: ydkproc にデバッガとして付き、例外を記録する調査用の道具。
 *
 * ydkproc は例外 (syscall の int3、FS base の遅延復元、ucopy の EFAULT) を VEH で処理する。VEH に届かない
 * 終わり方 (例外の記録を積む rsp が無効で、Windows のカーネルがプロセスを止める。WER も動かない) は、
 * デバッガが付いていれば second chance として見える。環境変数 YDK_DBG にこのプログラムのパスを入れると、
 * ydkproc が開始時と fork の子で自分の pid を渡して起動し、付くまで待つ (src/ydkproc/main.c、rpc.c)。
 *
 * 出すもの: second chance の例外と、first chance のうちアクセス違反とブレークポイント以外の例外
 * (レジスタ、rsp の領域、スタックの先頭)、プロセスの終了コード
 *
 * YDK_DBG_WATCH (16 進の番地、カンマ区切りで 4 個まで) があれば、デバッグレジスタでその 4 バイトへの書き込みを見張り、
 * 書かれるたびに rip と値を出す (watch_hit)。rip の「確保 +x」は、Linux の共有ライブラリなら ELF の番地になる
 * (ydkproc が ELF を写した確保の先頭からのずれ)。Waydroid の ART の lock word の調べもので使った (internal/history/waydroid-log.md の「ART の lock word が壊れた件」)
 */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void dump(DWORD pid, HANDLE proc, const DEBUG_EVENT *ev, int brief)
{
	const EXCEPTION_RECORD *er = &ev->u.Exception.ExceptionRecord;
	fprintf(stderr, "ydkdbg %lu: %s 例外 0x%08lx 番地 %p 情報 [%llx %llx] スレッド %lu\n", pid,
		ev->u.Exception.dwFirstChance ? "first chance" : "second chance", er->ExceptionCode,
		er->ExceptionAddress, (unsigned long long)er->ExceptionInformation[0],
		(unsigned long long)er->ExceptionInformation[1], ev->dwThreadId);
	HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, ev->dwThreadId);
	CONTEXT c;
	memset(&c, 0, sizeof c);
	c.ContextFlags = CONTEXT_FULL;
	if (!th || !GetThreadContext(th, &c)) {
		fprintf(stderr, "ydkdbg %lu:   レジスタを読めません (err %lu)\n", pid, GetLastError());
	} else {
		fprintf(stderr,
			"ydkdbg %lu:   rip %llx rsp %llx rbp %llx rax %llx rbx %llx rcx %llx rdx %llx\n"
			"ydkdbg %lu:   rsi %llx rdi %llx r8 %llx r9 %llx r10 %llx r11 %llx r12 %llx r13 %llx r14 %llx r15 %llx\n",
			pid, c.Rip, c.Rsp, c.Rbp, c.Rax, c.Rbx, c.Rcx, c.Rdx, pid, c.Rsi, c.Rdi, c.R8, c.R9, c.R10, c.R11,
			c.R12, c.R13, c.R14, c.R15);
		MEMORY_BASIC_INFORMATION mi;
		for (int k = 0; k < 2; k++) {
			unsigned long long a = c.Rsp - (k ? 0x1000 : 0);
			if (VirtualQueryEx(proc, (void *)a, &mi, sizeof mi))
				fprintf(stderr, "ydkdbg %lu:   rsp%s: 領域 %p (確保 %p) 大きさ %llx 状態 %lx 保護 %lx 種類 %lx\n",
					pid, k ? "-0x1000" : "", mi.BaseAddress, mi.AllocationBase,
					(unsigned long long)mi.RegionSize, mi.State, mi.Protect, mi.Type);
		}
		unsigned long long st[8];
		SIZE_T got = 0;
		if (ReadProcessMemory(proc, (void *)c.Rsp, st, sizeof st, &got) && got == sizeof st)
			fprintf(stderr, "ydkdbg %lu:   [rsp] %llx %llx %llx %llx %llx %llx %llx %llx\n", pid, st[0], st[1],
				st[2], st[3], st[4], st[5], st[6], st[7]);
		if (brief) {
			if (th)
				CloseHandle(th);
			return;
		}
		/* rsp のある確保の中の、状態ごとの並び (スタックのどこがコミットされているか) */
		if (VirtualQueryEx(proc, (void *)c.Rsp, &mi, sizeof mi)) {
			unsigned long long ab = (unsigned long long)mi.AllocationBase, a = ab;
			for (int n = 0; n < 32 && VirtualQueryEx(proc, (void *)a, &mi, sizeof mi) &&
					(unsigned long long)mi.AllocationBase == ab;
			     n++) {
				fprintf(stderr, "ydkdbg %lu:   確保 %llx の +%llx 大きさ %llx 状態 %lx 保護 %lx\n", pid, ab, a - ab,
					(unsigned long long)mi.RegionSize, mi.State, mi.Protect);
				a += mi.RegionSize;
			}
		}
		/* rip の周りがどのモジュールか */
		if (VirtualQueryEx(proc, (void *)c.Rip, &mi, sizeof mi))
			fprintf(stderr, "ydkdbg %lu:   rip: 確保 %p 種類 %lx (rip - 確保 = %llx)\n", pid, mi.AllocationBase,
				mi.Type, (unsigned long long)(c.Rip - (unsigned long long)mi.AllocationBase));
		/* スタックにある、イメージ (exe、DLL) の中を指す値 (戻り先の候補)。最初の 40 個と、最後の 40 個 */
		static unsigned long long buf[0x40000 / 8];
		unsigned long long base = c.Rsp & ~7ull;
		SIZE_T len = 0;
		for (SIZE_T want = sizeof buf; want >= 0x1000 && !len; want /= 2)
			if (!ReadProcessMemory(proc, (void *)base, buf, want, &len))
				len = 0;
		int shown = 0, total = 0;
		/* 1回目は数え、2回目に最初の 40 個と最後の 40 個を出す */
		for (SIZE_T i = 0; i < len / 8; i++) {
			MEMORY_BASIC_INFORMATION m2;
			if (buf[i] >= 0x10000 && VirtualQueryEx(proc, (void *)buf[i], &m2, sizeof m2) && m2.Type == MEM_IMAGE &&
			    (m2.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
				total++;
		}
		int k = 0;
		for (SIZE_T i = 0; i < len / 8; i++) {
			MEMORY_BASIC_INFORMATION m2;
			if (buf[i] < 0x10000 || !VirtualQueryEx(proc, (void *)buf[i], &m2, sizeof m2) || m2.Type != MEM_IMAGE ||
			    !(m2.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
				continue;
			k++;
			if (k == 41 && total > 80)
				fprintf(stderr, "ydkdbg %lu:     ...\n", pid);
			if (k <= 40 || k > total - 40) {
				char name[MAX_PATH] = "?";
				GetMappedFileNameA(proc, (void *)buf[i], name, sizeof name);
				const char *s = strrchr(name, '\\');
				fprintf(stderr, "ydkdbg %lu:     [rsp+%llx] %s+%llx\n", pid, (unsigned long long)(i * 8),
					s ? s + 1 : name, (unsigned long long)(buf[i] - (unsigned long long)m2.AllocationBase));
				shown++;
			}
		}
		(void)shown;
		fprintf(stderr, "ydkdbg %lu:   スタック %llx バイトに戻り先の候補 %d 個\n", pid, (unsigned long long)len, total);
	}
	if (th)
		CloseHandle(th);
}

/*
 * データの見張り (環境変数 YDK_DBG_WATCH="番地[,番地...]"、16 進で 4 個まで): 各スレッドのデバッグレジスタ (DR0〜3) に
 * 4 バイトの書き込みの見張りを置き、書かれるたびに rip と値を出す。YDK_DBG_WATCH_MASK と YDK_DBG_WATCH_VAL (16 進) が
 * あれば、(値 & MASK) == VAL のときにレジスタとスタックも出す。yadokari が CONTEXT を入れ直すとデバッグレジスタが
 * 消えることがあるので、200ms ごとに全部のスレッドに置き直す
 */
static unsigned long long watch[4];
static int nwatch;
static unsigned long long watch_mask, watch_val;
static struct wthread {
	DWORD pid, tid;
	HANDLE h;
} *wth;
static int nwth, capwth;

static void watch_set(HANDLE th, int running)
{
	if (!nwatch)
		return;
	if (running && SuspendThread(th) == (DWORD)-1)
		return;
	CONTEXT c;
	memset(&c, 0, sizeof c);
	c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	if (GetThreadContext(th, &c)) {
		DWORD64 dr7 = 0;
		DWORD64 *dr[4] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
		for (int i = 0; i < nwatch; i++) {
			*dr[i] = watch[i];
			dr7 |= 1ull << (i * 2) | 1ull << (16 + i * 4) | 3ull << (18 + i * 4); /* 有効、書き込み、4 バイト */
		}
		if ((c.Dr7 & 0xffff00ffull) != dr7 || c.Dr0 != watch[0]) {
			c.Dr7 = dr7;
			c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
			SetThreadContext(th, &c);
		}
	}
	if (running)
		ResumeThread(th);
}

static void watch_add(DWORD pid, DWORD tid, HANDLE h)
{
	if (!nwatch)
		return;
	if (nwth == capwth) {
		capwth = capwth ? capwth * 2 : 256;
		wth = realloc(wth, capwth * sizeof *wth);
	}
	HANDLE d;
	if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS))
		return;
	wth[nwth++] = (struct wthread){pid, tid, d};
	watch_set(d, 0);
}

static void watch_del(DWORD pid, DWORD tid)
{
	for (int i = 0; i < nwth; i++)
		if (wth[i].pid == pid && wth[i].tid == tid) {
			CloseHandle(wth[i].h);
			wth[i] = wth[--nwth];
			return;
		}
}

/* データの見張りの single step なら記録して 1 */
static int watch_hit(const DEBUG_EVENT *ev)
{
	HANDLE th = NULL;
	for (int i = 0; i < nwth; i++)
		if (wth[i].pid == ev->dwProcessId && wth[i].tid == ev->dwThreadId)
			th = wth[i].h;
	if (!th)
		return 0;
	CONTEXT c;
	memset(&c, 0, sizeof c);
	c.ContextFlags = CONTEXT_FULL | CONTEXT_DEBUG_REGISTERS;
	if (!GetThreadContext(th, &c) || !(c.Dr6 & 0xf))
		return 0;
	HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, ev->dwProcessId);
	for (int i = 0; i < nwatch; i++) {
		if (!(c.Dr6 & (1ull << i)))
			continue;
		unsigned v = 0;
		SIZE_T got = 0;
		if (p)
			ReadProcessMemory(p, (void *)watch[i], &v, 4, &got);
		MEMORY_BASIC_INFORMATION mi;
		char name[MAX_PATH] = "";
		unsigned long long ab = 0;
		if (p && VirtualQueryEx(p, (void *)c.Rip, &mi, sizeof mi)) {
			ab = (unsigned long long)mi.AllocationBase;
			if (mi.Type == MEM_IMAGE && GetMappedFileNameA(p, (void *)c.Rip, name, sizeof name)) {
				char *s = strrchr(name, '\\');
				if (s)
					memmove(name, s + 1, strlen(s));
			}
		}
		int bad = watch_mask && ((unsigned long long)v & watch_mask) == watch_val;
		fprintf(stderr, "ydkdbg %lu: %s書き込み %llx = %08x スレッド %lu rip %llx (確保 %llx +%llx %s) rsp %llx\n",
			ev->dwProcessId, bad ? "!!! " : "", watch[i], v, ev->dwThreadId, (unsigned long long)c.Rip, ab,
			(unsigned long long)c.Rip - ab, name, (unsigned long long)c.Rsp);
		if (bad && p) {
			DEBUG_EVENT e2 = *ev;
			e2.u.Exception.dwFirstChance = 1;
			dump(ev->dwProcessId, p, &e2, 0);
		}
	}
	if (p)
		CloseHandle(p);
	c.Dr6 = 0;
	c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	SetThreadContext(th, &c);
	return 1;
}

int main(int argc, char **argv)
{
	const char *w = getenv("YDK_DBG_WATCH");
	for (char *e; w && *w && nwatch < 4; w = *e == ',' ? e + 1 : e) {
		unsigned long long a = strtoull(w, &e, 16);
		if (e == w)
			break;
		watch[nwatch++] = a & ~3ull;
	}
	if (getenv("YDK_DBG_WATCH_MASK"))
		watch_mask = strtoull(getenv("YDK_DBG_WATCH_MASK"), NULL, 16);
	if (getenv("YDK_DBG_WATCH_VAL"))
		watch_val = strtoull(getenv("YDK_DBG_WATCH_VAL"), NULL, 16);
	if (argc < 2)
		return 2;
	DWORD pid = strtoul(argv[1], NULL, 10);
	/* YDK_DBG_LOG に %lu があれば pid を入れる (プロセスごとのファイル。同じファイルだと行が混ざる) */
	const char *log = getenv("YDK_DBG_LOG");
	if (log) {
		char path[MAX_PATH];
		snprintf(path, sizeof path, log, (unsigned long)pid);
		freopen(path, "a", stderr);
	}
	setvbuf(stderr, NULL, _IONBF, 0);
	if (!DebugActiveProcess(pid)) {
		fprintf(stderr, "ydkdbg: %lu に付けられません (err %lu)\n", pid, GetLastError());
		return 1;
	}
	DebugSetProcessKillOnExit(FALSE);
	HANDLE proc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
	/* 付いたプロセスが複製した子 (RtlCloneUserProcess) もデバッグのポートを引き継ぐことがあるので、
	 * イベントはプロセスごとに扱い、全部が終わったら終える */
	int attach_bp = 1, nproc = 0;
	/* YDK_DBG_ALL があれば first chance の例外を全部出す (syscall の int3 なども) */
	int all = getenv("YDK_DBG_ALL") != NULL;
	/* YDK_DBG_QUIET があれば first chance は調べずにすぐ返す (タイミングを変えにくくする。second chance と終了だけ出す) */
	int quiet = getenv("YDK_DBG_QUIET") != NULL;
	(void)proc;
	ULONGLONG last_set = GetTickCount64();
	for (;;) {
		DEBUG_EVENT ev;
		if (nwatch && GetTickCount64() - last_set >= 200) {
			for (int i = 0; i < nwth; i++)
				watch_set(wth[i].h, 1);
			last_set = GetTickCount64();
		}
		if (!WaitForDebugEvent(&ev, nwatch ? 200 : INFINITE)) {
			DWORD e = GetLastError();
			if (nwatch && (e == ERROR_SEM_TIMEOUT || e == WAIT_TIMEOUT))
				continue;
			fprintf(stderr, "ydkdbg %lu: WaitForDebugEvent が失敗しました (err %lu)\n", pid, e);
			return 1;
		}
		DWORD cont = DBG_CONTINUE;
		switch (ev.dwDebugEventCode) {
		case EXCEPTION_DEBUG_EVENT: {
			DWORD code = ev.u.Exception.ExceptionRecord.ExceptionCode;
			if (code == EXCEPTION_BREAKPOINT && attach_bp && ev.dwProcessId == pid) {
				attach_bp = 0; /* DebugActiveProcess が起こすもの */
				break;
			}
			if (code == EXCEPTION_SINGLE_STEP && nwatch && watch_hit(&ev))
				break; /* データの見張り (DBG_CONTINUE) */
			/* 調べもの: 見張りの間、ART の MonitorEnter+617 (libart の 0x71aad9) のアクセス違反なら、その時の見張り先の
			 * 値とスレッドの DR7 を出す */
			if (nwatch && code == EXCEPTION_ACCESS_VIOLATION &&
			    ((unsigned long long)ev.u.Exception.ExceptionRecord.ExceptionAddress & 0xfffff) == 0x1aad9) {
				HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, ev.dwProcessId);
				for (int i = 0; i < nwatch; i++) {
					unsigned v = 0;
					SIZE_T got = 0;
					if (p)
						ReadProcessMemory(p, (void *)watch[i], &v, 4, &got);
					fprintf(stderr, "ydkdbg %lu: MonitorEnter のアクセス違反 スレッド %lu: %llx の値 %08x\n",
						ev.dwProcessId, ev.dwThreadId, watch[i], v);
				}
				for (int i = 0; i < nwth; i++)
					if (wth[i].pid == ev.dwProcessId && wth[i].tid == ev.dwThreadId) {
						CONTEXT c;
						memset(&c, 0, sizeof c);
						c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
						if (GetThreadContext(wth[i].h, &c))
							fprintf(stderr, "ydkdbg %lu:   DR0 %llx DR7 %llx (見張りのスレッド %d 本)\n",
								ev.dwProcessId, (unsigned long long)c.Dr0,
								(unsigned long long)c.Dr7, nwth);
					}
				if (p) {
					dump(ev.dwProcessId, p, &ev, 1);
					CloseHandle(p);
				}
			}
			cont = DBG_EXCEPTION_NOT_HANDLED;
			if (quiet && ev.u.Exception.dwFirstChance)
				break;
			/* アクセス違反は、Windows の DLL や ydkproc の中 (イメージ) で起きたものだけ出す (Linux のコードの
			 * ものは FS base の遅延復元などでふつうに起きる) */
			int in_image = 0;
			if (code == EXCEPTION_ACCESS_VIOLATION && ev.u.Exception.dwFirstChance) {
				HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, ev.dwProcessId);
				MEMORY_BASIC_INFORMATION mi;
				in_image = p && VirtualQueryEx(p, ev.u.Exception.ExceptionRecord.ExceptionAddress, &mi, sizeof mi) &&
					   mi.Type == MEM_IMAGE;
				if (p)
					CloseHandle(p);
			}
			if (!ev.u.Exception.dwFirstChance || in_image || all ||
			    (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_BREAKPOINT && code != 0x406d1388 &&
			     code != DBG_PRINTEXCEPTION_C && code != 0x4001000a /* DBG_PRINTEXCEPTION_WIDE_C */ &&
			     code != EXCEPTION_ILLEGAL_INSTRUCTION /* %gs の書き換えで隠した命令への飛び込み (gs.c) */)) {
				HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, ev.dwProcessId);
				dump(ev.dwProcessId, p, &ev, ev.u.Exception.dwFirstChance && !in_image);
				if (p)
					CloseHandle(p);
			}
			break;
		}
		case CREATE_THREAD_DEBUG_EVENT:
			watch_add(ev.dwProcessId, ev.dwThreadId, ev.u.CreateThread.hThread);
			break;
		case EXIT_THREAD_DEBUG_EVENT:
			watch_del(ev.dwProcessId, ev.dwThreadId);
			break;
		case CREATE_PROCESS_DEBUG_EVENT:
			nproc++;
			watch_add(ev.dwProcessId, ev.dwThreadId, ev.u.CreateProcessInfo.hThread);
			if (nwatch)
				fprintf(stderr, "ydkdbg %lu: 付きました (プロセス %lu、見張り %d 個)\n", pid, ev.dwProcessId, nwatch);
			if (ev.u.CreateProcessInfo.hFile)
				CloseHandle(ev.u.CreateProcessInfo.hFile);
			if (ev.dwProcessId != pid)
				fprintf(stderr, "ydkdbg %lu: 子 %lu も見ます\n", pid, ev.dwProcessId);
			break;
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile)
				CloseHandle(ev.u.LoadDll.hFile);
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			/* Linux の終了コード (0〜255) は出さない。Windows の例外のコードなら出す */
			if (ev.u.ExitProcess.dwExitCode >= 0xc0000000)
				fprintf(stderr, "ydkdbg %lu: 終了コード 0x%08lx\n", ev.dwProcessId,
					ev.u.ExitProcess.dwExitCode);
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			if (--nproc <= 0)
				return 0;
			continue;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
	}
}
