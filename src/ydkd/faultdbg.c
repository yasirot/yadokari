/*
 * Linux のコードの同期的な例外を、デバッガの最初の機会で受ける (LKP_REQ_DEBUG。Go のプロセスが頼む)。
 *
 * Windows は例外を VEH に渡す前に、例外の記録 (CONTEXT、EXCEPTION_RECORD、XSAVE の領域。1.4〜4KB) を
 * その時の rsp の下に積む。Go のゴルーチンのスタックは 2KB からで、Go が rsp の下に保証する余白は 800 バイト
 * ほどしかない。そこで nil 参照のアクセス違反が起きると、記録が下にはみ出して隣のゴルーチンのスタックの上端を
 * 壊す (net/http の試験の GC が「traceback did not unwind completely」で落ちた。fmt は nil の *url.URL などの
 * String の panic を recover して <nil> と出すので、ふつうのプログラムでも起きる)。
 *
 * デバッガが付いていると、カーネルはユーザーのスタックに書く前にデバッガへ知らせる (最初の機会)。ここで受けて、
 * 非同期の配送 (runtime/signal.c の try_interrupt) と同じく、スレッドを処理用のスタックの上の int3
 * (lkr_dbg_sigtrap) に向け、元のレジスタと例外の情報 (struct lkp_dbgfault) をそのスタックに書いて続ける。
 * ydkproc の VEH はそれを元の場所で起きた例外として扱う (runtime/trap.c)。記録は処理用のスタックに積まれる。
 *
 * - 頼んだプロセスごとにデバッガのスレッドを1つ作る (デバッグのイベントは DebugActiveProcess を呼んだスレッドに
 *   届く)。fork の子 (RtlCloneUserProcess) がデバッグのポートを引き継いだら、そのイベントも同じスレッドに来る。
 *   中身は親のコピーなので、同じ情報 (TEB の位置、番地) で扱う。プロセスが全部終わったらスレッドも終わる
 * - 受けるのは、Linux のコード (私有のコミットされたメモリ) で Linux のスタックの上で起きたアクセス違反などの
 *   例外と int3 だけ。書き換えた syscall 命令の int3 (cc 90。rt_sigreturn はシグナルのスタックの上)、ydkproc の中の
 *   例外、処理用のスタックの上の例外は、これまでどおり VEH に任せる (DBG_EXCEPTION_NOT_HANDLED)
 * - デバッグのイベントの間はプロセスのスレッドが全部止まるので、監視スレッド (try_interrupt) と同時に
 *   書き換えることは無い。監視スレッドが先にスレッドを向け直していたら (例外の番地と rip が違う)、そのまま
 *   続けて元の命令でもう一度例外を起こさせる
 * - ydkd が終わってもプロセスを道連れにしない (DebugSetProcessKillOnExit(FALSE))
 */
#include <windows.h>
#include <winternl.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "ydkd.h"
#include "../runtime/runtime.h"

struct dproc {
	DWORD pid;
	HANDLE h;      /* CREATE_PROCESS のイベントのハンドル (システムが閉じる) */
	int seen_bp;   /* 付けたときのブレークポイント (DbgUiRemoteBreakin) を見た */
};

/* 頼んだサーバースレッドとデバッガのスレッドの受け渡し。両方が手放したら解放する */
struct dreq {
	HANDLE done;   /* 付け終わった (成功でも失敗でも) */
	long result;
	volatile LONG refs;
};

struct dbg {
	DWORD pid;
	u64 teb_off, trap, kstack_size;
	struct dreq *rq;
	struct dproc procs[64];
	int nprocs;
};

static void dreq_put(struct dreq *rq)
{
	if (InterlockedDecrement(&rq->refs) == 0) {
		CloseHandle(rq->done);
		free(rq);
	}
}

typedef NTSTATUS(NTAPI *NtQueryInformationThread_t)(HANDLE, int, PVOID, ULONG, PULONG);

struct tbi {
	NTSTATUS exit_status;
	PVOID teb;
	CLIENT_ID cid;
	ULONG_PTR affinity;
	LONG priority, base_priority;
};

static u64 teb_of(HANDLE th)
{
	static NtQueryInformationThread_t q;
	if (!q)
		q = (NtQueryInformationThread_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
	struct tbi b;
	if (!q || q(th, 0 /* ThreadBasicInformation */, &b, sizeof b, NULL) < 0)
		return 0;
	return (u64)b.teb;
}

static struct dproc *find(struct dbg *d, DWORD pid)
{
	for (int i = 0; i < d->nprocs; i++)
		if (d->procs[i].pid == pid)
			return &d->procs[i];
	return NULL;
}

/* 受ける例外か (Linux のコードの命令が起こすもの) */
static int fault_code(DWORD code)
{
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_UNDERFLOW:
	case EXCEPTION_FLT_INEXACT_RESULT:
	case EXCEPTION_FLT_DENORMAL_OPERAND:
	case EXCEPTION_FLT_STACK_CHECK:
		return 1;
	}
	return 0;
}

/* rsp の下 16KB (Windows が例外の記録を積む所。XSAVE を含めて数 KB) が全部コミット済みか */
static int stack_committed(HANDLE h, u64 rsp)
{
	for (u64 a = (rsp - (16 << 10)) & ~0xfffull; a < rsp;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQueryEx(h, (void *)a, &mi, sizeof mi) || mi.State != MEM_COMMIT)
			return 0;
		a = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}

static DWORD on_exception(struct dbg *d, struct dproc *p, const DEBUG_EVENT *ev)
{
	const EXCEPTION_RECORD *er = &ev->u.Exception.ExceptionRecord;
	/* DebugActiveProcess が起こすもの (DbgUiRemoteBreakin のスレッドの ntdll!DbgBreakPoint)。付けた直後に Linux の
	 * スレッドの例外 (遅延コミットのページに触ったなど) が先に来ることがあり、それを向けた先の lkr_dbg_sigtrap の
	 * int3 を「最初の int3」として飛ばすと ud2 に進んで SIGILL になっていた。番地で見分ける (ntdll はどのプロセス
	 * でも同じ番地) */
	static void *dbgbp;
	if (!dbgbp)
		dbgbp = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "DbgBreakPoint");
	if (er->ExceptionCode == EXCEPTION_BREAKPOINT && !p->seen_bp &&
	    (!dbgbp || er->ExceptionAddress == dbgbp)) {
		p->seen_bp = 1;
		return DBG_CONTINUE;
	}
	int bp = er->ExceptionCode == EXCEPTION_BREAKPOINT, sc = 0;
	if (!ev->u.Exception.dwFirstChance || !(fault_code(er->ExceptionCode) || bp))
		return DBG_EXCEPTION_NOT_HANDLED;
	if (bp) {
		/* int3 のうち、書き換えた syscall 命令 (cc 90) は VEH に任せる (rt_sigreturn はシグナルのスタックの上、
		 * それ以外の syscall はほとんど速い経路)。Go の debugCall などの int3 はゴルーチンのスタックの上で起きる */
		u8 ins[2] = {0};
		if (!ReadProcessMemory(p->h, er->ExceptionAddress, ins, 2, NULL))
			return DBG_EXCEPTION_NOT_HANDLED;
		sc = ins[0] == 0xcc && ins[1] == 0x90;
	}
	HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
			       ev->dwThreadId);
	if (!th)
		return DBG_EXCEPTION_NOT_HANDLED;
	DWORD cont = DBG_EXCEPTION_NOT_HANDLED;
	CONTEXT c;
	memset(&c, 0, sizeof c);
	c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	MEMORY_BASIC_INFORMATION mi;
	u64 teb, top = 0;
	if (!GetThreadContext(th, &c))
		goto out;
	/* int3 では、デバッガが読むスレッドの rip は int3 の次 (例外の番地 + 1) を指す。VEH と同じく int3 そのものに
	 * 直して扱う (これまでは向け直されたと見て VEH に任せてしまい、Go の debugCall の int3 で Windows が例外の
	 * 記録をゴルーチンのスタックに積んで、隣のスタックを壊していた) */
	if (bp && c.Rip == (u64)er->ExceptionAddress + 1)
		c.Rip = (u64)er->ExceptionAddress;
	if (c.Rip != (u64)er->ExceptionAddress) {
		/* 監視スレッドが先に向け直した (lkr_async_sigtrap)。それが戻した後、元の命令でもう一度起きる。
		 * int3 は飛ばしてしまわないよう VEH に任せる */
		if (!bp)
			cont = DBG_CONTINUE;
		goto out;
	}
	/* syscall の int3 は、rsp の下 (例外の記録を積む所) がコミット済みなら VEH に任せる。ydkproc の遅延コミット
	 * (runtime/sys.c) で予約だけのページがあると、Windows が記録を積めずにプロセスごと終わるので、ほかの例外と
	 * 同じく処理用のスタックに移す (VEH は元の場所の int3 として syscall を処理する) */
	if (sc && stack_committed(p->h, c.Rsp))
		goto out;
	/* Linux のコード (ydkproc の is_linux_code と同じく、Windows のイメージ (MEM_IMAGE) でないコミットされたメモリ)。
	 * 実行ファイルとライブラリは読むだけの区画のビュー (MEM_MAPPED) のこともある。前は MEM_PRIVATE だけを見ていて、
	 * ビューで写した Go の実行ファイル (docker の CLI。elf.c の load_mmap) の例外を受け流し、Windows が例外の記録を
	 * ゴルーチンのスタックに積んで隣のゴルーチンを壊した (GC の「unexpected return pc」「traceback did not unwind completely」) */
	if (!VirtualQueryEx(p->h, (void *)c.Rip, &mi, sizeof mi) || mi.Type == MEM_IMAGE || mi.State != MEM_COMMIT)
		goto out;
	/* Linux のスレッドの処理用のスタック (TEB の TLS の枠に上端)。無ければ ydkproc のスレッド */
	teb = teb_of(th);
	if (!teb || !ReadProcessMemory(p->h, (void *)(teb + d->teb_off), &top, 8, NULL) || !top)
		goto out;
	if (c.Rsp <= top && c.Rsp > top + 64 - d->kstack_size)
		goto out; /* 処理用のスタックの上 (ydkproc の処理の中) */
	struct lkp_dbgfault f = {
		LKP_DBGFAULT_MAGIC, er->ExceptionCode, (u64)er->ExceptionAddress,
		er->NumberParameters > 0 ? er->ExceptionInformation[0] : 0,
		er->NumberParameters > 1 ? er->ExceptionInformation[1] : 0,
		c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi,
		c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15,
		c.Rip, c.EFlags,
	};
	u64 rec = (top - 128 - sizeof f) & ~15ull;
	if (!WriteProcessMemory(p->h, (void *)rec, &f, sizeof f, NULL))
		goto out;
	c.Rsp = rec - 8; /* VEH の入口と同じく rsp + 8 が 16 の倍数。[rsp + 8] が記録 */
	c.Rip = d->trap;
	/* rip と rsp だけを書き換える。整数のレジスタは古い値が返ることがあり (runtime/signal.c の sig_async_restore)、
	 * 書き戻すとそれで上書きしてしまう。VEH は int3 のときのレジスタをそのまま使う (記録の整数のレジスタは見ない) */
	c.ContextFlags = CONTEXT_CONTROL;
	if (SetThreadContext(th, &c))
		cont = DBG_CONTINUE;
out:
	CloseHandle(th);
	return cont;
}

static DWORD WINAPI dbg_thread(void *arg)
{
	struct dbg *d = arg;
	struct dreq *rq = d->rq;
	int ok = DebugActiveProcess(d->pid);
	rq->result = ok ? 0 : -(long)GetLastError();
	if (ok)
		DebugSetProcessKillOnExit(FALSE);
	SetEvent(rq->done);
	dreq_put(rq);
	if (!ok) {
		free(d);
		return 0;
	}
	d->nprocs = 1;
	d->procs[0].pid = d->pid;
	DEBUG_EVENT ev;
	while (d->nprocs > 0 && WaitForDebugEvent(&ev, INFINITE)) {
		DWORD cont = DBG_CONTINUE;
		struct dproc *p = find(d, ev.dwProcessId);
		switch (ev.dwDebugEventCode) {
		case CREATE_PROCESS_DEBUG_EVENT:
			if (ev.u.CreateProcessInfo.hFile)
				CloseHandle(ev.u.CreateProcessInfo.hFile);
			if (!p && d->nprocs < (int)(sizeof d->procs / sizeof d->procs[0])) {
				/* fork の子がデバッグのポートを引き継いだ (中身は親のコピー。付けたときのブレークポイントは無い) */
				p = &d->procs[d->nprocs++];
				p->pid = ev.dwProcessId;
				p->seen_bp = 1;
			}
			if (p)
				p->h = ev.u.CreateProcessInfo.hProcess;
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			if (p)
				*p = d->procs[--d->nprocs];
			break;
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile)
				CloseHandle(ev.u.LoadDll.hFile);
			break;
		case EXCEPTION_DEBUG_EVENT:
			cont = p && p->h ? on_exception(d, p, &ev) : DBG_EXCEPTION_NOT_HANDLED;
			break;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
	}
	free(d);
	return 0;
}

long long debug_request(struct server *s, const long long *a)
{
	if (getenv("YDK_NODEBUG"))
		return 0;
	DWORD pid = GetProcessId(s->proc);
	if (!pid || !a[0] || !a[1] || !a[2])
		return -22;
	struct dreq *rq = calloc(1, sizeof *rq);
	struct dbg *d = calloc(1, sizeof *d);
	rq->done = CreateEventA(NULL, TRUE, FALSE, NULL);
	rq->refs = 2;
	rq->result = -1;
	d->pid = pid;
	d->teb_off = (u64)a[0];
	d->trap = (u64)a[1];
	d->kstack_size = (u64)a[2];
	d->rq = rq;
	HANDLE t = rq->done ? CreateThread(NULL, 64 << 10, dbg_thread, d, 0, NULL) : NULL;
	if (!t) {
		if (rq->done)
			CloseHandle(rq->done);
		free(rq);
		free(d);
		return -12;
	}
	CloseHandle(t);
	/* 付け終わるまで待つ (ydkproc は返事を待っている間は Linux のコードを動かさない) */
	WaitForSingleObject(rq->done, 10000);
	long r = rq->result;
	dreq_put(rq);
	if (r < 0 && lkr_verbose)
		lkr_log("tid %ld: デバッガを付けられません (%ld)", s->tid, -r);
	else if (lkr_verbose)
		lkr_log("tid %ld: デバッガを付けました (pid %lu)", s->tid, (unsigned long)pid);
	return r < 0 ? -1 : 0;
}
