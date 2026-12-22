/*
 * /dev/dxg (WSL2 の GPU の仮想化ドライバ dxgkrnl の口) を、ydkproc の中で Windows の D3DKMT のサンク
 * (gdi32.dll の D3DKMT*) で作る (Phase 4-3)。
 *
 * WSL2 では GPU のユーザーモードの部品 (libdxcore.so、libd3d12.so、各社の UMD) は Linux の .so で、
 * dxgkrnl は /dev/dxg の ioctl を VMBus でホストの dxgkrnl.sys に送るだけ。その ioctl の構造体は Windows の
 * D3DKMT_* と同じ配置 (ポインタは 64 ビット、ハンドルは 32 ビット) で作ってある。ydkproc はアプリケーションと
 * 同じ Windows のプロセスなので、構造体の中のポインタ (アプリケーションのメモリ) をそのまま D3DKMT に渡せ、
 * Lock2 が返す CPU の番地もそのまま使える。LKL は通さない (GPU の待ちで LKL の CPU を持たない)。
 *
 * - open("/dev/dxg") は LKL の /dev/null を開いて fd の番号を取り、その fd を覚える。ioctl はここで処理する。
 *   close と dup も追う。fork の子は親の記録を引き継ぐ (Linux の dxgkrnl と同じく GPU のハンドルは
 *   引き継がれないが、子が使わなければ問題ない)
 * - ioctl の番号 (_IOWR('G', n, 構造体)) ごとに D3DKMT の関数を呼ぶ。返り値は dxgkrnl と同じく、成功なら
 *   NTSTATUS (0 か STATUS_PENDING などの正の値)、失敗なら errno
 * - Linux だけの ioctl (sync file、ホストとの共有) は ENOTTY。資源と同期オブジェクトの共有 (ShareObjects と NT
 *   ハンドルからの問い合わせ、開き直し) は、NT ハンドルを ydkd に預けて fd にする。fd は fork や SCM_RIGHTS で
 *   ほかのプロセスに渡せる
 * - WaitForSynchronizationObjectFromCpu の async_event (Linux では eventfd) は、Windows のイベントにして
 *   ydkd に見張らせ、鳴ったら ydkd が eventfd に書く (LKP_REQ_DXG_EVENT)
 *
 * 構造体の定義は WSL2 のカーネル (microsoft/WSL2-Linux-Kernel の include/uapi/misc/d3dkmthk.h) による。
 */
#include <windows.h>
#define COBJMACROS
#include <dxgi.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"

#define DXG_MAX_FD 4096
static u8 dxg_fd[DXG_MAX_FD / 8];

static int is_dxg(i64 fd)
{
	return fd >= 0 && fd < DXG_MAX_FD && (dxg_fd[fd >> 3] & (1 << (fd & 7)));
}

static void mark(i64 fd, int on)
{
	if (fd < 0 || fd >= DXG_MAX_FD)
		return;
	if (on)
		dxg_fd[fd >> 3] |= (u8)(1 << (fd & 7));
	else
		dxg_fd[fd >> 3] &= (u8)~(1 << (fd & 7));
}

static int dxg_off;
static int native_env(void);

/* GPU を使わない閉じ込めの段階 (win32k を切ってある): /dev/dxg は ENODEV */
void dxg_disable(void)
{
	dxg_off = 1;
}

/*
 * D3DKMT は構造体の中のポインタ (アプリケーションのメモリ) をカーネルモードで読み書きするので、予約だけのページは
 * 例外にならずエラーになる。D3DKMT の ioctl を使うプロセスは遅延コミットをやめる (sys.c)。大きな PROT_NONE の予約は
 * placeholder にする (ph.c。ROCm が予約の途中に MAP_SHARED を置く)。
 * native_gpu のプロセスは、D3DKMT の ioctl が初めて来たときまで延ばす。Android のアプリは /dev/dxg を開いても
 * YDK_DXG_IOC_NATIVE で Windows の d3d12.dll を受け取るだけで、D3DKMT を呼ぶのはその DLL (自分で確保したメモリを
 * 渡す。DLL のコードが予約だけのページに触れば、ほかのスレッドでも VEH がコミットする)。開いたときにやめると、
 * ART のヒープなど大きな予約が全部コミットになり、アプリ 1 つで 370MB、system_server で 2GB を Windows のコミットに
 * 数えていた。中枢の再起動で古いアプリが残ると、その分ずつ積み上がって Windows のコミットを使い切った (2026-12-01)
 */
static void dxg_kmt_used(void)
{
	static volatile int done;
	if (__atomic_load_n(&done, __ATOMIC_ACQUIRE))
		return;
	mem_lazy_off();
	ph_enable();
	__atomic_store_n(&done, 1, __ATOMIC_RELEASE);
}

i64 dxg_open(i64 upath, i64 flags)
{
	char p[16];
	i64 n = uc_strnlen((const char *)upath, sizeof p);
	if (n != 8 || uc_copy(p, (const void *)upath, 9) < 0 || memcmp(p, "/dev/dxg", 9))
		return MAPS_NOT;
	if (dxg_off)
		return -19; /* ENODEV */
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/null", 2 /* O_RDWR */ | (flags & 02000000 /* CLOEXEC */), 0);
	if (fd >= 0) {
		mark(fd, 1);
		if (!native_env())
			dxg_kmt_used();
	}
	return fd;
}

/*
 * 共有の NT ハンドル (ShareObjects。ROCm はメモリプールの確保を共有して開き直す。win32-gpu-rail は絵を Weston に
 * 渡す)。Linux の dxgkrnl は NT ハンドルの代わりに fd を返し、QueryResourceInfoFromNtHandle と
 * OpenResourceFromNtHandle はその fd を受け取る。fd を fork や SCM_RIGHTS で受け取ったプロセスでも使える。
 * ここでは NT ハンドルを ydkd に預けて、それを表す fd (unix ソケット。ydkd/dxgshare.c) を返し、fd → 自分の
 * プロセスの NT ハンドルの表で読み替える。表に無い fd (ほかのプロセスから受け取ったもの) は、ydkd から自分の
 * プロセスに複製してもらって表に入れる。close で閉じ、dup で複製する。fork の子にハンドルは引き継がれないので、
 * 表は作ったプロセスの中でだけ使う (pid で確かめる。子は ydkd から取り直す)。ydkd に預けられないとき (ydkrun) は
 * LKL の /dev/null の fd を返し、同じプロセスの中だけで使える
 */
static struct {
	HANDLE h;
	DWORD pid;
} shared[DXG_MAX_FD];
static SRWLOCK shared_lock = SRWLOCK_INIT;

static HANDLE shared_get(i64 fd)
{
	if (fd < 0 || fd >= DXG_MAX_FD)
		return NULL;
	AcquireSRWLockShared(&shared_lock);
	HANDLE h = shared[fd].pid == GetCurrentProcessId() ? shared[fd].h : NULL;
	ReleaseSRWLockShared(&shared_lock);
	return h;
}

/* fd の NT ハンドルを h にする (前のものは閉じる。h は NULL でもよい) */
static void shared_set(i64 fd, HANDLE h)
{
	if (fd < 0 || fd >= DXG_MAX_FD) {
		if (h)
			CloseHandle(h);
		return;
	}
	/* ふつうの close と dup (共有を使わないプロセスがほとんど) ではロックを取らない */
	if (!h && !__atomic_load_n(&shared[fd].h, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&shared_lock);
	HANDLE old = shared[fd].pid == GetCurrentProcessId() ? shared[fd].h : NULL;
	shared[fd].h = h;
	shared[fd].pid = h ? GetCurrentProcessId() : 0;
	ReleaseSRWLockExclusive(&shared_lock);
	if (old)
		CloseHandle(old);
}

static void shared_dup(i64 from, i64 to)
{
	HANDLE src = shared_get(from), h = NULL;
	if (src && !DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
		h = NULL;
	shared_set(to, h);
}

void dxg_fd_op(u64 nr, const i64 *a, i64 r)
{
	/* nr は x86-64 の番号: close 3、dup 32、dup2 33、dup3 292、fcntl 72 (F_DUPFD 0、F_DUPFD_CLOEXEC 1030) */
	switch (nr) {
	case 3:
		if (r == 0) {
			mark(a[0], 0);
			shared_set(a[0], NULL);
		}
		break;
	case 32:
	case 33:
	case 292:
		if (r >= 0 && r != a[0]) {
			mark(r, is_dxg(a[0]));
			shared_dup(a[0], r);
		}
		break;
	case 72:
		if (r >= 0 && (a[1] == 0 || a[1] == 1030)) {
			mark(r, is_dxg(a[0]));
			shared_dup(a[0], r);
		}
		break;
	}
}

int dxg_is_fd(i64 fd)
{
	return is_dxg(fd);
}

/* ioctl の番号 (下位8ビット) → D3DKMT の関数名 */
static const char *const names[0x50] = {
	[0x01] = "D3DKMTOpenAdapterFromLuid",
	[0x02] = "D3DKMTCreateDevice",
	[0x04] = "D3DKMTCreateContextVirtual",
	[0x05] = "D3DKMTDestroyContext",
	[0x06] = "D3DKMTCreateAllocation2",
	[0x07] = "D3DKMTCreatePagingQueue",
	[0x08] = "D3DKMTReserveGpuVirtualAddress",
	[0x09] = "D3DKMTQueryAdapterInfo",
	[0x0a] = "D3DKMTQueryVideoMemoryInfo",
	[0x0b] = "D3DKMTMakeResident",
	[0x0c] = "D3DKMTMapGpuVirtualAddress",
	[0x0d] = "D3DKMTEscape",
	[0x0e] = "D3DKMTGetDeviceState",
	[0x0f] = "D3DKMTSubmitCommand",
	[0x10] = "D3DKMTCreateSynchronizationObject2",
	[0x11] = "D3DKMTSignalSynchronizationObject2",
	[0x12] = "D3DKMTWaitForSynchronizationObject2",
	[0x13] = "D3DKMTDestroyAllocation2",
	[0x14] = "D3DKMTEnumAdapters2",
	[0x15] = "D3DKMTCloseAdapter",
	[0x16] = "D3DKMTChangeVideoMemoryReservation",
	[0x18] = "D3DKMTCreateHwQueue",
	[0x19] = "D3DKMTDestroyDevice",
	[0x1b] = "D3DKMTDestroyHwQueue",
	[0x1c] = "D3DKMTDestroyPagingQueue",
	[0x1d] = "D3DKMTDestroySynchronizationObject",
	[0x1e] = "D3DKMTEvict",
	[0x1f] = "D3DKMTFlushHeapTransitions",
	[0x20] = "D3DKMTFreeGpuVirtualAddress",
	[0x21] = "D3DKMTGetContextInProcessSchedulingPriority",
	[0x22] = "D3DKMTGetContextSchedulingPriority",
	[0x24] = "D3DKMTInvalidateCache",
	[0x25] = "D3DKMTLock2",
	[0x26] = "D3DKMTMarkDeviceAsError",
	[0x27] = "D3DKMTOfferAllocations",
	[0x2a] = "D3DKMTQueryAllocationResidency",
	[0x2c] = "D3DKMTReclaimAllocations2",
	[0x2e] = "D3DKMTSetAllocationPriority",
	[0x2f] = "D3DKMTSetContextInProcessSchedulingPriority",
	[0x30] = "D3DKMTSetContextSchedulingPriority",
	[0x31] = "D3DKMTSignalSynchronizationObjectFromCpu",
	[0x32] = "D3DKMTSignalSynchronizationObjectFromGpu",
	[0x33] = "D3DKMTSignalSynchronizationObjectFromGpu2",
	[0x34] = "D3DKMTSubmitCommandToHwQueue",
	[0x35] = "D3DKMTSubmitSignalSyncObjectsToHwQueue",
	[0x36] = "D3DKMTSubmitWaitForSyncObjectsToHwQueue",
	[0x37] = "D3DKMTUnlock2",
	[0x38] = "D3DKMTUpdateAllocationProperty",
	[0x39] = "D3DKMTUpdateGpuVirtualAddress",
	[0x3a] = "D3DKMTWaitForSynchronizationObjectFromCpu",
	[0x3b] = "D3DKMTWaitForSynchronizationObjectFromGpu",
	[0x3c] = "D3DKMTGetAllocationPriority",
	[0x3d] = "D3DKMTQueryClockCalibration",
	[0x3e] = "D3DKMTEnumAdapters3",
	[0x43] = "D3DKMTQueryStatistics",
	[0x48] = "D3DKMTEnumProcesses",
	[0x49] = "D3DKMTIsFeatureEnabled",
	[0x3f] = "D3DKMTShareObjects",
	[0x40] = "D3DKMTOpenSyncObjectFromNtHandle2",
	[0x41] = "D3DKMTQueryResourceInfoFromNtHandle",
	[0x42] = "D3DKMTOpenResourceFromNtHandle",
	/* 0x44-0x47 Linux だけ (ホストとの共有、sync file) は無し */
};

typedef LONG(APIENTRY *d3dkmt_fn)(void *);
static d3dkmt_fn fns[0x50];
static u8 looked[0x50];

/* NTSTATUS → errno (dxgkrnl の ntstatus2int と同じ考え方) */
static i64 nt_errno(LONG st)
{
	switch ((u32)st) {
	case 0xC0000017: /* NO_MEMORY */
	case 0xC000009A: /* INSUFFICIENT_RESOURCES */
		return -12;
	case 0xC0000022: /* ACCESS_DENIED */
		return -13;
	case 0xC0000120: /* CANCELLED */
		return -125;
	case 0xC0000034: /* OBJECT_NAME_NOT_FOUND */
	case 0xC0000225: /* NOT_FOUND */
		return -2;
	case 0xC00000BB: /* NOT_SUPPORTED */
	case 0xC0000002: /* NOT_IMPLEMENTED */
		return -95; /* EOPNOTSUPP */
	case 0xC0000023: /* BUFFER_TOO_SMALL */
		return -105; /* ENOBUFS */
	case 0xC01E0001: /* GRAPHICS_... DEVICE_REMOVED */
		return -19;
	case 0xC0000024: /* OBJECT_TYPE_MISMATCH: libd3d12 の OpenSharedHandle は、共有の fd をまず資源として問い合わせ、
			  * これなら同期オブジェクト (フェンス) として開き直す (dxgkrnl の ntstatus2int も EPROTOTYPE) */
		return -91; /* EPROTOTYPE */
	default:
		return -22; /* EINVAL */
	}
}

/*
 * KMTQAITYPE_UMDRIVERNAME (D3DKMT_UMDFILENAMEINFO { KMTUMDVERSION Version; WCHAR UmdFileName[MAX_PATH]; }) は、
 * Windows のプロセスには Windows の UMD (DriverStore の igd12umd64.dll など) を返す。WSL2 の GPU-PV のアダプター
 * なら Linux の UMD を返すところで、libd3d12core はそのパスを /usr/lib/wsl/drivers の下に読み替えて dlopen する。
 * 同じフォルダに "lib" + 名前 + ".so" (Intel の libigd12umd64.so) か名前 + ".so" (AMD の amdxc64.so) があれば
 * それに替える。各社が WSL2 の VM に返す Linux の UMD は表示アダプターのクラスのキーの UserModeDriverNameWsl に
 * あり、Intel と AMD はこの名前と同じ。
 * NVIDIA は Windows の UMD が nvldumdx.dll、Linux の UMD が libnvwgf2umx.so で、名前の置き換えでは当たらない
 * (替えないと D3D12 のデバイスを作るところで DXGI_ERROR_UNSUPPORTED になる)。そこで、表示アダプターのクラスの
 * キーの UserModeDriverNameWsl に替える。libnvwgf2umx.so は、VM から来たことを示す Escape の VirtualMachineData を
 * 前提にしているとみられ、Windows のプロセスからはその印を付けられない (付けると STATUS_INVALID_PARAMETER)。
 * 替えて読み込ませると、いくつかの Escape が失敗する (閉じ込めると STATUS_INVALID_HANDLE) が、UMD は気にせず進み、
 * D3D12 と d3d12 の OpenGL と Vulkan (dzn) が動いた (2026-11-14、RTX 3090)。失敗させている Escape が何をするもの
 * かは分かっていない。ydkd を起動する Windows の環境変数に YDK_DXG_WSL_UMD=0 があれば替えない
 *
 * あるかどうかは、LKL の中の /usr/lib/wsl/drivers (ydkd が DriverStore\FileRepository を見せたもの) で確かめる。
 * 閉じ込めた ydkproc (ydkd の sandbox.c) は DriverStore を直接は読めず、Windows のパスで確かめると「無い」に
 * なって d3d12 が動かなかった
 */
static int umd_so_exists(const WCHAR *so)
{
	const WCHAR *p = so;
	for (; *p; p++)
		if (!_wcsnicmp(p, L"\\FileRepository\\", 16))
			break;
	if (!*p)
		return GetFileAttributesW(so) != INVALID_FILE_ATTRIBUTES; /* DriverStore の外 */
	char rest[MAX_PATH * 3], path[MAX_PATH * 3 + 32];
	if (!WideCharToMultiByte(CP_UTF8, 0, p + 16, -1, rest, sizeof rest, NULL, NULL))
		return 0;
	for (char *c = rest; *c; c++)
		if (*c == '\\')
			*c = '/';
	snprintf(path, sizeof path, "/usr/lib/wsl/drivers/%s", rest);
	return LK4(__lkl__NR_faccessat, LKL_AT_FDCWD, path, 0 /* F_OK */, 0) == 0;
}

/* Windows の UMD を UserModeDriverName に持つアダプターの UserModeDriverNameWsl に替える (YDK_DXG_WSL_UMD=0 なら
 * 替えない)。閉じ込めた ydkproc はレジストリを読めないので、閉じ込める前 (dxg_preload) に表にしておく。
 * ydkd が d3d12 を既定にするかを決めるときも同じ決まりで数える (boot.c の gpu_gl_probe) */
#define UMD_ADAPTERS 8
static struct {
	WCHAR win[2048]; /* UserModeDriverName (REG_MULTI_SZ) */
	WCHAR wsl[MAX_PATH];
} umds[UMD_ADAPTERS];
static int n_umds;
static INIT_ONCE umd_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK umd_table_load(INIT_ONCE *once, void *param, void **ctx)
{
	(void)once, (void)param, (void)ctx;
	char off[4];
	if (GetEnvironmentVariableA("YDK_DXG_WSL_UMD", off, sizeof off) == 1 && off[0] == '0')
		return TRUE;
	HKEY cls;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
			  L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}", 0,
			  KEY_READ, &cls))
		return TRUE;
	WCHAR sub[16];
	for (DWORD i = 0; n_umds < UMD_ADAPTERS; i++) {
		DWORD sl = sizeof sub / sizeof sub[0];
		LONG e = RegEnumKeyExW(cls, i, sub, &sl, NULL, NULL, NULL, NULL);
		if (e == ERROR_NO_MORE_ITEMS)
			break;
		if (e)
			continue;
		memset(&umds[n_umds], 0, sizeof umds[0]);
		DWORD wl = sizeof umds[0].wsl, ul = sizeof umds[0].win - 2 * sizeof(WCHAR);
		if (RegGetValueW(cls, sub, L"UserModeDriverNameWsl", RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, NULL,
				 umds[n_umds].wsl, &wl) ||
		    RegGetValueW(cls, sub, L"UserModeDriverName", RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, NULL,
				 umds[n_umds].win, &ul))
			continue;
		n_umds++;
	}
	RegCloseKey(cls);
	return TRUE;
}

static const WCHAR *umd_wsl(const WCHAR *win)
{
	InitOnceExecuteOnce(&umd_once, umd_table_load, NULL, NULL);
	for (int i = 0; i < n_umds; i++)
		for (const WCHAR *p = umds[i].win; *p; p += wcslen(p) + 1)
			if (!_wcsicmp(p, win))
				return umds[i].wsl;
	return NULL;
}

static void umd_name(u8 *info, u32 size)
{
	if (!info || size < 4 + 2 * 16)
		return;
	WCHAR *name = (WCHAR *)(info + 4);
	size_t max = (size - 4) / 2, n = 0;
	while (n < max && name[n])
		n++;
	if (n < 5 || n >= max || n + 8 >= MAX_PATH)
		return;
	if (_wcsicmp(name + n - 4, L".dll"))
		return;
	const WCHAR *wsl = umd_wsl(name);
	if (wsl && wcslen(wsl) < max && umd_so_exists(wsl)) {
		wcscpy(name, wsl);
		if (lkr_verbose)
			lkr_log("/dev/dxg: UMD を Linux のもの (%ls、UserModeDriverNameWsl) にしました", wsl);
		return;
	}
	size_t base = n;
	while (base > 0 && name[base - 1] != L'\\' && name[base - 1] != L'/')
		base--;
	WCHAR so[MAX_PATH + 8];
	memcpy(so, name, base * 2);
	memcpy(so + base, L"lib", 6);
	memcpy(so + base + 3, name + base, (n - 4 - base) * 2);
	memcpy(so + n - 1, L".so", 8); /* base + 3 + (n - 4 - base) = n - 1 */
	size_t len = n + 3; /* NUL まで */
	if (!umd_so_exists(so)) {
		memmove(so + base, so + base + 3, (n - base) * 2); /* "lib" を外す (".so" と NUL も詰める) */
		len = n;
		if (!umd_so_exists(so)) {
			if (lkr_verbose)
				lkr_log("/dev/dxg: UMD %ls の Linux のもの (lib*.so / *.so) がありません", name);
			return;
		}
	}
	if (len > max)
		return;
	memcpy(name, so, len * 2);
	if (lkr_verbose)
		lkr_log("/dev/dxg: UMD を Linux のもの (%ls) にしました", so + base);
}

/*
 * gdi32.dll (D3DKMT は dxcore への転送で、dxcore は番号でしか出していないので gdi32 から引く) を読み込む。gdi32 は
 * gdi32full、user32、imm32 も引き込み、それらの DLL_THREAD_DETACH が Linux のスレッドの終わりに走って落ちた
 * (imm32 でアクセス違反。最初のスレッドが終わった後もそのスタックの上で続くスレッドなど)。ここでは D3DKMT のため
 * だけに入るので、スレッドごとの通知を止める
 */
static HMODULE gdi_load(void)
{
	HMODULE g = GetModuleHandleA("gdi32.dll");
	if (g)
		return g;
	g = LoadLibraryA("gdi32.dll");
	static const char *const quiet[] = {"gdi32.dll", "gdi32full.dll", "user32.dll", "imm32.dll"};
	for (unsigned i = 0; g && i < sizeof quiet / sizeof quiet[0]; i++) {
		HMODULE m = GetModuleHandleA(quiet[i]);
		if (m)
			DisableThreadLibraryCalls(m);
	}
	return g;
}

/*
 * 複製した子 (RtlCloneUserProcess。fork と、予備のひな形の複製) で win32k の syscall (D3DKMT) を使えるようにする。子は win32k に
 * つながっていないので、最初の D3DKMT でカーネルがプロセスとスレッドをつなぎ直す。次の 2 つがあると、それが失敗して
 * D3DKMT がどれも STATUS_INVALID_SYSTEM_SERVICE (0xc000001c) になる (1 つ目は exp/clonegui.c で、2 つ目は ydkproc で確かめた。
 * internal/backlog.md):
 * - スレッドをつなぐとき、カーネルは user32 の ClientThreadSetup を呼び返す。この関数は TEB の Win32ClientInfo の最初の
 *   0x8 (初期化済み) が立っていると失敗を返す。子の TEB は親の写しなので、親が win32k を使った後 (user32 を読み込むだけで
 *   使う) なら立っている。子で、新しいスレッドと同じ 0 にする
 * - プロセスをつなぐとき、カーネルはウィンドウステーションとデスクトップを、プロセスのパラメータの DesktopInfo の名前で
 *   開く。親は起動の間のトークンでつないだが、子には制限トークン (sandbox.c の sb_primary) しか無く、失敗する。名前が
 *   無ければ継承したハンドルを使うので、親で 2 つのハンドルを継承するものにし (desk_inherit)、子で名前を消す。
 *   渡るのは親が今使っているものだけ (docs/security.md)
 */
static int desk_inherited;

static void desk_inherit(void)
{
	typedef HANDLE(WINAPI * winsta_t)(void);
	typedef HANDLE(WINAPI * desk_t)(DWORD);
	HMODULE u = GetModuleHandleA("user32.dll");
	winsta_t ws = u ? (winsta_t)(void *)GetProcAddress(u, "GetProcessWindowStation") : NULL;
	desk_t dk = u ? (desk_t)(void *)GetProcAddress(u, "GetThreadDesktop") : NULL;
	HANDLE w = ws ? ws() : NULL, d = dk ? dk(GetCurrentThreadId()) : NULL;
	desk_inherited = w && d && SetHandleInformation(w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
			 SetHandleInformation(d, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	if (!desk_inherited)
		lkr_log("/dev/dxg: デスクトップのハンドルを継承するものにできません (err %lu。fork の子で GPU を使えません)",
			GetLastError());
}

/* 複製した子で、Linux のコードや Windows の DLL が win32k を使う前に呼ぶ (rpc.c の lk_fork と tmpl_serve)。/dev/dxg を使わせない
 * ydkproc では何もしない: win32-rail の Weston はユーザーの画面のデスクトップ (WinSta0\\Default) にいるので、fork の子まで
 * そこにつながれるようにしない */
void dxg_clone_child(void)
{
	if (dxg_off)
		return;
	u8 *teb = (u8 *)NtCurrentTeb();
	*(u64 *)(teb + 0x78) = 0;	/* Win32ThreadInfo */
	memset(teb + 0x800, 0, 62 * 8); /* Win32ClientInfo[62] */
	if (desk_inherited) {
		u8 *peb = *(u8 **)(teb + 0x60), *params = *(u8 **)(peb + 0x20);
		memset(params + 0xc0, 0, 16); /* RTL_USER_PROCESS_PARAMETERS の DesktopInfo (UNICODE_STRING) */
	}
}

/* 閉じ込めた ydkproc は、起動の間のトークンを捨てると gdi32.dll を読めなくなるので、先に引いておく */
void dxg_preload(void)
{
	InitOnceExecuteOnce(&umd_once, umd_table_load, NULL, NULL);
	HMODULE g = gdi_load();
	for (unsigned nr = 0; nr < 0x50; nr++)
		if (names[nr] && !looked[nr]) {
			fns[nr] = g ? (d3dkmt_fn)GetProcAddress(g, names[nr]) : NULL;
			looked[nr] = 1;
		}
	desk_inherit();
}

static __thread int in_d3dkmt;

/* D3DKMT を呼んでいる間か (trap.c: その間の STATUS_INVALID_HANDLE の例外は、呼び出しの失敗として続ける) */
int dxg_in_call(void)
{
	return in_d3dkmt;
}

/*
 * ShareObjects。Windows の D3DKMTShareObjects はほかと違って構造体を受け取らず、(cObjects, hObjects,
 * pObjectAttributes, dwDesiredAccess, phSharedNtHandle) の 5 つの引数を取る。pObjectAttributes は省けない。
 * Linux の d3dkmt_shareobjects (object_count +0、objects +8、object_attr +16、desired_access +24、shared_handle +32)
 * の object_attr は Linux では使わないので、名前も記述子も無い OBJECT_ATTRIBUTES を渡す。返る NT ハンドルは fd にして
 * shared_handle に書く
 */
typedef LONG(APIENTRY *share_fn)(UINT, const UINT *, void *, DWORD, HANDLE *);

static i64 share_objects(d3dkmt_fn fn, u8 *arg)
{
	struct {
		ULONG Length;
		HANDLE RootDirectory;
		void *ObjectName;
		ULONG Attributes;
		void *SecurityDescriptor;
		void *SecurityQualityOfService;
	} oa = {sizeof oa, NULL, NULL, 0, NULL, NULL};
	u32 count = *(u32 *)arg, access = *(u32 *)(arg + 24);
	const UINT *objs = *(const UINT **)(arg + 8);
	u64 *out = *(u64 **)(arg + 32);
	if (!objs || !out)
		return -14;
	HANDLE h = NULL;
	in_d3dkmt = 1;
	LONG st = ((share_fn)(void *)fn)(count, objs, &oa, access, &h);
	in_d3dkmt = 0;
	if (lkr_verbose)
		lkr_log("/dev/dxg: D3DKMTShareObjects = 0x%lx", (unsigned long)st);
	if (st < 0)
		return nt_errno(st);
	i64 fd = lk_dxg_share(h, 0);
	if (fd == -38 /* ENOSYS: ydkrun */)
		fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/null", 2 /* O_RDWR */ | 02000000 /* O_CLOEXEC */, 0);
	if (fd < 0 || fd >= DXG_MAX_FD) {
		if (fd >= 0)
			LK1(__lkl__NR_close, fd);
		CloseHandle(h);
		return fd < 0 ? fd : -24; /* EMFILE */
	}
	shared_set(fd, h);
	*out = (u64)fd;
	return 0;
}

/* 共有の fd の、自分のプロセスの NT ハンドル。表に無ければ ydkd から複製してもらって表に入れる。*owned が 1 なら
 * 表に入れられなかった (fd が大きい) ので呼んだ側が閉じる */
static HANDLE shared_for(i64 fd, int *owned)
{
	*owned = 0;
	HANDLE h = shared_get(fd);
	if (h)
		return h;
	i64 r = lk_dxg_import(fd);
	if (r <= 0)
		return NULL;
	h = (HANDLE)(uintptr_t)r;
	if (fd < 0 || fd >= DXG_MAX_FD) {
		*owned = 1;
		return h;
	}
	/* 同じ fd をほかのスレッドが先に入れていたら、そちらを使う */
	AcquireSRWLockExclusive(&shared_lock);
	HANDLE cur = shared[fd].pid == GetCurrentProcessId() ? shared[fd].h : NULL;
	if (!cur) {
		shared[fd].h = h;
		shared[fd].pid = GetCurrentProcessId();
	}
	ReleaseSRWLockExclusive(&shared_lock);
	if (cur) {
		CloseHandle(h);
		return cur;
	}
	return h;
}

/*
 * YDK_DXG_IOC_NTHANDLE: 共有の fd (ShareObjects が返したもの。ほかのプロセスから受け取ったものでもよい) の NT ハンドルを、
 * 呼んだプロセスのものとして複製して *(u64 *)arg に書く (呼んだ側が閉じる)。Weston の win32-gpu-rail が、アプリから
 * Wayland で受け取った絵とフェンスを D3D11 で開くのに使う。/dev/dxg を開いていないプロセスでも使える
 */
i64 dxg_nthandle_ioctl(i64 fd, i64 arg)
{
	if (!arg)
		return -14;
	int owned;
	HANDLE h = shared_for(fd, &owned);
	if (!h)
		return -22;
	HANDLE out = NULL;
	if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS))
		out = NULL;
	if (owned)
		CloseHandle(h);
	if (!out)
		return -12;
	u64 v = (u64)(uintptr_t)out;
	if (uc_copy((void *)arg, &v, sizeof v) < 0) {
		CloseHandle(out);
		return -14;
	}
	return 0;
}

/*
 * native_gpu (ydk.conf。ydkd が YDK_NATIVE_GPU=1 で知らせる。internal/android.md): Linux のプログラムに、Windows の
 * D3D12 の入口の関数 (下の表のものだけ) を渡す。ydkproc は Windows のプロセスなので、Linux のコードは受け取った関数と
 * その COM のオブジェクトを Windows の呼び出し規約 (ms_abi) でそのまま呼べる (TEB のスタックの範囲は Linux のスタックに
 * 合わせてある。thread.c の set_stack_bounds)。中で起きた例外はその DLL の SEH に任せる (trap.c)
 *
 * YDK_DXG_IOC_NATIVE: 入力は "DLL!関数" (NUL 終端、56 バイトまで)、出力は +56 の u64 の番地。表に無いものと、native_gpu で
 * ないプロセスは EPERM
 */
#define YDK_DXG_IOC_NATIVE 0xc0404771u /* _IOWR('G', 0x71, 64 バイト) */
static const char *const native_allow[] = {
	"d3d12.dll!D3D12CreateDevice",
	"d3d12.dll!D3D12GetDebugInterface",
	"d3d12.dll!D3D12GetInterface",
	"d3d12.dll!D3D12EnableExperimentalFeatures",
	"d3d12.dll!D3D12SerializeRootSignature",
	"d3d12.dll!D3D12SerializeVersionedRootSignature",
	"d3d12.dll!D3D12CreateRootSignatureDeserializer",
	"d3d12.dll!D3D12CreateVersionedRootSignatureDeserializer",
	"dxcore.dll!DXCoreCreateAdapterFactory",
	/* フェンスを待つイベント (ID3D12Fence::SetEventOnCompletion に渡す) と、共有のハンドルを閉じる。Mesa の d3d12 */
	"kernel32.dll!CreateEventW",
	"kernel32.dll!WaitForSingleObject",
	"kernel32.dll!CloseHandle",
};
static int native_on = -1;
static volatile int native_used;

static int native_env(void)
{
	if (native_on < 0) {
		char v[4] = "";
		native_on = GetEnvironmentVariableA("YDK_NATIVE_GPU", v, sizeof v) == 1 && v[0] == '1';
	}
	return native_on;
}

/*
 * fork の子 (RtlCloneUserProcess) には、カーネルや csrss や win32k がプロセスに写した区画のうち、子に引き継がない形
 * (ViewUnmap) のものが写らない。調べると、CSR の読み取り専用の共有メモリ (PEB の ReadOnlySharedMemoryBase、1 MB) と
 * win32k の区画 4 つ (PEB の GdiSharedHandleTable、user32 の gSharedInfo が指すウィンドウのハンドルの表など) が子に
 * 無かった。CSR の区画には BASE_STATIC_SERVER_DATA (Windows のディレクトリ、版など) があり、KERNELBASE の
 * GetSystemDirectoryW などが読む (d3d12.dll の DllMain が呼ぶ)。AMD のドライバー (amdihk64.dll) は user32 の IsWindow
 * を呼び、これはハンドルの表を読む。子でこれらを読むと落ちた (Android のアプリは zygote を fork したもの)。
 * そこで、最初の fork の前に、親がこれらの区画の中身を私有のメモリに写しておき (fork でそのまま子に写る)、子でその番地が
 * 空いていたら、同じ番地に私有のメモリを取って中身を戻す (読み取り専用)。CSR の区画は csrss が作ったあと変わらない。
 * win32k の区画はカーネルが中身を変えるので、子が見るのは写したときの古いもの (子の Linux のプログラムはウィンドウを
 * 使わず、D3D12 は D3DKMT を使う。IsWindow は子に無いウィンドウを無いと答えればよい)。fork しないプロセスは何もしない
 */
#define VIEW_RANGES 16
static struct view {
	u64 base, span;
	int n;
	u64 off[VIEW_RANGES], len[VIEW_RANGES];
	u8 *copy;
} views[8];
static int nviews, views_taken;

static void view_take(u64 ptr)
{
	MEMORY_BASIC_INFORMATION m;
	if (!ptr || nviews == 8 || !VirtualQuery((void *)ptr, &m, sizeof m) || m.Type != MEM_MAPPED)
		return;
	u64 base = (u64)m.AllocationBase, a = base, total = 0;
	for (int i = 0; i < nviews; i++)
		if (views[i].base == base)
			return;
	struct view *v = &views[nviews];
	int n = 0;
	while (VirtualQuery((void *)a, &m, sizeof m) && (u64)m.AllocationBase == base && m.State != MEM_FREE) {
		if (m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
			if (n == VIEW_RANGES)
				return;
			v->off[n] = a - base;
			v->len[n] = m.RegionSize;
			total += m.RegionSize;
			n++;
		}
		a += m.RegionSize;
	}
	u8 *p = n ? VirtualAlloc(NULL, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
	if (!p)
		return;
	for (int i = 0, o = 0; i < n; o += v->len[i], i++)
		memcpy(p + o, (void *)(base + v->off[i]), v->len[i]);
	v->base = base;
	v->span = a - base;
	v->n = n;
	v->copy = p;
	nviews++;
}

static void views_take(void)
{
	u64 peb = __readgsqword(0x60); /* TEB の ProcessEnvironmentBlock */
	view_take(*(u64 *)(peb + 0x88)); /* ReadOnlySharedMemoryBase (CSR) */
	view_take(*(u64 *)(peb + 0xf8)); /* GdiSharedHandleTable */
	/* user32 の SHAREDINFO: psi (SERVERINFO)、aheList (ハンドルの表)、HeEntrySize、pDispInfo */
	HMODULE u = GetModuleHandleA("user32.dll");
	u64 *si = u ? (u64 *)(void *)GetProcAddress(u, "gSharedInfo") : NULL;
	if (si) {
		view_take(si[0]);
		view_take(si[1]);
		view_take(si[3]);
	}
}

static void views_restore(void)
{
	for (int k = 0; k < nviews; k++) {
		struct view *v = &views[k];
		MEMORY_BASIC_INFORMATION m;
		if (!VirtualQuery((void *)v->base, &m, sizeof m) || m.State != MEM_FREE)
			continue;
		if (!VirtualAlloc((void *)v->base, v->span, MEM_RESERVE, PAGE_NOACCESS)) {
			lkr_log("/dev/dxg: native_gpu: fork の子に Windows のセクションを 0x%llx に戻せません (err %lu)",
				(unsigned long long)v->base, GetLastError());
			continue;
		}
		DWORD old;
		for (int i = 0, o = 0; i < v->n; o += v->len[i], i++) {
			void *d = (void *)(v->base + v->off[i]);
			if (!VirtualAlloc(d, v->len[i], MEM_COMMIT, PAGE_READWRITE))
				break;
			memcpy(d, v->copy + o, v->len[i]);
			VirtualProtect(d, v->len[i], PAGE_READONLY, &old);
		}
	}
}

/*
 * ntdll のローダーは、プロセスの初めに開いた \KnownDlls のオブジェクトディレクトリのハンドルで、DLL を読み込むたびに
 * KnownDlls の区画を探す (LdrpFindKnownDll)。fork の子 (RtlCloneUserProcess) には継承するハンドルしか写らないので、
 * 子で DLL を読み込むと無効なハンドルになり、厳しいハンドルの確かめで落ちた (D3D12 を子で初めて使うとき)。そのハンドルを
 * 継承するものにしておく (子にも同じ値で写る)。ハンドルは自分のハンドルの一覧 (ProcessHandleInformation) から、種類が
 * Directory で名前が \KnownDlls のものを探す (無効なハンドルを調べると、それも厳しい確かめで落ちるので、当て推量はしない)。
 * レジストリの Image File Execution Options のキーのハンドルも同じ: ntdll が覚えていて、RPC を初めて使うときに読む
 * (rpcrt4 の PerformRpcInitialization → RpcpApplyIFEOConfigurations → LdrQueryImageFileExecutionOptions)。Android の
 * アプリが GPU を使い始めると LsaLookupPrivilegeValue から RPC が初期化され、子では無効なハンドルで終わるか (終了コード
 * 137)、そのスレッドだけが消えて止まっていた (ANR。2026-12-03)
 */
typedef LONG(NTAPI *ntqip_t)(HANDLE, int, void *, ULONG, ULONG *);
typedef LONG(NTAPI *ntqo2_t)(HANDLE, int, void *, ULONG, ULONG *);
struct hsnap_ent {
	HANDLE h;
	ULONG_PTR handle_count, pointer_count;
	ULONG access, type_index, attributes, reserved;
};
struct hsnap {
	ULONG_PTR n, reserved;
	struct hsnap_ent e[1];
};
struct ustr {
	USHORT len, max;
	WCHAR *buf;
};

static void knowndlls_inherit(void)
{
	HMODULE nt = GetModuleHandleA("ntdll.dll");
	ntqip_t qip = (ntqip_t)(void *)GetProcAddress(nt, "NtQueryInformationProcess");
	ntqo2_t qo = (ntqo2_t)(void *)GetProcAddress(nt, "NtQueryObject");
	if (!qip || !qo)
		return;
	ULONG size = 1 << 16, got = 0;
	struct hsnap *s = NULL;
	for (int tries = 0; tries < 4; tries++) {
		s = malloc(size);
		if (!s)
			return;
		LONG st = qip(GetCurrentProcess(), 51 /* ProcessHandleInformation */, s, size, &got);
		if (st >= 0)
			break;
		free(s);
		s = NULL;
		size = got > size ? got + 4096 : size * 2;
	}
	if (!s)
		return;
	union {
		struct ustr name;
		BYTE b[1024];
	} u;
	static const WCHAR ifeo_tail[] = L"\\Image File Execution Options";
	const USHORT ifeo_len = (USHORT)(sizeof ifeo_tail - sizeof(WCHAR));
	int known = 0, ifeo = 0;
	for (ULONG_PTR i = 0; i < s->n && !(known && ifeo); i++) {
		HANDLE h = s->e[i].h;
		if (qo(h, 2 /* ObjectTypeInformation */, &u, sizeof u, &got) < 0 || !u.name.buf)
			continue;
		int dir = u.name.len == 18 && !wcsncmp(u.name.buf, L"Directory", 9);
		int key = u.name.len == 6 && !wcsncmp(u.name.buf, L"Key", 3);
		if (!dir && !key)
			continue;
		if (qo(h, 1 /* ObjectNameInformation */, &u, sizeof u, &got) < 0 || !u.name.buf)
			continue;
		if (dir && !known && u.name.len == 20 && !wcsncmp(u.name.buf, L"\\KnownDlls", 10)) {
			if (SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
				known = 1;
		} else if (key && !ifeo && u.name.len >= ifeo_len &&
			   !_wcsnicmp(u.name.buf + (u.name.len - ifeo_len) / sizeof(WCHAR), ifeo_tail, ifeo_len / sizeof(WCHAR))) {
			if (SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
				ifeo = 1;
		}
	}
	free(s);
	if (!known)
		lkr_log("/dev/dxg: \\KnownDlls のハンドルを継承するものにできません (fork の子で DLL を読み込めません)");
	/* IFEO のキーはローダーがプロセスの初めに読んだときだけ開いている (無ければ子も自分で開くので困らない) */
	if (!ifeo && lkr_verbose)
		lkr_log("/dev/dxg: native_gpu: Image File Execution Options のキーのハンドルがありません");
}

/*
 * fork の子は csrss とつながっていない (CSR のポートのハンドルとその共有メモリが子に無い)。Windows の NLS (ロケール、
 * 照合、文字コードの変換の表) は、初めて使うときに表を読み込み、ユーザーの既定のロケール (名前なし) の設定の写しは
 * csrss に問い合わせて作る。子で初めて使うと落ちる (internal/history/phase4.md の lkr_log の getenv と同じ。DXCore の
 * std::wstring_convert が作る std::locale は msvcp_win の _Getdateorder で名前なしのロケールを使う)。そこで最初の
 * fork の前に親で一通り使っておく。ydkproc の最初のスレッドは、スレッド専用の写しを使う (TEB の +0x179c が 2、+0x17a0
 * が写し) が、Linux のスレッドはプロセス全体の写しを使うので、新しいスレッドで使う。D3D12 の DLL は親で読み込まない
 * (DLL が作ったハンドルが子に無く、無効なハンドルで落ちる)
 */
static DWORD WINAPI nls_warm(void *arg)
{
	(void)arg;
	WCHAR name[LOCALE_NAME_MAX_LENGTH], buf[256];
	char cb[256];
	if (!GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH))
		wcscpy(name, L"en-US");
	GetSystemDefaultLocaleName(buf, 256);
	static const LCTYPE types[] = {LOCALE_SNAME, LOCALE_SDECIMAL, LOCALE_STHOUSAND, LOCALE_IDEFAULTANSICODEPAGE,
				       LOCALE_SISO639LANGNAME, LOCALE_SENGLISHLANGUAGENAME, LOCALE_IDATE, LOCALE_ILDATE,
				       LOCALE_SSHORTDATE, LOCALE_SLONGDATE, LOCALE_STIMEFORMAT};
	const WCHAR *locs[] = {LOCALE_NAME_USER_DEFAULT, name, LOCALE_NAME_INVARIANT, L"en-US"};
	for (unsigned l = 0; l < sizeof locs / sizeof locs[0]; l++) {
		for (unsigned t = 0; t < sizeof types / sizeof types[0]; t++)
			GetLocaleInfoEx(locs[l], types[t], buf, 256);
		CompareStringEx(locs[l], NORM_IGNORECASE, L"Abc", -1, L"abd", -1, NULL, NULL, 0);
		LCMapStringEx(locs[l], LCMAP_LOWERCASE, L"ABC", -1, buf, 256, NULL, NULL, 0);
		LCMapStringEx(locs[l], LCMAP_SORTKEY, L"ABC", -1, buf, 256, NULL, NULL, 0);
	}
	GetLocaleInfoW(LOCALE_USER_DEFAULT, LOCALE_ILDATE, buf, 256);
	GetLocaleInfoA(LOCALE_USER_DEFAULT, LOCALE_ILDATE, cb, sizeof cb);
	GetThreadLocale();
	CompareStringOrdinal(L"abc", -1, L"ABC", -1, TRUE);
	WORD ty[4];
	GetStringTypeW(CT_CTYPE1, L"aB1", 3, ty);
	GetStringTypeW(CT_CTYPE2, L"aB1", 3, ty);
	GetStringTypeW(CT_CTYPE3, L"aB1", 3, ty);
	static const UINT cps[] = {CP_ACP, CP_OEMCP, CP_UTF8, 1252, 932};
	for (unsigned i = 0; i < sizeof cps / sizeof cps[0]; i++) {
		MultiByteToWideChar(cps[i], 0, "abc", -1, buf, 256);
		WideCharToMultiByte(cps[i], 0, L"abc", -1, cb, sizeof cb, NULL, NULL);
	}
	FoldStringW(MAP_FOLDCZONE, L"abc", -1, buf, 256);
	/* msvcp_win (C++ の実行時ライブラリ。D3D12 と DXCore が使う) は読み込んでも DLL のハンドルを作らない */
	HMODULE cp = LoadLibraryExA("msvcp_win.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	int (*dateorder)(void) = cp ? (int (*)(void))(void *)GetProcAddress(cp, "_Getdateorder") : NULL;
	if (dateorder)
		dateorder();
	return 0;
}

/* fork の子で Windows の DLL を読み込むことがあるか: native_gpu と、/dev/kvm (kvm.c。QEMU は -daemonize で fork した子で
 * /dev/kvm を開いて WHP の DLL を読む。libvirt は QEMU の能力をそうして調べる) */
static int fork_dll_env(void)
{
	return native_env() || kvm_on();
}

/* native_gpu と kvm: fork の前に親で呼ぶ (rpc.c の lk_fork。fork の錠を取る前)。用意は最初の fork のときだけ */
void dxg_fork_before(void)
{
	if (views_taken || !fork_dll_env())
		return;
	views_taken = 1;
	HANDLE t = CreateThread(NULL, 0, nls_warm, NULL, 0, NULL);
	if (t) {
		WaitForSingleObject(t, INFINITE);
		CloseHandle(t);
	}
	knowndlls_inherit();
	views_take();
	if (lkr_verbose) {
		u64 total = 0;
		for (int k = 0; k < nviews; k++)
			for (int i = 0; i < views[k].n; i++)
				total += views[k].len[i];
		lkr_log("/dev/dxg: native_gpu: fork の子に引き継がれない Windows のセクション %d 個 (%llu KB) をコピーしました", nviews,
			(unsigned long long)(total >> 10));
	}
}

/* native_gpu と kvm: fork の子で、Linux のコードに戻る前に呼ぶ (rpc.c の lk_fork) */
void dxg_fork_child(void)
{
	if (!fork_dll_env())
		return;
	views_restore();
	/* ローダーは DLL を読み込むたびに、kernel32 が登録した関数で DLL のマニフェストを調べ、あれば活性化コンテキスト
	 * を csrss に作らせる (CreateActCtx)。子は csrss とつながっていないので落ちる (D3D12Core.dll が GPU のドライバーの
	 * DLL を読み込むとき)。子では調べさせない (ローダーは NULL なら飛ばす) */
	typedef void(NTAPI * prober_t)(void *, void *, void *);
	prober_t set = (prober_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrSetDllManifestProber");
	if (set)
		set(NULL, NULL, NULL);
}

int dxg_native_used(void)
{
	return native_used;
}

static i64 native_proc(i64 arg)
{
	if (!native_env())
		return -1; /* EPERM */
	struct {
		char name[56];
		u64 fn;
	} a;
	if (uc_copy(&a, (const void *)arg, sizeof a) < 0)
		return -14;
	a.name[sizeof a.name - 1] = 0;
	unsigned i = 0;
	while (i < sizeof native_allow / sizeof native_allow[0] && strcmp(a.name, native_allow[i]))
		i++;
	if (i == sizeof native_allow / sizeof native_allow[0]) {
		lkr_log("/dev/dxg: native_gpu で渡さない関数です: %s", a.name);
		return -1;
	}
	char dll[32];
	const char *bang = strchr(a.name, '!');
	size_t dl = (size_t)(bang - a.name);
	memcpy(dll, a.name, dl);
	dll[dl] = 0;
	HMODULE m = LoadLibraryExA(dll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	FARPROC p = m ? GetProcAddress(m, bang + 1) : NULL;
	if (!p) {
		lkr_log("/dev/dxg: %s を読み込めません (err %lu)", a.name, GetLastError());
		return -2; /* ENOENT */
	}
	if (!native_used) {
		lkr_log("/dev/dxg: native_gpu: Windows の %s を Linux のプログラムに渡します", dll);
		/* Windows の DLL (MSVC の __chkstk は TEB の StackLimit を見る) が Linux のスタックで動くので、syscall のたびに
		 * 伸ばすスタックをやめて全部コミットする (sys.c の mem_stack_lazy) */
		mem_stack_stop();
	}
	native_used = 1;
	a.fn = (u64)(uintptr_t)p;
	return uc_copy((void *)arg, &a, sizeof a) < 0 ? -14 : 0;
}

/*
 * YDK_DXG_IOC_SHARE (native_gpu): Linux のプログラムが Windows の D3D12 で作った共有の NT ハンドル (CreateSharedHandle) を、
 * ほかのプロセスに渡せる fd (ShareObjects と同じ、ydkd に預けたもの) にする。入力は { NT ハンドル、資源の大きさ (バイト。
 * 分からなければ 0) }、出力は先頭の u64 に fd。NT ハンドルはこの fd の表が引き取る (呼んだ側は閉じない)。fd は dmabuf として
 * 配れ、受け取った側は YDK_DXG_IOC_NTHANDLE で自分の NT ハンドルにする。大きさは fd の lseek (SEEK_END) が返す (sys.c)。
 * 大きさの無い 8 バイトの形 (_IOWR('G', 0x72, __u64)) も受ける
 */
#define YDK_DXG_IOC_SHARE 0xc0084772u    /* _IOWR('G', 0x72, __u64) */
#define YDK_DXG_IOC_SHARE_SZ 0xc0104772u /* _IOWR('G', 0x72, 16 バイト) */
static i64 share_nt(i64 arg, int sized)
{
	if (native_on != 1)
		return -1; /* EPERM: native_gpu で関数を受け取っていない */
	u64 v[2] = {0, 0};
	if (uc_copy(v, (const void *)arg, sized ? 16 : 8) < 0)
		return -14;
	HANDLE h = (HANDLE)(uintptr_t)v[0];
	if (!h)
		return -9; /* EBADF */
	/* 確かめは ydkd がする (複製できて、種類が GPU の共有のもの。dxgshare.c の dxgk_shared)。ここで
	 * GetHandleInformation などで見ると、無効なハンドルは厳しいハンドルの確かめの例外になる */
	i64 fd = lk_dxg_share(h, v[1]);
	if (fd < 0 || fd >= DXG_MAX_FD) {
		if (fd >= 0)
			LK1(__lkl__NR_close, fd);
		return fd < 0 ? fd : -24;
	}
	shared_set(fd, h);
	v[0] = (u64)fd;
	return uc_copy((void *)arg, v, 8) < 0 ? -14 : 0;
}

/*
 * YDK_DXG_IOC_ADAPTER (native_gpu): win32-gpu-rail の Weston が絵を出す GPU の LUID。Mesa の d3d12 (YDK_MSABI) は
 * MESA_D3D12_DEFAULT_ADAPTER_NAME の無いときにこれを選ぶ (共有のテクスチャはほかの GPU では開けない。ydk_gpu_v1 も dmabuf も)。
 * 決まりは src/ydkproc/present.cpp の pick_adapter と同じ: DXGI の既定のアダプター。DXCore がそれを知らなければ (リモート
 * デスクトップのセッションの代わりのもの)、同じ GPU で DXCore が知っているもの。出力は u64 (下位 32 ビットが LowPart、
 * 上位が HighPart)。DXGI は Windows のスレッド (自分のスタック) で 1 度だけ調べる
 */
#define YDK_DXG_IOC_ADAPTER 0x80084773u /* _IOR('G', 0x73, __u64) */
static u64 adapter_luid;

static int dxcore_knows(LUID l)
{
	static const GUID iid_factory = {0x78ee5945, 0xc36e, 0x4b13, {0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06}};
	static const GUID iid_adapter = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
	typedef HRESULT(WINAPI * create_t)(REFIID, void **);
	typedef HRESULT(STDMETHODCALLTYPE * byluid_t)(void *, const LUID *, REFIID, void **);
	typedef ULONG(STDMETHODCALLTYPE * release_t)(void *);
	HMODULE m = LoadLibraryExA("dxcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	create_t create = m ? (create_t)(void *)GetProcAddress(m, "DXCoreCreateAdapterFactory") : NULL;
	void *f = NULL, *a = NULL;
	if (!create || FAILED(create(&iid_factory, &f)) || !f)
		return 0;
	int ok = SUCCEEDED(((byluid_t)(*(void ***)f)[4])(f, &l, &iid_adapter, &a)); /* GetAdapterByLuid */
	if (a)
		((release_t)(*(void ***)a)[2])(a);
	((release_t)(*(void ***)f)[2])(f);
	return ok;
}

static DWORD WINAPI adapter_probe(void *unused)
{
	(void)unused;
	static const GUID iid_factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
	typedef HRESULT(WINAPI * create_t)(REFIID, void **);
	HMODULE m = LoadLibraryExA("dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	create_t create = m ? (create_t)(void *)GetProcAddress(m, "CreateDXGIFactory1") : NULL;
	IDXGIFactory1 *f = NULL;
	if (!create || FAILED(create(&iid_factory1, (void **)&f)))
		return 0;
	IDXGIAdapter1 *a;
	DXGI_ADAPTER_DESC1 d0;
	LUID pick = {0, 0};
	if (IDXGIFactory1_EnumAdapters1(f, 0, &a) == S_OK) {
		HRESULT hr = IDXGIAdapter1_GetDesc1(a, &d0);
		IDXGIAdapter1_Release(a);
		if (SUCCEEDED(hr)) {
			pick = d0.AdapterLuid;
			if (!dxcore_knows(d0.AdapterLuid)) {
				for (UINT i = 1; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
					DXGI_ADAPTER_DESC1 d;
					hr = IDXGIAdapter1_GetDesc1(a, &d);
					IDXGIAdapter1_Release(a);
					if (SUCCEEDED(hr) && d.VendorId == d0.VendorId && d.DeviceId == d0.DeviceId &&
					    d.SubSysId == d0.SubSysId && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
					    dxcore_knows(d.AdapterLuid)) {
						pick = d.AdapterLuid;
						break;
					}
				}
			}
		}
	}
	IDXGIFactory1_Release(f);
	adapter_luid = (u64)(u32)pick.HighPart << 32 | pick.LowPart;
	return 0;
}

static i64 compositor_adapter(i64 arg)
{
	if (!native_env())
		return -1; /* EPERM */
	static volatile int done;
	if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
		HANDLE t = CreateThread(NULL, 0, adapter_probe, NULL, 0, NULL);
		if (t) {
			WaitForSingleObject(t, INFINITE);
			CloseHandle(t);
		}
		__atomic_store_n(&done, 1, __ATOMIC_RELEASE);
		if (lkr_verbose)
			lkr_log("/dev/dxg: Weston が絵を出す GPU の LUID は %08x:%08x", (unsigned)(adapter_luid >> 32),
				(unsigned)adapter_luid);
	}
	if (!adapter_luid)
		return -19; /* ENODEV */
	u64 v = adapter_luid;
	return uc_copy((void *)arg, &v, 8) < 0 ? -14 : 0;
}

i64 dxg_ioctl(i64 fd, u64 cmd, i64 arg)
{
	(void)fd;
	if ((u32)cmd == YDK_DXG_IOC_NATIVE)
		return native_proc(arg);
	if ((u32)cmd == YDK_DXG_IOC_ADAPTER)
		return compositor_adapter(arg);
	if ((u32)cmd == YDK_DXG_IOC_SHARE || (u32)cmd == YDK_DXG_IOC_SHARE_SZ)
		return share_nt(arg, (u32)cmd == YDK_DXG_IOC_SHARE_SZ);
	if (((cmd >> 8) & 0xff) != 0x47)
		return -25; /* ENOTTY */
	unsigned nr = cmd & 0xff;
	if (nr >= 0x50 || !names[nr])
		return -25;
	if (!looked[nr]) {
		HMODULE g = gdi_load();
		fns[nr] = g ? (d3dkmt_fn)GetProcAddress(g, names[nr]) : NULL;
		looked[nr] = 1;
		if (!fns[nr])
			lkr_log("/dev/dxg: %s が gdi32.dll にありません", names[nr]);
	}
	if (!fns[nr])
		return -25;
	if (!arg)
		return -14; /* EFAULT */
	dxg_kmt_used(); /* native_gpu のプロセスでも D3DKMT を呼ぶなら (dxg_open の上の注釈) */
	if (nr == 0x3f)
		return share_objects(fns[nr], (u8 *)arg);
	if (nr == 0x40 || nr == 0x41 || nr == 0x42) {
		/* nt_handle (0x41 と 0x42 は +8、0x40 は +0) は ShareObjects が返した fd (ほかのプロセスから受け取ったものでも
		 * よい)。呼ぶ間だけ NT ハンドルに読み替える */
		u64 *nt = (u64 *)((u8 *)arg + (nr == 0x40 ? 0 : 8)), fd = *nt;
		int owned;
		HANDLE h = shared_for((i64)fd, &owned);
		if (!h)
			return -22; /* EINVAL (dxgkrnl も共有の fd でなければ EINVAL) */
		*nt = (u64)(uintptr_t)h;
		in_d3dkmt = 1;
		LONG st = fns[nr]((void *)arg);
		in_d3dkmt = 0;
		*nt = fd;
		if (owned)
			CloseHandle(h);
		if (lkr_verbose)
			lkr_log("/dev/dxg: %s = 0x%lx", names[nr], (unsigned long)st);
		return st >= 0 ? (i64)st : nt_errno(st);
	}
	/* WaitForSynchronizationObjectFromCpu: async_event (+0x18) は Linux の eventfd で、呼び出しは待たずに戻り、
	 * フェンスが届いたら eventfd が読めるようになる (libd3d12core は待たずに先の作業を投入するので、ここで
	 * 同期で待つと止まる)。Windows のイベントを渡して D3DKMT はすぐ戻し、ydkd に「鳴ったら eventfd に書く」
	 * よう頼む (ydkd の dxgevt.c) */
	i64 efd = -1;
	HANDLE ev_h = NULL;
	if (nr == 0x3a) {
		u64 *ev = (u64 *)((u8 *)arg + 0x18);
		efd = (i64)*ev;
		if (efd > 0) {
			ev_h = CreateEventA(NULL, TRUE, FALSE, NULL);
			*ev = (u64)(uintptr_t)ev_h;
		}
	}
	/* async_event の無い WaitForSynchronizationObjectFromCpu は、フェンスが届くまで戻らない */
	int waits = nr == 0x3a && !ev_h;
	in_d3dkmt = 1;
	if (waits)
		lk_native_wait(1);
	LONG st = fns[nr]((void *)arg);
	if (waits)
		lk_native_wait(0);
	in_d3dkmt = 0;
	if (ev_h) {
		*(u64 *)((u8 *)arg + 0x18) = (u64)efd;
		i64 er = st >= 0 ? lk_dxg_event(efd, ev_h) : 0;
		CloseHandle(ev_h);
		if (er < 0) {
			lkr_log("/dev/dxg: 非同期の待ちを頼めません (%lld)", (long long)er);
			return er;
		}
		efd = -1;
	}
	if (nr == 0x09 && st >= 0 && ((u32 *)arg)[1] == 1 /* KMTQAITYPE_UMDRIVERNAME */)
		umd_name((u8 *)(uintptr_t)((u64 *)arg)[1], ((u32 *)arg)[4]);

	if (lkr_verbose && nr == 0x09)
		lkr_log("/dev/dxg: %s (type %u, %u バイト) = 0x%lx", names[nr], ((u32 *)arg)[1], ((u32 *)arg)[4],
			(unsigned long)st);
	else if (lkr_verbose)
		lkr_log("/dev/dxg: %s = 0x%lx", names[nr], (unsigned long)st);
	return st >= 0 ? (i64)st : nt_errno(st);
}
