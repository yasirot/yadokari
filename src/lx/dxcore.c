/*
 * libdxcore.so の代わり (WSL のパッケージ無しで CUDA、nvidia-smi、ROCm を動かす。internal/ideas/dxcore.md)。
 *
 * WSL の libdxcore.so (Microsoft の非公開の部品) は、D3DKMT の関数を /dev/dxg の ioctl に包む層。ioctl の構造体は
 * Windows の D3DKMT_* と同じ配置なので (WSL のカーネルの include/uapi/misc/d3dkmthk.h)、ここでも引数の構造体を
 * そのまま ioctl に渡す。yadokari の /dev/dxg (src/runtime/dxg.c) は番号 (下位 8 ビット) で D3DKMT の関数を選び、
 * 構造体を Windows の D3DKMT にそのまま渡す。番号は dxg.c の names[] と同じ。
 *
 * - 使う側: libcuda と libnvidia-ml は dlopen して EnumAdapters2、EnumAdapters3、QueryAdapterInfo の 3 つを引く。
 *   ROCm (librocdxg) は 33 個が必須、2 個が任意。どちらも DXCore の COM は使わない
 * - libdxcore が出す名前はみな出す (欠けた名前で読み込みが止まらないように)。/dev/dxg に番号の無いもの (v1 の関数、
 *   キー付きの mutex、保護されたセッションなど) は STATUS_NOT_SUPPORTED。DXCore の工場は E_NOINTERFACE
 * - 返り値: ioctl が成功なら NTSTATUS (0 か STATUS_PENDING などの正の値)、失敗なら errno なので、dxg.c の nt_errno の
 *   逆で NTSTATUS に戻す
 * - libc を使わない (どのディストリの glibc でも musl でも読める)。システムコールは直接出す
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
typedef long long i64;
typedef int i32;
typedef unsigned int u32;
typedef unsigned long long u64;

#define EXPORT __attribute__((visibility("default")))

/* libc を使わないので、コンパイラーがループや初期化から呼ぶ memcpy と memset を持つ (外には出さない) */
void *memcpy(void *d, const void *s, unsigned long n)
{
	unsigned char *dp = d;
	const unsigned char *sp = s;
	while (n--)
		*dp++ = *sp++;
	return d;
}

void *memset(void *d, int c, unsigned long n)
{
	unsigned char *dp = d;
	while (n--)
		*dp++ = (unsigned char)c;
	return d;
}

#define SYS_ioctl 16
#define SYS_close 3
#define SYS_openat 257
#define AT_FDCWD (-100)
#define O_RDWR 02
#define O_CLOEXEC 02000000

static i64 sys3(i64 n, i64 a, i64 b, i64 c)
{
	i64 r;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
	return r;
}

static i64 sys4(i64 n, i64 a, i64 b, i64 c, i64 d)
{
	i64 r;
	register i64 r10 __asm__("r10") = d;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
	return r;
}

/* /dev/dxg (初めて使うときに開き、プロセスの間ずっと持つ。fork の子も同じ fd を使う。WSL の libdxcore と同じ) */
static int dxg_fd = -1;

static int dxg(void)
{
	int fd = __atomic_load_n(&dxg_fd, __ATOMIC_ACQUIRE);
	if (fd >= 0)
		return fd;
	i64 r = sys4(SYS_openat, AT_FDCWD, (i64) "/dev/dxg", O_RDWR | O_CLOEXEC, 0);
	if (r < 0)
		return (int)r;
	int want = -1;
	if (!__atomic_compare_exchange_n(&dxg_fd, &want, (int)r, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		sys3(SYS_close, r, 0, 0); /* ほかのスレッドが先に開いた */
		return want;
	}
	return (int)r;
}

/* errno → NTSTATUS (src/runtime/dxg.c の nt_errno の逆) */
static i32 errno_nt(i64 e)
{
	switch (-e) {
	case 12: /* ENOMEM */
		return (i32)0xC0000017; /* STATUS_NO_MEMORY */
	case 13: /* EACCES */
		return (i32)0xC0000022; /* STATUS_ACCESS_DENIED */
	case 125: /* ECANCELED */
		return (i32)0xC0000120; /* STATUS_CANCELLED */
	case 2: /* ENOENT */
		return (i32)0xC0000225; /* STATUS_NOT_FOUND */
	case 95: /* EOPNOTSUPP */
		return (i32)0xC00000BB; /* STATUS_NOT_SUPPORTED */
	case 105: /* ENOBUFS */
		return (i32)0xC0000023; /* STATUS_BUFFER_TOO_SMALL */
	case 19: /* ENODEV */
		return (i32)0xC01E0001; /* STATUS_GRAPHICS_DEVICE_REMOVED (yadokari の nt_errno と同じ組) */
	case 91: /* EPROTOTYPE */
		return (i32)0xC0000024; /* STATUS_OBJECT_TYPE_MISMATCH */
	case 14: /* EFAULT */
		return (i32)0xC0000005; /* STATUS_ACCESS_VIOLATION */
	case 9: /* EBADF */
		return (i32)0xC0000008; /* STATUS_INVALID_HANDLE */
	case 25: /* ENOTTY (yadokari の /dev/dxg に無い番号) */
		return (i32)0xC0000002; /* STATUS_NOT_IMPLEMENTED */
	case 22: /* EINVAL */
		return (i32)0xC000000D; /* STATUS_INVALID_PARAMETER */
	default:
		return (i32)0xC0000001; /* STATUS_UNSUCCESSFUL */
	}
}

#ifdef DXCORE_TRACE
/* 調べ用 (-DDXCORE_TRACE で作る): 呼ばれた関数と返した NTSTATUS を標準エラーに書く */
#define SYS_write 1
static void trace(const char *name, i32 st)
{
	char b[128];
	int n = 0;
	static const char pre[] = "dxcore: ";
	for (const char *p = pre; *p && n < 100; p++)
		b[n++] = *p;
	for (const char *p = name; *p && n < 100; p++)
		b[n++] = *p;
	b[n++] = ' ';
	b[n++] = '0';
	b[n++] = 'x';
	for (int i = 7; i >= 0; i--)
		b[n++] = "0123456789abcdef"[((u32)st >> (i * 4)) & 15];
	b[n++] = '\n';
	sys3(SYS_write, 2, (i64)b, n);
}
/* 構造体の頭 96 バイトを 16 進で書く (build/test/ioctlspy.c と同じ形。WSL の libdxcore と比べる) */
static void trace_dump(const char *tag, u32 nr, const void *p)
{
	char b[400];
	int n = 0;
	const char *t = "spy ";
	while (*t)
		b[n++] = *t++;
	while (*tag)
		b[n++] = *tag++;
	b[n++] = ' ';
	b[n++] = "0123456789abcdef"[(nr >> 4) & 15];
	b[n++] = "0123456789abcdef"[nr & 15];
	b[n++] = ':';
	for (int i = 0; i < 96; i++) {
		if (i % 8 == 0)
			b[n++] = ' ';
		unsigned c = ((const unsigned char *)p)[i];
		b[n++] = "0123456789abcdef"[c >> 4];
		b[n++] = "0123456789abcdef"[c & 15];
	}
	b[n++] = '\n';
	sys3(SYS_write, 2, (i64)b, n);
}
#else
#define trace(name, st) ((void)0)
#define trace_dump(tag, nr, p) ((void)0)
#endif

/*
 * QueryAdapterInfo の文字列: Linux の呼び出し側の WCHAR は wchar_t (4 バイト。DirectX-Headers の wsl/winadapter.h) だが、
 * /dev/dxg (Windows の D3DKMT) は UTF-16 (2 バイト) で返す。WSL の libdxcore は詰め替えるので、ここでも詰め替える
 * (ROCm は KMTQAITYPE_ADAPTERREGISTRYINFO を 4160 バイト (= 2080 × 2) で問い合わせ、そのまま渡すと
 * STATUS_INVALID_PARAMETER になって落ちた)。構造体を「そのまま写すバイト」と「WCHAR の配列」の並びで表し、呼び出し側の
 * 大きさが Linux 側の大きさとちょうど同じときだけ詰め替える (違えばそのまま渡す)。種類の番号は Wine の
 * include/ddk/d3dkmthk.h の KMTQUERYADAPTERINFOTYPE と同じ
 */
struct seg {
	unsigned char wide; /* 1: WCHAR の配列 (n 文字)、0: そのまま写す n バイト */
	unsigned short n;
};
static const struct seg q_name[] = {{1, 260}, {0, 0}};                     /* WCHAR [MAX_PATH] */
static const struct seg q_umd[] = {{0, 4}, {1, 260}, {0, 0}};              /* D3DKMT_UMDFILENAMEINFO */
static const struct seg q_reg[] = {{1, 260}, {1, 260}, {1, 260}, {1, 260}, {0, 0}}; /* D3DKMT_ADAPTERREGISTRYINFO */
static const struct seg q_gpuver[] = {{0, 4}, {1, 32}, {1, 32}, {0, 0}};   /* D3DKMT_GPUVERSION */
static const struct seg q_desc[] = {{1, 4096}, {0, 0}};                    /* D3DKMT_DRIVER_DESCRIPTION */
/* D3DKMT_NODEMETADATA: NodeOrdinalAndAdapterIndex、EngineType、FriendlyName[32]、Flags、GpuMmuSupported、IoMmuSupported と詰め物 */
static const struct seg q_node[] = {{0, 8}, {1, 32}, {0, 8}, {0, 0}};

static const struct seg *q_layout(u32 type)
{
	switch (type) {
	case 1:  /* UMDRIVERNAME */
	case 71: /* DISPLAY_UMDRIVERNAME */
		return q_umd;
	case 8:  /* ADAPTERREGISTRYINFO */
	case 54: /* ADAPTERREGISTRYINFO_RENDER */
		return q_reg;
	case 21: /* DLIST_DRIVER_NAME */
	case 26: /* CPDRIVERNAME */
	case 29: /* MIRACASTCOMPANIONDRIVERNAME */
	case 78: /* WSAUMDIMAGENAME */
		return q_name;
	case 25: /* NODEMETADATA */
		return q_node;
	case 64: /* GPUVERSION */
		return q_gpuver;
	case 65: /* DRIVER_DESCRIPTION */
	case 66: /* DRIVER_DESCRIPTION_RENDER */
		return q_desc;
	}
	return 0;
}

static u32 seg_size(const struct seg *s, int wsz)
{
	u32 n = 0;
	for (; s->n; s++)
		n += s->wide ? s->n * (u32)wsz : s->n;
	return n;
}

/* lin (4 バイトの文字) と win (UTF-16) の間で写す。to_win なら lin → win (呼ぶ前。BMP の外は '?')、ほかは win → lin
 * (呼んだ後。サロゲートの対は 1 文字にする) */
static void seg_copy(const struct seg *s, unsigned char *lin, unsigned char *win, int to_win)
{
	for (; s->n; s++) {
		if (!s->wide) {
			for (u32 i = 0; i < s->n; i++) {
				if (to_win)
					win[i] = lin[i];
				else
					lin[i] = win[i];
			}
			lin += s->n, win += s->n;
			continue;
		}
		u32 *l = (u32 *)lin;
		unsigned short *w = (unsigned short *)win;
		if (to_win) {
			for (u32 i = 0; i < s->n; i++)
				w[i] = l[i] > 0xffff ? '?' : (unsigned short)l[i];
		} else {
			u32 j = 0;
			for (u32 i = 0; i < s->n && j < s->n; i++) {
				u32 c = w[i];
				if (c >= 0xd800 && c < 0xdc00 && i + 1 < s->n && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000) {
					c = 0x10000 + ((c - 0xd800) << 10) + (w[i + 1] - 0xdc00);
					i++;
				}
				l[j++] = c;
			}
			while (j < s->n)
				l[j++] = 0;
		}
		lin += s->n * 4, win += s->n * 2;
	}
}

/* _IOWR('G', nr, ...)。大きさは yadokari の /dev/dxg が見ないので 0 */
static i64 ioctl_dxg(int fd, u32 nr, void *args)
{
	return sys3(SYS_ioctl, fd, (i64)((3u << 30) | ('G' << 8) | nr), (i64)args);
}

/*
 * KMTQAITYPE_QUERYREGISTRY (48。D3DDDI_QUERYREGISTRY_INFO): QueryType、QueryFlags、WCHAR ValueName[MAX_PATH]、ValueType、
 * PhysicalAdapterIndex、OutputValueSize、Status、出力 (DWORD、QWORD、文字列、バイト列の union) と、その後ろの出力の領域。
 * 出力は Linux では 1064 バイト目から、Windows では 544 バイト目から (どちらも 8 の倍数)。名前を UTF-16 にして渡し、
 * 出力の文字列は 4 バイトの文字に広げ、OutputValueSize (バイト) もそれに合わせる。DriverStore のパス (QueryType 2、3) は
 * Linux のパスに直す。足りないときは Status を 1 (あふれ) にし、要る大きさを返す (呼び出し側は聞き直す)。WSL の
 * libdxcore が呼び出し側に返す形を、tests/gpu/dxcore-shim.c で見て合わせた。
 * - AMD のドライバ (ROCm): 名前を詰め替えずに渡すと 1 文字目しか届かず、STATUS_NOT_FOUND になった
 * - CUDA と NVML: ドライバの置き場を聞く。UTF-16 の Windows のパスのまま返すと cuInit が 801 (NOT_SUPPORTED)、
 *   NVML の初期化が N/A で失敗した
 */
#define QR_LIN_HDR 1064 /* 出力の union の位置 (Linux の形) */
#define QR_WIN_HDR 544  /* 同じく Windows の形 */
#define QR_LIN_MIN 1072 /* 構造体の大きさ (union の 8 バイトまで) */
#define QR_WIN_MIN 552

/* Windows の DriverStore のパスを、ydkd が見せている Linux のパス (/usr/lib/wsl/drivers。src/boot/boot.c の boot_gpu) に */
static const char qr_store[] = "\\SystemRoot\\System32\\DriverStore\\FileRepository\\";
static const char qr_lx[] = "/usr/lib/wsl/drivers/";

static int qr_prefix(const unsigned short *s, u32 n)
{
	u32 k = sizeof qr_store - 1;
	if (n < k)
		return 0;
	for (u32 i = 0; i < k; i++) {
		u32 a = s[i], b = (unsigned char)qr_store[i];
		if (a >= 'A' && a <= 'Z')
			a += 32;
		if (b >= 'A' && b <= 'Z')
			b += 32;
		if (a != b)
			return 0;
	}
	return 1;
}

/*
 * 出力の文字列 (UTF-16 の ws、nw 文字。NUL を含むことがある) を 4 バイトの文字で ls に書き、要る文字数を返す (cap を
 * 超える分は書かない)。path なら DriverStore のパスを Linux の形にし、'\' を '/' にする (WSL の libdxcore と同じ。
 * CUDA と NVML はこの形のパスでドライバの部品を探す)
 */
static u32 qr_widen(const unsigned short *ws, u32 nw, u32 *ls, u32 cap, int path)
{
	u32 j = 0, i = 0;
	if (path && qr_prefix(ws, nw)) {
		for (const char *p = qr_lx; *p; p++, j++)
			if (j < cap)
				ls[j] = (unsigned char)*p;
		i = sizeof qr_store - 1;
	}
	for (; i < nw; i++, j++) {
		u32 c = ws[i];
		if (path && c == '\\')
			c = '/';
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < nw && ws[i + 1] >= 0xdc00 && ws[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (ws[i + 1] - 0xdc00);
			i++;
		}
		if (j < cap)
			ls[j] = c;
	}
	return j;
}

static i64 query_registry(int fd, void *args, unsigned char *lin, u32 lsz)
{
	unsigned char win[QR_WIN_MIN + 4096];
	/* Windows に渡す大きさ: 出力の union より後ろは文字列の領域として半分にする (WSL の libdxcore と同じ。NVML の 2112
	 * バイトは 1072 バイトになる) */
	u32 wsz = QR_WIN_MIN + (lsz - QR_LIN_MIN) / 2;
	if (wsz > sizeof win)
		wsz = sizeof win;
	u32 *li = (u32 *)lin;
	unsigned short *wn = (unsigned short *)(win + 8);
	memset(win, 0, wsz);
	((u32 *)win)[0] = li[0], ((u32 *)win)[1] = li[1]; /* QueryType、QueryFlags */
	for (int i = 0; i < 260; i++)
		wn[i] = li[2 + i] > 0xffff ? '?' : (unsigned short)li[2 + i];
	memcpy(win + 528, lin + 1048, 16); /* ValueType、PhysicalAdapterIndex、OutputValueSize、Status */
	memcpy(win + QR_WIN_HDR, lin + QR_LIN_HDR, 8);
	void **pdata = (void **)((unsigned char *)args + 8);
	u32 *psize = (u32 *)args + 4;
	*pdata = win;
	*psize = wsz;
	i64 r = ioctl_dxg(fd, 0x09, args);
	*pdata = lin;
	*psize = lsz;
	if (r < 0)
		return r;
	u32 qtype = li[0], vtype = *(u32 *)(win + 528), size = *(u32 *)(win + 536), status = *(u32 *)(win + 540);
	memcpy(lin + 1048, win + 528, 16);
	/* 文字列: DriverStore のパス (QueryType 2) とドライバのファイルのパス (3)、REG_SZ (1)、REG_EXPAND_SZ (2)、
	 * REG_MULTI_SZ (7) */
	int path = qtype == 2 || qtype == 3;
	if (path || vtype == 1 || vtype == 2 || vtype == 7) {
		u32 cap = (lsz - QR_LIN_HDR) / 4, nw = size / 2;
		if (status == 0 /* D3DDDI_QUERYREGISTRY_STATUS_SUCCESS */) {
			u32 have = (wsz - QR_WIN_HDR) / 2;
			u32 n = qr_widen((const unsigned short *)(win + QR_WIN_HDR), nw < have ? nw : have, (u32 *)(lin + QR_LIN_HDR),
					 cap, path);
			*(u32 *)(lin + 1056) = n * 4;
			if (n > cap)
				*(u32 *)(lin + 1060) = 1; /* BUFFER_OVERFLOW (Linux の形では収まらない) */
		} else {
			/* あふれ (1) など: 要る大きさを 4 バイトの文字で返す (パスを直す前の長さなので、少し大きめ) */
			*(u32 *)(lin + 1056) = nw * 4;
		}
	} else {
		u32 n = wsz - QR_WIN_HDR, cap = lsz - QR_LIN_HDR;
		memcpy(lin + QR_LIN_HDR, win + QR_WIN_HDR, n < cap ? n : cap);
	}
	return r;
}

/* QueryAdapterInfo (D3DKMT_QUERYADAPTERINFO: hAdapter、Type、pPrivateDriverData (+8)、PrivateDriverDataSize (+16)) */
static i64 query_adapter_info(int fd, void *args)
{
	u32 *a = (u32 *)args;
	void **pdata = (void **)((unsigned char *)args + 8);
	u32 *psize = &a[4];
	if (a[1] == 48 && *pdata && *psize >= QR_LIN_MIN)
		return query_registry(fd, args, *pdata, *psize);
	const struct seg *s = q_layout(a[1]);
	if (!s || !*pdata || *psize != seg_size(s, 4))
		return ioctl_dxg(fd, 0x09, args);
	unsigned char win[8192 + 64];
	u32 wsz = seg_size(s, 2);
	if (wsz > sizeof win)
		return ioctl_dxg(fd, 0x09, args);
	void *lin = *pdata;
	u32 lsz = *psize;
	seg_copy(s, lin, win, 1);
	*pdata = win;
	*psize = wsz;
	i64 r = ioctl_dxg(fd, 0x09, args);
	*pdata = lin;
	*psize = lsz;
	if (r >= 0)
		seg_copy(s, lin, win, 0);
	return r;
}

static i32 call(const char *name, u32 nr, void *args)
{
	(void)name;
	int fd = dxg();
	if (fd < 0)
		return errno_nt(fd);
	int dump = args && (nr == 0x06 || nr == 0x3f || nr == 0x41 || nr == 0x42);
	if (dump)
		trace_dump("in ", nr, args);
	i64 r = nr == 0x09 && args ? query_adapter_info(fd, args) : ioctl_dxg(fd, nr, args);
	if (dump)
		trace_dump("out", nr, args);
	i32 st = r >= 0 ? (i32)r : errno_nt(r);
#ifdef DXCORE_TRACE
	if (nr == 0x09) { /* QueryAdapterInfo: 種類 (+4) と大きさ (+16) も */
		char t[64] = "D3DKMTQueryAdapterInfo type ";
		int n = 28;
		u32 v = ((u32 *)args)[1], sz = ((u32 *)args)[4];
		n += (v >= 100) ? 3 : (v >= 10) ? 2 : 1;
		for (int i = n - 1; i >= 28; i--, v /= 10)
			t[i] = (char)('0' + v % 10);
		t[n++] = ' ';
		t[n++] = 's';
		t[n++] = 'z';
		int m = n + ((sz >= 1000) ? 4 : (sz >= 100) ? 3 : (sz >= 10) ? 2 : 1);
		for (int i = m - 1; i >= n; i--, sz /= 10)
			t[i] = (char)('0' + sz % 10);
		t[m] = 0;
		trace(t, st);
		return st;
	}
#endif
	trace(name, st);
	return st;
}

/* /dev/dxg に番号のある関数 (名前, 番号) */
#define DXG_FUNCS(X)                                       \
	X(D3DKMTOpenAdapterFromLuid, 0x01)                 \
	X(D3DKMTCreateDevice, 0x02)                        \
	X(D3DKMTCreateContextVirtual, 0x04)                \
	X(D3DKMTDestroyContext, 0x05)                      \
	X(D3DKMTCreateAllocation2, 0x06)                   \
	X(D3DKMTCreatePagingQueue, 0x07)                   \
	X(D3DKMTReserveGpuVirtualAddress, 0x08)            \
	X(D3DKMTQueryAdapterInfo, 0x09)                    \
	X(D3DKMTQueryVideoMemoryInfo, 0x0a)                \
	X(D3DKMTMakeResident, 0x0b)                        \
	X(D3DKMTMapGpuVirtualAddress, 0x0c)                \
	X(D3DKMTEscape, 0x0d)                              \
	X(D3DKMTGetDeviceState, 0x0e)                      \
	X(D3DKMTSubmitCommand, 0x0f)                       \
	X(D3DKMTCreateSynchronizationObject2, 0x10)        \
	X(D3DKMTSignalSynchronizationObject2, 0x11)        \
	X(D3DKMTWaitForSynchronizationObject2, 0x12)       \
	X(D3DKMTDestroyAllocation2, 0x13)                  \
	X(D3DKMTEnumAdapters2, 0x14)                       \
	X(D3DKMTCloseAdapter, 0x15)                        \
	X(D3DKMTChangeVideoMemoryReservation, 0x16)        \
	X(D3DKMTCreateHwQueue, 0x18)                       \
	X(D3DKMTDestroyDevice, 0x19)                       \
	X(D3DKMTDestroyHwQueue, 0x1b)                      \
	X(D3DKMTDestroyPagingQueue, 0x1c)                  \
	X(D3DKMTDestroySynchronizationObject, 0x1d)        \
	X(D3DKMTEvict, 0x1e)                               \
	X(D3DKMTFlushHeapTransitions, 0x1f)                \
	X(D3DKMTFreeGpuVirtualAddress, 0x20)               \
	X(D3DKMTGetContextInProcessSchedulingPriority, 0x21) \
	X(D3DKMTGetContextSchedulingPriority, 0x22)        \
	X(D3DKMTInvalidateCache, 0x24)                     \
	X(D3DKMTLock2, 0x25)                               \
	X(D3DKMTMarkDeviceAsError, 0x26)                   \
	X(D3DKMTOfferAllocations, 0x27)                    \
	X(D3DKMTQueryAllocationResidency, 0x2a)            \
	X(D3DKMTReclaimAllocations2, 0x2c)                 \
	X(D3DKMTSetAllocationPriority, 0x2e)               \
	X(D3DKMTSetContextInProcessSchedulingPriority, 0x2f) \
	X(D3DKMTSetContextSchedulingPriority, 0x30)        \
	X(D3DKMTSignalSynchronizationObjectFromCpu, 0x31)  \
	X(D3DKMTSignalSynchronizationObjectFromGpu, 0x32)  \
	X(D3DKMTSignalSynchronizationObjectFromGpu2, 0x33) \
	X(D3DKMTSubmitCommandToHwQueue, 0x34)              \
	X(D3DKMTSubmitSignalSyncObjectsToHwQueue, 0x35)    \
	X(D3DKMTSubmitWaitForSyncObjectsToHwQueue, 0x36)   \
	X(D3DKMTUnlock2, 0x37)                             \
	X(D3DKMTUpdateAllocationProperty, 0x38)            \
	X(D3DKMTUpdateGpuVirtualAddress, 0x39)             \
	X(D3DKMTWaitForSynchronizationObjectFromCpu, 0x3a) \
	X(D3DKMTWaitForSynchronizationObjectFromGpu, 0x3b) \
	X(D3DKMTGetAllocationPriority, 0x3c)               \
	X(D3DKMTQueryClockCalibration, 0x3d)               \
	X(D3DKMTEnumAdapters3, 0x3e)                       \
	X(D3DKMTOpenSyncObjectFromNtHandle2, 0x40)         \
	X(D3DKMTQueryResourceInfoFromNtHandle, 0x41)       \
	X(D3DKMTOpenResourceFromNtHandle, 0x42)            \
	X(D3DKMTQueryStatistics, 0x43)                     \
	X(D3DKMTEnumProcesses, 0x48)                       \
	X(D3DKMTIsFeatureEnabled, 0x49)

/* WSL の libdxcore が出すが、/dev/dxg に番号の無いもの (STATUS_NOT_SUPPORTED) */
#define UNSUPPORTED_FUNCS(X)                       \
	X(D3DKMTAcquireKeyedMutex2)                \
	X(D3DKMTCloseDxCoreDevice)                 \
	X(D3DKMTCreateContext)                     \
	X(D3DKMTCreateHwContext)                   \
	X(D3DKMTCreateKeyedMutex2)                 \
	X(D3DKMTCreateProtectedSession)            \
	X(D3DKMTCreateSyncFile)                    \
	X(D3DKMTCreateSynchronizationObject)       \
	X(D3DKMTCreateTrackedWorkload)             \
	X(D3DKMTDestroyAllocation)                 \
	X(D3DKMTDestroyHwContext)                  \
	X(D3DKMTDestroyKeyedMutex)                 \
	X(D3DKMTDestroyProtectedSession)           \
	X(D3DKMTDestroyTrackedWorkload)            \
	X(D3DKMTGetAvailableTrackedWorkloadIndex)  \
	X(D3DKMTGetMultisampleMethodList)          \
	X(D3DKMTGetSharedResourceAdapterLuid)      \
	X(D3DKMTGetTrackedWorkloadStatistics)      \
	X(D3DKMTLock)                              \
	X(D3DKMTOpenKeyedMutex2)                   \
	X(D3DKMTOpenNtHandleFromName)              \
	X(D3DKMTOpenProtectedSessionFromNtHandle)  \
	X(D3DKMTOpenResource)                      \
	X(D3DKMTOpenSyncObjectFromSyncFile)        \
	X(D3DKMTOpenSyncObjectNtHandleFromName)    \
	X(D3DKMTOpenSynchronizationObject)         \
	X(D3DKMTPinResources)                      \
	X(D3DKMTPresent)                           \
	X(D3DKMTQueryProtectedSessionInfoFromNtHandle) \
	X(D3DKMTQueryProtectedSessionStatus)       \
	X(D3DKMTQueryResourceInfo)                 \
	X(D3DKMTRender)                            \
	X(D3DKMTResetTrackedWorkloadStatistics)    \
	X(D3DKMTSetDisplayPrivateDriverFormat)     \
	X(D3DKMTSetQueuedLimit)                    \
	X(D3DKMTSetStablePowerState)               \
	X(D3DKMTShareObjectWithHost)               \
	X(D3DKMTSignalSynchronizationObject)       \
	X(D3DKMTSubmitPresentToHwQueue)            \
	X(D3DKMTUnlock)                            \
	X(D3DKMTUnpinResources)                    \
	X(D3DKMTUpdateTrackedWorkload)             \
	X(D3DKMTWaitForSynchronizationObject)      \
	X(D3DKMTWaitSyncFile)

#define DEF_DXG(name, nr)                    \
	EXPORT i32 name(void *args)          \
	{                                    \
		return call(#name, nr, args); \
	}
DXG_FUNCS(DEF_DXG)

#define DEF_UNSUPPORTED(name)                  \
	EXPORT i32 name(void *args)            \
	{                                      \
		(void)args;                    \
		trace(#name, (i32)0xC00000BB); \
		return (i32)0xC00000BB;        \
	}
UNSUPPORTED_FUNCS(DEF_UNSUPPORTED)

/*
 * D3DKMTShareObjects だけは構造体 1 つでなく引数を 5 つ取る (Windows と同じ形: cObjects、hObjects、pObjectAttributes、
 * dwDesiredAccess、phSharedNtHandle)。ioctl の構造体 (WSL の uapi の d3dkmt_shareobjects: object_count、reserved、objects、
 * object_attr、desired_access、reserved1、shared_handle) に組み立てて渡す (WSL の libdxcore が出す ioctl と同じ形を
 * 見て確かめた)。ROCm のメモリプール (hipMallocAsync) が使う。前は 1 つ目の引数を構造体のポインタとして読んで落ちた
 */
EXPORT i32 D3DKMTShareObjects(u32 count, const u32 *objects, void *attr, u32 access, u64 *shared)
{
	struct {
		u32 count, reserved;
		u64 objects, attr;
		u32 access, reserved1;
		u64 shared;
	} a = {count, 0, (u64)objects, (u64)attr, access, 0, (u64)shared};
	return call("D3DKMTShareObjects", 0x3f, &a);
}

/* DXCore の工場 (COM)。CUDA と ROCm は使わない。グラフィックスは Windows の dxcore.dll を直接呼ぶ道にする */
EXPORT i32 DXCoreCreateAdapterFactory(const void *riid, void **ppv)
{
	(void)riid;
	if (ppv)
		*ppv = 0;
	return (i32)0x80004002; /* E_NOINTERFACE */
}

EXPORT i32 DXCoreCreateInternalFactory(const void *riid, void **ppv)
{
	return DXCoreCreateAdapterFactory(riid, ppv);
}
