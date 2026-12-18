/*
 * 例外処理 (VEH)。
 *
 * - int3 (書き換えた syscall 命令) を受けて sys_call に渡す。Linux の syscall と同じく、
 *   戻り値を rax に、戻り先を rcx に、rflags を r11 に入れて次の命令から再開する
 * - FS base の遅延復元: Windows はコンテキストスイッチで FS base を 0 に戻す。
 *   %fs を使う命令がアクセス違反になったら、スレッドごとに覚えている値を wrfsbase して再実行する
 *   (internal/history/phase0.md 実験2)
 * - syscall から戻るとき、rt_sigreturn、速い経路と非同期の印 (lkr_*_sigtrap) で、シグナルを配送する (signal.c)
 * - それ以外の Linux コードの例外はシグナルとして配送し、ハンドラが無ければそのシグナルで死ぬ
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "runtime.h"
#include "../lkp.h"

static DWORD tls_fs = TLS_OUT_OF_INDEXES;
static DWORD tls_kstack = TLS_OUT_OF_INDEXES;
static const struct linux_image *image;

/* --- 処理用のスタック ------------------------------------------------------------
 * Linux のスタックの上で ydkproc の C のコード (syscall の処理、シグナルの配送) を動かすと、小さなスタック
 * (Go のゴルーチンは 2KB から、nosplit の関数が保証する余白は 800 バイト程度) の下にはみ出して隣の
 * メモリを壊す。Linux のカーネルが自分のスタックで syscall を処理するのと同じく、スレッドごとのスタックに
 * 移ってから処理する。速い経路の asm は TEB の TLS の枠 (gs:0x1480 + 8 * 番号) から上端を読む
 */
u32 lkr_kstack_teb, lkr_fs_teb, lkr_scratch_teb;
static DWORD tls_scratch = TLS_OUT_OF_INDEXES;

/* TLS の枠 (FS base、処理用のスタック、g の書き込みのスタブの作業用) を取る (何度呼んでもよい)。速い経路の
 * asm が読める枠 (TlsSlots の 64 個) なら 1 */
int kstack_tls_init(void)
{
	if (tls_scratch == TLS_OUT_OF_INDEXES) {
		tls_scratch = TlsAlloc();
		if (tls_scratch < 64)
			lkr_scratch_teb = 0x1480 + 8 * tls_scratch;
	}
	if (tls_fs == TLS_OUT_OF_INDEXES) {
		tls_fs = TlsAlloc();
		if (tls_fs < 64)
			lkr_fs_teb = 0x1480 + 8 * tls_fs;
	}
	if (tls_kstack == TLS_OUT_OF_INDEXES) {
		tls_kstack = TlsAlloc();
		if (tls_kstack < 64)
			lkr_kstack_teb = 0x1480 + 8 * tls_kstack;
	}
	return lkr_kstack_teb != 0;
}

int kstack_alloc(struct lthread *t)
{
	t->kstack = VirtualAlloc(NULL, KSTACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	return t->kstack ? 0 : -1;
}

void kstack_free(struct lthread *t)
{
	if (t->kstack)
		VirtualFree(t->kstack, 0, MEM_RELEASE);
	t->kstack = NULL;
}

void kstack_enter(struct lthread *t)
{
	if (tls_kstack != TLS_OUT_OF_INDEXES)
		TlsSetValue(tls_kstack, t && t->kstack ? t->kstack + KSTACK_SIZE - 64 : NULL);
	/* Windows の __chkstk (4KB を超えるフレーム。msvcrt の vsnprintf など) は、新しい rsp が TEB の
	 * StackLimit より下だと StackLimit から1ページずつ触って (ガードページを進めて) いく。処理用のスタック、
	 * Linux のスタック、Go のゴルーチンのスタックは互いに離れていて、間の確保されていないページを踏んで
	 * 落ちる。どのスタックも最初から確保してある (ガードページで伸ばさない) ので、StackLimit を下限にして
	 * 触らせない */
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib));
	tib->StackLimit = (void *)0x10000;
}

u64 kstack_top(void)
{
	return tls_kstack == TLS_OUT_OF_INDEXES ? 0 : (u64)TlsGetValue(tls_kstack);
}

/* rsp が呼んだスレッドの処理用のスタックの中か */
static int on_kstack(u64 top)
{
	u64 sp = (u64)__builtin_frame_address(0);
	return sp <= top && sp > top + 64 - KSTACK_SIZE;
}

/*
 * 処理用のスタックから、中で SEH や C++ の例外を投げて自分で受ける Windows の DLL (WHP の WinHvPlatform.dll など) を
 * 呼ぶ間だけ、TEB の StackBase を処理用のスタックの上端まで広げる。Windows は例外の受け手を探すとき、フレームが
 * StackLimit〜StackBase の中にあるかを確かめ、外なら探すのをやめる。StackBase は Linux のスタックか Windows の
 * スタックの上端 (thread.c の set_stack_bounds) で、別に確保した処理用のスタックはその上にあることがあり、受け手が
 * 見つからずに ydkproc ごと終わった (/dev/kvm の KVM_RUN でゲストが予約だけのページに触ったとき、0xe06d7363)。
 * いつも広げると、StackBase をこのスレッドの Windows のスタックの範囲として読むもの (sys.c の pvm_touchable) が
 * 狂うので、呼ぶ間だけにする。kstack_seh_leave には返した値を渡す
 */
void *kstack_seh_enter(void)
{
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib));
	void *old = tib->StackBase;
	u64 top = kstack_top();
	if (top && on_kstack(top) && (u64)old < top + 64)
		tib->StackBase = (void *)(top + 64);
	return old;
}

void kstack_seh_leave(void *old)
{
	NT_TIB *tib;
	__asm__("mov %%gs:0x30, %0" : "=r"(tib));
	tib->StackBase = old;
}

/* fn(arg) を sp (16 バイト境界) のスタックで呼ぶ (rcx = arg, rdx = fn, r8 = sp) */
LONG lkr_call_on_stack(void *arg, LONG (*fn)(void *), u64 sp);
__asm__(".text\n"
	".globl lkr_call_on_stack\n"
	"lkr_call_on_stack:\n"
	"	push %rbp\n"
	"	mov %rsp, %rbp\n"
	"	mov %r8, %rsp\n"
	"	sub $32, %rsp\n" /* 影の領域 */
	"	call *%rdx\n"
	"	mov %rbp, %rsp\n"
	"	pop %rbp\n"
	"	ret\n");

static inline u64 rdfsbase(void)
{
	u64 v;
	__asm__ volatile("rdfsbase %0" : "=r"(v));
	return v;
}

static inline void wrfsbase(u64 v)
{
	__asm__ volatile("wrfsbase %0" : : "r"(v) : "memory");
}

void trap_set_fsbase(u64 v)
{
	TlsSetValue(tls_fs, (void *)v);
	wrfsbase(v);
	lk_ptrace_fsbase(v); /* トレーサーに見せる (PTRACE_GETREGS の fs_base。gdb はスレッドの TLS を見る) */
}

u64 trap_get_fsbase(void)
{
	return (u64)TlsGetValue(tls_fs);
}

void trap_reset_thread(void)
{
	wrfsbase(0);
	TlsSetValue(tls_fs, NULL);
	if (tls_kstack != TLS_OUT_OF_INDEXES)
		TlsSetValue(tls_kstack, NULL);
}

void trap_exit_thread(int code)
{
	trap_reset_thread();
	ExitThread(code);
}

/* Linux のコード (読み込んだ ELF、mmap(PROT_EXEC) した共有ライブラリ) の中か */
static int in_image(u64 ip)
{
	return elf_in_code(ip);
}

/* 命令の先頭 (最大4個のプレフィックス) に FS セグメントプレフィックス 0x64 があるか */
static int has_fs_prefix(const u8 *p)
{
	u8 ip[5];
	if (uc_copy(ip, p, 5) < 0) /* 実行できない番地に飛んだときなど */
		return 0;
	for (int i = 0; i < 5; i++) {
		u8 b = ip[i];
		if (b == 0x64)
			return 1;
		if (b == 0x66 || b == 0x67 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x3e ||
		    b == 0x26 || b == 0x36 || b == 0x65 || b == 0xf0 || (b & 0xf0) == 0x40)
			continue;
		return 0;
	}
	return 0;
}

/* 速い経路と非同期の配送で使う int3 (この番地の int3 は VEH が扱う) */
__asm__(".text\n"
	".globl lkr_async_sigtrap\n"
	"lkr_async_sigtrap:\n"
	"	int3\n"
	"	ud2\n");

/* ydkd のデバッガ (ydkd/faultdbg.c) が、Linux のコードで起きた例外のスレッドをここに向ける。rsp は処理用の
 * スタックの上で、[rsp + 8] に struct lkp_dbgfault (元のレジスタと例外の情報) がある */
__asm__(".text\n"
	".globl lkr_dbg_sigtrap\n"
	"lkr_dbg_sigtrap:\n"
	"	int3\n"
	"	ud2\n");

/*
 * Go のコードを読み込んだプロセスは、Linux のコードの同期的な例外 (nil 参照など) を ydkd のデバッガに最初の
 * 機会で受けてもらう。Windows は例外の記録を VEH の前に rsp の下に積むので、ゴルーチンのスタックの下端の近くで
 * 起きると隣のゴルーチンのスタックを壊す。デバッガは記録が積まれる前にスレッドを処理用のスタックに移す
 */
static int debugged; /* デバッガが付いた (fork の子はデバッグのポートを引き継ぐ) */

void trap_debug_request(void)
{
	static int requested;
	if (requested || !kstack_tls_init() || getenv("YDK_DBG") || getenv("YDK_NODEBUG"))
		return;
	requested = 1;
	i64 r = lk_debug_me(lkr_kstack_teb, (u64)lkr_dbg_sigtrap, KSTACK_SIZE);
	debugged = r == 0;
	if (lkr_verbose)
		lkr_log("デバッガに例外を受けてもらいます: %lld", (long long)r);
}

/*
 * いまデバッガが付いているか。頼んだだけでは足りない: fork の子は debugged を受け継ぐが、デバッグのポートは
 * 受け継がないことがある (Firefox の fork server の子。付いていないのに mem_commit_stack がスタックのコミットを
 * 飛ばし、使い回したスタックで例外の記録を積めずにプロセスごと落ちていた)
 */
int trap_debugged(void)
{
	BOOL on = FALSE;
	return debugged && CheckRemoteDebuggerPresent(GetCurrentProcess(), &on) && on;
}

/*
 * lkr_dbg_sigtrap の int3: 記録から元の状態と例外を作り直す。c と er を書き換える。デバッガが書き換えるのは rip と rsp
 * だけなので、ほかのレジスタは c (int3 のときの値) のままにする (GetThreadContext の整数のレジスタは古い値が返ることが
 * ある。signal.c の sig_async_restore)
 */
static void dbg_fault_restore(CONTEXT *c, EXCEPTION_RECORD *er)
{
	const struct lkp_dbgfault *f = (const struct lkp_dbgfault *)(c->Rsp + 8);
	memset(er, 0, sizeof *er);
	er->ExceptionCode = (DWORD)f->code;
	er->ExceptionAddress = (void *)f->addr;
	er->NumberParameters = 2;
	er->ExceptionInformation[0] = f->info0;
	er->ExceptionInformation[1] = f->info1;
	c->Rip = f->rip, c->EFlags = (DWORD)f->eflags;
	c->Rsp = f->rsp;
}

static LONG resume(void)
{
	/* 待ちが入るとコンテキストスイッチで FS base が消えているので、戻る前に入れ直す */
	u64 fs = trap_get_fsbase();
	if (fs)
		wrfsbase(fs);
	return EXCEPTION_CONTINUE_EXECUTION;
}

/* Windows の例外を Linux のシグナルと si_code にする */
static int map_exception(EXCEPTION_RECORD *er, int *code, u64 *addr, const char **name)
{
	*addr = (u64)er->ExceptionAddress;
	switch (er->ExceptionCode) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_STACK_OVERFLOW: {
		*addr = er->ExceptionInformation[1];
		MEMORY_BASIC_INFORMATION mi;
		/* 何も無い所なら SEGV_MAPERR、保護の違反なら SEGV_ACCERR */
		*code = VirtualQuery((void *)*addr, &mi, sizeof mi) && mi.State == MEM_COMMIT ? 2 : 1;
		*name = "SIGSEGV";
		return 11;
	}
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
		*code = 1;
		*name = "SIGBUS";
		return 7;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		*code = 1; /* ILL_ILLOPC */
		*name = "SIGILL";
		return 4;
	case EXCEPTION_PRIV_INSTRUCTION:
		*code = 5; /* ILL_PRVOPC */
		*name = "SIGILL";
		return 4;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
		*code = 1; /* FPE_INTDIV */
		*name = "SIGFPE";
		return 8;
	case EXCEPTION_INT_OVERFLOW:
		*code = 2;
		*name = "SIGFPE";
		return 8;
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_UNDERFLOW:
	case EXCEPTION_FLT_INEXACT_RESULT:
		*code = 0;
		*name = "SIGFPE";
		return 8;
	case EXCEPTION_BREAKPOINT:
		/* Linux の int3 は do_trap の force_sig で SI_KERNEL、si_addr は 0 */
		*code = 0x80;
		*addr = 0;
		*name = "SIGTRAP";
		return 5;
	case EXCEPTION_SINGLE_STEP:
		*code = 2; /* TRAP_TRACE */
		*name = "SIGTRAP";
		return 5;
	}
	*code = 0;
	*name = "SIGSEGV";
	return 11;
}

static int in_pe_image(u64 ip)
{
	MEMORY_BASIC_INFORMATION mi;
	return VirtualQuery((void *)ip, &mi, sizeof mi) && mi.Type == MEM_IMAGE;
}

/*
 * 無効なハンドルを使った (STATUS_INVALID_HANDLE)。AppContainer の ydkproc は厳しいハンドルの確かめで例外になり、
 * プロセスが落ちる (ydkd の sandbox.c)。どこから使ったかの手がかりに、呼び出しの番地を出す (モジュールの先頭からの
 * ずれは、ntdll と kernelbase の公開している関数の一覧と照らして読む)。CONTEXT をコピーするので、処理用のスタックか
 * Windows のスレッドのスタックで呼ぶ
 */
static void log_invalid_handle(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode != 0xC0000008)
		return;
	CONTEXT c = *ep->ContextRecord;
	u64 fr[12] = {0}, base = (u64)GetModuleHandleA(NULL), nt = (u64)GetModuleHandleA("ntdll.dll"),
	    kb = (u64)GetModuleHandleA("kernelbase.dll");
	for (int i = 0; i < 12; i++) {
		fr[i] = c.Rip;
		u64 ib;
		PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &ib, NULL);
		if (!f)
			break;
		void *hd;
		u64 ef;
		RtlVirtualUnwind(0, ib, c.Rip, f, &c, &hd, &ef, NULL);
	}
	lkr_log("無効なハンドルを使いました: ydkproc %llx ntdll %llx kernelbase %llx pid %lu tid %lu 呼び出し %llx %llx %llx %llx %llx "
		"%llx %llx %llx %llx %llx %llx %llx",
		base, nt, kb, GetCurrentProcessId(), GetCurrentThreadId(), fr[0], fr[1], fr[2], fr[3], fr[4], fr[5], fr[6],
		fr[7], fr[8], fr[9], fr[10], fr[11]);
}

/* i386 のプログラムの例外: レジスタと、スタックにあるファイルの写像を指す 32 ビットの値 (戻り先の候補) */
static void log_ia32_fault(CONTEXT *c)
{
	char nm[64];
	u64 off;
	if (maps_lookup((u32)c->Rip, nm, sizeof nm, &off))
		lkr_log("  eip は %s+0x%llx", nm, (unsigned long long)off);
	lkr_log("  eax=0x%x ebx=0x%x ecx=0x%x edx=0x%x esi=0x%x edi=0x%x ebp=0x%x esp=0x%x", (u32)c->Rax, (u32)c->Rbx,
		(u32)c->Rcx, (u32)c->Rdx, (u32)c->Rsi, (u32)c->Rdi, (u32)c->Rbp, (u32)c->Rsp);
	u32 st[512] = {0};
	uc_copy(st, (void *)(uintptr_t)(u32)c->Rsp, sizeof st);
	for (int k = 0, shown = 0; k < 512 && shown < 16; k++) {
		if (st[k] <= 0x10000)
			continue;
		if (maps_lookup(st[k], nm, sizeof nm, &off) && nm[0]) {
			u8 b[8] = {0};
			uc_copy(b, (void *)(uintptr_t)(st[k] - 8), 8);
			lkr_log("  [esp+0x%x] 0x%x %s+0x%llx (前 %02x %02x %02x %02x %02x %02x %02x %02x)", k * 4, st[k], nm,
				(unsigned long long)off, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
			shown++;
		}
	}
}

/* Linux のコードの例外 (シグナルにして送るか、それで終わる): 調べるときの手がかりとして、領域、命令、レジスタ、
 * スタックにあるファイルの写像を指す値 (戻り先の候補) を出す */
static void log_linux_fault(CONTEXT *c, u64 ip, u64 addr, DWORD code, int scode, const char *name, const char *what)
{
	MEMORY_BASIC_INFORMATION mi = {0};
	VirtualQuery((void *)addr, &mi, sizeof mi);
	u8 b[16] = {0};
	uc_copy(b, (void *)ip, sizeof b);
	lkr_log("%s %s (例外 0x%08lx、si_code %d) rip=0x%llx rsp=0x%llx addr=0x%llx (状態 0x%lx 保護 0x%lx "
		"種類 0x%lx) gs=0x%llx fs=0x%llx 命令 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
		name, what, (unsigned long)code, scode, (unsigned long long)ip, (unsigned long long)c->Rsp,
		(unsigned long long)addr, mi.State, mi.Protect, mi.Type, (unsigned long long)gs_get(),
		(unsigned long long)trap_get_fsbase(), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
		b[11]);
	char nm[64];
	u64 off;
	if (maps_lookup(ip, nm, sizeof nm, &off))
		lkr_log("  rip は %s+0x%llx", nm, (unsigned long long)off);
	lkr_log("  rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx rsi=0x%llx rdi=0x%llx rbp=0x%llx",
		(unsigned long long)c->Rax, (unsigned long long)c->Rbx, (unsigned long long)c->Rcx,
		(unsigned long long)c->Rdx, (unsigned long long)c->Rsi, (unsigned long long)c->Rdi, (unsigned long long)c->Rbp);
	u64 st[256] = {0};
	uc_copy(st, (void *)c->Rsp, sizeof st);
	for (int k = 0, shown = 0; k < 256 && shown < 16; k++) {
		if (st[k] <= 0x10000)
			continue;
		HMODULE hm = NULL;
		char mod[MAX_PATH];
		if (in_pe_image(st[k]) &&
		    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				       (const char *)st[k], &hm) &&
		    GetModuleFileNameA(hm, mod, sizeof mod)) {
			lkr_log("  [rsp+0x%x] %s+0x%llx", k * 8, strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod,
				(unsigned long long)(st[k] - (u64)hm));
			shown++;
		} else if (maps_lookup(st[k], nm, sizeof nm, &off) && nm[0]) {
			lkr_log("  [rsp+0x%x] %s+0x%llx", k * 8, nm, (unsigned long long)off);
			shown++;
		}
	}
	if (lkr_cur)
		lkr_log("  in_sys %d in_kvm %p 処理用のスタックの上端 0x%llx", (int)lkr_cur->in_sys, lkr_cur->in_kvm,
			(unsigned long long)kstack_top());
}

/*
 * Windows の DLL の中で落ちた (native_gpu の D3D12 など)。触った番地の領域 (状態、種類、割り当ての先頭、写したファイル)
 * と、呼び出しの元をモジュールの名前とずれで出す
 */
DWORD WINAPI K32GetMappedFileNameA(HANDLE, LPVOID, LPSTR, DWORD);

static void log_pe_fault(EXCEPTION_POINTERS *ep)
{
	u64 addr = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
	MEMORY_BASIC_INFORMATION mi = {0};
	char file[MAX_PATH] = "";
	if (addr && VirtualQuery((void *)addr, &mi, sizeof mi))
		K32GetMappedFileNameA(GetCurrentProcess(), (void *)addr, file, sizeof file);
	lkr_log("  addr の領域: 状態 0x%lx 種類 0x%lx 保護 0x%lx 割り当ての先頭 0x%llx 大きさ 0x%llx %s", mi.State, mi.Type,
		mi.Protect, (unsigned long long)(u64)mi.AllocationBase, (unsigned long long)mi.RegionSize, file);
	CONTEXT c = *ep->ContextRecord;
	for (int i = 0; i < 16; i++) {
		char mod[MAX_PATH] = "?";
		HMODULE hm = NULL;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				       (const char *)c.Rip, &hm))
			GetModuleFileNameA(hm, mod, sizeof mod);
		lkr_log("  呼び出し %d: 0x%llx %s+0x%llx", i, (unsigned long long)c.Rip,
			strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)(c.Rip - (u64)hm));
		u64 ib;
		PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &ib, NULL);
		if (!f)
			break;
		void *hd;
		u64 ef;
		RtlVirtualUnwind(0, ib, c.Rip, f, &c, &hd, &ef, NULL);
		if (!c.Rip)
			break;
	}
}

/* log_native_av の 1 行: 番地 a の Windows の領域と、Linux の写像 (ファイルなら名前とずれ、遅延コミットの範囲か) */
static void log_region(const char *tag, u64 a)
{
	MEMORY_BASIC_INFORMATION mi = {0};
	char file[MAX_PATH] = "", nm[96] = "";
	u64 off = 0;
	if (!VirtualQuery((void *)a, &mi, sizeof mi)) {
		lkr_log("  %s 0x%llx: VirtualQuery に失敗", tag, (unsigned long long)a);
		return;
	}
	if (mi.Type == MEM_MAPPED || mi.Type == MEM_IMAGE)
		K32GetMappedFileNameA(GetCurrentProcess(), (void *)a, file, sizeof file);
	if (!maps_lookup(a, nm, sizeof nm, &off))
		nm[0] = 0;
	MEMORY_BASIC_INFORMATION lm;
	int lazy = mem_query(a, &lm) && lm.State == MEM_COMMIT && mi.State == MEM_RESERVE;
	lkr_log("  %s 0x%llx: 領域 0x%llx+0x%llx 状態 0x%lx 種類 0x%lx 保護 0x%lx (割り当て 0x%llx)%s %s", tag,
		(unsigned long long)a, (unsigned long long)(u64)mi.BaseAddress, (unsigned long long)mi.RegionSize, mi.State,
		mi.Type, mi.Protect, (unsigned long long)(u64)mi.AllocationBase, lazy ? " 遅延コミットの範囲" : "", file);
	if (nm[0])
		lkr_log("    Linux のマップ: %s+0x%llx", nm, (unsigned long long)off);
}

/*
 * native_gpu で Linux のコードが呼んだ Windows の DLL (D3D12 と UMD) の中のアクセス違反。SEH に任せる前に、触った番地と
 * よく使うレジスタの指す所が何だったかを出す (2026-12-01: AMD の UMD が CreatePipelineState の中の memcpy で、渡された
 * 大きさの途中の読めないページに当たって system_server が落ちた。前の報告には r8 (大きさ) も領域も無かった)。最初の数回だけ
 */
static void log_native_av(EXCEPTION_POINTERS *ep)
{
	static volatile LONG n;
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || ep->ExceptionRecord->NumberParameters < 2 ||
	    InterlockedIncrement(&n) > 4)
		return;
	CONTEXT *c = ep->ContextRecord;
	u64 a = ep->ExceptionRecord->ExceptionInformation[1];
	char mod[MAX_PATH] = "?";
	HMODULE hm = NULL;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			       (const char *)c->Rip, &hm))
		GetModuleFileNameA(hm, mod, sizeof mod);
	lkr_log("native_gpu: Windows の DLL の中のアクセス違反 (%s 0x%llx) rip=%s+0x%llx tid %lu",
		ep->ExceptionRecord->ExceptionInformation[0] ? "書き込み" : "読み取り", (unsigned long long)a,
		strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)(c->Rip - (u64)hm),
		GetCurrentThreadId());
	lkr_log("  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx", c->Rax, c->Rbx, c->Rcx, c->Rdx,
		c->Rsi, c->Rdi, c->Rbp, c->Rsp);
	lkr_log("  r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx", c->R8, c->R9, c->R10, c->R11,
		c->R12, c->R13, c->R14, c->R15);
	log_region("addr", a);
	if (a >= 0x1000)
		log_region("addr-1", a - 1);
	log_region("rdx", c->Rdx);
	log_region("rcx", c->Rcx);
	log_pe_fault(ep); /* 呼び出しの元 */
}

/* KERNELBASE の RaiseException が投げた例外か (例外の番地はその関数の先頭、rip はその中) */
static int raised_by_dll(const EXCEPTION_RECORD *er, u64 ip)
{
	static u64 re;
	if (!re)
		re = (u64)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "RaiseException");
	return re && ((u64)er->ExceptionAddress == re || (ip >= re && ip < re + 0x100));
}

/* トレースされたタスクがトレーサーに止まった後: PTRACE_SINGLESTEP で続けられたなら TF を立てて 1 命令で止まるように
 * し、そうでなければ下ろす (再開する CONTEXT に) */
static void ptrace_resume_flags(CONTEXT *c)
{
	if (lk_ptrace_flags() & LKL_PTRACE_STEP)
		c->EFlags |= 0x100;
	else
		c->EFlags &= ~0x100u;
}

/* 単一ステップのトラップを報告する (syscall 命令を 1 命令として実行した後。CPU のトラップは ydkproc の中で起きるので
 * 代わりに)。SIGTRAP (TRAP_TRACE) で止まり、トレーサーが通せば Linux と同じく配送するか終わる */
static void ptrace_step_trap(CONTEXT *c)
{
	if (sig_handled(5)) {
		lk_sigfault_traced(c, 5, 2 /* TRAP_TRACE */, 0);
	} else {
		lk_ptrace_publish(c, 0);
		lk_sigexit_traced(5, 2, 0); /* トレースされていなければ何もせず 1 (付けたトレーサーが外れた) */
		lk_ptrace_publish(NULL, 0);
	}
	ptrace_resume_flags(c);
}

static LONG veh_body(void *arg)
{
	EXCEPTION_POINTERS *ep = arg;
	if (ep->ExceptionRecord->ExceptionCode == 0xC0000008 && dxg_in_call()) {
		if (lkr_verbose)
			lkr_log("/dev/dxg: D3DKMT の中の無効なハンドルを続けます (flags 0x%lx)",
				(unsigned long)ep->ExceptionRecord->ExceptionFlags);
		return resume();
	}
	log_invalid_handle(ep);
	CONTEXT *c = ep->ContextRecord;
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	u64 ip = c->Rip;
	EXCEPTION_RECORD dbg_er;
	int from_dbg = 0;

	if (code == EXCEPTION_BREAKPOINT && ip == (u64)lkr_dbg_sigtrap &&
	    ((const struct lkp_dbgfault *)(c->Rsp + 8))->magic == LKP_DBGFAULT_MAGIC) {
		/* デバッガが最初の機会で受けて、処理用のスタックに移してきた例外。以下は元の場所で起きたものとして扱う */
		dbg_fault_restore(c, &dbg_er);
		ep->ExceptionRecord = &dbg_er;
		code = dbg_er.ExceptionCode;
		ip = c->Rip;
		from_dbg = 1;
		if (lkr_verbose >= 2)
			lkr_log("デバッガから: 例外 0x%08lx rip 0x%llx rsp 0x%llx", (unsigned long)code,
				(unsigned long long)ip, (unsigned long long)c->Rsp);
	}

	/*
	 * Windows の DLL が RaiseException で投げた例外 (C++ の例外 0xe06d7363、OutputDebugString、スレッドの名前など) は、
	 * その DLL が自分で受け止めるためのものなので SEH に任せる。D3D11 は OpenSharedResource などの中で C++ の例外を
	 * 投げて自分で受け止める (win32-gpu-rail の Weston が、Android の d3d12 が作った dmabuf を受け取るとき)。シグナルに
	 * すると Weston が死んだ。誰も受け止めなければ、Windows のプログラムと同じくプロセスが終わる
	 */
	if (!from_dbg && raised_by_dll(ep->ExceptionRecord, ip))
		return EXCEPTION_CONTINUE_SEARCH;

	/* PTRACE_SINGLESTEP の TF のまま ydkproc のコード (vDSO の関数など) に入った: Linux のコードに戻るまで止めずに進める
	 * (トラップは Linux のコードの命令の後で報告する) */
	if (code == EXCEPTION_SINGLE_STEP && in_pe_image(ip) && (lk_ptrace_flags() & LKL_PTRACE_STEP)) {
		c->EFlags |= 0x100;
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	/* 遅延コミットの範囲 (予約だけ) に触った: コミットしてその命令からやり直す (sys.c の lazy の注釈)。
	 * Linux のコードでも ydkproc の中 (詰め替えの memcpy、uc_copy) でも同じ */
	if (code == EXCEPTION_ACCESS_VIOLATION &&
	    (mem_lazy_fault(ep->ExceptionRecord->ExceptionInformation[1], ep->ExceptionRecord->ExceptionInformation[0]) ||
	     mem_cow_fault(ep->ExceptionRecord->ExceptionInformation[1], ep->ExceptionRecord->ExceptionInformation[0]) ||
	     lkp_slot_fault((u64)ep->ExceptionRecord->ExceptionInformation[1])))
		return resume();
	/* ART の JIT のコードを書く写像 (jit.c が読むだけにして見張っている) への書き込み: 印を付けて書けるようにする */
	if (code == EXCEPTION_ACCESS_VIOLATION &&
	    jit_write_fault(ep->ExceptionRecord->ExceptionInformation[1], ep->ExceptionRecord->ExceptionInformation[0]))
		return resume();

	/* i386 のプログラム (互換モード。ia32.c): int $0x80 は syscall。ほかの例外はシグナルにする */
	if (c->SegCs == 0x23) {
		if (lkr_verbose) {
			/* 種類ごとの数 (1、10、100… 回目に出す。遅い道を見つけるため) */
			static volatile LONG ncnt[4];
			static const char *const what[4] = {"int $0x80", "セレクタ", "%gs の int3", "%fs の入れ直し"};
			int k = code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->ExceptionInformation[1] == ~0ull ? 0
				: code == EXCEPTION_BREAKPOINT || code == 0x4000001f ? 2
				: code == EXCEPTION_ACCESS_VIOLATION ? 3 : -1;
			if (k >= 0) {
				LONG n = InterlockedIncrement(&ncnt[k]);
				if (n == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000 || n == 1000000)
					lkr_log("i386: 例外の数: %s %ld 回目 (eip 0x%llx)", what[k], n, (unsigned long long)ip);
			}
		}
		if (ia32_trap(c, ep->ExceptionRecord))
			return resume();
		/* セレクタを %gs / %fs に入れる命令 (#GP。set_thread_area の枠) */
		if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->ExceptionInformation[1] == ~0ull &&
		    gs32_seg_load(c))
			return resume();
		/* int3 にした短い %gs の命令 (gs32.c)。互換モードの int3 は STATUS_WX86_BREAKPOINT で、Rip は int3 か次 */
		if (code == EXCEPTION_BREAKPOINT || code == 0x4000001f) {
			/* 速い経路で syscall を処理した後、配るシグナルがある (ia32.c)。__kernel_vsyscall の ret から続ける */
			u32 back = ia32_sigtrap_ret((u32)ip);
			if (back) {
				c->Rip = back;
				c->Rax = (u64)(i64)(int32_t)c->Rax; /* 中断の印 (-512 など) を 64 ビットの負の数に */
				sig_deliver(c, 1, lkr_cur->fast_nr);
				return resume();
			}
			u32 to = gs32_redirect((u32)ip);
			if (!to)
				to = gs32_redirect((u32)ip - 1);
			if (to) {
				c->Rip = to;
				return resume();
			}
		}
		/* Windows が FS base を 0 に戻した後の %fs の命令 (ART の Thread)。入れ直してやり直す */
		if (code == EXCEPTION_ACCESS_VIOLATION && trap_get_fsbase() && rdfsbase() == 0) {
			u8 b[4] = {0};
			uc_copy(b, (void *)(uintptr_t)(u32)ip, sizeof b);
			for (int i = 0; i < 4; i++)
				if (b[i] == 0x64)
					return resume();
		}
		int scode;
		u64 addr;
		const char *name;
		if (code == 0x4000001f) /* STATUS_WX86_BREAKPOINT: 互換モードの int3 */
			ep->ExceptionRecord->ExceptionCode = code = EXCEPTION_BREAKPOINT;
		int sig = map_exception(ep->ExceptionRecord, &scode, &addr, &name);
		/* Linux の int3 は eip が次の命令 */
		u8 op = 0;
		if (code == EXCEPTION_BREAKPOINT && uc_copy(&op, (void *)(uintptr_t)(u32)ip, 1) >= 0 && op == 0xcc)
			c->Rip = (u32)ip + 1;
		if (sig_handled(sig)) {
			static volatile LONG nlogged;
			if (InterlockedIncrement(&nlogged) <= 4) {
				lkr_log("i386 のプログラムに %s を送ります (例外 0x%08lx) eip=0x%llx addr=0x%llx", name, (unsigned long)code,
					(unsigned long long)ip, (unsigned long long)addr);
				log_ia32_fault(c);
			}
			sig_force(c, sig, scode, addr);
			return resume();
		}
		lkr_log("i386 のプログラムが %s (例外 0x%08lx) eip=0x%llx esp=0x%llx addr=0x%llx", name, (unsigned long)code,
			(unsigned long long)ip, (unsigned long long)c->Rsp, (unsigned long long)addr);
		log_ia32_fault(c);
		lk_sigexit(sig);
	}

	if (!from_dbg && lkr_verbose) {
		/* Linux のスタックの上で起きた例外 (Windows が例外の記録をそこに積んだ)。syscall の int3 以外を出す */
		u64 top = kstack_top(), sp = c->Rsp;
		if (top && !(sp <= top && sp > top + 64 - KSTACK_SIZE) &&
		    !(code == EXCEPTION_BREAKPOINT && elf_is_syscall_site(ip))) {
			u64 ret = 0;
			MEMORY_BASIC_INFORMATION mi = {0};
			uc_copy(&ret, (void *)sp, 8);
			VirtualQuery((void *)sp, &mi, sizeof mi);
			lkr_log("例外 0x%08lx rip 0x%llx rsp 0x%llx [rsp] 0x%llx (Linux のスタックの上。領域 %p+0x%llx)",
				(unsigned long)code, (unsigned long long)ip, (unsigned long long)sp,
				(unsigned long long)ret, mi.AllocationBase,
				(unsigned long long)(sp - (u64)mi.AllocationBase));
		}
	}

	/* %gs の命令を書き換えた所 (gs.c): jmp の下に隠した命令の先頭 (#UD) か、int3 にした %gs の命令から、トランポリンの
	 * 中の同じ命令へ */
	if (code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_BREAKPOINT) {
		u64 to = gs_redirect(ip);
		if (to) {
			c->Rip = to;
			return resume();
		}
	}

	if (code == EXCEPTION_BREAKPOINT && elf_is_syscall_site(ip)) {
		if (c->Rax == 15) {
			/* rt_sigreturn: sigframe に積んだ状態に戻す (rip も rax も frame の値になる) */
			sig_sigreturn(c);
			return resume();
		}
		u64 nr = c->Rax;
		i64 args[6] = {(i64)c->Rdi, (i64)c->Rsi, (i64)c->Rdx, (i64)c->R10, (i64)c->R8, (i64)c->R9};
		lkr_cur->ctx = c; /* clone が子の CONTEXT を作るのに使う (子は rsp と rax 以外を引き継ぐ) */
		lkr_cur->sys_rsp = c->Rsp;
		mem_stack_check(lkr_cur, c->Rsp);
		lkr_cur->sys_ip = ip + 2; /* syscall 命令の次 (seccomp) */
		/* トレースされていれば、止まっている間のレジスタとしてこの CONTEXT を出す (トレーサーが書き換えたら c に入る。
		 * Rip は syscall 命令のまま) */
		int traced = (lk_ptrace_flags() & LKL_PTRACE_TRACED) != 0;
		if (traced)
			lk_ptrace_publish(c, LK_REGS_SYSCALL);
		i64 r = sys_call(nr, args);
		if (traced)
			lk_ptrace_publish(NULL, 0);
		lkr_cur->ctx = NULL;
		if (lkr_verbose >= 2)
			lkr_log("  = %lld (int3)", (long long)r);
		c->Rax = (u64)r;
		c->Rip += 2;
		c->Rcx = c->Rip;
		c->R11 = c->EFlags;
		/* PTRACE_SINGLESTEP で syscall 命令を実行した: syscall の後で止まる (Linux の syscall の後の単一ステップのトラップ) */
		if (traced && (lk_ptrace_flags() & LKL_PTRACE_STEP))
			ptrace_step_trap(c);
		sig_deliver(c, 1, nr);
		return resume();
	}

	if (code == EXCEPTION_BREAKPOINT && ip == (u64)lkr_fast_sigtrap) {
		/* 速い経路から戻るところで配送するシグナルがあった。処理用のスタックの [rsp] が戻り先
		 * (syscall 命令の次)、[rsp + 8] が Linux のスタックの rsp (fast.c) */
		u64 back = ((u64 *)c->Rsp)[0];
		c->Rsp = ((u64 *)c->Rsp)[1];
		c->Rip = back;
		c->Rcx = back;
		c->R11 = c->EFlags;
		/* syscall の中で付けられて PTRACE_SINGLESTEP で続けられた: syscall の後で止まる */
		if (lk_ptrace_flags() & LKL_PTRACE_STEP)
			ptrace_step_trap(c);
		sig_deliver(c, 1, lkr_cur->fast_nr);
		return resume();
	}

	if (code == EXCEPTION_BREAKPOINT && ip == (u64)lkr_async_sigtrap) {
		/* 監視スレッドが Linux のコードの途中から向けてきた */
		sig_async_restore(c);
		sig_deliver(c, 0, 0);
		return resume();
	}
	if (ip == (u64)lkr_async_sigtrap && lkr_cur && lkr_cur->async_pending) {
		/*
		 * Linux のコードで起きた例外 (fsbase が消えて fs:0x28 を読んだ AV など) を Windows が配る途中で、監視スレッドが
		 * スレッドを止めて rip を書き換えた (止めたときの文脈は例外の起きた場所だった)。例外の記録は元の命令のもの
		 * なので、元の場所に戻してシグナルを配り、その命令からやり直す (本物の例外ならもう一度起きる)
		 */
		u64 want = trap_get_fsbase();
		if (want && rdfsbase() == 0)
			wrfsbase(want);
		sig_async_restore(c);
		sig_deliver(c, 0, 0);
		return resume();
	}
	if (code == EXCEPTION_BREAKPOINT && ip == (u64)lkr_async_sigtrap - 1 && lkr_cur && lkr_cur->async_pending) {
		/*
		 * 上と同じだが int3 (書き換えた syscall 命令、Go の debugCall など) の例外を配る途中: カーネルは書き換えた
		 * 後の rip から int3 の分の 1 を引くので lkr_async_sigtrap - 1 になり、SIGTRAP で死んでいた (go test の
		 * runtime/pprof の「trace/breakpoint trap」)。止めたときの rip は int3 の次を指していることがあるので、
		 * int3 からやり直させる (syscall はまだ処理していない)
		 */
		u64 want = trap_get_fsbase();
		if (want && rdfsbase() == 0)
			wrfsbase(want);
		sig_async_restore(c);
		u8 op = 0, prev = 0;
		if (uc_copy(&op, (void *)c->Rip, 1) >= 0 && op != 0xcc && uc_copy(&prev, (void *)(c->Rip - 1), 1) >= 0 &&
		    prev == 0xcc)
			c->Rip--;
		sig_deliver(c, 0, 0);
		return resume();
	}

	if (code == EXCEPTION_ACCESS_VIOLATION) {
		u64 want = trap_get_fsbase();
		if (want && rdfsbase() == 0 && has_fs_prefix((const u8 *)ip)) {
			wrfsbase(want);
			return EXCEPTION_CONTINUE_EXECUTION;
		}
		/* ユーザーのメモリの読み書き (ucopy.c) が不正なポインタに当たった: -EFAULT を返させる */
		if (uc_fixup(c))
			return EXCEPTION_CONTINUE_EXECUTION;
	}
	if ((code == STATUS_GUARD_PAGE_VIOLATION || code == STATUS_STACK_OVERFLOW) && uc_fixup(c)) {
		/*
		 * ユーザーのメモリの読み書き (ucopy.c) が、ほかのスレッドの Windows のスタックの見張りのページに当たった (Android の
		 * ART が SIGSEGV のハンドラで、ArtMethod かもしれない値を process_vm_readv で読んだ)。Linux なら読めない所なので
		 * -EFAULT にする。Windows は例外を出すときに見張りを外すので付け直す (外したままだと、そのスレッドのスタックが
		 * 伸びられなくなる)
		 */
		u64 a = ep->ExceptionRecord->ExceptionInformation[1];
		MEMORY_BASIC_INFORMATION mbi;
		DWORD old;
		if (VirtualQuery((void *)a, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD))
			VirtualProtect((void *)(a & ~0xfffull), 1, mbi.Protect | PAGE_GUARD, &old);
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	/*
	 * native_gpu (dxg.c): Linux のコードが直接呼んだ Windows の D3D12 (d3d12.dll、UMD、そこから呼ぶ kernelbase など) の
	 * 中の例外は、Windows のプログラムと同じくその DLL の SEH に任せる (C++ の例外、OutputDebugString の例外など。シグナルに
	 * すると、Windows では受け止められる例外でプロセスが死ぬ)。ydkproc 自身のコードと、syscall の処理の中 (ydkproc が
	 * 呼んだ Windows の関数) は今まで通り
	 */
	if (dxg_native_used() && lkr_cur && !lkr_cur->in_sys && in_pe_image(ip)) {
		MEMORY_BASIC_INFORMATION mi;
		if (VirtualQuery((void *)ip, &mi, sizeof mi) && mi.AllocationBase != (void *)GetModuleHandleA(NULL)) {
			log_native_av(ep);
			return EXCEPTION_CONTINUE_SEARCH;
		}
	}

	if (in_image(ip) || trap_get_fsbase()) {
		int scode;
		u64 addr;
		const char *name;
		int sig = map_exception(ep->ExceptionRecord, &scode, &addr, &name);
		/* Windows の int3 は rip が int3 そのものを指す。Linux は次の命令を指す (Go の debugCall は
		 * rip - 1 が 0xcc かで自分の int3 かを見る) */
		u8 op = 0;
		if (code == EXCEPTION_BREAKPOINT && !in_pe_image(ip) && uc_copy(&op, (void *)ip, 1) >= 0 && op == 0xcc)
			c->Rip = ip + 1;
		/* Linux のコードの例外はシグナルとして配送する。ydkproc の中 (詰め替えで不正なポインタを
		 * 読んだなど) やハンドラが無いときは、そのシグナルで死ぬ */
		if (!in_pe_image(ip) && sig_handled(sig)) {
			if (lk_ptrace_flags() & LKL_PTRACE_TRACED) {
				/* トレースされていれば、ハンドラを呼ぶ前にトレーサーに止まる (Linux の signal-delivery-stop。gdb は
				 * 自分の SIGSEGV のハンドラを持つプログラムでも、例外の場所で止まる)。配送するもの (トレーサーが消したら
				 * 無い。替えたものも) は ydkd がキューに入れる。止まっている間のレジスタはこの CONTEXT */
				lk_sigfault_traced(c, sig, scode, addr);
				ptrace_resume_flags(c);
				sig_deliver(c, 0, 0);
				return resume();
			}
			/* 調べるときの手がかり。わざと起こすプログラム (JVM、wasm のガードページ) もあるので最初の数回だけ */
			static volatile LONG nlogged;
			if (InterlockedIncrement(&nlogged) <= 4)
				log_linux_fault(c, ip, addr, code, scode, name, "を送ります");
			sig_force(c, sig, scode, addr);
			return resume();
		}
		/* トレースされていれば、このシグナルでトレーサーに止まる (Linux の signal-delivery-stop)。トレーサーが消したら例外の
		 * 次から続ける (int3 なら上で rip を次の命令にした。ほかの例外はその命令からやり直し、また起きる。Linux と同じ)。
		 * 替えたシグナルは届いているので配送する。止まっている間のレジスタはこの CONTEXT */
		if (!in_pe_image(ip)) {
			lk_ptrace_publish(c, 0);
			int traced_cont = lk_sigexit_traced(sig, scode, addr) == 0;
			lk_ptrace_publish(NULL, 0);
			if (traced_cont) {
				ptrace_resume_flags(c);
				sig_deliver(c, 0, 0);
				return resume();
			}
		}
		char mod[MAX_PATH] = "?";
		HMODULE hm = NULL;
		if (in_pe_image(ip) &&
		    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				       (const char *)ip, &hm))
			GetModuleFileNameA(hm, mod, sizeof mod);
		lkr_log("Linux プロセスが %s (例外 0x%08lx) rip=0x%llx (%s+0x%llx) addr=0x%llx fsbase=0x%llx",
			name, (unsigned long)code, (unsigned long long)ip,
			strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned long long)(ip - (u64)hm),
			(unsigned long long)ep->ExceptionRecord->ExceptionInformation[1],
			(unsigned long long)rdfsbase());
		if (hm)
			log_pe_fault(ep);
		else
			log_linux_fault(c, ip, addr, code, scode, name, "で終わります");
		lk_sigexit(sig);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/* msvcrt を使わずに書く (例外の処理の中で msvcrt が壊れているかもしれないとき) */
static char *put_hex(char *p, u64 v)
{
	*p++ = '0';
	*p++ = 'x';
	int i = 60;
	while (i > 0 && !((v >> i) & 0xf))
		i -= 4;
	for (; i >= 0; i -= 4)
		*p++ = "0123456789abcdef"[(v >> i) & 0xf];
	return p;
}

static void raw_report(const char *what, const u64 *e)
{
	char buf[256], *p = buf;
	for (const char *s = what; *s; s++)
		*p++ = *s;
	static const char *const names[6] = {" コード ", " rip ", " rsp ", " 番地 ", " [rsp] ", " [rsp+8] "};
	for (int i = 0; i < 6; i++) {
		for (const char *s = names[i]; *s; s++)
			*p++ = *s;
		p = put_hex(p, e[i]);
	}
	*p++ = '\n';
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, (DWORD)(p - buf), &w, NULL);
}

/* 入れ子の深さの上限。ucopy の EFAULT などで 2 段にはなる。それを超えて繰り返すのは処理そのものが
 * 例外を起こしている (処理用のスタックを使い切って黙って消える) ので、記録して終える */
#define VEH_MAX_DEPTH 6

static LONG veh_counted(void *arg)
{
	EXCEPTION_POINTERS *ep = arg;
	struct lthread *t = lkr_cur;
	u64 e[6] = {ep->ExceptionRecord->ExceptionCode, ep->ContextRecord->Rip, ep->ContextRecord->Rsp,
		    ep->ExceptionRecord->ExceptionInformation[1], 0, 0};
	if (t->veh_depth == 0)
		uc_copy(&e[4], (void *)ep->ContextRecord->Rsp, 16);
	if (t->veh_depth == 0)
		memcpy(t->veh_first, e, sizeof e);
	if (t->veh_depth >= VEH_MAX_DEPTH) {
		raw_report("ydkproc: 例外の処理の中で例外が繰り返されました。一番外側:", t->veh_first);
		raw_report("ydkproc:   いま:", e);
		TerminateProcess(GetCurrentProcess(), 0xc0000005);
	}
	t->veh_depth++;
	LONG r = veh_body(ep);
	t->veh_depth--;
	return r;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	/* スロットの予約だけのページ (詰め替えの memcpy、uc_copy の書き先など): その区切りをコミットして続ける (lkp.h) */
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 &&
	    lkp_slot_fault((u64)ep->ExceptionRecord->ExceptionInformation[1]))
		return EXCEPTION_CONTINUE_EXECUTION;
	/* syscall のたびに伸ばすスタック (sys.c の mem_stack_lazy): カーネルがガードページで伸ばすと TEB の StackLimit を
	 * 書き換えるので戻す。カーネルが扱わずに来たガードページの例外 (DeallocationStack の外など) は、そこから伸ばして続ける */
	if (lkr_cur && lkr_cur->stk_commit) {
		mem_stack_limit(); /* DeallocationStack は変えない (Windows のスタックの上の例外かもしれない) */
		EXCEPTION_RECORD *er = ep->ExceptionRecord;
		if (er->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && er->NumberParameters >= 2 &&
		    er->ExceptionInformation[1] >= lkr_cur->stk_lo && er->ExceptionInformation[1] < lkr_cur->stk_top) {
			mem_stack_grow(lkr_cur, er->ExceptionInformation[1]);
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}
	if (!lkr_cur) {
		/* Linux のスレッドでない (ydkproc の main や監視スレッド)。遅延コミットの範囲を読み書きしたときだけ扱う */
		log_invalid_handle(ep);
		EXCEPTION_RECORD *er = ep->ExceptionRecord;
		if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 &&
		    (mem_lazy_fault(er->ExceptionInformation[1], er->ExceptionInformation[0]) ||
		     mem_cow_fault(er->ExceptionInformation[1], er->ExceptionInformation[0])))
			return EXCEPTION_CONTINUE_EXECUTION;
		return EXCEPTION_CONTINUE_SEARCH;
	}
	/* 例外の記録と CONTEXT は Windows が例外の時点の rsp の下に積む (Linux のスタックのこともある)。
	 * そこから先の処理は処理用のスタックで行う */
	u64 top = kstack_top();
	LONG r = !top || on_kstack(top) ? veh_counted(ep) : lkr_call_on_stack(ep, veh_counted, top);
	/* 互換モード (i386) の文脈へ戻るなら、Windows が cs を 0x33 にするので 64 ビットのスタブを通す (ia32.c) */
	if (r == EXCEPTION_CONTINUE_EXECUTION)
		ia32_fix_resume(ep->ContextRecord);
	return r;
}

void trap_init(const struct linux_image *img)
{
	image = img;
	static int done;
	if (!done) {
		done = 1;
		kstack_tls_init();
		AddVectoredExceptionHandler(1, veh);
	}
}
