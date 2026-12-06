/*
 * 実験2: Windowsのユーザーモードで FS base を設定できるか。
 *
 * 1. CPUがFSGSBASE命令を持つか (CPUID.7.0:EBX[0])
 * 2. rdfsbase / rdgsbase / wrfsbase がユーザーモードで #UD にならないか
 * 3. wrfsbase した値が %fs:0 経由で読めるか
 * 4. その値が、syscall・スレッド切り替え・VEH例外処理(NtContinue)をまたいで残るか
 * 5. 複数スレッドがそれぞれ別の値を持てるか
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <cpuid.h>

static volatile int expect_fault, faulted;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	if (expect_fault && (code == EXCEPTION_ILLEGAL_INSTRUCTION ||
			     code == EXCEPTION_PRIV_INSTRUCTION)) {
		faulted = 1;
		ep->ContextRecord->Rip += 5; /* 試した命令はすべて5バイト */
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (code == EXCEPTION_BREAKPOINT) {
		/* x64 Windows では Rip が int3 自身を指して届くので、1バイト進める */
		ep->ContextRecord->Rip += 1;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (code == EXCEPTION_ACCESS_VIOLATION) {
		uint64_t fsb;
		__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc0" : "=a"(fsb));
		char buf[256];
		int n = sprintf(buf, "\n!! ACCESS VIOLATION tid=%lu rip=%p addr=%p (%s) fsbase=0x%llx\n",
				GetCurrentThreadId(), ep->ExceptionRecord->ExceptionAddress,
				(void *)ep->ExceptionRecord->ExceptionInformation[1],
				ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
				(unsigned long long)fsb);
		DWORD w;
		WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, n, &w, NULL);
		HMODULE mod = NULL;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				   (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &mod);
		char path[MAX_PATH] = "?";
		if (mod)
			GetModuleFileNameA(mod, path, sizeof path);
		n = sprintf(buf, "   module=%s base=%p\n", path, (void *)mod);
		WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, n, &w, NULL);
		TerminateProcess(GetCurrentProcess(), 3);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static uint64_t rdfsbase(void)
{
	uint64_t v = 0;
	__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc0" : "+a"(v)); /* rdfsbase %rax */
	return v;
}

static uint64_t rdgsbase(void)
{
	uint64_t v = 0;
	__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xc8" : "+a"(v)); /* rdgsbase %rax */
	return v;
}

static void wrfsbase(uint64_t v)
{
	__asm__ volatile(".byte 0xf3,0x48,0x0f,0xae,0xd0" : : "a"(v) : "memory"); /* wrfsbase %rax */
}

static uint64_t read_fs0(void)
{
	uint64_t v;
	__asm__ volatile("movq %%fs:0, %0" : "=r"(v));
	return v;
}

static uint16_t fs_selector(void)
{
	uint16_t s;
	__asm__ volatile("movw %%fs, %0" : "=r"(s));
	return s;
}

static int try_op(const char *name, uint64_t (*fn)(void), uint64_t *out)
{
	faulted = 0;
	expect_fault = 1;
	*out = fn();
	expect_fault = 0;
	printf("  %-10s %s", name, faulted ? "#UD (使えない)\n" : "OK");
	if (!faulted)
		printf("  value=0x%016llx\n", (unsigned long long)*out);
	return !faulted;
}

/* --- スレッドごとの保持テスト --- */
#define MAXTHREADS 128
static volatile LONG stop;
static int mode;
static const char *mode_name[] = {
	"SwitchToThread", "Sleep(0)", "int3+VEH", "NtTestAlert(syscall)",
	"preempt only (busy)", "Sleep(1) (待機状態)",
};
#define NMODES 6

struct tdata {
	uint64_t self[8]; /* %fs:0 はここを指し、self[0] = 自分のアドレス */
	long iters, bad;
	uint64_t last_bad;
};

typedef LONG(NTAPI *NtTestAlert_t)(void);
static NtTestAlert_t pNtTestAlert;

static DWORD WINAPI worker(void *arg)
{
	struct tdata *t = arg;
	uint64_t orig = rdfsbase();
	t->self[0] = (uint64_t)t->self;
	wrfsbase((uint64_t)t->self);
	while (!stop) {
		switch (mode) {
		case 0: SwitchToThread(); break;
		case 1: Sleep(0); break;
		case 2: __asm__ volatile("int3"); break;
		case 3: pNtTestAlert(); break;
		case 4: for (volatile int i = 0; i < 1000; i++); break;
		case 5: Sleep(1); break;
		}
		uint64_t b = rdfsbase();
		if (b != (uint64_t)t->self) {
			t->bad++;
			t->last_bad = b;
			wrfsbase((uint64_t)t->self); /* 戻して続行 */
		}
		t->iters++;
	}
	wrfsbase(orig);
	return 0;
}

static long run_mode(int m, int nthreads, int ms)
{
	static struct tdata td[MAXTHREADS];
	HANDLE th[MAXTHREADS];
	long iters = 0, bad = 0;
	uint64_t last_bad = 0;
	mode = m;
	stop = 0;
	memset(td, 0, sizeof td);
	for (int i = 0; i < nthreads; i++)
		th[i] = CreateThread(NULL, 0, worker, &td[i], 0, NULL);
	Sleep(ms);
	stop = 1;
	for (int i = 0; i < nthreads; i += MAXIMUM_WAIT_OBJECTS) {
		int n = nthreads - i < MAXIMUM_WAIT_OBJECTS ? nthreads - i : MAXIMUM_WAIT_OBJECTS;
		WaitForMultipleObjects(n, th + i, TRUE, INFINITE);
	}
	for (int i = 0; i < nthreads; i++) {
		iters += td[i].iters;
		bad += td[i].bad;
		if (td[i].bad)
			last_bad = td[i].last_bad;
		CloseHandle(th[i]);
	}
	printf("  %-22s threads=%3d iters=%9ld bad=%ld", mode_name[m], nthreads, iters, bad);
	if (bad)
		printf(" (化けた値=0x%llx)", (unsigned long long)last_bad);
	printf("\n");
	return bad;
}

int main(void)
{
	unsigned a, b, c, d;
	uint64_t v;

	setvbuf(stdout, NULL, _IONBF, 0);
	AddVectoredExceptionHandler(1, veh);

	__cpuid_count(7, 0, a, b, c, d);
	printf("CPU FSGSBASE support (CPUID.7.0:EBX[0]) = %u\n", b & 1);
	printf("FS selector = 0x%04x, TEB = %p\n", fs_selector(), (void *)NtCurrentTeb());

	printf("[1] 読み出し命令\n");
	int can_rdfs = try_op("rdfsbase", rdfsbase, &v);
	uint64_t gs;
	if (try_op("rdgsbase", rdgsbase, &gs))
		printf("  GS base == TEB ? %s\n", gs == (uint64_t)NtCurrentTeb() ? "yes" : "no");

	if (!can_rdfs) {
		printf("\n結論: FSGSBASE命令はユーザーモードで無効。%%fs書き換え方式が必要。\n");
		return 0;
	}

	printf("[2] wrfsbase\n");
	static uint64_t buf[8];
	buf[0] = (uint64_t)buf;
	uint64_t orig = rdfsbase();
	faulted = 0;
	expect_fault = 1;
	wrfsbase((uint64_t)buf);
	expect_fault = 0;
	if (faulted) {
		printf("  wrfsbase #UD (使えない)\n");
		printf("\n結論: wrfsbaseは無効。%%fs書き換え方式が必要。\n");
		return 0;
	}
	printf("  wrfsbase OK, rdfsbase=0x%016llx, %%fs:0=0x%016llx (期待 %p)\n",
	       (unsigned long long)rdfsbase(), (unsigned long long)read_fs0(), (void *)buf);
	wrfsbase(orig);

	pNtTestAlert = (NtTestAlert_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtTestAlert");
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	int ncpu = si.dwNumberOfProcessors;
	int over = ncpu * 2 > MAXTHREADS ? MAXTHREADS : ncpu * 2;
	printf("[3] イベントごとに FS base が残るか (各1秒, CPU=%d)\n", ncpu);
	long bad = 0;
	for (int m = 0; m < NMODES; m++)
		bad += run_mode(m, m == 4 ? over : 4, 1000);
	printf("\n結論: wrfsbaseは%s\n", bad ? "使えるが、値が消えるイベントがある" : "使え、値も保持される");
	return 0;
}
