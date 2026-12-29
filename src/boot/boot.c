/*
 * LKL の起動と標準入出力の中継 (ydkd と ydkrun で共有する)。
 *
 * 1. LKL を起動し、rootfs.img (ext4) をマウントして chroot する
 * 2. /proc をマウントし、/dev を tmpfs にして基本のデバイスファイルを作る
 * 3. 標準入出力: LKL のパイプ (標準入出力がコンソールでないとき) か pty の従側 (コンソールのとき) を
 *    fd 0/1/2 にし、ホスト側のスレッドで Windows の標準入出力と中継する
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#define COBJMACROS
#include <dxgi.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "boot.h"
#include "wintz.h"
#include "../runtime/runtime.h"

long long boot_sys(long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return lkl_syscall(nr, p);
}
#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))

/* Windows に IPv6 の大域の経路があるか (UDP の connect は何も送らずに経路と送り元の番地だけを決める) */
static int win_has_ipv6(void)
{
	WSADATA wd;
	if (WSAStartup(MAKEWORD(2, 2), &wd))
		return 0;
	SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return 0;
	struct sockaddr_in6 a = {0}, l = {0};
	int ll = sizeof l;
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(53);
	/* 2001:4860:4860::8888 (経路を引くだけで、何も送らない) */
	static const unsigned char dst[16] = {0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88};
	memcpy(&a.sin6_addr, dst, 16);
	/* inet_pton は使わない (この組み合わせでは番地が入らず、connect が WSAEADDRNOTAVAIL になった) */
	int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&l, &ll) == 0 &&
		 (l.sin6_addr.s6_addr[0] & 0xe0) == 0x20; /* 2000::/3 */
	if (lkr_verbose)
		lkr_log("Windows の IPv6 の大域の経路: %s", ok ? "あり" : "なし");
	closesocket(s);
	return ok;
}

static int remote(void);
static int wenv_ipv6(void);
static int gpu_enabled = 1; /* boot_set_gpu */
static void make_kvm_node(void);

/*
 * lo に「外とつながっている」ことを示す番地を足す。初期のネットワーク名前空間のソケットは hostsock で Windows の
 * ソケットになるので通信はできるが、名前空間には lo の 127.0.0.1 と ::1 しか無い。glibc の getaddrinfo の
 * AI_ADDRCONFIG はそれ以外の番地が無いと IPv4 も IPv6 も無いとみなし、AF_INET (AF_INET6) で引くと必ず EAI_NONAME
 * を返す (Firefox が IPv4 だけで引き直したとき、AAAA の無い www.watch.impress.co.jp や www.yahoo.co.jp が「サーバーが
 * 見つからない」になった)。WSL2 と同じく 10.255.255.254/32 を足し、Windows に IPv6 の大域の経路があれば ULA の
 * fd00:7964:6b00::1/128 も足す。どちらも /32 と /128 で lo にあるので、--net の eth0 の経路は変わらない
 */
static void lo_add_presence(void)
{
	unsigned char v4[4] = {10, 255, 255, 254};
	int r = lkl_if_add_ip(1, LKL_AF_INET, v4, 32);
	if (r < 0 && lkr_verbose)
		lkr_log("lo に 10.255.255.254 を足せません (%d)", r);
	if (remote() ? !wenv_ipv6() : !win_has_ipv6())
		return;
	static const unsigned char v6[16] = {0xfd, 0x00, 0x79, 0x64, 0x6b, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
	r = lkl_if_add_ip(1, LKL_AF_INET6, (void *)v6, 128);
	if (r < 0 && lkr_verbose)
		lkr_log("lo に fd00:7964:6b00::1 を足せません (%d)", r);
}

long long boot_hi_fd(long long fd)
{
	if (fd < 0)
		return fd;
	long long r = L(__lkl__NR_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 100, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	return r;
}

static void boot_hostfs(void);
static void boot_gpu(void);
static void boot_mesa_native(void);
static void boot_lxtools(void);
static void boot_system(void);
static void mkdir_p(const char *dir);
static int lkl_path_of(const char *win, char *out, size_t n, int esc);
static int win_dir_exists(const char *path);

/* --- 分けたとき (src/ydkd/split.c。docs/ydkd-split.md) ---------------------------------------
 * カーネル側は閉じ込められていて Windows を調べられないので、broker が調べた値 (struct winenv) を受け取って使う。
 * hostfs_broker が入っていればカーネル側 (boot.h)
 */
static int remote(void)
{
	return hostfs_broker != NULL;
}

struct winenv {
	unsigned drives;          /* /mnt/<x> にマウントするドライブ (ビット 0 が A) */
	char gpulib[2][MAX_PATH]; /* GPU の部品 (/usr/lib/wsl/lib に重ねる) */
	int ngpulib;
	char gpudrv[MAX_PATH]; /* DriverStore\FileRepository (無ければ空) */
	int dxcore;            /* yadokari の libdxcore.so を置く (gpu_dirs) */
	int gpugl;             /* d3d12 の OpenGL に使える GPU の数 (gpu_gl_probe。無ければ 0) */
	char gpuname[256];     /* Mesa に選ばせる GPU の名前 (要らなければ空) */
	char dns[3][64];       /* Windows の DNS サーバー */
	int ndns;
	int ipv6;                 /* Windows に IPv6 の大域の経路がある */
	char state[MAX_PATH * 3]; /* %LOCALAPPDATA%\ydk\ydkg (UTF-8。無ければ空) */
	char tz[128];             /* タイムゾーンの IANA の名前 (wintz_query。無ければ空) */
	char tzposix[160];        /* 同じく POSIX の TZ 文字列 (作れなければ空) */
};
static struct winenv wenv;

static int wenv_ipv6(void)
{
	return wenv.ipv6;
}

static int dns_servers(char out[3][64]);

/* Windows の DNS サーバー (分けたときのカーネル側は broker から受け取ったもの。netslirp.c の 10.0.2.3 の行き先) */
int boot_winenv_dns(char out[3][64])
{
	if (!remote())
		return dns_servers(out);
	memcpy(out, wenv.dns, sizeof wenv.dns);
	return wenv.ndns;
}

/* 固定とリムーバブルの、媒体の入ったドライブ */
static unsigned host_drives(void)
{
	DWORD old;
	SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old);
	DWORD drives = GetLogicalDrives();
	unsigned r = 0;
	for (int i = 0; i < 26; i++) {
		if (!(drives & (1u << i)))
			continue;
		char root[4] = {(char)('A' + i), ':', '\\', 0};
		UINT type = GetDriveTypeA(root);
		if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE)
			continue;
		if (!GetVolumeInformationA(root, NULL, 0, NULL, NULL, NULL, NULL, 0))
			continue;
		r |= 1u << i;
	}
	SetThreadErrorMode(old, NULL);
	return r;
}

/*
 * GPU の部品の場所 (boot_gpu)。libs に有るものを入れて数を返す。drv は無ければ空。*dxcore が 1 なら yadokari の
 * libdxcore.so (src/lx/dxcore.c) を上の層に置く。Windows の環境変数 YDK_DXCORE で選ぶ:
 * - auto (既定): WSL のパッケージ (%ProgramFiles%\WSL\lib。libdxcore.so、libd3d12.so) があればそれ、無ければ yadokari のもの
 * - ydk: WSL のパッケージを使わず、yadokari のもの (WSL の無い PC と同じ形を試す。d3d12 の OpenGL は使えない)
 * - wsl: WSL のパッケージだけ (前の形)
 */
static int gpu_dirs(char libs[2][MAX_PATH], char *drv, int *dxcore)
{
	char wsl[MAX_PATH], sys[MAX_PATH], lxss[MAX_PATH + 16], mode[16];
	int n = 0;
	drv[0] = 0;
	*dxcore = 0;
	if (!ExpandEnvironmentStringsA("%ProgramFiles%\\WSL\\lib", wsl, sizeof wsl) || !GetSystemDirectoryA(sys, sizeof sys))
		return 0;
	DWORD ml = GetEnvironmentVariableA("YDK_DXCORE", mode, sizeof mode);
	if (!ml || ml >= sizeof mode)
		strcpy(mode, "auto");
	snprintf(lxss, sizeof lxss, "%s\\lxss\\lib", sys);
	if (strcmp(mode, "ydk") && win_dir_exists(wsl)) {
		snprintf(libs[n++], MAX_PATH, "%s", wsl);
	} else if (strcmp(mode, "wsl")) {
		*dxcore = 1;
		lkr_log("yadokari の libdxcore.so を使います (%s)", !strcmp(mode, "ydk") ? "YDK_DXCORE=ydk" : "WSL のパッケージが無い");
	} else {
		lkr_log("%s が無いので GPU は使えません (WSL を入れると置かれます)", wsl);
	}
	if (win_dir_exists(lxss))
		snprintf(libs[n++], MAX_PATH, "%s", lxss);
	char d[MAX_PATH + 32];
	snprintf(d, sizeof d, "%s\\DriverStore\\FileRepository", sys);
	if (win_dir_exists(d))
		snprintf(drv, MAX_PATH, "%.*s", MAX_PATH - 1, d);
	return n;
}

static int wfile_exists(const WCHAR *p)
{
	return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

/* Windows の UMD (…\igd12umd64.dll) の隣に Linux の UMD (lib + 名前 + .so か、名前 + .so) があるか
 * (src/runtime/dxg.c の umd_name と同じ決まり) */
static int umd_linux_beside(const WCHAR *dll)
{
	size_t n = wcslen(dll);
	if (n < 5 || n + 8 >= MAX_PATH || _wcsicmp(dll + n - 4, L".dll"))
		return 0;
	size_t base = n;
	while (base > 0 && dll[base - 1] != L'\\' && dll[base - 1] != L'/')
		base--;
	WCHAR so[MAX_PATH + 8];
	memcpy(so, dll, base * 2);
	memcpy(so + base, L"lib", 6);
	memcpy(so + base + 3, dll + base, (n - 4 - base) * 2);
	memcpy(so + n - 1, L".so", 8);
	if (wfile_exists(so))
		return 1;
	memcpy(so, dll, (n - 4) * 2);
	memcpy(so + n - 4, L".so", 8);
	return wfile_exists(so);
}

/*
 * d3d12 の OpenGL (Mesa の GALLIUM_DRIVER=d3d12) に使える GPU の数。Ubuntu の Mesa は GALLIUM_DRIVER を付けないと
 * d3d12 を試さず llvmpipe (CPU) になり、付けると d3d12 が使えないときに llvmpipe に戻らず OpenGL ごと失敗する
 * (2026-11-24 に Intel Arc で確かめた) ので、使える GPU があるときだけ付ける (session.c)。
 * GPU は DXGI で今あるもの (ソフトウェアのものを除く) を数え、表示アダプターのクラスのキーを DriverDesc で引いて、
 * /dev/dxg が Linux の UMD を返せるか (src/runtime/dxg.c の umd_name と同じ決まり: YDK_DXG_WSL_UMD=0 でなければ
 * UserModeDriverNameWsl、ほかは Windows の UMD の隣の lib*.so / *.so) を見る。
 * GPU が 2 つ以上あるときは、名前を付けないと Mesa は内蔵の GPU を先に選ぶ (デスクトップの PC の使っていない Intel の
 * iGPU でも) ので、使えるもののうち、Windows が絵を出す GPU (DXGI の既定のアダプター = 主のモニターの GPU。
 * win32-gpu-rail の Weston と同じ。src/ydkproc/present.cpp の pick_adapter) の名前を name に入れる
 * (MESA_D3D12_DEFAULT_ADAPTER_NAME)。その GPU が使えなければ (Linux の UMD が無いなど)、AMD、Intel、NVIDIA でない
 * もの、NVIDIA の順 (NVIDIA は Escape を失敗させたまま動かしている)
 */
static int gpu_gl_probe(char *name, size_t nn)
{
	name[0] = 0;
	char off[4];
	int subst = !(GetEnvironmentVariableA("YDK_DXG_WSL_UMD", off, sizeof off) == 1 && off[0] == '0');
	HMODULE dx = LoadLibraryA("dxgi.dll");
	typedef HRESULT(WINAPI * create_t)(REFIID, void **);
	create_t create = dx ? (create_t)(void *)GetProcAddress(dx, "CreateDXGIFactory1") : NULL;
	static const GUID iid_factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
	IDXGIFactory1 *f = NULL;
	HKEY cls = NULL;
	int usable = 0, present = 0, best = -1, best_rank = -1;
	WCHAR best_desc[128] = L"";
	if (!create || FAILED(create(&iid_factory1, (void **)&f)) ||
	    RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
			  0, KEY_READ, &cls))
		goto out;
	IDXGIAdapter1 *ad;
	DXGI_ADAPTER_DESC1 d0 = {0}; /* 既定のアダプター (0 番)。リモートデスクトップの代わりのものなら、同じ GPU の別の番号を */
	for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &ad) == S_OK; i++) {
		DXGI_ADAPTER_DESC1 d;
		HRESULT hr = IDXGIAdapter1_GetDesc1(ad, &d);
		IDXGIAdapter1_Release(ad);
		if (SUCCEEDED(hr) && i == 0 && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			d0 = d;
		if (FAILED(hr) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			continue;
		present++;
		int ok = 0;
		static WCHAR win[4096];
		for (DWORD k = 0; !ok; k++) {
			WCHAR sub[16], desc[128] = L"", wsl[MAX_PATH] = L"";
			DWORD sl = sizeof sub / sizeof sub[0], l = sizeof desc;
			LONG e = RegEnumKeyExW(cls, k, sub, &sl, NULL, NULL, NULL, NULL);
			if (e == ERROR_NO_MORE_ITEMS)
				break;
			if (e || RegGetValueW(cls, sub, L"DriverDesc", RRF_RT_REG_SZ, NULL, desc, &l) || wcscmp(desc, d.Description))
				continue;
			memset(win, 0, sizeof win);
			l = sizeof win - 2 * sizeof(WCHAR);
			if (RegGetValueW(cls, sub, L"UserModeDriverName", RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, NULL, win, &l))
				continue;
			l = sizeof wsl;
			if (subst && !RegGetValueW(cls, sub, L"UserModeDriverNameWsl", RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, NULL, wsl,
						   &l) && wsl[0] && wfile_exists(wsl))
				ok = 1;
			for (const WCHAR *p = win; !ok && *p; p += wcslen(p) + 1)
				ok = umd_linux_beside(p);
		}
		if (lkr_verbose)
			lkr_log("GPU: %ls (vendor %04x): d3d12 の OpenGL に%s", d.Description, d.VendorId, ok ? "使えます" : "使えません");
		if (!ok)
			continue;
		usable++;
		int shows = d0.VendorId && d.VendorId == d0.VendorId && d.DeviceId == d0.DeviceId && d.SubSysId == d0.SubSysId;
		int rank = shows ? 4 : d.VendorId == 0x1002 ? 3 : d.VendorId == 0x8086 ? 2 : d.VendorId != 0x10de ? 1 : 0;
		if (rank > best_rank) {
			best_rank = rank, best = (int)i;
			wcsncpy(best_desc, d.Description, 127);
			best_desc[127] = 0;
		}
	}
	if (usable && present > 1 && best >= 0)
		WideCharToMultiByte(CP_UTF8, 0, best_desc, -1, name, (int)nn, NULL, NULL);
out:
	if (cls)
		RegCloseKey(cls);
	if (f)
		IDXGIFactory1_Release(f);
	return usable;
}

/* Windows の DNS サーバー (IPv4。3 つまで) */
static int dns_servers(char out[3][64])
{
	int found = 0;
	ULONG sz = 0;
	GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, NULL, NULL, &sz);
	IP_ADAPTER_ADDRESSES *aa = malloc(sz ? sz : 1);
	if (sz && aa && GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, NULL, aa, &sz) == 0) {
		for (IP_ADAPTER_ADDRESSES *a = aa; a && found < 3; a = a->Next) {
			if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
				continue;
			for (IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d && found < 3; d = d->Next) {
				char host[64];
				if (d->Address.lpSockaddr->sa_family != AF_INET)
					continue; /* IPv6 のサイトローカル (fec0::) などは避ける */
				if (getnameinfo(d->Address.lpSockaddr, d->Address.iSockaddrLength, host, sizeof host, NULL, 0,
						NI_NUMERICHOST))
					continue;
				int dup = 0;
				for (int i = 0; i < found; i++)
					dup |= !strcmp(out[i], host);
				if (!dup)
					snprintf(out[found++], 64, "%s", host);
			}
		}
	}
	free(aa);
	return found;
}

/* 起動をまたいで残すものの置き場 %LOCALAPPDATA%\ydk\ydkg を作り、UTF-8 で返す。無ければ -1 */
static int state_dir(wchar_t *w, char *u8, size_t n)
{
	DWORD k = GetEnvironmentVariableW(L"LOCALAPPDATA", w, MAX_PATH);
	if (!k || k + 10 >= MAX_PATH)
		return -1;
	wcscat(w, L"\\ydk");
	CreateDirectoryW(w, NULL);
	wcscat(w, L"\\ydkg");
	CreateDirectoryW(w, NULL);
	return WideCharToMultiByte(CP_UTF8, 0, w, -1, u8, (int)n, NULL, NULL) ? 0 : -1;
}

/* broker: カーネル側に渡す値を調べて buf に書く ("名前=値" の行)。書いた長さを返す */
unsigned boot_winenv_collect(char *buf, unsigned size)
{
	unsigned len = 0;
#define ADD(...)                                                                                                     \
	do {                                                                                                         \
		int k_ = snprintf(buf + len, size - len, __VA_ARGS__);                                                \
		if (k_ > 0 && (unsigned)k_ < size - len)                                                             \
			len += (unsigned)k_;                                                                         \
	} while (0)
	ADD("drives=%u\n", host_drives());
	char libs[2][MAX_PATH], drv[MAX_PATH];
	int dxcore;
	int n = gpu_dirs(libs, drv, &dxcore);
	for (int i = 0; i < n; i++)
		ADD("gpulib=%s\n", libs[i]);
	if (drv[0])
		ADD("gpudrv=%s\n", drv);
	if (dxcore)
		ADD("dxcore=1\n");
	if (n || dxcore) {
		char gname[256];
		int ngl = gpu_gl_probe(gname, sizeof gname);
		ADD("gpugl=%d\n", ngl);
		if (gname[0])
			ADD("gpuname=%s\n", gname);
	}
	char dns[3][64];
	int nd = dns_servers(dns);
	for (int i = 0; i < nd; i++)
		ADD("dns=%s\n", dns[i]);
	ADD("ipv6=%d\n", win_has_ipv6());
	wchar_t w[MAX_PATH + 16];
	char u[MAX_PATH * 3];
	if (state_dir(w, u, sizeof u) == 0)
		ADD("state=%s\n", u);
	char iana[128], posix[160];
	if (wintz_query(iana, sizeof iana, posix, sizeof posix) == 0) {
		if (iana[0])
			ADD("tz=%s\n", iana);
		ADD("tzposix=%s\n", posix);
	}
#undef ADD
	return len;
}

/* カーネル側: broker から受け取って wenv に入れる */
static void winenv_fetch(void)
{
	static char buf[8192];
	unsigned n = 0;
	long long h[4] = {0};
	if (hostfs_broker(0x600 /* BK_ENV */, NULL, 0, NULL, 0, buf, sizeof buf - 1, &n, h) < 0)
		n = 0;
	buf[n] = 0;
	for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = 0;
		const char *v = eq + 1;
		if (!strcmp(line, "drives"))
			wenv.drives = (unsigned)strtoul(v, NULL, 10);
		else if (!strcmp(line, "gpulib") && wenv.ngpulib < 2)
			snprintf(wenv.gpulib[wenv.ngpulib++], MAX_PATH, "%s", v);
		else if (!strcmp(line, "gpudrv"))
			snprintf(wenv.gpudrv, sizeof wenv.gpudrv, "%s", v);
		else if (!strcmp(line, "dxcore"))
			wenv.dxcore = atoi(v);
		else if (!strcmp(line, "gpugl"))
			wenv.gpugl = atoi(v);
		else if (!strcmp(line, "gpuname"))
			snprintf(wenv.gpuname, sizeof wenv.gpuname, "%s", v);
		else if (!strcmp(line, "dns") && wenv.ndns < 3)
			snprintf(wenv.dns[wenv.ndns++], 64, "%s", v);
		else if (!strcmp(line, "ipv6"))
			wenv.ipv6 = atoi(v);
		else if (!strcmp(line, "state"))
			snprintf(wenv.state, sizeof wenv.state, "%s", v);
		else if (!strcmp(line, "tz"))
			snprintf(wenv.tz, sizeof wenv.tz, "%s", v);
		else if (!strcmp(line, "tzposix"))
			snprintf(wenv.tzposix, sizeof wenv.tzposix, "%s", v);
	}
}

/* LKL のメモリ (boot_set_memory_mb)。0 は既定 (memory_defaults): 最初は 1G、上限は 4G (RAM の半分のほうが小さければそれ) */
static unsigned memory_min_mb, memory_max_mb;

void boot_set_memory_mb(unsigned min_mb, unsigned max_mb)
{
	memory_min_mb = min_mb;
	memory_max_mb = max_mb;
}

/*
 * LKL の CPU の数 (boot_set_cpus)。Windows の論理プロセッサの数より多くはしない (CPU ごとにホストのスレッドが回る)。
 * 0 は決めていない (boot_cpus_auto)
 */
static unsigned lkl_cpus;

void boot_set_cpus(unsigned n)
{
	DWORD host = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	if (host && n > host) {
		lkr_log("cpus = %u は Windows の論理プロセッサの数 (%lu) より多いので、%lu にします", n, host, host);
		n = host;
	}
	lkl_cpus = n ? n : 1;
}

/*
 * cpus を書いていないとき: ydkd が使える物理コアの数の半分 (1〜BOOT_CPUS_AUTO_MAX)。LKL の CPU はカーネルのコードを同時に
 * 動かせるスレッドの数で、Linux のプログラムのユーザー空間はそれとは別に Windows の CPU の上で走る。半分をカーネルに、
 * 残りをユーザー空間と ydkd に回す。ハイパースレッドの 2 つ目は数えない (同じコアではカーネルのコードがあまり伸びない)
 */
#define BOOT_CPUS_AUTO_MAX 4

static unsigned boot_cpus_auto(void)
{
	DWORD_PTR pmask = 0, smask = 0;
	if (!GetProcessAffinityMask(GetCurrentProcess(), &pmask, &smask))
		pmask = 0;
	DWORD len = 0;
	GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
	SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *buf = len ? malloc(len) : NULL;
	unsigned cores = 0, all = 0;
	if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, buf, &len)) {
		for (DWORD off = 0; off < len;) {
			SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (void *)((char *)buf + off);
			all++;
			/* プロセスの集合は 1 つのグループの中のマスク (グループをまたぐときは全部を数える) */
			if (e->Processor.GroupMask[0].Group == 0 && (e->Processor.GroupMask[0].Mask & pmask))
				cores++;
			off += e->Size;
		}
	}
	free(buf);
	if (!cores)
		cores = all;
	unsigned n = cores / 2;
	if (n < 1)
		n = 1;
	if (n > BOOT_CPUS_AUTO_MAX)
		n = BOOT_CPUS_AUTO_MAX;
	return n;
}

static void memory_defaults(void)
{
	if (!memory_max_mb) {
		MEMORYSTATUSEX ms = {sizeof ms};
		unsigned long long half = GlobalMemoryStatusEx(&ms) ? ms.ullTotalPhys / 2 >> 20 : 4096;
		memory_max_mb = half < 4096 ? (unsigned)half : 4096;
		if (memory_max_mb < memory_min_mb)
			memory_max_mb = memory_min_mb;
	}
	/* 256M ではカーネル、slab、GUI の共有メモリだけで足りなくなり、起動の途中で確保の失敗も出た */
	if (!memory_min_mb)
		memory_min_mb = memory_max_mb < 1024 ? memory_max_mb : 1024;
}

/*
 * LKL のメモリは上限 (mem=) の大きさを予約だけして、カーネルが使う所をコミットさせる (パッチ 0027 の mem_commit)。
 * 最初は mem_min= の分で、捨てられないもの (memfd、tmpfs、slab) で足りなくなると 64MB ずつ、ページキャッシュでメモリが
 * 埋まると 256MB ずつ足す (パッチ 0045)。コミットは返さない (memory-return は物理メモリだけ返す。mem_trim_thread)。
 * 予約の先頭はバディの最大の塊 (4MB) にそろえる
 */
static void *mem_reserved;

/* 大きさはカーネルの unsigned long (LP64) なので、Windows では unsigned long long */
static void *mem_page_alloc(unsigned long long size)
{
	const uintptr_t align = 4u << 20;
	mem_reserved = VirtualAlloc(NULL, size + align, MEM_RESERVE, PAGE_READWRITE);
	if (!mem_reserved) {
		lkr_log("LKL のメモリ (%llu MB) の番地を予約できません (%lu)", size >> 20, GetLastError());
		return NULL;
	}
	return (void *)(((uintptr_t)mem_reserved + align - 1) & ~(align - 1));
}

static void mem_page_free(void *addr, unsigned long long size)
{
	(void)addr, (void)size;
	VirtualFree(mem_reserved, 0, MEM_RELEASE);
}

static int mem_commit(void *addr, unsigned long long size)
{
	if (VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE))
		return 0;
	lkr_log("LKL のメモリを %llu MB 足せません (Windows のコミットの上限か。%lu)", size >> 20, GetLastError());
	return -12; /* ENOMEM */
}

/*
 * LKL が空いたと知らせたページ (free page reporting。パッチ 0038 の mem_discard) の物理メモリを Windows に返す。
 * コミットは残すので、カーネルがまた使うときは触るだけでよい (中身は 0 か前のまま)。コミットを外すと、使い直すときに
 * 確保し直す道がカーネルに要る。ページキャッシュは返したページもまた埋めるので、冷えたキャッシュは mem_trim_thread が
 * 捨てる
 */
static int memory_return;

void boot_set_memory_return(int on)
{
	memory_return = on;
}

int boot_memory_return(void)
{
	return memory_return;
}

/* DiscardVirtualMemory (Windows 8.1 から。boot_kernel が引く)。BOOL でなく Win32 のエラーの番号を返す */
typedef DWORD(WINAPI *discard_fn)(void *, SIZE_T);
static discard_fn discard_vm;

static void mem_discard(void *addr, unsigned long long size)
{
	if (discard_vm && discard_vm(addr, (SIZE_T)size) == ERROR_SUCCESS)
		return;
	/* MEM_RESET はページを捨ててよいと印を付けるだけなので、VirtualUnlock で作業セットから外す (ロックしていない範囲には
	 * 失敗を返すが、外れる) */
	if (VirtualAlloc(addr, (SIZE_T)size, MEM_RESET, PAGE_READWRITE))
		VirtualUnlock(addr, (SIZE_T)size);
}

/*
 * memory-return: ページキャッシュは空いたページを埋めたまま残るので、冷えたものを捨てて、空いたページを Windows に返す
 * (mem_discard)。捨てるのは cgroup v2 の根の memory.reclaim (書いた量を、古いものから回収する)。TRIM_PERIOD_MS ごとに見て
 * - Windows のメモリが足りない (LowMemoryResourceNotification): キャッシュの半分
 * - LKL が暇 (コンテキストスイッチが TRIM_PERIOD_MS で TRIM_IDLE_CTXT 回未満。暇なときは 750〜870 回、翻訳エンジンの
 *   1 回の翻訳では 2 万 2 千回) が TRIM_IDLE_AFTER 回続いた後: TRIM_IDLE_EVERY 回ごとにキャッシュの 1/4
 * を捨てる。TRIM_KEEP_MB は残す。捨てたファイルを読み直すときは、イメージの Windows のキャッシュ (スタンバイ) から来る
 * ので、ディスクから読むより速い (2GB で LKL に残っているとき 0.4 秒、捨てた後 0.7〜0.9 秒、USB の HDD から 19 秒)
 */
#define TRIM_PERIOD_MS 5000
#define TRIM_IDLE_CTXT 2500
#define TRIM_IDLE_AFTER 12 /* 1 分 */
#define TRIM_IDLE_EVERY 6  /* 30 秒 */
#define TRIM_KEEP_MB 64
static volatile int trim_stop;

/* LKL のファイル path の中で、key で始まる行の次の数 (無ければ -1) */
static long long lkl_file_num(const char *path, const char *key)
{
	static char buf[65536];
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	long long n = 0, k;
	while (n < (long long)sizeof buf - 1 && (k = L(__lkl__NR_read, fd, buf + n, sizeof buf - 1 - n, 0)) > 0)
		n += k;
	L(__lkl__NR_close, fd, 0, 0, 0);
	buf[n > 0 ? n : 0] = 0;
	size_t kl = strlen(key);
	for (char *p = buf; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
		if (!strncmp(p, key, kl))
			return strtoll(p + kl, NULL, 10);
	return -1;
}

static DWORD WINAPI mem_trim_thread(void *arg)
{
	(void)arg;
	HANDLE low = CreateMemoryResourceNotification(LowMemoryResourceNotification);
	long long prev = -1;
	int idle = 0, warned = 0;
	while (!trim_stop) {
		Sleep(TRIM_PERIOD_MS);
		if (trim_stop)
			break;
		long long ctxt = lkl_file_num("/proc/stat", "ctxt ");
		idle = prev >= 0 && ctxt >= 0 && ctxt - prev < TRIM_IDLE_CTXT ? idle + 1 : 0;
		prev = ctxt;
		BOOL lowmem = FALSE;
		if (low)
			QueryMemoryResourceNotification(low, &lowmem);
		long long cached = lkl_file_num("/proc/meminfo", "Cached:"); /* kB */
		if (cached < 0)
			continue;
		long long mb = cached >> 10, drop = 0;
		if (lowmem)
			drop = mb / 2;
		else if (idle >= TRIM_IDLE_AFTER && (idle - TRIM_IDLE_AFTER) % TRIM_IDLE_EVERY == 0)
			drop = mb / 4;
		if (drop > mb - TRIM_KEEP_MB)
			drop = mb - TRIM_KEEP_MB;
		if (drop < 16)
			continue;
		char s[32];
		int sl = snprintf(s, sizeof s, "%lldM", drop);
		long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/sys/fs/cgroup/memory.reclaim", LKL_O_WRONLY | LKL_O_CLOEXEC, 0);
		long long r = fd < 0 ? fd : L(__lkl__NR_write, fd, s, sl, 0);
		if (fd >= 0)
			L(__lkl__NR_close, fd, 0, 0, 0);
		/* -EAGAIN (11) は頼んだ量まで回収できなかっただけ */
		if (r < 0 && r != -11 && !warned++)
			lkr_log("LKL のキャッシュを捨てられません (memory.reclaim、%lld)", r);
		if (lowmem)
			lkr_log("Windows のメモリが足りないので、LKL のキャッシュを %lld MB 捨てました", drop);
	}
	if (low)
		CloseHandle(low);
	return 0;
}

/* rootfs を読み取り専用で使う (boot_set_root_ro)。root_rw は / が読み書きの ext4 (boot_unmount_disks で片付ける) */
static int root_ro, root_rw;

void boot_set_root_ro(int on)
{
	root_ro = on;
}
static long long read_file(const char *path, char *buf, size_t size);
static void write_file(const char *path, const char *s);

/*
 * LKL の乱数 (crng) の初期化。LKL には CPU の乱数 (RDRAND) も割り込みの揺らぎもほとんど無く、entropy が
 * 256 ビットたまるまで約 2 分かかる。その間 getrandom と /dev/random が止まる (passwd の salt など)。
 * Windows の乱数を RNDADDENTROPY で入れ、entropy として数えさせる (仮想マシンが virtio-rng で受けるのと同じ扱い)
 */
static void boot_seed_random(void)
{
	struct {
		int entropy_count; /* ビット */
		int buf_size;      /* バイト */
		unsigned char buf[64];
	} pool;
	if (BCryptGenRandom(NULL, pool.buf, sizeof pool.buf, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		lkr_log("BCryptGenRandom に失敗しました");
		return;
	}
	pool.entropy_count = sizeof pool.buf * 8;
	pool.buf_size = sizeof pool.buf;
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/random", LKL_O_WRONLY, 0);
	if (fd < 0) {
		lkr_log("/dev/random を開けません (%lld)", fd);
		return;
	}
	long long r = L(__lkl__NR_ioctl, fd, 0x40085203 /* RNDADDENTROPY */, &pool, 0);
	if (r < 0)
		lkr_log("RNDADDENTROPY に失敗しました (%lld)", r);
	L(__lkl__NR_close, fd, 0, 0, 0);
	SecureZeroMemory(&pool, sizeof pool);
}

void boot_thread_done(void)
{
	long long p[6] = {0};
	lkl_syscall(__lkl__NR_exit, p);
}

/*
 * rootfs のほかのディスク (Docker の /var/lib/docker など。rootfs の 2GB では足りない)。lkl_disk_add は
 * カーネルの起動前に行い、chroot の後でデバイスファイル (/dev/vdb など) を作って ext4 としてマウントする
 */
#define MAX_EXTRA 8
static struct {
	char path[MAX_PATH], mnt[256];
	struct lkl_disk disk;
	int id, ro, mounted;
} extra[MAX_EXTRA];
static int nextra;

/*
 * イメージをスパースファイルにする。ext4 は discard でマウントし、消したブロックは仮想ディスクの DISCARD から
 * FSCTL_SET_ZERO_DATA でファイルの穴にする (lkl の nt-host.c。パッチ 0014)。スパースでないと 0 を書くだけで縮まない
 */
static void make_sparse(HANDLE h, const char *path)
{
	DWORD r;
	FILE_SET_SPARSE_BUFFER sb = {TRUE};
	if (!DeviceIoControl(h, FSCTL_SET_SPARSE, &sb, sizeof sb, NULL, 0, &r, NULL))
		lkr_log("%s をスパースファイルにできません (err %lu)。消したブロックの分は縮みません", path, GetLastError());
}

/*
 * ディスクのイメージを開いて d に入れる。ファイルの頭が VHDX なら VHDX の層 (vhdx.c) を通し、それ以外は生のイメージ
 * (書けるならスパースファイルにする)。share は CreateFile の共有のしかた。成功なら 0
 */
/* イメージを開く (broker が開いてカーネル側に渡すときも同じ開き方)。開けなければ INVALID_HANDLE_VALUE */
void *boot_open_image(const char *path, int ro)
{
	HANDLE h = CreateFileA(path, ro ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
			       0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		lkr_log("%s を開けません (err %lu)", path, GetLastError());
	return h;
}

static int open_disk(const char *path, int ro, DWORD share, struct lkl_disk *d)
{
	memset(d, 0, sizeof *d);
	/* "@<16 進>": 分けたときに broker が開いて渡したハンドル */
	HANDLE h = path[0] == '@' ? (HANDLE)(uintptr_t)strtoull(path + 1, NULL, 16)
				  : CreateFileA(path, ro ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, share, NULL,
						OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE || !h) {
		lkr_log("%s を開けません (err %lu)", path, GetLastError());
		return -1;
	}
	if (vhdx_is(h)) {
		void *v = vhdx_open(h, ro, path);
		if (!v) {
			CloseHandle(h);
			return -1;
		}
		d->handle = v;
		d->ops = &vhdx_blk_ops;
		return 0;
	}
	if (!ro)
		make_sparse(h, path);
	d->handle = h;
	return 0;
}

/*
 * "D:\x\docker.img:/var/lib/docker": ドライブ文字の ':' の後の、最後の ':' で分ける。
 * マウント先が無ければ (":/..." で終わらない) デバイスファイルを作るだけでマウントしない (mkfs する空のイメージなど)。
 * 末尾の ":ro" は読み取り専用 (イメージのファイルも読むだけで開くので、ほかの ydkd と共有できる)。
 * path は MAX_PATH、mnt は 256 バイト。形が違えば -1
 */
int boot_disk_spec(const char *spec, char *path, char *mnt, int *ro)
{
	char buf[MAX_PATH + 256];
	if (snprintf(buf, sizeof buf, "%s", spec) >= (int)sizeof buf)
		return -1;
	size_t bl = strlen(buf);
	*ro = bl > 5 && !strcmp(buf + bl - 3, ":ro");
	if (*ro)
		buf[bl - 3] = 0;
	const char *sep = strrchr(buf, ':');
	if (!sep || sep - buf < 2 || sep[1] != '/')
		sep = buf + strlen(buf);
	if (sep == buf || (size_t)(sep - buf) >= MAX_PATH || strlen(sep) >= 256)
		return -1;
	memcpy(path, buf, sep - buf);
	path[sep - buf] = 0;
	strcpy(mnt, *sep ? sep + 1 : "");
	return 0;
}

int boot_add_disk(const char *spec)
{
	if (nextra == MAX_EXTRA ||
	    boot_disk_spec(spec, extra[nextra].path, extra[nextra].mnt, &extra[nextra].ro) < 0)
		return -1;
	nextra++;
	return 0;
}

/*
 * / に重ねる OverlayFS の上の層 (boot_set_upper。ydk.conf の upper)。元の root のイメージは読むだけの下の層に
 * なる。上の層は ext4 のディスク (upper_path) で、中の upper/ と work/ を使う。upper_on は重ねて起動できた
 * (boot_upper_active)。
 * メモリ (tmpfs) には置けない: LKL の tmpfs は ramfs (MMU が無く shmem が入らない) で拡張属性が無く、OverlayFS が
 * opaque の印を付けられないので、下の層にあるディレクトリを消すと EIO になる
 */
static char upper_path[MAX_PATH];
static int upper_on;
static struct lkl_disk upper_disk;
static int upper_id = -1;

int boot_set_upper(const char *spec)
{
	upper_path[0] = 0;
	if (!spec || !*spec)
		return 0;
	if (snprintf(upper_path, sizeof upper_path, "%s", spec) >= (int)sizeof upper_path) {
		upper_path[0] = 0;
		return -1;
	}
	return 0;
}

int boot_upper_active(void)
{
	return upper_on;
}

/*
 * 重ねを通さないパス (boot_set_upper_direct。ydk.conf の upper-direct)。上の層のディスクの direct/<パス> を、重ねの中の
 * 同じパスに bind する。そこへの書き込みは ext4 に直接入るので、Podman や Docker のカーネルの overlay の置き場に使える
 * (OverlayFS の upperdir は OverlayFS の上に置けない)。上の層の一部なので ydk --reset-upper で一緒に消え、
 * ydk --commit-upper では書き込まない
 */
#define MAX_DIRECT 8
static char direct[MAX_DIRECT][256];
static int ndirect;

int boot_set_upper_direct(const char *list)
{
	char buf[MAX_DIRECT * 256 + 64];
	ndirect = 0;
	if (!list)
		return 0;
	if (snprintf(buf, sizeof buf, "%s", list) >= (int)sizeof buf)
		return -1;
	for (char *t = strtok(buf, " \t,;"); t; t = strtok(NULL, " \t,;")) {
		size_t n = strlen(t);
		while (n > 1 && t[n - 1] == '/')
			t[--n] = 0;
		/* 絶対パスで、/ そのものでなく、. と .. を含まないもの */
		if (ndirect == MAX_DIRECT || t[0] != '/' || n < 2 || n >= sizeof direct[0] || strstr(t, "/./") ||
		    strstr(t, "/../") || (n >= 2 && !strcmp(t + n - 2, "/.")) || (n >= 3 && !strcmp(t + n - 3, "/..")))
			return -1;
		strcpy(direct[ndirect++], t);
	}
	return 0;
}

/* path (絶対パス) のディレクトリを、無い所から作る。作ったものの持ち主は、いちばん近くにある親と同じにし、
 * モードは root なら 0755、ほかは 0700。最後のディレクトリの持ち主とモードを *st に返す。失敗なら負 */
static long long mkdir_owned(const char *path, struct lkl_stat *st)
{
	char p[512];
	if (snprintf(p, sizeof p, "%s", path) >= (int)sizeof p)
		return -36;
	long long r = L(__lkl__NR_newfstatat, LKL_AT_FDCWD, "/", st, 0);
	for (char *c = p + 1;; c++) {
		if (*c != '/' && *c)
			continue;
		char save = *c;
		*c = 0;
		struct lkl_stat cur;
		if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, p, &cur, 0) == 0) {
			*st = cur;
		} else {
			unsigned mode = st->st_uid ? 0700 : 0755;
			if ((r = L(__lkl__NR_mkdirat, LKL_AT_FDCWD, p, mode, 0)) < 0)
				return r;
			long long a[6] = {LKL_AT_FDCWD, (long long)p, st->st_uid, st->st_gid, 0, 0};
			lkl_syscall(__lkl__NR_fchownat, a);
			L(__lkl__NR_fchmodat, LKL_AT_FDCWD, p, mode, 0);
			st->st_mode = 040000 | mode;
		}
		*c = save;
		if (!save)
			break;
	}
	return 0;
}

/* path が無いか、空のディレクトリ */
static int dir_absent_or_empty(const char *path)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd == -2 /* ENOENT */;
	char buf[512];
	long long n = L(__lkl__NR_getdents64, fd, buf, sizeof buf, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	/* linux_dirent64: d_ino 8、d_off 8、d_reclen 2、d_type 1、d_name */
	for (long long off = 0; off < n;) {
		unsigned short reclen = *(unsigned short *)(buf + off + 16);
		const char *name = buf + off + 19;
		if (strcmp(name, ".") && strcmp(name, ".."))
			return 0;
		off += reclen;
	}
	return n >= 0;
}

/*
 * 重ねる前 (上の層をまだ OverlayFS に渡していないとき) に呼ぶ: 除外を足す前に重ねの中で作ったもの (上の層の upper/<パス>) を、
 * direct/<パス> がまだ無ければそこへ移す (同じディスクの中の rename)。下の層 (lower) のそのパスに中身があれば移さない
 * (upper/ にあるのは差分 (白抜き、opaque の印) だけで、それだけを移すと中身が違ってしまう。bind の下に隠れて残る)
 */
static void move_to_direct(const char *umnt, const char *lower)
{
	for (int i = 0; i < ndirect; i++) {
		char src[400], old[400], low[400];
		struct lkl_stat st;
		snprintf(src, sizeof src, "%.64s/direct%.255s", umnt, direct[i]);
		snprintf(old, sizeof old, "%.64s/upper%.255s", umnt, direct[i]);
		snprintf(low, sizeof low, "%.64s%.255s", lower, direct[i]);
		if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, src, &st, 0) == 0 ||
		    L(__lkl__NR_newfstatat, LKL_AT_FDCWD, old, &st, 0x100 /* AT_SYMLINK_NOFOLLOW */) < 0 || !LKL_S_ISDIR(st.st_mode))
			continue;
		if (!dir_absent_or_empty(low)) {
			lkr_log("upper-direct: %s は元の root にも中身があるので、今の中身を移しません (除外の下に隠れます)", direct[i]);
			continue;
		}
		char parent[400];
		snprintf(parent, sizeof parent, "%s", src);
		*strrchr(parent, '/') = 0;
		struct lkl_stat pst;
		long long r = mkdir_owned(parent, &pst);
		if (r == 0)
			r = L(__lkl__NR_renameat2, LKL_AT_FDCWD, old, LKL_AT_FDCWD, src); /* flags は 0 */
		if (r < 0)
			lkr_log("upper-direct: %s の今の中身を移せません (%lld)", direct[i], r);
		else
			lkr_log("upper-direct: %s の今の中身を除外の置き場に移しました", direct[i]);
	}
}

/* 重ね (/ovl) の中の除外のパスに、上の層のディスク (umnt) の direct/<パス> を bind する */
static void bind_direct(const char *umnt)
{
	for (int i = 0; i < ndirect; i++) {
		char dst[300], src[400];
		struct lkl_stat st, sst;
		snprintf(dst, sizeof dst, "/ovl%.255s", direct[i]);
		snprintf(src, sizeof src, "%.64s/direct%.255s", umnt, direct[i]);
		long long r = mkdir_owned(dst, &st);
		if (r < 0 || !LKL_S_ISDIR(st.st_mode)) {
			lkr_log("upper-direct: %s を作れません (%lld)", direct[i], r < 0 ? r : -20);
			continue;
		}
		/* direct/ の中は、初めて作るときに重ねの中の同じパスと同じ持ち主とモードにする (後で変えたものは残す) */
		if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, src, &sst, 0) < 0) {
			if ((r = mkdir_owned(src, &sst)) < 0) {
				lkr_log("upper-direct: 上の層のディスクに %s を作れません (%lld)", direct[i], r);
				continue;
			}
			long long a[6] = {LKL_AT_FDCWD, (long long)src, st.st_uid, st.st_gid, 0, 0};
			lkl_syscall(__lkl__NR_fchownat, a);
			L(__lkl__NR_fchmodat, LKL_AT_FDCWD, src, st.st_mode & 07777, 0);
		}
		if ((r = L(__lkl__NR_mount, src, dst, 0, 4096 /* MS_BIND */)) < 0)
			lkr_log("upper-direct: %s を bind できません (%lld)", direct[i], r);
	}
}

/* システムディストリ (boot_set_system)。読み取り専用のディスクとして足す */
static char system_path[MAX_PATH];
static struct lkl_disk system_disk;
static int system_id = -1, system_mounted;

void boot_set_system(const char *path)
{
	snprintf(system_path, sizeof system_path, "%s", path ? path : "");
}

int boot_system_mounted(void)
{
	return system_mounted;
}

static int add_extra_disks(void)
{
	if (system_path[0]) {
		if (open_disk(system_path, 1, FILE_SHARE_READ, &system_disk) < 0)
			lkr_log("システムディストリ %s を使わずに起動します", system_path);
		else if ((system_id = lkl_disk_add(&system_disk)) < 0)
			lkr_log("%s: lkl_disk_add に失敗しました (%d)", system_path, system_id);
	}
	for (int i = 0; i < nextra; i++) {
		/* 読み取り専用なら、書く人がいなければほかの ydkd とも共有できる (FILE_SHARE_READ) */
		if (open_disk(extra[i].path, extra[i].ro, FILE_SHARE_READ, &extra[i].disk) < 0)
			return -1;
		extra[i].id = lkl_disk_add(&extra[i].disk);
		if (extra[i].id < 0) {
			lkr_log("%s: lkl_disk_add に失敗しました (%d)", extra[i].path, extra[i].id);
			return -1;
		}
	}
	return 0;
}

static void mount_extra_disks(void)
{
	for (int i = 0; i < nextra; i++) {
		unsigned int dev;
		if (lkl_get_virtio_blkdev(extra[i].id, 0, &dev) < 0) {
			lkr_log("%s: デバイスがありません", extra[i].path);
			continue;
		}
		char node[32];
		snprintf(node, sizeof node, "/dev/vd%c", 'b' + i);
		L(__lkl__NR_mknodat, LKL_AT_FDCWD, node, 060000 | 0660, dev);
		if (!extra[i].mnt[0])
			continue; /* デバイスファイルだけ */
		/* マウント先を作る (途中のディレクトリも) */
		char path[256];
		for (char *p = strcpy(path, extra[i].mnt) + 1; *p; p++)
			if (*p == '/') {
				*p = 0;
				L(__lkl__NR_mkdirat, LKL_AT_FDCWD, path, 0755, 0);
				*p = '/';
			}
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, path, 0711, 0);
		/* 読み取り専用はジャーナルも再生しない (noload。再生はイメージに書くので) */
		long long mp[6] = {(long long)node, (long long)extra[i].mnt, (long long)"ext4", extra[i].ro ? 1 /* MS_RDONLY */ : 0,
				   (long long)(extra[i].ro ? "noload" : "discard")};
		long long r = lkl_syscall(__lkl__NR_mount, mp);
		if (r < 0)
			lkr_log("%s を %s にマウントできません (%lld)", extra[i].path, extra[i].mnt, r);
		else
			extra[i].mounted = 1;
	}
}

/*
 * sync だけでは ext4 はジャーナルを残したまま (needs_recovery) で、読み取り専用 (noload) でマウントすると
 * ジャーナルにだけある分が見えない (mksystem.sh の system.img)。umount か読み取り専用への remount で
 * ジャーナルを書き出し、印を消す。/ は外せないので remount する
 */
static void unmount_rw(const char *what, const char *mnt, int can_umount)
{
	long long r = can_umount ? L(__lkl__NR_umount2, mnt, 0, 0, 0) : -1;
	if (r < 0)
		r = L(__lkl__NR_mount, 0, mnt, 0, 32 | 1 /* MS_REMOUNT | MS_RDONLY */);
	if (r < 0)
		lkr_log("%s (%s) を外せません (%lld)。ジャーナルが残ります (次に読み書きでマウントすれば再生されます)", what, mnt, r);
}

void boot_unmount_disks(void)
{
	trim_stop = 1;
	L(__lkl__NR_sync, 0, 0, 0, 0);
	for (int i = nextra - 1; i >= 0; i--)
		if (extra[i].mounted && !extra[i].ro)
			unmount_rw(extra[i].path, extra[i].mnt, 1);
	if (root_rw)
		unmount_rw("rootfs", "/", 0);
	/* 重ねたときの上の層は外さない (重ねの下に隠れている。serve は / も外さず sync だけで終わり、次の起動の読み書きの
	 * マウントでジャーナルを再生する) */
}

/*
 * 元の root (mnt にマウントした読むだけの下の層) に上の層を重ねて、重ねたものを /ovl に置く。上の層のディスクは
 * /mnt/xxxx (lkl_mount_dev) にマウントし、その中の upper/ と work/ を使う (term の upper.vhdx と同じ形)。
 * redirect_dir、metacopy、index は切る (上の層の中身がふつうのファイルと白抜きと opaque の印だけになり、
 * ydk --commit-upper で下の層に写せる。src/ydkd/upper.c)。成功なら 0 で、mnt を "/ovl" にする
 */
static int mount_upper(char *mnt, size_t mntlen)
{
	char umnt[64];
	long long r = lkl_mount_dev(upper_id, 0, "ext4", 0, "discard", umnt, sizeof umnt);
	if (r < 0) {
		lkr_log("上の層 %s をマウントできません (%lld)", upper_path, r);
		return -1;
	}
	char up[96], work[96];
	snprintf(up, sizeof up, "%s/upper", umnt);
	snprintf(work, sizeof work, "%s/work", umnt);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, up, 0755, 0);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, work, 0755, 0);
	move_to_direct(umnt, mnt);
	/* mount の data は 1 ページの領域から写される (boot_hostfs と同じく静的な 1 ページに置く) */
	static char data[4096];
	snprintf(data, sizeof data, "lowerdir=%s,upperdir=%s,workdir=%s,redirect_dir=off,metacopy=off,index=off", mnt, up,
		 work);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/ovl", 0755, 0);
	long long mp[6] = {(long long)"overlay", (long long)"/ovl", (long long)"overlay", 0, (long long)data, 0};
	if ((r = lkl_syscall(__lkl__NR_mount, mp)) < 0) {
		lkr_log("上の層 %s を / に重ねられません (%lld)", upper_path, r);
		return -1;
	}
	bind_direct(umnt);
	snprintf(mnt, mntlen, "/ovl");
	upper_on = 1;
	return 0;
}

/*
 * hostfs の守りの既定の規則 (hostfs.c。docs/security.md)。Linux の root が書き換えると ydkd の外に出られるもの、ほかの
 * ディストリのものを断る: yadokari を置いたフォルダ (ydkd.exe、lkl.dll)、%LOCALAPPDATA%\ydk (ディストリのイメージ、RDP の
 * 鍵)、このディストリのイメージとディスクと system.img (生の ext4 を書けば root になれ、/etc/shadow も読める)。
 * X の認証のクッキー (%LOCALAPPDATA%\ydk\Xauthority-*) は gui = apps と xfce が /mnt/c から読むので、読むだけ許す
 */
static void boot_hostfs_rules(const char *imgpath)
{
	wchar_t w[MAX_PATH + 32];
	DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH);
	wchar_t *sl = n && n < MAX_PATH ? wcsrchr(w, L'\\') : NULL;
	if (sl)
		*sl = 0;
	/* パスを得られなければ NULL を渡して、起動を止めさせる (断る規則を黙って落とさない) */
	hostfs_rule_w(sl ? w : NULL, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
	n = GetEnvironmentVariableW(L"LOCALAPPDATA", w, MAX_PATH);
	if (n && n < MAX_PATH) {
		wcscat(w, L"\\ydk");
		hostfs_rule_w(w, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
		wcscat(w, L"\\Xauthority-");
		hostfs_rule_w(w, HOSTFS_RO, HOSTFS_OWNER_USER, 1);
	} else {
		hostfs_rule_w(NULL, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
	}
	if (imgpath && !(GetFileAttributesA(imgpath) & FILE_ATTRIBUTE_DIRECTORY))
		hostfs_rule(imgpath, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
	for (int i = 0; i < nextra; i++)
		hostfs_rule(extra[i].path, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
	if (system_path[0])
		hostfs_rule(system_path, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
	if (upper_path[0] && upper_path[0] != '@')
		hostfs_rule(upper_path, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
}

void boot_hostfs_deny(const char *win)
{
	hostfs_rule(win, HOSTFS_DENY, HOSTFS_OWNER_USER, 0);
}

/*
 * hostfs の守りの規則を入れる (分けないときは boot_kernel が、分けたときは broker が boot_broker_policy で)。
 * GPU の部品と、システムディストリの状態の置き場の例外もここで足す
 */
static int hostfs_policy_all(const char *imgpath)
{
	boot_hostfs_rules(imgpath);
	/* imgpath がディレクトリなら hostfs を / にする。その下は持ち主とモードを拡張属性に持つ */
	char full[MAX_PATH];
	if (imgpath && win_dir_exists(imgpath) && GetFullPathNameA(imgpath, sizeof full, full, NULL))
		hostfs_add_meta_dir(full);
	/* 環境変数 YDK_HOSTFS_META (';' で区切った Windows のディレクトリ): その下の hostfs で持ち主とモードを持つ
	 * (ディレクトリの rootfs を ext4 のイメージから作るとき。cp -a で /mnt/d/... にコピーする) */
	const char *meta = getenv("YDK_HOSTFS_META");
	if (meta) {
		char buf[MAX_PATH * 4];
		snprintf(buf, sizeof buf, "%s", meta);
		for (char *s = strtok(buf, ";"); s; s = strtok(NULL, ";"))
			hostfs_add_meta_dir(s);
	}
	/* GPU の部品は読むだけで、root の 0555 に見せる (どのユーザーも使える。umask を当てない) */
	if (gpu_enabled && !root_ro) {
		char libs[2][MAX_PATH], drv[MAX_PATH];
		int dxcore;
		int n = gpu_dirs(libs, drv, &dxcore);
		for (int i = 0; i < n; i++)
			hostfs_rule(libs[i], HOSTFS_RO, HOSTFS_OWNER_ROOT, 0);
		if (n && drv[0])
			hostfs_rule(drv, HOSTFS_RO, HOSTFS_OWNER_ROOT, 0);
	}
	/* %LOCALAPPDATA%\ydk は断る場所なので、システムディストリの状態の置き場だけ ydkg (1000) の 0700 で読み書きを許す */
	if (system_path[0]) {
		wchar_t w[MAX_PATH + 16];
		char u[MAX_PATH * 3];
		if (state_dir(w, u, sizeof u) == 0)
			hostfs_rule_w(w, HOSTFS_RW, HOSTFS_OWNER_YDKG, 0);
	}
	if (hostfs_rules_lost()) {
		lkr_log("hostfs のセキュリティの規則を入れられません (多すぎるか、メモリがありません)");
		return -1;
	}
	return 0;
}

int boot_broker_policy(const char *imgpath)
{
	return hostfs_policy_all(imgpath);
}

int boot_kernel(const char *imgpath, int verbose)
{
	/* 分けたときのカーネル側は規則を持たない (broker が判定する)。Windows の値も broker から受け取る */
	if (remote())
		winenv_fetch();
	else if (hostfs_policy_all(imgpath) < 0)
		return -1;
	/* AF_INET / AF_INET6 は LKL の TCP/IP ではなく Windows のソケットを使う */
	lkl_host_ops.hostsock_ops = hostsock_ops();
	/* Windows のドライブを hostfs で見せる (boot_hostfs) */
	lkl_host_ops.hostfs_ops = hostfs_ops();
	hosttime_install();
	hostsync_install();
	modmem_install();
	lkl_host_ops.page_alloc = mem_page_alloc;
	lkl_host_ops.page_free = mem_page_free;
	lkl_host_ops.mem_commit = mem_commit;
	if (memory_return) {
		discard_vm = (discard_fn)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "DiscardVirtualMemory");
		lkl_host_ops.mem_discard = mem_discard;
	}
	memory_defaults();
	if (lkl_init(&lkl_host_ops) < 0) {
		lkr_log("lkl_init に失敗しました");
		return -1;
	}
	/* imgpath が NULL なら rootfs のイメージを使わず、カーネルの初期の ramfs を / のままにする (ydkd --ram-root。
	 * rootfs のイメージを作るとき: tools/image/mkrootfs-ubuntu.sh) */
	/* imgpath がディレクトリなら、ext4 のイメージではなく hostfs (Windows のディレクトリ) を / にする (持ち主と
	 * モードは拡張属性。hostfs_policy_all)。分けたときは、broker が開いたイメージは "@<ハンドル>" で、それ以外は
	 * broker が確かめた絶対パスのディレクトリ */
	const char *rootdir = NULL;
	static char rootfull[MAX_PATH];
	if (imgpath) {
		int isdir;
		if (remote()) {
			isdir = imgpath[0] != '@';
			snprintf(rootfull, sizeof rootfull, "%s", imgpath);
		} else {
			DWORD at = GetFileAttributesA(imgpath);
			isdir = at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY) &&
				GetFullPathNameA(imgpath, sizeof rootfull, rootfull, NULL);
		}
		if (isdir) {
			rootdir = rootfull;
			imgpath = NULL;
		}
	}
	/* 重ねるのは ext4 のイメージの root だけ (ディレクトリの root、--ram-root、--ro-root とは一緒に使えない) */
	if (upper_path[0] && (!imgpath || rootdir || root_ro)) {
		lkr_log("上の層 (upper) を重ねられるのは、ext4 のイメージ (.img、.vhdx) の root だけです%s",
			rootdir ? " (ディレクトリの root では使えません)" : root_ro ? " (--ro-root とは一緒に使えません)" : "");
		return -1;
	}
	static struct lkl_disk disk;
	int disk_id = -1;
	if (imgpath) {
		if (open_disk(imgpath, root_ro, FILE_SHARE_READ, &disk) < 0)
			return -1;
		disk_id = lkl_disk_add(&disk);
		if (disk_id < 0) {
			lkr_log("lkl_disk_add に失敗しました (%d)", disk_id);
			return -1;
		}
	}
	if (add_extra_disks() < 0)
		return -1;
	/* 上の層のディスク (ydk.conf の upper)。ほかの ydkd と分け合わない (読み書き) */
	if (upper_path[0]) {
		if (open_disk(upper_path, 0, FILE_SHARE_READ, &upper_disk) < 0)
			return -1;
		if ((upper_id = lkl_disk_add(&upper_disk)) < 0) {
			lkr_log("%s: lkl_disk_add に失敗しました (%d)", upper_path, upper_id);
			return -1;
		}
	}
	/* --net: eth0 を libslirp につなぐ (netslirp.c。カーネルの起動の前に足す) */
	if (netslirp_add() < 0)
		return -1;
	/* 環境変数 YDK_KERNEL_ARGS はカーネルの起動オプションに足す (調べるとき。slub_debug=U など) */
	char kargs[512];
	const char *extra = getenv("YDK_KERNEL_ARGS");
	/* fs.pipe-max-size は 2MB (Linux の既定は 1MB)。ydkd は /dev/fuse の読み書きをパイプの splice に置き換える
	 * (server.c の fuse_rw) が、libfuse3 の要求は「見出し + 1MB」で、一般ユーザーは pipe-max-size より大きなパイプを
	 * 作れない。1MB のままだと sshfs が「fuse: reading device: Invalid argument」で止まった */
	/* lkl_cpus= はカーネルが SMP でビルドされているときだけ効く (patches/lkl の SMP のパッチ) */
	char cpus[64] = "";
	if (!lkl_cpus) {
		lkl_cpus = boot_cpus_auto();
		lkr_log("LKL の CPU を %u 個にします (物理コアの半分。.ydk.conf の cpus で変えられます)", lkl_cpus);
	}
	/*
	 * CPU が複数だと RCU は tree RCU の普通の猶予期間で、synchronize_rcu() が 1 回約 40ms 待った (CPU 1 つでは
	 * すぐ返る)。急ぎの形 (IPI で全部の CPU に静止状態を聞く) にすると 0.1ms ほど
	 */
	if (lkl_cpus > 1)
		snprintf(cpus, sizeof cpus, " lkl_cpus=%u rcupdate.rcu_expedited=1", lkl_cpus);
	snprintf(kargs, sizeof kargs, "mem=%uM mem_min=%uM loglevel=%d sysctl.fs.pipe-max-size=2097152%s%s%s", memory_max_mb,
		 memory_min_mb, verbose ? 7 : 3, cpus, extra ? " " : "", extra ? extra : "");
	if (lkl_start_kernel(kargs) < 0) {
		lkr_log("カーネルの起動に失敗しました");
		return -1;
	}
	/* LKL の時刻を Windows の時刻に合わせる。LKL は起動時にホストの時刻を読むが、自分の時計 (clocksource) に
	 * 切り替わるまでの間を jiffies (10ms 刻み) で進めるので、10ms ほどずれる。ydkproc の vDSO は Windows の
	 * 時刻を直接読むので、ずれていると絶対時刻のタイマーが遅れる */
	{
		FILETIME ft;
		GetSystemTimePreciseAsFileTime(&ft);
		unsigned long long t = (((unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime) -
					116444736000000000ull) * 100;
		long long ts[2] = {(long long)(t / 1000000000), (long long)(t % 1000000000)};
		L(__lkl__NR_clock_settime, 0, ts, 0, 0);
	}
	/* ループバック (lo) を上げておく。netlink や getifaddrs が 127.0.0.1 と ::1 を返す */
	lkl_if_up(1);
	lo_add_presence();
	netslirp_up();
	long long r;
	if (imgpath || rootdir) {
		char mnt[64];
		if (rootdir) {
			/* hostfs の data はホストのディレクトリ ("D:/x/y")。1ページの領域に置く (boot_hostfs と同じ) */
			static char data[4096];
			snprintf(data, sizeof data, "%s", rootdir);
			for (char *c = data; *c; c++)
				if (*c == '\\')
					*c = '/';
			snprintf(mnt, sizeof mnt, "/rootfs");
			L(__lkl__NR_mkdirat, LKL_AT_FDCWD, mnt, 0755, 0);
			long long mp[6] = {(long long)data, (long long)mnt, (long long)"hostfs", 0, (long long)data, 0};
			r = lkl_syscall(__lkl__NR_mount, mp);
		} else if (upper_path[0]) {
			/* 重ねる下の層は読むだけでマウントする。イメージは読み書きで開いているので、ジャーナルが残っていれば
			 * 再生する (noload にすると、前に重ねずに起動して書いた分が見えないことがある) */
			r = lkl_mount_dev(disk_id, 0, "ext4", 1 /* MS_RDONLY */, NULL, mnt, sizeof mnt);
		} else {
			/* 読み取り専用はジャーナルも再生しない (--disk の :ro と同じ) */
			r = root_ro ? lkl_mount_dev(disk_id, 0, "ext4", 1 /* MS_RDONLY */, "noload", mnt, sizeof mnt)
				    : lkl_mount_dev(disk_id, 0, "ext4", 0, "discard", mnt, sizeof mnt);
		}
		if (r < 0) {
			lkr_log("rootfs をマウントできません (%lld)", r);
			return -1;
		}
		/* 上の層を重ねて、重ねたものを / にする (setns で入ったプロセスにも、ふつうのディストリと同じく重ねが根に
		 * 見える。下の層と上の層のマウントは、初めの ramfs の下に隠れる) */
		if (upper_path[0] && mount_upper(mnt, sizeof mnt) < 0)
			return -1;
		/* rootfs を初期の ramfs の "/" の上に移してから chroot する (initramfs の switch_root と同じ)。/mnt/xxxx に
		 * 置いたまま chroot すると、マウント名前空間の根が ramfs のまま残り、setns(CLONE_NEWNS) で入ったプロセス
		 * (docker exec、nsenter) の root が空の ramfs になった (setns は名前空間の根から "/" に重なったマウントを
		 * たどる) */
		if (L(__lkl__NR_chdir, mnt, 0, 0, 0) < 0 || L(__lkl__NR_mount, ".", "/", 0, 8192 /* MS_MOVE */) < 0 ||
		    L(__lkl__NR_chroot, ".", 0, 0, 0) < 0 || L(__lkl__NR_chdir, "/", 0, 0, 0) < 0) {
			lkr_log("rootfs を / に移せません");
			return -1;
		}
		root_rw = !rootdir && !root_ro && !upper_on; /* 重ねたとき / は overlay で、下の層は読むだけ */
	} else {
		/* 空の ramfs。マウント先と /tmp を作る (ext4 の rootfs にはあるもの) */
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/proc", 0555, 0);
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/dev", 0755, 0);
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/tmp", 01777, 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/tmp", 01777, 0);
	}
	L(__lkl__NR_mount, "proc", "/proc", "proc", 0);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/sys", 0555, 0);
	L(__lkl__NR_mount, "sysfs", "/sys", "sysfs", 0);
	/* cgroup v2 (systemd や WSL と同じく起動時に)。マウント先の /sys/fs/cgroup は sysfs にある。dockerd
	 * (cgroupfs のドライバ) や init.d のスクリプトはマウント済みの前提で動く */
	r = L(__lkl__NR_mount, "cgroup2", "/sys/fs/cgroup", "cgroup2", 0);
	if (r < 0)
		lkr_log("cgroup2 をマウントできません (%lld)", r);
	else if (memory_return) {
		HANDLE t = CreateThread(NULL, 0, mem_trim_thread, NULL, 0, NULL);
		if (t)
			CloseHandle(t);
	}
	/* LKL には devtmpfs が無いので、/dev を tmpfs にして基本のデバイスファイルを作る */
	if (L(__lkl__NR_mount, "devtmpfs", "/dev", "devtmpfs", 0) < 0 &&
	    L(__lkl__NR_mount, "tmpfs", "/dev", "tmpfs", 0) == 0) {
		static const struct {
			const char *path;
			int major, minor;
		} nodes[] = {
			{"/dev/null", 1, 3}, {"/dev/zero", 1, 5}, {"/dev/full", 1, 7},
			{"/dev/random", 1, 8}, {"/dev/urandom", 1, 9},
			/* dmesg (util-linux) は /dev/kmsg を読む。/dev/tty は制御端末 */
			{"/dev/kmsg", 1, 11}, {"/dev/tty", 5, 0},
			/* GPU (WSL2 の dxgkrnl と同じ口)。LKL にドライバは無く、開くのは ydkproc が横取りする (src/runtime/dxg.c) */
			{"/dev/dxg", 10, 127},
			/* TUN / TAP (CONFIG_TUN の misc デバイス。devtmpfs なら net/tun に作られる) */
			{"/dev/net/tun", 10, 200},
			/* FUSE (CONFIG_FUSE_FS の misc デバイス) */
			{"/dev/fuse", 10, 229},
			/* DRM の render node (LKL のパッチ 0036。ioctl は ydkproc が答える。src/runtime/drm.c) */
			{"/dev/dri/renderD128", 226, 128},
		};
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/dev/net", 0755, 0);
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/dev/dri", 0755, 0);
		/* mknod / mkdir の mode には umask (022) がかかるので、作った後で chmod する */
		for (size_t i = 0; i < sizeof nodes / sizeof nodes[0]; i++) {
			L(__lkl__NR_mknodat, LKL_AT_FDCWD, nodes[i].path, 020000 | 0666,
			  (nodes[i].major << 8) | nodes[i].minor);
			L(__lkl__NR_fchmodat, LKL_AT_FDCWD, nodes[i].path, 0666, 0);
		}
		/* loop デバイス (CONFIG_BLK_DEV_LOOP)。loop-control は misc の 237、loopN はブロックの 7:N。カーネルが
		 * 起動時に作るのは loop0〜7 だけで、udev が無いので、それより後の loop (LOOP_CTL_GET_FREE が足したもの) の
		 * ファイルは自分では現れない。loop63 まで作っておく (まだ無い番号は、開いたときにカーネルが作る。
		 * CONFIG_BLOCK_LEGACY_AUTOLOAD)。持ち主は root で 0660 (/dev/vda と同じ) */
		for (int i = -1; i < 64; i++) {
			char node[24] = "/dev/loop-control";
			if (i >= 0)
				snprintf(node, sizeof node, "/dev/loop%d", i);
			L(__lkl__NR_mknodat, LKL_AT_FDCWD, node, (i < 0 ? 020000 : 060000) | 0660,
			  i < 0 ? (10 << 8) | 237 : (7 << 8) | i);
			L(__lkl__NR_fchmodat, LKL_AT_FDCWD, node, 0660, 0);
		}
		make_kvm_node();
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/dev/pts", 0755, 0);
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/dev/shm", 01777, 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/dev/shm", 01777, 0);
	}
	/* 端末 (pty)。/dev/ptmx は pts/ptmx へのシンボリックリンクにするので ptmxmode が要る。mount の5つ目の
	 * 引数 (オプション) を渡すため6引数で呼ぶ */
	long long p[6] = {(long long)"devpts", (long long)"/dev/pts", (long long)"devpts", 0,
			  (long long)"mode=620,ptmxmode=666", 0};
	r = lkl_syscall(__lkl__NR_mount, p);
	if (r < 0)
		lkr_log("devpts をマウントできません (%lld)", r);
	L(__lkl__NR_symlinkat, "pts/ptmx", LKL_AT_FDCWD, "/dev/ptmx", 0);
	boot_seed_random();
	L(__lkl__NR_symlinkat, "/proc/self/fd", LKL_AT_FDCWD, "/dev/fd", 0);
	L(__lkl__NR_symlinkat, "/proc/self/fd/0", LKL_AT_FDCWD, "/dev/stdin", 0);
	L(__lkl__NR_symlinkat, "/proc/self/fd/1", LKL_AT_FDCWD, "/dev/stdout", 0);
	L(__lkl__NR_symlinkat, "/proc/self/fd/2", LKL_AT_FDCWD, "/dev/stderr", 0);
	/* /run と /var/run (サーバーが pid やソケットを置く)。起動のたびに空にする */
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/run", 0755, 0);
	L(__lkl__NR_mount, "tmpfs", "/run", "tmpfs", 0);
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/run", 0755, 0);
	/* サーバーが pid やソケットを置くディレクトリ (Debian のパッケージなら systemd-tmpfiles が持ち主を決めて
	 * 作るもの)。ユーザーに依らないよう、だれでも作れる (/tmp と同じ) ようにしておく */
	static const char *const rundirs[] = {"/run/postgresql", "/run/redis", "/run/lock"};
	for (size_t i = 0; i < sizeof rundirs / sizeof rundirs[0]; i++) {
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, rundirs[i], 01777, 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, rundirs[i], 01777, 0);
	}
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/var", 0755, 0);
	L(__lkl__NR_symlinkat, "/run", LKL_AT_FDCWD, "/var/run", 0);
	/* 読み取り専用の rootfs (--ro-root): /tmp は書けるものにする */
	if (root_ro) {
		L(__lkl__NR_mount, "tmpfs", "/tmp", "tmpfs", 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/tmp", 01777, 0);
	}
	/* X と ICE のソケットのディレクトリ (systemd-tmpfiles が作るもの)。XWayland (weston --xwayland) や
	 * XFCE のセッション管理が使う */
	static const char *const tmpdirs[] = {"/tmp/.X11-unix", "/tmp/.ICE-unix"};
	for (size_t i = 0; i < sizeof tmpdirs / sizeof tmpdirs[0]; i++) {
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, tmpdirs[i], 01777, 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, tmpdirs[i], 01777, 0);
	}
	/* rootfs のデバイスファイル /dev/vda (--disk は /dev/vdb から)。resize2fs /dev/vda で、イメージを
	 * (fsutil file seteof で) 伸ばした後に / のまま広げられる */
	unsigned int rootdev;
	if (disk_id >= 0 && lkl_get_virtio_blkdev(disk_id, 0, &rootdev) >= 0)
		L(__lkl__NR_mknodat, LKL_AT_FDCWD, "/dev/vda", 060000 | 0660, rootdev);
	mount_extra_disks();
	boot_net_files();
	boot_hostfs();
	boot_gpu();
	boot_lxtools();
	boot_system();
	boot_mesa_native();
	/* マウントの伝播を共有にする (systemd が PID 1 のホストと同じ。systemd の mount_setup の mount --make-rshared /)。
	 * Docker の rslave の bind (distrobox の /dev:/dev:rslave など) は、元が shared か slave でないと
	 * 「not a shared or slave mount」でコンテナが起動しない。上の bind (システムディストリの /dev と、/mnt/ydkg を
	 * 自分の下へ) より後にするので、それぞれ別の peer group になり、後のマウントが写し合わない */
	if ((r = L(__lkl__NR_mount, "none", "/", 0, 16384 | 1048576 /* MS_REC | MS_SHARED */)) < 0)
		lkr_log("/ のマウントの伝播を共有にできません (%lld)", r);
	return 0;
}

/* --- システムディストリ (WSLg の system.vhd に当たるもの) --------------------------- */
#define YDKG YDKG_DIR
#define YDKG_UID 1000 /* system.img の ydkg (tools/image/system-setup.sh) */

/*
 * system.img を読み取り専用で /mnt/ydkg/distro にマウントし、chroot して動かせるように中を整える
 * (動かすのは session.c の session_run_system)。/mnt/ydkg は ramfs で、ソケット (PulseServer) と
 * runtime-dir (Wayland) をユーザーのディストリと共有する場所。systemd の unshare より前に作るので、systemd の
 * マウントの名前空間にも写る
 */
/*
 * 起動をまたいで残すもの (Weston の RDP の証明書と鍵。作り直すと mstsc の「今後確認しない」が効かなくなる) の置き場。
 * %LOCALAPPDATA%\ydk\ydkg を /mnt/ydkg/state に見せる。無くても動く (ydkg-weston は毎回作る)
 */
static void boot_system_state(void)
{
	wchar_t w[MAX_PATH];
	/* 置き場は hostfs_policy_all が作り、ydkg (1000) の 0700 で読み書きを許している (分けたときは broker が) */
	char u[MAX_PATH * 3], p[MAX_PATH * 3 + 8];
	if (remote()) {
		if (!wenv.state[0])
			return;
		snprintf(u, sizeof u, "%s", wenv.state);
	} else if (state_dir(w, u, sizeof u) < 0) {
		return;
	}
	if (lkl_path_of(u, p, sizeof p, 0) < 0)
		return;
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG "/state", 0700, 0);
	long long r;
	if ((r = L(__lkl__NR_mount, p, YDKG "/state", 0, 4096 /* MS_BIND */)) < 0 ||
	    (r = L(__lkl__NR_mount, YDKG "/state", YDKG "/distro" YDKG "/state", 0, 4096)) < 0)
		lkr_log("%s を " YDKG "/state に bind できません (%lld)", u, r);
}

static void boot_system(void)
{
	if (system_id < 0)
		return;
	unsigned int dev;
	if (lkl_get_virtio_blkdev(system_id, 0, &dev) < 0) {
		lkr_log("システムディストリのデバイスがありません");
		return;
	}
	char node[32];
	snprintf(node, sizeof node, "/dev/vd%c", 'b' + nextra);
	L(__lkl__NR_mknodat, LKL_AT_FDCWD, node, 060000 | 0440, dev);
	mkdir_p(YDKG);
	if (L(__lkl__NR_mount, "tmpfs", YDKG, "tmpfs", 0) < 0) {
		lkr_log(YDKG " をマウントできません");
		return;
	}
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, YDKG, 0755, 0);
	L(__lkl__NR_fchownat, LKL_AT_FDCWD, YDKG, YDKG_UID, YDKG_UID);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG "/runtime-dir", 0700, 0);
	L(__lkl__NR_fchownat, LKL_AT_FDCWD, YDKG "/runtime-dir", YDKG_UID, YDKG_UID);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG "/distro", 0755, 0);
	long long mp[6] = {(long long)node, (long long)YDKG "/distro", (long long)"ext4", 1 /* MS_RDONLY */,
			   (long long)"noload", 0};
	long long r = lkl_syscall(__lkl__NR_mount, mp);
	if (r < 0) {
		lkr_log("システムディストリをマウントできません (%lld)", r);
		return;
	}
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, YDKG "/distro/usr/local/sbin/ydkg-init", 1 /* X_OK */, 0) < 0) {
		lkr_log("%s に /usr/local/sbin/ydkg-init がありません (tools/image/mksystem.sh で作ったものではありません)", system_path);
		L(__lkl__NR_umount2, YDKG "/distro", 0, 0, 0);
		return;
	}
	/* 書く場所は起動のたびに空のものを用意する (イメージは読み取り専用) */
	struct {
		const char *src, *dst, *type;
		long long flags;
	} m[] = {
		{"proc", YDKG "/distro/proc", "proc", 0},
		{"sysfs", YDKG "/distro/sys", "sysfs", 0},
		{"/dev", YDKG "/distro/dev", NULL, 4096 | 16384 /* MS_BIND | MS_REC */},
		{"tmpfs", YDKG "/distro/tmp", "tmpfs", 0},
		{"tmpfs", YDKG "/distro/run", "tmpfs", 0},
		/* 自分自身 (distro を含まない。MS_REC なし) */
		{YDKG, YDKG "/distro" YDKG, NULL, 4096 /* MS_BIND */},
	};
	for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
		if ((r = L(__lkl__NR_mount, m[i].src, m[i].dst, m[i].type, m[i].flags)) < 0)
			lkr_log("システムディストリの %s をマウントできません (%lld)", m[i].dst, r);
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, YDKG "/distro/tmp", 01777, 0);
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, YDKG "/distro/run", 0755, 0);
	/* X のソケットはユーザーのディストリと同じもの (XWayland が作る) */
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG "/distro/tmp/.X11-unix", 01777, 0);
	if ((r = L(__lkl__NR_mount, "/tmp/.X11-unix", YDKG "/distro/tmp/.X11-unix", 0, 4096)) < 0)
		lkr_log("システムディストリに /tmp/.X11-unix を bind できません (%lld)", r);
	boot_system_state();
	/* 名前の解決 (ydk --import の取得)。system.img の /etc/resolv.conf は /run/resolv.conf へのリンク */
	char buf[4096];
	if (read_file("/etc/resolv.conf", buf, sizeof buf) > 0)
		write_file(YDKG "/distro/run/resolv.conf", buf);
	system_mounted = 1;
	/* system.img の道具 (ydk-start-session。tools/image/system-setup.sh) をログインシェルの PATH の最後にも足す。ydk は
	 * コマンドの PATH に足す (session.c の SESSION_PATH) が、Debian の /etc/profile は PATH を固定の値で作り直すので、
	 * シェルに入ると消えていた (boot_gpu の ydk-wsl-lib.sh と同じ)。ディレクトリが無い起動 (system.img 無し) では何もしない */
	static const char prof[] =
		"# yadokari: system.img の道具 (ydk-start-session など) を PATH の最後に足す (ydkd が書く)\n"
		"case \":$PATH:\" in\n"
		"*:" YDKG_ROOT "/opt/ydk/bin:*) ;;\n"
		"*) [ -d " YDKG_ROOT "/opt/ydk/bin ] && PATH=\"$PATH:" YDKG_ROOT "/opt/ydk/bin\" ;;\n"
		"esac\n";
	static char pcur[sizeof prof + 16];
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/etc/profile.d", 0, 0) == 0 &&
	    (read_file("/etc/profile.d/ydk-tools.sh", pcur, sizeof pcur) < 0 || strcmp(pcur, prof)))
		write_file("/etc/profile.d/ydk-tools.sh", prof);
}

/*
 * システムディストリに bind した /tmp/.X11-unix が、ユーザーのディストリの今の /tmp/.X11-unix と違えば bind し直す。
 * ユーザーのディストリの systemd (systemd-tmpfiles の x11.conf) は起動のときに /tmp/.X11-unix を作り直すので、
 * 起動のときに bind したものは消えたディレクトリを指したままになり、Weston の Xwayland が X0 を作れない
 * (failed to bind to /tmp/.X11-unix/X0) か、作ってもユーザーのディストリから見えない。システムディストリの
 * セッションを始めるたびに呼ぶ (session.c。Weston はその中で起動する)
 */
void boot_system_rebind_x11(void)
{
	if (!system_mounted)
		return;
	struct lkl_stat u, s;
	if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, "/tmp/.X11-unix", &u, 0) < 0) {
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/tmp/.X11-unix", 01777, 0);
		L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/tmp/.X11-unix", 01777, 0);
		if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, "/tmp/.X11-unix", &u, 0) < 0)
			return;
	}
	if (L(__lkl__NR_newfstatat, LKL_AT_FDCWD, YDKG "/distro/tmp/.X11-unix", &s, 0) == 0 && s.st_dev == u.st_dev &&
	    s.st_ino == u.st_ino && s.st_nlink > 0)
		return;
	L(__lkl__NR_umount2, YDKG "/distro/tmp/.X11-unix", 2 /* MNT_DETACH */, 0, 0);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, YDKG "/distro/tmp/.X11-unix", 01777, 0);
	long long r = L(__lkl__NR_mount, "/tmp/.X11-unix", YDKG "/distro/tmp/.X11-unix", 0, 4096 /* MS_BIND */);
	lkr_log("システムディストリの /tmp/.X11-unix を bind し直しました (ユーザーのディストリで作り直されていました。%lld)", r);
}

/* --- GPU の部品 (WSL2 の /usr/lib/wsl と同じ) ------------------------------------ */
static int gpu_mounted;
static int gpu_gl;              /* d3d12 の OpenGL を既定にする (boot_gpu_gl) */
static char gpu_gl_name[256];   /* そのとき Mesa に選ばせる GPU の名前 (要らなければ空) */

void boot_set_gpu(int on)
{
	gpu_enabled = on;
}

static int kvm_enabled; /* boot_set_kvm */

void boot_set_kvm(int on)
{
	kvm_enabled = on;
}

/* /etc/group の名前 name の gid (無ければ -1) */
static long group_gid(const char *name)
{
	char buf[16384];
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/etc/group", 0 /* O_RDONLY */, 0);
	if (fd < 0)
		return -1;
	long long n = L(__lkl__NR_read, fd, buf, sizeof buf - 1, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	size_t nl = strlen(name);
	for (char *line = buf; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		/* 名前:パスワード:gid:メンバー */
		if (strncmp(line, name, nl) || line[nl] != ':')
			continue;
		char *p = strchr(line + nl + 1, ':');
		return p ? strtol(p + 1, NULL, 10) : -1;
	}
	return -1;
}

/*
 * /dev/kvm。WSL2 と同じく root:kvm の 0660 (kvm のグループが無ければ 0666)。使う一般ユーザーは kvm のグループに入れる
 * (WSL2 も同じ)。libvirt の QEMU (libvirt-qemu) は kvm のグループに入っている
 */
static void make_kvm_node(void)
{
	if (!kvm_enabled)
		return;
	long gid = group_gid("kvm");
	long long r = L(__lkl__NR_mknodat, LKL_AT_FDCWD, "/dev/kvm", 020000 | 0660, (10 << 8) | 232);
	if (r < 0 && r != -17 /* EEXIST */) {
		lkr_log("/dev/kvm を作れません (%lld)", r);
		return;
	}
	if (gid >= 0) {
		long long p[6] = {LKL_AT_FDCWD, (long long)"/dev/kvm", 0, gid, 0, 0};
		lkl_syscall(__lkl__NR_fchownat, p);
	}
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/dev/kvm", gid >= 0 ? 0660 : 0666, 0);
}

/* --- Linux 側の道具 (src/lx。ydkpath、interop の中継) ----------------------------------------------------- */
#define LX_DIR "/usr/lib/ydk"
/* tools/build/build-progs.sh が ELF を埋め込んだもの (lxbin.S) */
extern const unsigned char lxbin_ydkpath[], lxbin_ydkpath_end[], lxbin_interop[], lxbin_interop_end[], lxbin_ydkopen[],
	lxbin_ydkopen_end[], lxbin_libdxcore[], lxbin_libdxcore_end[];
static const struct {
	const char *name;
	const unsigned char *b, *e;
	int link;          /* /usr/bin からリンクする (interop の中継は ydkd が execve で使うだけ) */
	const char *alias; /* /usr/local/bin のこの名前からもリンクする (ydkopen は xdg-open。xdg-utils が無いとき。lxtool_alias) */
} lxtools[] = {
	{"ydkpath", lxbin_ydkpath, lxbin_ydkpath_end, 1, NULL},
	{"interop", lxbin_interop, lxbin_interop_end, 0, NULL},
	{"ydkopen", lxbin_ydkopen, lxbin_ydkopen_end, 1, "xdg-open"},
};

/* /usr/bin/<name> → path のリンクを置く: 無いときと、前に ydkd が置いた (/usr/lib/ydk/ を指す) ときだけ */
static void lxtool_link(const char *name, const char *path)
{
	char link[128], cur[128];
	snprintf(link, sizeof link, "/usr/bin/%s", name);
	long long cl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, link, cur, sizeof cur - 1);
	cur[cl > 0 ? cl : 0] = 0;
	if (cl == -2 /* ENOENT */)
		L(__lkl__NR_symlinkat, path, LKL_AT_FDCWD, link, 0);
	else if (cl > 0 && !strncmp(cur, LX_DIR "/", strlen(LX_DIR) + 1) && strcmp(cur, path)) {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, link, 0, 0);
		L(__lkl__NR_symlinkat, path, LKL_AT_FDCWD, link, 0);
	}
}

/* link が /usr/lib/ydk/ を指すリンク (前に ydkd が置いたもの) か */
static int is_ours(const char *link)
{
	char cur[128];
	long long cl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, link, cur, sizeof cur - 1);
	return cl > 0 && cl < (long long)sizeof cur && !strncmp(cur, LX_DIR "/", strlen(LX_DIR) + 1);
}

/*
 * 別名 (xdg-open) は、ディストリに同じ名前のものが無いときだけ /usr/local/bin に置く。/usr/bin に置くと、後でそれを
 * 持つパッケージ (xdg-utils) を入れるときに pacman がファイルのぶつかりで止まる (Arch で KDE を入れようとして起きた。
 * apt は黙って上書きする)。前の版が /usr/bin に置いたリンクは外す。ディストリのものが入ったら、/usr/local/bin の
 * 自分のリンクも外す (/usr/local/bin が PATH の前なので、残すとディストリのものを隠す)
 */
static void lxtool_alias(const char *name, const char *path)
{
	char usr[128], local[128];
	snprintf(usr, sizeof usr, "/usr/bin/%s", name);
	snprintf(local, sizeof local, "/usr/local/bin/%s", name);
	if (is_ours(usr))
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, usr, 0, 0);
	struct lkl_stat st;
	int distro = L(__lkl__NR_newfstatat, LKL_AT_FDCWD, usr, &st, 0) == 0;
	if (distro) {
		if (is_ours(local))
			L(__lkl__NR_unlinkat, LKL_AT_FDCWD, local, 0, 0);
		return;
	}
	char cur[128];
	long long cl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, local, cur, sizeof cur - 1);
	if (cl == -2 /* ENOENT */) {
		mkdir_p("/usr/local/bin");
		L(__lkl__NR_symlinkat, path, LKL_AT_FDCWD, local, 0);
	} else if (is_ours(local)) {
		cur[cl] = 0;
		if (strcmp(cur, path)) {
			L(__lkl__NR_unlinkat, LKL_AT_FDCWD, local, 0, 0);
			L(__lkl__NR_symlinkat, path, LKL_AT_FDCWD, local, 0);
		}
	}
}

/*
 * 道具を tmpfs の /usr/lib/ydk に書き出し (イメージには書かないので、いつも ydkd と同じ版。/usr/lib/wsl と同じ形)、
 * /usr/bin/<名前> からリンクする (PATH を作り直すログインシェル、sudo、cron からも見つかるように。WSL の
 * /usr/bin/wslpath と同じ)。リンクは、無いときと、前に ydkd が置いた (/usr/lib/ydk/ を指す) ときだけ置く。同じ名前の
 * ほかのものはユーザーのものとして残す。読み取り専用の / では何もしない
 */
static void boot_lxtools(void)
{
	if (root_ro)
		return;
	mkdir_p(LX_DIR);
	long long r = L(__lkl__NR_mount, "tmpfs", LX_DIR, "tmpfs", 0);
	if (r < 0) {
		lkr_log("%s をマウントできません (%lld)", LX_DIR, r);
		return;
	}
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, LX_DIR, 0755, 0);
	for (size_t i = 0; i < sizeof lxtools / sizeof lxtools[0]; i++) {
		char path[128];
		snprintf(path, sizeof path, LX_DIR "/%s", lxtools[i].name);
		long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
		if (fd < 0)
			continue;
		const unsigned char *p = lxtools[i].b;
		while (p < lxtools[i].e) {
			long long w = L(__lkl__NR_write, fd, p, lxtools[i].e - p, 0);
			if (w <= 0)
				break;
			p += w;
		}
		L(__lkl__NR_close, fd, 0, 0, 0);
		if (p != lxtools[i].e) {
			lkr_log("%s を書けません", path);
			continue;
		}
		if (!lxtools[i].link)
			continue;
		lxtool_link(lxtools[i].name, path);
		if (lxtools[i].alias)
			lxtool_alias(lxtools[i].alias, path);
	}
}

/* Windows のパス ("C:\Program Files\WSL\lib") を boot_hostfs のマウントから見たパスにする。
 * overlayfs のオプションの区切り (',' と ':') は '\' で逃がす (esc が 1 のとき) */
static int lkl_path_of(const char *win, char *out, size_t n, int esc)
{
	if (!((win[0] | 0x20) >= 'a' && (win[0] | 0x20) <= 'z') || win[1] != ':' || (win[2] != '\\' && win[2] != '/'))
		return -1;
	size_t o = (size_t)snprintf(out, n, "/mnt/%c", win[0] | 0x20);
	for (const char *s = win + 2; *s; s++) {
		if (o + 3 >= n)
			return -1;
		if (esc && (*s == ',' || *s == ':'))
			out[o++] = '\\';
		out[o++] = *s == '\\' ? '/' : *s;
	}
	out[o] = 0;
	return 0;
}

static int win_dir_exists(const char *path)
{
	DWORD at = GetFileAttributesA(path);
	return at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY);
}

static void mkdir_p(const char *dir)
{
	char path[256];
	snprintf(path, sizeof path, "%s", dir);
	for (char *p = path + 1; *p; p++)
		if (*p == '/') {
			*p = 0;
			L(__lkl__NR_mkdirat, LKL_AT_FDCWD, path, 0755, 0);
			*p = '/';
		}
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, path, 0755, 0);
}

/* 読み取り専用の bind (MS_BIND の後で MS_REMOUNT | MS_BIND | MS_RDONLY) */
static long long bind_ro(const char *src, const char *dst)
{
	long long r = L(__lkl__NR_mount, src, dst, 0, 4096 /* MS_BIND */);
	if (r < 0)
		return r;
	return L(__lkl__NR_mount, src, dst, 0, 32 | 4096 | 1 /* MS_REMOUNT | MS_BIND | MS_RDONLY */);
}

/*
 * Windows の GPU の部品を WSL2 と同じ場所に読み取り専用で見せる (src/runtime/dxg.c の /dev/dxg が使う)。
 * - /usr/lib/wsl/lib: WSL の libdxcore.so など (%ProgramFiles%\WSL\lib) と、GPU のドライバが置くもの
 *   (System32\lxss\lib。NVIDIA の libcuda.so、nvidia-smi など) を overlayfs で 1 つに重ねる。WSL のパッケージが無いか
 *   YDK_DXCORE=ydk なら、yadokari の libdxcore.so (src/lx/dxcore.c) を一番上の層に置く (gpu_dirs)
 * - /usr/lib/wsl/drivers: DriverStore\FileRepository (各社の Linux 用の UMD。dxg.c がこの下のパスを返す)
 * /usr/lib/wsl には ramfs をかぶせるので、イメージには何も書かない (前に gpu-setup.sh で作ったリンクも隠れる)
 */
static void boot_gpu(void)
{
	/* 読み取り専用の rootfs には /usr/lib/wsl を作れない */
	if (!gpu_enabled || root_ro)
		return;
	/* 読むだけで root の 0555 に見せる規則は hostfs_policy_all (分けたときは broker) */
	static char dirs[2][MAX_PATH], drv[MAX_PATH];
	const char *libs[2];
	int nlib, dxcore;
	if (remote()) {
		nlib = wenv.ngpulib;
		memcpy(dirs, wenv.gpulib, sizeof dirs);
		snprintf(drv, sizeof drv, "%s", wenv.gpudrv);
		dxcore = wenv.dxcore;
	} else {
		nlib = gpu_dirs(dirs, drv, &dxcore);
	}
	for (int i = 0; i < nlib; i++)
		libs[i] = dirs[i];
	if (!nlib && !dxcore)
		return;
	mkdir_p("/usr/lib/wsl");
	if (L(__lkl__NR_mount, "tmpfs", "/usr/lib/wsl", "tmpfs", 0) < 0) {
		lkr_log("/usr/lib/wsl をマウントできません");
		return;
	}
	L(__lkl__NR_fchmodat, LKL_AT_FDCWD, "/usr/lib/wsl", 0755, 0);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/usr/lib/wsl/lib", 0755, 0);
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/usr/lib/wsl/drivers", 0755, 0);
	/* yadokari の libdxcore.so: tmpfs の /usr/lib/wsl/.ydk に書き出し、/usr/lib/wsl/lib の一番上の層にする (WSL の
	 * libdxcore.so と同じ名前なので、上の層が勝つ) */
	static const char own_dir[] = "/usr/lib/wsl/.ydk";
	if (dxcore) {
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, own_dir, 0755, 0);
		long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/usr/lib/wsl/.ydk/libdxcore.so", LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC,
				 0755);
		const unsigned char *p = lxbin_libdxcore;
		while (fd >= 0 && p < lxbin_libdxcore_end) {
			long long w = L(__lkl__NR_write, fd, p, lxbin_libdxcore_end - p, 0);
			if (w <= 0)
				break;
			p += w;
		}
		if (fd >= 0)
			L(__lkl__NR_close, fd, 0, 0, 0);
		if (fd < 0 || p != lxbin_libdxcore_end) {
			lkr_log("%s/libdxcore.so を書けません", own_dir);
			dxcore = 0;
			if (!nlib)
				return;
		}
	}
	/* 下の層 (上から): yadokari の libdxcore、WSL のパッケージ、GPU のドライバが置くもの */
	const char *layers[3];
	int nl = 0, overlay = dxcore + nlib > 1; /* overlay の lowerdir に書く形 (lkl_path_of の最後の引数) */
	static char lp[2][MAX_PATH + 64];
	if (dxcore)
		layers[nl++] = own_dir;
	for (int i = 0; i < nlib; i++) {
		if (lkl_path_of(libs[i], lp[i], sizeof lp[i], overlay) < 0)
			return;
		layers[nl++] = lp[i];
	}
	long long r;
	if (nl == 1) {
		/* overlayfs は upperdir なしだと下の層が 2 つ要る */
		r = bind_ro(layers[0], "/usr/lib/wsl/lib");
	} else {
		/* mount の data は 1 ページの領域に置く (boot_hostfs と同じ) */
		static char data[4096];
		int k = snprintf(data, sizeof data, "lowerdir=%s", layers[0]);
		for (int i = 1; i < nl && k > 0 && k < (int)sizeof data; i++)
			k += snprintf(data + k, sizeof data - k, ":%s", layers[i]);
		long long mp[6] = {(long long)"overlay", (long long)"/usr/lib/wsl/lib", (long long)"overlay", 1 /* MS_RDONLY */,
				   (long long)data, 0};
		r = lkl_syscall(__lkl__NR_mount, mp);
	}
	if (r < 0) {
		lkr_log("/usr/lib/wsl/lib をマウントできません (%lld)", r);
		return;
	}
	gpu_mounted = 1;
	int drv_ok = 0;
	char p0[MAX_PATH + 64];
	if (drv[0] && lkl_path_of(drv, p0, sizeof p0, 0) == 0) {
		if ((r = bind_ro(p0, "/usr/lib/wsl/drivers")) < 0)
			lkr_log("/usr/lib/wsl/drivers をマウントできません (%lld)", r);
		else
			drv_ok = 1;
	}
	/* d3d12 の OpenGL を既定にするか (session.c が GALLIUM_DRIVER=d3d12 を付ける)。Linux の UMD のある GPU、
	 * DriverStore (dxg.c が UMD の有無をここで見る)、WSL の libd3d12.so がみな揃うときだけ */
	char gname[256] = "";
	int ngl = remote() ? wenv.gpugl : gpu_gl_probe(gname, sizeof gname);
	if (remote())
		snprintf(gname, sizeof gname, "%s", wenv.gpuname);
	if (ngl > 0 && drv_ok && L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/usr/lib/wsl/lib/libd3d12.so", 0, 0) == 0) {
		gpu_gl = 1;
		snprintf(gpu_gl_name, sizeof gpu_gl_name, "%s", gname);
		lkr_log("OpenGL は d3d12 を既定にします (使える GPU %d 個%s%s)", ngl, gname[0] ? "、" : "", gname);
	} else
		lkr_log("OpenGL は llvmpipe のままです (使える GPU %d 個、DriverStore %s)", ngl, drv_ok ? "あり" : "なし");
	/* WSL2 と同じく ld.so に登録する (glibc のディストリだけ。キャッシュは boot_gpu_needs_ldconfig) */
	static const char conf[] = "/usr/lib/wsl/lib\n";
	char cur[64];
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/etc/ld.so.conf.d", 0, 0) == 0 &&
	    (read_file("/etc/ld.so.conf.d/ld.wsl.conf", cur, sizeof cur) < 0 || strcmp(cur, conf)))
		write_file("/etc/ld.so.conf.d/ld.wsl.conf", conf);
	/* ログインシェルの PATH の最後にも足す (nvidia-smi のため)。ydk はコマンドの PATH に足すが、Debian の /etc/profile は
	 * PATH を固定の値で作り直すので、シェルに入ると消えていた。/etc/profile は最後に /etc/profile.d を読む */
	static const char prof[] =
		"# yadokari: Windows の GPU の部品 (nvidia-smi など) を PATH の最後に足す (ydkd が書く)\n"
		"case \":$PATH:\" in\n"
		"*:/usr/lib/wsl/lib:*) ;;\n"
		"*) [ -d /usr/lib/wsl/lib ] && PATH=\"$PATH:/usr/lib/wsl/lib\" ;;\n"
		"esac\n";
	static char pcur[sizeof prof + 16];
	if (L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/etc/profile.d", 0, 0) == 0 &&
	    (read_file("/etc/profile.d/ydk-wsl-lib.sh", pcur, sizeof pcur) < 0 || strcmp(pcur, prof)))
		write_file("/etc/profile.d/ydk-wsl-lib.sh", prof);
}

const char *boot_gpu_gl(void)
{
	return gpu_gl ? gpu_gl_name : NULL;
}

/*
 * native_gpu のディストリに yadokari の Mesa (Windows の d3d12.dll を直接呼ぶもの。system.img の /opt/ydk-mesa-native。
 * tools/build/mesa-ydk-native.sh、internal/ideas/mesa-native.md) を差し込む。環境変数でなく、ディストリの部品が自分で
 * 探す置き場に、どのパッケージも持たない名前で置く (ケーパビリティ付きのプログラムや、環境変数を受け継がない起動でも効く):
 * - EGL: /etc/glvnd/egl_vendor.d/10_ydk_native.json。glvnd は /etc を /usr/share より先に、名前の順に読む (ディストリの
 *   Mesa の 50_mesa.json より先に試す)
 * - GBM: ディストリの libgbm の隣の gbm/vgem_gbm.so (ドライバの名前の vgem で、dri_gbm.so より先に探す) から、yadokari の
 *   Mesa のバックエンドへのリンク
 * native_gpu でないとき、system.img が無いとき、その Mesa が無いときは、前に置いたもの (yadokari の Mesa を指すもの) を
 * 外す。置いたままにすると、native の使えない ydkproc で softpipe が既定になる
 */
static int native_gpu_on; /* boot_set_native_gpu */

void boot_set_native_gpu(int on)
{
	native_gpu_on = on;
}

#define MESA_NATIVE YDKG_DIR "/distro/opt/ydk-mesa-native"
#define MESA_NATIVE_LIB MESA_NATIVE "/lib/x86_64-linux-gnu"
static const char egl_native_json[] = "/etc/glvnd/egl_vendor.d/10_ydk_native.json";
static const char *const gbm_libdirs[] = {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib"};

/* path が yadokari の Mesa を指すリンクか */
static int points_to_mesa_native(const char *path)
{
	char cur[256];
	long long cl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, path, cur, sizeof cur - 1);
	return cl > 0 && cl < (long long)sizeof cur && !strncmp(cur, MESA_NATIVE "/", strlen(MESA_NATIVE) + 1);
}

/* gbm_libdirs[i] の gbm/vgem_gbm.so のパス。フォルダそのものがリンク (Arch の /usr/lib64 → lib) なら -1 (リンク先の側で
 * 扱う。2 度見ると、置いたものを外す) */
static int gbm_link_path(size_t i, char *link, size_t n)
{
	char tmp[64];
	if (L(__lkl__NR_readlinkat, LKL_AT_FDCWD, gbm_libdirs[i], tmp, sizeof tmp - 1) > 0)
		return -1;
	snprintf(link, n, "%s/gbm/vgem_gbm.so", gbm_libdirs[i]);
	return 0;
}

static void boot_mesa_native(void)
{
	if (root_ro)
		return;
	static const char json[] = "{\n"
				   "    \"file_format_version\" : \"1.0.0\",\n"
				   "    \"ICD\" : {\n"
				   "        \"library_path\" : \"" MESA_NATIVE_LIB "/libEGL_ydk.so.0\"\n"
				   "    }\n"
				   "}\n";
	char cur[sizeof json + 64], link[128];
	long long n = read_file(egl_native_json, cur, sizeof cur);
	int json_ours = n > 0 && strstr(cur, MESA_NATIVE "/");
	/* GBM を置くフォルダ: libgbm.so.1 のあるもの (Debian 系は /usr/lib/x86_64-linux-gnu、Fedora は /usr/lib64、Arch は
	 * /usr/lib)。そこにほかの vgem_gbm.so があれば置かない */
	int gbm_at = -1, gbm_free = 0;
	for (size_t i = 0; i < sizeof gbm_libdirs / sizeof gbm_libdirs[0] && gbm_at < 0; i++) {
		char lib[96];
		snprintf(lib, sizeof lib, "%s/libgbm.so.1", gbm_libdirs[i]);
		if (gbm_link_path(i, link, sizeof link) == 0 && L(__lkl__NR_faccessat, LKL_AT_FDCWD, lib, 0, 0) == 0) {
			gbm_at = (int)i;
			char t[8];
			gbm_free = points_to_mesa_native(link) ||
				   L(__lkl__NR_readlinkat, LKL_AT_FDCWD, link, t, sizeof t) == -2 /* ENOENT */;
		}
	}
	/* EGL と GBM はそろえて置く (片方だけだと、yadokari の EGL にディストリの GBM のデバイスが渡り、またはその逆になり、
	 * 中の構造体を読み違える)。EGL はディストリが glvnd を使うときだけ (Mesa の 50_mesa.json の置き場がある) */
	int on = native_gpu_on && gpu_enabled && system_mounted &&
		 L(__lkl__NR_faccessat, LKL_AT_FDCWD, MESA_NATIVE_LIB "/libEGL_ydk.so.0", 0, 0) == 0 &&
		 L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/usr/share/glvnd/egl_vendor.d", 0, 0) == 0 && (n < 0 || json_ours) &&
		 gbm_at >= 0 && gbm_free;
	if (on) {
		if (n < 0 || strcmp(cur, json)) {
			mkdir_p("/etc/glvnd/egl_vendor.d");
			write_file(egl_native_json, json);
		}
		gbm_link_path((size_t)gbm_at, link, sizeof link);
		if (!points_to_mesa_native(link)) {
			char dir[96];
			snprintf(dir, sizeof dir, "%s/gbm", gbm_libdirs[gbm_at]);
			mkdir_p(dir);
			L(__lkl__NR_symlinkat, MESA_NATIVE_LIB "/gbm/dri_gbm.so", LKL_AT_FDCWD, link, 0);
		}
	} else if (json_ours) {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, egl_native_json, 0, 0);
	}
	/* 置いたもののほかの、前に置いた自分のリンクを外す */
	for (size_t i = 0; i < sizeof gbm_libdirs / sizeof gbm_libdirs[0]; i++)
		if ((!on || (int)i != gbm_at) && gbm_link_path(i, link, sizeof link) == 0 && points_to_mesa_native(link))
			L(__lkl__NR_unlinkat, LKL_AT_FDCWD, link, 0, 0);
	if (on)
		lkr_log("native_gpu: EGL と GBM に yadokari の Mesa (%s) を差し込みました", MESA_NATIVE);
	else if (native_gpu_on && gpu_enabled)
		lkr_log("native_gpu: yadokari の Mesa は差し込みません (system.img にその Mesa、ディストリに glvnd と libgbm が要ります)");
}

int boot_gpu_needs_ldconfig(void)
{
	if (!gpu_mounted || L(__lkl__NR_faccessat, LKL_AT_FDCWD, "/sbin/ldconfig", 1 /* X_OK */, 0) < 0)
		return 0;
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, "/etc/ld.so.cache", LKL_O_RDONLY, 0);
	if (fd < 0)
		return 1;
	/* キャッシュはライブラリの絶対パスを持つ。/usr/lib/wsl/lib/ の下のものが無ければ作り直す */
	static const char key[] = "/usr/lib/wsl/lib/";
	char buf[65536 + sizeof key];
	size_t keep = 0;
	int found = 0;
	for (;;) {
		long long n = L(__lkl__NR_read, fd, buf + keep, sizeof buf - keep, 0);
		if (n <= 0)
			break;
		size_t len = keep + (size_t)n;
		for (size_t i = 0; i + sizeof key - 1 <= len && !found; i++)
			found = !memcmp(buf + i, key, sizeof key - 1);
		if (found)
			break;
		keep = len < sizeof key - 1 ? len : sizeof key - 1;
		memmove(buf, buf + len - keep, keep);
	}
	L(__lkl__NR_close, fd, 0, 0, 0);
	return !found;
}

/*
 * Windows のドライブ (固定とリムーバブル) を /mnt/c などに hostfs でマウントする (WSL と同じ配置)。
 * hostfs.c の MNT_BASE と合わせる
 */
static void boot_hostfs(void)
{
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/mnt", 0755, 0);
	/* 固定とリムーバブルの、媒体の入ったドライブ (分けたときは broker が調べたもの) */
	unsigned drives = remote() ? wenv.drives : host_drives();
	for (int i = 0; i < 26; i++) {
		if (!(drives & (1u << i)))
			continue;
		/* hostfs のマウントの data はホストのディレクトリ。カーネルは data を長さに依らず1ページ分
		 * コピーする (LKL では読めないところで止まらない) ので、1ページの領域に置く */
		static char data[4096];
		char mnt[8];
		snprintf(data, sizeof data, "%c:/", 'A' + i);
		snprintf(mnt, sizeof mnt, "/mnt/%c", 'a' + i);
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, mnt, 0755, 0);
		long long p[6] = {(long long)data, (long long)mnt, (long long)"hostfs", 0, (long long)data, 0};
		long long r = lkl_syscall(__lkl__NR_mount, p);
		if (r < 0)
			lkr_log("%s を %s にマウントできません (%lld)", data, mnt, r);
	}
}

/* --- 名前の解決 ------------------------------------------------------------- */
#define GEN_MARK "# ydkd が Windows の設定から作った (消すと作らなくなる)\n"
/* 2026-11-10 に lklsrv から ydkd に名前を変える前に作ったもの。これも作り直してよい */
#define GEN_MARK_OLD "# lklsrv が Windows の設定から作った (消すと作らなくなる)\n"

/* LKL のファイルを読む。読んだ長さか負のエラー */
static long long read_file(const char *path, char *buf, size_t size)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY, 0);
	if (fd < 0)
		return fd;
	long long n = L(__lkl__NR_read, fd, buf, size - 1, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	if (n >= 0)
		buf[n] = 0;
	return n;
}

static void write_file(const char *path, const char *s)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	if (fd < 0)
		return;
	L(__lkl__NR_write, fd, s, strlen(s), 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
}

/*
 * /etc/hosts にホスト名が無ければ "127.0.1.1 ホスト名" を足す (Debian のインストーラーと同じ)。無いと sudo が
 * 「unable to resolve host」を出す
 */
static void boot_hosts_entry(void)
{
	char uts[390], buf[8192];
	if (L(__lkl__NR_uname, uts, 0, 0, 0) < 0)
		return;
	const char *host = uts + 65; /* nodename */
	size_t hl = strlen(host);
	if (!hl || hl > 64)
		return;
	long long n = read_file("/etc/hosts", buf, sizeof buf);
	if (n < 0)
		n = 0, buf[0] = 0;
	/* 行の中に空白で区切られた語として現れるか (# の後ろは見ない) */
	for (char *line = buf; *line;) {
		char *end = line + strcspn(line, "\n");
		char *hash = memchr(line, '#', end - line), *stop = hash ? hash : end;
		for (char *p = line; p + hl <= stop; p++)
			if (!memcmp(p, host, hl) && (p == line || p[-1] == ' ' || p[-1] == '\t') &&
			    (p + hl == stop || p[hl] == ' ' || p[hl] == '\t' || p[hl] == '\r'))
				return;
		line = *end ? end + 1 : end;
	}
	if ((size_t)n + hl + 64 >= sizeof buf)
		return;
	size_t len = (size_t)n;
	if (len && buf[len - 1] != '\n')
		buf[len++] = '\n';
	snprintf(buf + len, sizeof buf - len, "127.0.1.1\t%s\n", host);
	write_file("/etc/hosts", buf);
}

static void boot_timezone(void);

/*
 * /etc/resolv.conf: 無いか、前に ydkd が作ったものなら、Windows の DNS サーバーで作り直す (WSL と同じ)。
 * ホスト名は /etc/hostname
 */
void boot_net_files(void)
{
	char buf[4096];
	L(__lkl__NR_mkdirat, LKL_AT_FDCWD, "/etc", 0755, 0); /* 空の ramfs が / のとき (ydkd --ram-root) */
	long long n = read_file("/etc/resolv.conf", buf, sizeof buf);
	/* Ubuntu の /etc/resolv.conf は ../run/systemd/resolve/stub-resolv.conf へのシンボリックリンク。LKL では
	 * systemd-resolved が動かず /run は起動のたびに空なので、リンク先が無い。そのときはリンク先のディレクトリを
	 * 作ってそこに書く (リンクは残す) */
	char wpath[300] = "/etc/resolv.conf", target[256];
	long long tl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, "/etc/resolv.conf", target, sizeof target - 1);
	if (n < 0 && tl > 0) {
		target[tl] = 0;
		snprintf(wpath, sizeof wpath, "%s%s", target[0] == '/' ? "" : "/etc/", target);
		for (char *p = wpath + 1; *p; p++)
			if (*p == '/') {
				*p = 0;
				L(__lkl__NR_mkdirat, LKL_AT_FDCWD, wpath, 0755, 0);
				*p = '/';
			}
	}
	if (n < 0 || !strncmp(buf, GEN_MARK, strlen(GEN_MARK)) || !strncmp(buf, GEN_MARK_OLD, strlen(GEN_MARK_OLD))) {
		char out[4096];
		size_t len = (size_t)snprintf(out, sizeof out, "%s", GEN_MARK);
		/* Windows の DNS サーバー (分けたときは broker が調べたもの) */
		char dns[3][64];
		int found = remote() ? wenv.ndns : dns_servers(dns);
		for (int i = 0; i < found; i++)
			len += (size_t)snprintf(out + len, sizeof out - len, "nameserver %s\n", remote() ? wenv.dns[i] : dns[i]);
		if (found)
			write_file(wpath, out);
	}
	n = read_file("/etc/hostname", buf, sizeof buf);
	if (n > 0) {
		buf[strcspn(buf, "\r\n")] = 0;
		if (*buf)
			L(__lkl__NR_sethostname, buf, strlen(buf), 0, 0);
	}
	boot_hosts_entry();
	boot_timezone();
}

/* --- タイムゾーン -------------------------------------------------------------- */
#define TZ_DIR "/var/lib/ydk"
#define TZ_LAST TZ_DIR "/localtime-link" /* ydkd が前に /etc/localtime に書いたリンク先 */
#define TZ_FILE TZ_DIR "/localtime"      /* tzdata の無いときに作る TZif */
#define ZONEINFO "/usr/share/zoneinfo/"

/* /usr/share/zoneinfo/<name> が TZif か (tzdata が入っていて、その名前があるか) */
static int zoneinfo_has(const char *name)
{
	char path[256], head[8];
	if (!name || !wintz_name_ok(name))
		return 0;
	snprintf(path, sizeof path, ZONEINFO "%s", name);
	return read_file(path, head, sizeof head) >= 4 && !memcmp(head, "TZif", 4);
}

/* /etc/localtime が、ydkd が書き換えてよいものか: 無い、リンク先が無い (tzdata の無い ubuntu-base の Etc/UTC など)、
 * 前に ydkd が書いたリンクのまま、Etc/UTC か UTC (tzdata の既定。選んだものと区別できない) のどれか。ふつうの
 * ファイル (ゾーンのファイルを写したもの) と、ユーザーがほかのゾーンにしたリンクは、ユーザーが決めたものとして残す。
 * cur には今のリンク先 (無ければ "") を入れる */
static int localtime_ours(char *cur, size_t n)
{
	long long cl = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, "/etc/localtime", cur, n - 1);
	cur[cl > 0 ? cl : 0] = 0;
	if (cl == -2 /* ENOENT */)
		return 1;
	if (cl < 0)
		return 0; /* -EINVAL: リンクでない */
	char last[256], head[8];
	if (read_file(TZ_LAST, last, sizeof last) > 0) {
		last[strcspn(last, "\n")] = 0;
		if (!strcmp(last, cur))
			return 1;
	}
	if (read_file("/etc/localtime", head, sizeof head) < 0)
		return 1;
	static const char *const utc[] = {"Etc/UTC", "UTC", "Etc/Universal", "Universal", "Etc/Zulu", "Zulu"};
	const char *z = strstr(cur, "zoneinfo/");
	for (size_t i = 0; z && i < sizeof utc / sizeof utc[0]; i++)
		if (!strcmp(z + 9, utc[i]))
			return 1;
	return 0;
}

/*
 * /etc/localtime を Windows のタイムゾーンにする (WSL の [time] useWindowsTimezone と同じく起動のたびに)。tzdata が
 * あれば /usr/share/zoneinfo/<IANA の名前> へのリンク (名前をリンク先から読むプログラムがあるので 1 段のリンク)、
 * 無ければ Windows の規則から作った TZif (/var/lib/ydk/localtime) へのリンクにする。ユーザーが自分で決めたもの
 * (localtime_ours) と、読み取り専用の / では何もしない。/etc/timezone (Debian) は、あれば名前をそろえる
 */
static void boot_timezone(void)
{
	char iana[128] = "", posix[160] = "";
	if (root_ro)
		return;
	if (remote()) {
		snprintf(iana, sizeof iana, "%s", wenv.tz);
		snprintf(posix, sizeof posix, "%s", wenv.tzposix);
	} else if (wintz_query(iana, sizeof iana, posix, sizeof posix) < 0)
		posix[0] = 0;
	if (!posix[0])
		return;
	char cur[256];
	if (!localtime_ours(cur, sizeof cur))
		return;
	const char *name = NULL;
	if (zoneinfo_has(iana))
		name = iana;
	else if (wintz_new_name(iana) && zoneinfo_has(wintz_new_name(iana)))
		name = wintz_new_name(iana);
	char target[256];
	mkdir_p(TZ_DIR);
	if (name)
		snprintf(target, sizeof target, ZONEINFO "%s", name);
	else {
		unsigned char f[512];
		int n = wintz_tzif(posix, f, sizeof f);
		if (n < 0)
			return;
		long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, TZ_FILE, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
		if (fd < 0)
			return;
		long long w = L(__lkl__NR_write, fd, f, n, 0);
		L(__lkl__NR_close, fd, 0, 0, 0);
		if (w != n)
			return;
		snprintf(target, sizeof target, "%s", TZ_FILE);
	}
	if (strcmp(cur, target)) {
		/* 別名に作ってから置き換える (途中で止まっても /etc/localtime が無くならない) */
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, "/etc/.localtime.ydk", 0, 0);
		long long r = L(__lkl__NR_symlinkat, target, LKL_AT_FDCWD, "/etc/.localtime.ydk", 0);
		if (r >= 0)
			r = L(__lkl__NR_renameat2, LKL_AT_FDCWD, "/etc/.localtime.ydk", LKL_AT_FDCWD, "/etc/localtime");
		if (r < 0) {
			L(__lkl__NR_unlinkat, LKL_AT_FDCWD, "/etc/.localtime.ydk", 0, 0);
			lkr_log("/etc/localtime を %s にできません (%lld)", target, r);
			return;
		}
	}
	char line[300];
	snprintf(line, sizeof line, "%s\n", target);
	write_file(TZ_LAST, line);
	char old[256];
	if (name && read_file("/etc/timezone", old, sizeof old) >= 0) {
		snprintf(line, sizeof line, "%s\n", name);
		if (strcmp(old, line))
			write_file("/etc/timezone", line);
	}
}

/* --- 標準入出力の中継 ------------------------------------------------------- */
#define FD_STDIN_W 201  /* Linux の標準入力パイプの書き込み側 (ホストが書く) */
#define FD_STDOUT_R 202 /* Linux の標準出力パイプの読み出し側 (ホストが読む) */

static HANDLE out_pump, in_pump;

void boot_host0_drain(void)
{
	static unsigned long long all = ~0ull; /* sigset (64 ビット) */
	struct lkl_timespec zero = {0, 0};
	char info[128];
	int n = 0;
	while (n < 64 && L(__lkl__NR_rt_sigtimedwait, &all, info, &zero, sizeof all) > 0)
		n++;
	if (!n)
		Sleep(1); /* ほかのスレッドが先に取り除いた、または取り除けないもの (SIGKILL など) */
}

static DWORD WINAPI stdout_pump(void *arg)
{
	(void)arg;
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
	char buf[4096];
	for (;;) {
		long long n = L(__lkl__NR_read, FD_STDOUT_R, buf, sizeof buf, 0);
		if (boot_interrupted(n)) {
			/* 中断されただけ (Go の syscall の TestExecPtrace のあとに出力が全部消えていた) */
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		DWORD w;
		WriteFile(h, buf, (DWORD)n, &w, NULL);
	}
	boot_thread_done();
	return 0;
}

static DWORD WINAPI stdin_pump(void *arg)
{
	(void)arg;
	HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
	char buf[4096];
	for (;;) {
		DWORD n;
		if (!ReadFile(h, buf, sizeof buf, &n, NULL) || n == 0)
			break;
		/* Windows のコンソールは改行を CRLF で返すので LF にそろえる */
		DWORD j = 0;
		for (DWORD i = 0; i < n; i++)
			if (buf[i] != '\r')
				buf[j++] = buf[i];
		long long w;
		while (boot_interrupted(w = L(__lkl__NR_write, FD_STDIN_W, buf, j, 0)))
			boot_host0_drain();
		if (w < 0)
			break;
	}
	L(__lkl__NR_close, FD_STDIN_W, 0, 0, 0);
	boot_thread_done();
	return 0;
}

/* --- 端末 (pty) ---------------------------------------------------------- */
#define FD_PTY_MASTER 204
#define LX_TIOCSWINSZ 0x5414
#define LX_TIOCGPTN 0x80045430
#define LX_TIOCSPTLCK 0x40045431

static int tty_mode;
static HANDLE con_in, con_out;
static DWORD saved_in_mode, saved_out_mode;
static UINT saved_cp, saved_out_cp;

int console_is_tty(void)
{
	DWORD m;
	return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &m) &&
	       GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &m);
}

/* コンソールの表示範囲の大きさを pty に入れる (変わると LKL が前面のプロセスグループに SIGWINCH) */
static void tty_resize(void)
{
	CONSOLE_SCREEN_BUFFER_INFO bi;
	if (!GetConsoleScreenBufferInfo(con_out, &bi))
		return;
	struct {
		unsigned short row, col, xpixel, ypixel;
	} ws = {(unsigned short)(bi.srWindow.Bottom - bi.srWindow.Top + 1),
		(unsigned short)(bi.srWindow.Right - bi.srWindow.Left + 1), 0, 0};
	L(__lkl__NR_ioctl, FD_PTY_MASTER, LX_TIOCSWINSZ, &ws, 0);
}

static DWORD WINAPI tty_out_pump(void *arg)
{
	(void)arg;
	char buf[4096];
	for (;;) {
		/* 従側を開いているものが無くなると EIO */
		long long n = L(__lkl__NR_read, FD_PTY_MASTER, buf, sizeof buf, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		DWORD w;
		WriteFile(con_out, buf, (DWORD)n, &w, NULL);
	}
	boot_thread_done();
	return 0;
}

/* キー入力を UTF-8 にして pty の主側に書く。VT 入力モードなので、矢印キーなどはエスケープシーケンスの
 * 文字として届く。Ctrl-C も文字 (0x03) で届く (ENABLE_PROCESSED_INPUT を外してある) */
static DWORD WINAPI tty_in_pump(void *arg)
{
	(void)arg;
	INPUT_RECORD rec[64];
	char buf[64 * 4 * 4];
	WCHAR hi = 0; /* サロゲートの前半 */
	for (;;) {
		DWORD n;
		if (!ReadConsoleInputW(con_in, rec, 64, &n))
			break;
		int len = 0, resized = 0;
		for (DWORD i = 0; i < n; i++) {
			if (rec[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
				resized = 1;
				continue;
			}
			if (rec[i].EventType != KEY_EVENT || !rec[i].Event.KeyEvent.bKeyDown)
				continue;
			WCHAR c = rec[i].Event.KeyEvent.uChar.UnicodeChar;
			if (!c)
				continue;
			unsigned cp = c;
			if (c >= 0xd800 && c < 0xdc00) {
				hi = c;
				continue;
			}
			if (c >= 0xdc00 && c < 0xe000) {
				if (!hi)
					continue;
				cp = 0x10000 + ((hi - 0xd800) << 10) + (c - 0xdc00);
				hi = 0;
			}
			for (WORD r = rec[i].Event.KeyEvent.wRepeatCount ? rec[i].Event.KeyEvent.wRepeatCount : 1;
			     r > 0 && len < (int)sizeof buf - 4; r--) {
				if (cp < 0x80) {
					buf[len++] = (char)cp;
				} else if (cp < 0x800) {
					buf[len++] = (char)(0xc0 | cp >> 6);
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				} else if (cp < 0x10000) {
					buf[len++] = (char)(0xe0 | cp >> 12);
					buf[len++] = (char)(0x80 | (cp >> 6 & 0x3f));
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				} else {
					buf[len++] = (char)(0xf0 | cp >> 18);
					buf[len++] = (char)(0x80 | (cp >> 12 & 0x3f));
					buf[len++] = (char)(0x80 | (cp >> 6 & 0x3f));
					buf[len++] = (char)(0x80 | (cp & 0x3f));
				}
			}
		}
		if (resized)
			tty_resize();
		if (len && L(__lkl__NR_write, FD_PTY_MASTER, buf, len, 0) < 0)
			break;
	}
	boot_thread_done();
	return 0;
}

static int tty_setup(void)
{
	/* devpts は boot_kernel がマウントしてある */
	long long m =L(__lkl__NR_openat, LKL_AT_FDCWD, "/dev/ptmx", LKL_O_RDWR | LKL_O_NOCTTY, 0);
	if (m < 0) {
		lkr_log("/dev/ptmx を開けません (%lld)", m);
		return -1;
	}
	int unlock = 0;
	unsigned ptn = 0;
	if (L(__lkl__NR_ioctl, m, LX_TIOCSPTLCK, &unlock, 0) < 0 || L(__lkl__NR_ioctl, m, LX_TIOCGPTN, &ptn, 0) < 0) {
		lkr_log("pty を用意できません");
		return -1;
	}
	L(__lkl__NR_dup3, m, FD_PTY_MASTER, LKL_O_CLOEXEC, 0);
	L(__lkl__NR_close, m, 0, 0, 0);
	char name[32];
	snprintf(name, sizeof name, "/dev/pts/%u", ptn);
	long long sl = L(__lkl__NR_openat, LKL_AT_FDCWD, name, LKL_O_RDWR | LKL_O_NOCTTY, 0);
	if (sl < 0) {
		lkr_log("%s を開けません (%lld)", name, sl);
		return -1;
	}
	for (int fd = 0; fd < 3; fd++)
		if (sl != fd)
			L(__lkl__NR_dup3, sl, fd, 0, 0);
	if (sl > 2)
		L(__lkl__NR_close, sl, 0, 0, 0);

	/* Windows のコンソール: 入力は加工せずに VT のシーケンスで、出力は VT として解釈させる (UTF-8) */
	con_in = GetStdHandle(STD_INPUT_HANDLE);
	con_out = GetStdHandle(STD_OUTPUT_HANDLE);
	GetConsoleMode(con_in, &saved_in_mode);
	GetConsoleMode(con_out, &saved_out_mode);
	saved_cp = GetConsoleCP();
	saved_out_cp = GetConsoleOutputCP();
	SetConsoleCP(CP_UTF8);
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleMode(con_in, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT);
	/* ENABLE_WRAP_AT_EOL_OUTPUT: 右端で折り返す (Linux の端末の既定の DECAWM。src/ydk/main.c と同じ) */
	SetConsoleMode(con_out, ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
					DISABLE_NEWLINE_AUTO_RETURN);
	tty_resize();
	tty_mode = 1;
	out_pump = CreateThread(NULL, 0, tty_out_pump, NULL, 0, NULL);
	in_pump = CreateThread(NULL, 0, tty_in_pump, NULL, 0, NULL);
	return 0;
}

int console_setup(int tty)
{
	if (tty)
		return tty_setup();
	int in[2], out[2];
	if (L(__lkl__NR_pipe2, in, 0, 0, 0) < 0 || L(__lkl__NR_pipe2, out, 0, 0, 0) < 0)
		return -1;
	/* いったん高い番号に移してから 0/1/2 に置く */
	L(__lkl__NR_dup3, in[0], 200, 0, 0);
	L(__lkl__NR_dup3, in[1], FD_STDIN_W, LKL_O_CLOEXEC, 0);
	L(__lkl__NR_dup3, out[0], FD_STDOUT_R, LKL_O_CLOEXEC, 0);
	L(__lkl__NR_dup3, out[1], 203, 0, 0);
	L(__lkl__NR_close, in[0], 0, 0, 0);
	L(__lkl__NR_close, in[1], 0, 0, 0);
	L(__lkl__NR_close, out[0], 0, 0, 0);
	L(__lkl__NR_close, out[1], 0, 0, 0);
	L(__lkl__NR_dup3, 200, 0, 0, 0);
	L(__lkl__NR_dup3, 203, 1, 0, 0);
	L(__lkl__NR_dup3, 203, 2, 0, 0);
	L(__lkl__NR_close, 200, 0, 0, 0);
	L(__lkl__NR_close, 203, 0, 0, 0);
	out_pump = CreateThread(NULL, 0, stdout_pump, NULL, 0, NULL);
	in_pump = CreateThread(NULL, 0, stdin_pump, NULL, 0, NULL);
	return 0;
}

void console_finish(void)
{
	L(__lkl__NR_close, 0, 0, 0, 0);
	L(__lkl__NR_close, 1, 0, 0, 0);
	L(__lkl__NR_close, 2, 0, 0, 0);
	if (tty_mode) {
		/* 後ろで動いているプロセスが従側を開いたままだと主側の read は終わらないので、長くは待たない */
		WaitForSingleObject(out_pump, 500);
		SetConsoleMode(con_in, saved_in_mode);
		SetConsoleMode(con_out, saved_out_mode);
		SetConsoleCP(saved_cp);
		SetConsoleOutputCP(saved_out_cp);
		return;
	}
	WaitForSingleObject(out_pump, 5000);
}
