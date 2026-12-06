/*
 * 例外で落ちたときに、例外コード・アドレス・rbp チェーンを stderr に出す。
 * アドレスはモジュール (exe か lkl.dll) の先頭からのオフセットでも出すので、
 *   x86_64-w64-mingw32-addr2line -f -e ydkd.exe 0x<イメージベース+オフセット>
 * でソース位置に変換できる。カーネル (lkl.dll+0x...) はデバッグ情報を分けてあるので -e lkl.dll.debug にし、
 * イメージベースは objdump -p lkl.dll の ImageBase を使う。
 * カーネルは -fno-omit-frame-pointer でビルドされているので rbp をたどれる。
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

static void put(const char *s, int n)
{
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, n, &w, NULL);
}

static void addr_line(const char *tag, uint64_t a)
{
	char buf[256], path[MAX_PATH] = "?";
	HMODULE mod = NULL;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &mod);
	if (mod)
		GetModuleFileNameA(mod, path, sizeof path);
	const char *base = strrchr(path, '\\');
	int n = snprintf(buf, sizeof buf, "  %-6s 0x%016llx  %s+0x%llx\n", tag,
			 (unsigned long long)a, base ? base + 1 : path,
			 (unsigned long long)(a - (uint64_t)mod));
	put(buf, n);
}

static int readable(uint64_t p)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)p, &mi, sizeof mi))
		return 0;
	return mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

DWORD WINAPI K32GetMappedFileNameA(HANDLE, LPVOID, LPSTR, DWORD);

/*
 * 番地 a を含む領域 (VirtualQuery) を出す。ファイルの写しならファイル名も。Windows の DLL の中のアクセス違反で、読んだ所が
 * 何だったか (確保の終わりの先、解いた所、ファイルの写しなど) を見分けるため
 */
static void region_line(const char *tag, uint64_t a)
{
	MEMORY_BASIC_INFORMATION mi;
	char buf[512];
	if (!VirtualQuery((void *)a, &mi, sizeof mi)) {
		put(buf, snprintf(buf, sizeof buf, "  %-6s 0x%llx: VirtualQuery に失敗\n", tag, (unsigned long long)a));
		return;
	}
	char file[MAX_PATH] = "";
	if (mi.Type == MEM_MAPPED || mi.Type == MEM_IMAGE)
		K32GetMappedFileNameA(GetCurrentProcess(), (void *)a, file, sizeof file);
	const char *st = mi.State == MEM_COMMIT ? "COMMIT" : mi.State == MEM_RESERVE ? "RESERVE" : "FREE";
	const char *ty = mi.Type == MEM_PRIVATE ? "PRIVATE" : mi.Type == MEM_MAPPED ? "MAPPED" : mi.Type == MEM_IMAGE ? "IMAGE" : "-";
	put(buf, snprintf(buf, sizeof buf, "  %-6s 0x%llx: 領域 0x%llx+0x%llx %s %s 保護 0x%lx (割り当て 0x%llx 保護 0x%lx) %s\n",
			  tag, (unsigned long long)a, (unsigned long long)(uintptr_t)mi.BaseAddress,
			  (unsigned long long)mi.RegionSize, st, ty, (unsigned long)mi.Protect,
			  (unsigned long long)(uintptr_t)mi.AllocationBase, (unsigned long)mi.AllocationProtect, file));
}

static LONG CALLBACK crash_veh(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	/* デバッグ出力やC++例外などは無視する */
	if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
	    code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW &&
	    code != EXCEPTION_PRIV_INSTRUCTION && code != STATUS_HEAP_CORRUPTION)
		return EXCEPTION_CONTINUE_SEARCH;

	CONTEXT *c = ep->ContextRecord;
	char buf[256];
	int n = snprintf(buf, sizeof buf,
			 "\n*** exception 0x%08lx tid=%lu  info=[%llx, %llx]\n",
			 (unsigned long)code, GetCurrentThreadId(),
			 (unsigned long long)ep->ExceptionRecord->ExceptionInformation[0],
			 (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
	put(buf, n);
	n = snprintf(buf, sizeof buf,
		     "  rax=%llx rbx=%llx rcx=%llx rdx=%llx\n  rsi=%llx rdi=%llx rsp=%llx rbp=%llx\n",
		     c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rsp, c->Rbp);
	put(buf, n);
	n = snprintf(buf, sizeof buf, "  r8=%llx r9=%llx r10=%llx r11=%llx\n  r12=%llx r13=%llx r14=%llx r15=%llx\n",
		     c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
	put(buf, n);
	if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
		uint64_t a = ep->ExceptionRecord->ExceptionInformation[1];
		region_line("addr", a);
		if (a >= 0x1000)
			region_line("addr-1", a - 1); /* 確保の終わりを越えたのか */
		region_line("rdx", c->Rdx);
		region_line("rsi", c->Rsi);
	}
	addr_line("rip", c->Rip);
	/* 不正な関数ポインタを呼んだ直後なら [rsp] が戻り先 */
	if (readable(c->Rsp))
		addr_line("[rsp]", *(uint64_t *)c->Rsp);
	/* 表 (.pdata) で巻き戻す: ntdll の中で起きたもの (ヒープの壊れの検出など) でも呼び出し元が分かる */
	CONTEXT u = *c;
	for (int i = 0; i < 24 && u.Rip && readable(u.Rsp); i++) {
		DWORD64 base;
		RUNTIME_FUNCTION *f = RtlLookupFunctionEntry(u.Rip, &base, NULL);
		if (!f) {
			/* 葉の関数: [rsp] が戻り先 */
			u.Rip = *(uint64_t *)u.Rsp;
			u.Rsp += 8;
		} else {
			void *hd;
			DWORD64 ef;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, f, &u, &hd, &ef, NULL);
		}
		if (u.Rip)
			addr_line("unwind", u.Rip);
	}
	uint64_t fp = c->Rbp;
	for (int i = 0; i < 32 && fp && readable(fp) && readable(fp + 8); i++) {
		uint64_t ret = ((uint64_t *)fp)[1];
		addr_line("frame", ret);
		uint64_t next = ((uint64_t *)fp)[0];
		if (next <= fp)
			break;
		fp = next;
	}
	TerminateProcess(GetCurrentProcess(), 0xC0DE);
	return EXCEPTION_CONTINUE_SEARCH;
}

__attribute__((constructor)) static void crashdump_init(void)
{
	AddVectoredExceptionHandler(1, crash_veh);
}
