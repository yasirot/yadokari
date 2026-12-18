/* ログ出力 (ydkproc / ydkrun / ydkd で共有) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "runtime.h"
#include "../tt.h"

#ifdef YDK_TT
/* 性能の内訳を取る時刻の印 (src/tt.h)。ファイルの形: "YDKTT1\0\0"、pid、名前 (16 バイト)、TSC と QPC の組を 2 つ
 * (始めと書き出す時。TSC の周波数を出す)、数、印の並び */
struct tt_ev *tt_buf;
volatile long tt_pos;
static char tt_who[16];
static uint64_t tt_tsc0, tt_qpc0;

void tt_init(const char *who)
{
	char d[MAX_PATH];
	if (tt_buf || !GetEnvironmentVariableA("YDK_TT_DIR", d, sizeof d))
		return;
	strncpy(tt_who, who, sizeof tt_who - 1);
	LARGE_INTEGER q;
	QueryPerformanceCounter(&q);
	tt_qpc0 = (uint64_t)q.QuadPart;
	tt_tsc0 = __rdtsc();
	tt_buf = VirtualAlloc(NULL, TT_N * sizeof *tt_buf, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void tt_dump(void)
{
	char d[MAX_PATH], path[MAX_PATH + 64];
	struct tt_ev *b = tt_buf;
	if (!b || !GetEnvironmentVariableA("YDK_TT_DIR", d, sizeof d))
		return;
	tt_buf = NULL;
	long n = tt_pos < (long)TT_N ? tt_pos : (long)TT_N;
	LARGE_INTEGER q, f;
	QueryPerformanceCounter(&q);
	QueryPerformanceFrequency(&f);
	uint64_t hdr[8] = {0x3154544b4459ull /* "YDKTT1" */, GetCurrentProcessId(), 0, 0, tt_tsc0, tt_qpc0, __rdtsc(),
			   (uint64_t)q.QuadPart};
	memcpy(&hdr[2], tt_who, 16);
	uint64_t tail[2] = {(uint64_t)f.QuadPart, (uint64_t)n};
	snprintf(path, sizeof path, "%s\\tt-%s-%lu.bin", d, tt_who, GetCurrentProcessId());
	HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	DWORD w;
	WriteFile(h, hdr, sizeof hdr, &w, NULL);
	WriteFile(h, tail, sizeof tail, &w, NULL);
	WriteFile(h, b, (DWORD)(n * sizeof *b), &w, NULL);
	CloseHandle(h);
}
#endif

int lkr_verbose;
const char *lkr_progname = "ydkrun";
const char *lkr_exe = "";

/*
 * Windows 11 は、窓を持たずに待っているプロセスを電力スロットリング (EcoQoS。効率コアと低いクロック) の対象に
 * することがある。前もって起動して待たせておく ydkproc (予備) で処理が 2〜3 倍遅くなったので、明示的に外す
 */
void lkr_no_throttle(void)
{
#ifndef PROCESS_POWER_THROTTLING_EXECUTION_SPEED
	typedef struct {
		ULONG Version, ControlMask, StateMask;
	} PROCESS_POWER_THROTTLING_STATE;
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 1
#define PROCESS_POWER_THROTTLING_CURRENT_VERSION 1
#endif
	PROCESS_POWER_THROTTLING_STATE st = {PROCESS_POWER_THROTTLING_CURRENT_VERSION,
					     PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0};
	typedef BOOL(WINAPI * fn_t)(HANDLE, int, void *, DWORD);
	fn_t f = (fn_t)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
	if (f)
		f(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof st);
}

/*
 * 標準出力か標準エラーが Windows のコンソールなら、終わるまでコンソールの出力のコードページを UTF-8 にする。
 * メッセージは UTF-8 なので、コンソールが CP932 などのままだと使い方の表示やログが文字化けする
 */
static UINT saved_out_cp;

static void restore_out_cp(void)
{
	if (saved_out_cp)
		SetConsoleOutputCP(saved_out_cp);
}

void lkr_console_utf8(void)
{
	DWORD m;
	if (saved_out_cp || !(GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &m) ||
			      GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &m)))
		return;
	UINT cp = GetConsoleOutputCP();
	if (cp == CP_UTF8)
		return;
	saved_out_cp = cp;
	SetConsoleOutputCP(CP_UTF8);
	atexit(restore_out_cp);
}

/*
 * 環境変数 YDK_LOGTIME を1度だけ調べる。msvcrt の getenv は名前をロケールの照合 (kernel32 の NLS) で比べ、
 * 照合表は最初に使ったときに読み込まれる。fork の子 (RtlCloneUserProcess の複製) で初めて使うと読み込みに
 * 失敗して不正な番地を読み、例外の記録 (lkr_log) の中でまた例外になって処理用のスタックを使い切った。
 * ydkproc は起動時に呼ぶ (子は結果を引き継ぐ)
 */
static int logtime = -1;

void lkr_log_init(void)
{
	if (logtime < 0)
		logtime = getenv("YDK_LOGTIME") != NULL;
}

void lkr_log(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n;
	lkr_log_init();
	if (logtime) {
		/* 時刻 (ミリ秒、マシンの起動から) を付ける。プロセスをまたいで比べられる */
		LARGE_INTEGER c, f;
		QueryPerformanceCounter(&c);
		QueryPerformanceFrequency(&f);
		n = snprintf(buf, sizeof buf, "%.3f %s: ", (double)c.QuadPart * 1000.0 / (double)f.QuadPart, lkr_progname);
	} else {
		n = snprintf(buf, sizeof buf, "%s: ", lkr_progname);
	}
	n += vsnprintf(buf + n, sizeof buf - n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof buf - 2)
		n = sizeof buf - 2;
	buf[n++] = '\n';
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, n, &w, NULL);
}

/* NtQueryInformationProcess(ProcessVmCounters) の VM_COUNTERS_EX2 */
struct vm_counters {
	SIZE_T peak_virtual, virtual_size;
	ULONG page_faults;
	SIZE_T peak_ws, ws, quota_peak_paged, quota_paged, quota_peak_nonpaged, quota_nonpaged, pagefile, peak_pagefile,
		private_usage, private_ws, shared_commit;
};

typedef LONG(NTAPI *QueryFn)(HANDLE, int, void *, ULONG, ULONG *);

static QueryFn vm_query(void)
{
	static QueryFn query;
	if (!query)
		query = (QueryFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	return query;
}

/*
 * 仮想の大きさの基準。Windows はどのプロセスにも予約を置き (この PC の Windows 11 では 4GB と 32MB。cmd.exe にもある)、
 * ydkproc.exe と DLL の分もあるので、Windows の VirtualSize をそのまま VmSize にすると、bash でも 4.4GB になる。
 * 「VmSize + いくら」を RLIMIT_AS にするプログラム (gVisor の mmap_test の ExceedLimitAS) は上限が 4GB 大きくなり、
 * 上限を越える mmap が通っていた。Linux のコードをまだ動かしていない ydkproc (起動し終えて go を待つ予備) の
 * VirtualSize を基準にして、VmSize と VmPeak から引く。Linux の写像を含まないので、測ったうちの最小を使う
 * (fork の子もひな形の複製の予備も、Windows の分は同じ)。測るまでは 0 で、引かない
 */
static u64 vsize_base;

int win_task_mem_has_base(void)
{
	return __atomic_load_n(&vsize_base, __ATOMIC_RELAXED) != 0;
}

void win_task_mem_base(HANDLE proc)
{
	struct vm_counters vm = {0};
	QueryFn query = vm_query();
	if (!query || query(proc, 3 /* ProcessVmCounters */, &vm, offsetof(struct vm_counters, private_ws), NULL) < 0 ||
	    !vm.virtual_size)
		return;
	u64 v = vm.virtual_size, cur = __atomic_load_n(&vsize_base, __ATOMIC_RELAXED);
	while ((!cur || v < cur) &&
	       !__atomic_compare_exchange_n(&vsize_base, &cur, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

/*
 * Windows のプロセスのメモリを、Linux の /proc/<pid>/stat、statm、status の形 (patches/lkl/0034 の struct lkl_task_mem)
 * にする。仮想の大きさは予約を含み (Linux の VmSize も PROT_NONE の写像を含む)、Windows の分 (vsize_base) を引く。
 * 共有の常駐は作業セットのうちプライベートでないもの (DLL、写したファイル、共有の区画)、data はプライベートのコミット
 */
int win_task_mem(HANDLE proc, struct lkl_task_mem *mem)
{
	QueryFn query = vm_query();
	if (!query)
		return -38; /* ENOSYS */
	struct vm_counters vm = {0};
	LONG st = query(proc, 3 /* ProcessVmCounters */, &vm, sizeof vm, NULL);
	if (st < 0) {
		/* VM_COUNTERS_EX2 の無い Windows: 作業セットのどれだけがプライベートかは分からない */
		memset(&vm, 0, sizeof vm);
		st = query(proc, 3, &vm, offsetof(struct vm_counters, private_ws), NULL);
		vm.private_ws = vm.ws;
	}
	if (st < 0)
		return -3; /* ESRCH */
	u64 base = __atomic_load_n(&vsize_base, __ATOMIC_RELAXED);
	mem->vsize = vm.virtual_size > base ? vm.virtual_size - base : 0;
	mem->vpeak = vm.peak_virtual > base ? vm.peak_virtual - base : 0;
	mem->rss = vm.ws;
	mem->hwm = vm.peak_ws;
	mem->rss_shared = vm.ws > vm.private_ws ? vm.ws - vm.private_ws : 0;
	mem->data = vm.private_usage;
	return 0;
}
