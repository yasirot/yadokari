/*
 * 自前の vDSO と時計。
 *
 * Linux の vDSO (linux-vdso.so.1) は clock_gettime などを syscall なしで答える共有ライブラリで、カーネルが
 * 補助ベクタの AT_SYSINFO_EHDR でその ELF の番地を渡す。glibc (静的リンクも) と Go のランタイムはそこから
 * __vdso_clock_gettime などを探して呼ぶ。ここでは関数を ydkproc の中に SysV の呼び出し規約で置き、それを
 * 指す小さな ELF のイメージ (ヘッダ、PT_LOAD、PT_DYNAMIC、DT_HASH、記号表) をメモリに組んで渡す。記号の値は
 * 「関数の番地 - イメージの番地」(2^64 の剰余) にする。glibc も Go も、イメージの番地 + 記号の値で関数を求める。
 *
 * 時計: LKL の時計は ydkd の hosttime.c が GetSystemTimePreciseAsFileTime から作るので、CLOCK_REALTIME は
 * 同じ関数で求めれば LKL と一致する。CLOCK_MONOTONIC (と BOOTTIME など) は LKL の REALTIME との差が一定
 * (LKL の中で時刻を変えない限り) なので、起動時に LKL から差を1度だけ読む。CPU 時間は LKL では意味が無い
 * (LKL のタスクは syscall の間しか動かない) ので、Windows のプロセスとスレッドが使った CPU から作る (cpu_ns)。
 * time() と *_COARSE は LKL に聞く (ファイルの時刻を付ける粗い時計。Windows の粗い時刻とは刻みも位置も違う)。
 * 毎回聞くと 1 回ごとに ydkd との往復になり、time() を回し続けるスレッドは時間のほとんどを ydkproc の中 (LKL を
 * 待つ間) で過ごす (監視スレッドは Linux のコードにいるところでしか割り込まないので、シグナルも届くのが遅れる)。
 * そこで聞いた値をスレッドごとに CRS_REUSE_NS の間使い回す。このプロセスで syscall が終わったら (vdso_gen が
 * 変わったら) 捨てる。使い回す値は前に LKL から聞いた値なので「time() <= その後に付くファイルの時刻」は崩れず、
 * syscall の後は聞き直すので「ファイルの時刻を見た後の time() >= その時刻」も保つ
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"

#define LX_EINVAL 22
#define LX_EFAULT 14

#define DIFF_1601_TO_1970_100NS 116444736000000000ull

static i64 mono_off; /* LKL の CLOCK_REALTIME - CLOCK_MONOTONIC (ns) */
static i64 rt_off;   /* LKL の CLOCK_REALTIME - Windows の時刻 (ns)。ふつうは 0 (ydkd が起動時に合わせる) */
static int mono_ok;
struct vdso_gen vdso_gen;
/* これまでに LKL から聞いた粗い時計の一番大きい値 (プロセスの中)。控えはスレッドごとなので、別のスレッドが聞いた
 * 新しい値より古い値を返さないように、控えを返すときはこれと比べて大きい方にする */
static i64 crs_floor[2];

/* LKL の粗い時計は HZ = 100 で 10ms ごとに進む。聞くのは回り続けるスレッドでも 1 秒に 500 回まで */
#define CRS_REUSE_NS 2000000

struct lx_timespec {
	i64 sec, nsec;
};

static inline i64 ft_ns(const FILETIME *ft)
{
	ULARGE_INTEGER u;
	u.LowPart = ft->dwLowDateTime;
	u.HighPart = ft->dwHighDateTime;
	return (i64)(u.QuadPart - DIFF_1601_TO_1970_100NS) * 100;
}

static inline i64 real_ns(void)
{
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	return ft_ns(&ft);
}

static inline i64 real_coarse_ns(void)
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	return ft_ns(&ft);
}

static inline i64 ft_dur(const FILETIME *a, const FILETIME *b)
{
	ULARGE_INTEGER x, y;
	x.LowPart = a->dwLowDateTime;
	x.HighPart = a->dwHighDateTime;
	y.LowPart = b->dwLowDateTime;
	y.HighPart = b->dwHighDateTime;
	return (i64)(x.QuadPart + y.QuadPart) * 100;
}

/* LKL の粗い時計 (clk は 5 か 6) を ns で *ns に入れて 0。控え (struct lthread の crs_*) が使えればそれを返す。
 * 聞けなければ 1 */
static int coarse_ns(int clk, i64 *ns)
{
	struct lthread *t = lkr_cur;
	int i = clk - 5;
	i64 now = real_ns();
	u32 gen = __atomic_load_n(&vdso_gen.v, __ATOMIC_ACQUIRE);
	if (t && t->crs_at[i] && t->crs_gen[i] == gen && now >= t->crs_at[i] && now - t->crs_at[i] < CRS_REUSE_NS) {
		i64 f = __atomic_load_n(&crs_floor[i], __ATOMIC_ACQUIRE);
		*ns = f > t->crs_ns[i] ? f : t->crs_ns[i];
		return 0;
	}
	struct lx_timespec c;
	if (LK2(__lkl__NR_clock_gettime, clk, &c) < 0)
		return 1;
	*ns = c.sec * 1000000000 + c.nsec;
	i64 f = __atomic_load_n(&crs_floor[i], __ATOMIC_RELAXED);
	if (f - *ns > 1000000000) /* LKL の中で時刻を戻した (同時に聞いた差は 1 刻みほど)。下限も戻す */
		__atomic_store_n(&crs_floor[i], f = *ns, __ATOMIC_RELEASE);
	while (f < *ns && !__atomic_compare_exchange_n(&crs_floor[i], &f, *ns, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
		;
	if (f > *ns) /* 同時に聞いた別のスレッドが先に新しい値を返した */
		*ns = f;
	if (t) {
		t->crs_ns[i] = *ns;
		t->crs_at[i] = now; /* 聞く前の時刻と vdso_gen (古い側に倒す) */
		t->crs_gen[i] = gen;
	}
	return 0;
}

void vdso_init(void)
{
	struct lx_timespec r1, m, r2;
	i64 h1 = real_ns();
	if (LK2(__lkl__NR_clock_gettime, 0, &r1) < 0 || LK2(__lkl__NR_clock_gettime, 1, &m) < 0 ||
	    LK2(__lkl__NR_clock_gettime, 0, &r2) < 0)
		return;
	i64 h2 = real_ns();
	i64 rt = ((r1.sec + r2.sec) * 1000000000ll + r1.nsec + r2.nsec) / 2;
	mono_off = rt - (m.sec * 1000000000ll + m.nsec);
	/* LKL の時刻と Windows の時刻のずれ。往復の誤差 (数 us) より小さければ 0 とみなす (プロセスごとに
	 * 測る誤差が REALTIME に乗らないように) */
	rt_off = rt - (h1 + h2) / 2;
	if (rt_off > -100000 && rt_off < 100000)
		rt_off = 0;
	mono_off -= rt_off;
	mono_ok = 1;
}

/*
 * CPU 時間の時計 (ns)。Windows の GetProcessTimes / GetThreadTimes は、クロックの刻み (15.6ms) ごとに、その間に
 * 動いていたスレッドへまとめて足すので、15.6ms 刻みの値になる (Python の time.process_time で測る test_int が、
 * 1/64 秒と 1/128 秒を比べて落ちた)。ydkd が TSC の速さを測っていれば (環境変数 YDK_TSC_MULT。boot/hosttime.c)、
 * 使った CPU のサイクル数 (QueryProcessCycleTime / QueryThreadCycleTime。Windows は TSC で数える) から作る。
 * 0 なら使えない (Windows の時間のまま)
 */
static u64 tsc_mult;
static int tsc_mult_read;

static u64 cyc_mult(void)
{
	if (!__atomic_load_n(&tsc_mult_read, __ATOMIC_ACQUIRE)) {
		char b[24];
		DWORD n = GetEnvironmentVariableA("YDK_TSC_MULT", b, sizeof b);
		u64 m = n && n < sizeof b ? strtoull(b, NULL, 16) : 0;
		__atomic_store_n(&tsc_mult, m, __ATOMIC_RELAXED);
		__atomic_store_n(&tsc_mult_read, 1, __ATOMIC_RELEASE);
	}
	return __atomic_load_n(&tsc_mult, __ATOMIC_RELAXED);
}

/* CPU のサイクル数を ns に。TSC の速さが分からなければ 0 (CPU 時間の時計を使う sys.c の clock_nanosleep と POSIX の
 * タイマー、thread.c の thread_cpu_time も同じ源にそろえる) */
int cpu_cyc_ns(u64 cyc, u64 *ns)
{
	u64 m = cyc_mult();
	if (!m)
		return 0;
	*ns = (u64)((unsigned __int128)cyc * m >> 32);
	return 1;
}

/* clk はプロセス (2) かスレッド (3)。求められなければ 1 */
static int cpu_ns(int clk, i64 *ns)
{
	u64 m = cyc_mult();
	if (!m)
		return 1;
	ULONG64 cyc = 0;
	if (clk == 2) {
		if (!QueryProcessCycleTime(GetCurrentProcess(), &cyc))
			return 1;
	} else {
		if (!QueryThreadCycleTime(GetCurrentThread(), &cyc))
			return 1;
		/* 使い回した Windows のスレッドの前の分を引く */
		u64 base = lkr_cur ? lkr_cur->base_cyc : 0;
		cyc = cyc > base ? cyc - base : 0;
	}
	*ns = (i64)((unsigned __int128)cyc * m >> 32);
	return 0;
}

/* 求められた時計なら 0 を返して *ns に入れる。求められなければ 1 (LKL に聞く) */
static int local_clock(int clk, i64 *ns)
{
	FILETIME c, e, k, u;
	switch (clk) {
	case 0:  /* CLOCK_REALTIME */
	case 8:  /* CLOCK_REALTIME_ALARM */
		*ns = real_ns() + rt_off;
		return 0;
	case 5:  /* CLOCK_REALTIME_COARSE */
	case 6:  /* CLOCK_MONOTONIC_COARSE */
		/* LKL に聞く: ファイルの時刻は LKL の粗い時計 (HZ=100) で付き、Windows の時刻より 5〜15ms 遅れる。Linux と
		 * 同じく「粗い時計で取った時刻 <= その後に付いたファイルの時刻」にする (LTP の utime、statx06) */
		return coarse_ns(clk, ns);
	case 1:  /* CLOCK_MONOTONIC */
	case 4:  /* CLOCK_MONOTONIC_RAW */
	case 7:  /* CLOCK_BOOTTIME */
	case 9:  /* CLOCK_BOOTTIME_ALARM */
		if (!mono_ok)
			return 1;
		*ns = real_ns() - mono_off;
		return 0;
	case 2:  /* CLOCK_PROCESS_CPUTIME_ID */
		if (!cpu_ns(clk, ns))
			return 0;
		if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
			return 1;
		*ns = ft_dur(&k, &u);
		return 0;
	case 3: { /* CLOCK_THREAD_CPUTIME_ID (使い回した Windows のスレッドの前の分を引く) */
		if (!cpu_ns(clk, ns))
			return 0;
		u64 tk, tu;
		if (!thread_times(lkr_cur, GetCurrentThread(), &tk, &tu))
			return 1;
		*ns = (i64)((tk + tu) * 100);
		return 0;
	}
	}
	return 1;
}

/* --- syscall の口 (sys.c) ------------------------------------------------------------ */
/* noinline: SysV の関数 (v_*) を葉にしない (葉の SysV の関数は red zone を使うが、Windows の例外の配送はそこを壊す) */
__attribute__((noinline)) i64 vdso_clock_gettime(i64 clk, i64 ts)
{
	i64 ns;
	if (local_clock((int)clk, &ns))
		return LK2(__lkl__NR_clock_gettime, clk, ts);
	if (!ts)
		return -LX_EFAULT;
	struct lx_timespec t = {ns / 1000000000, ns % 1000000000};
	return uc_copy((void *)ts, &t, sizeof t) < 0 ? -LX_EFAULT : 0;
}

/* noinline: SysV の関数 (v_*) を葉にしない (葉の SysV の関数は red zone を使うが、Windows の例外の配送はそこを壊す) */
__attribute__((noinline)) i64 vdso_gettimeofday(i64 tv, i64 tz)
{
	i64 ns = real_ns() + rt_off;
	i64 v[2] = {ns / 1000000000, ns % 1000000000 / 1000};
	if (tv && uc_copy((void *)tv, v, sizeof v) < 0)
		return -LX_EFAULT;
	if (tz && uc_copy((void *)tz, &(i64){0}, 8) < 0) /* LKL の sys_tz は 0 */
		return -LX_EFAULT;
	return 0;
}

/* noinline: SysV の関数 (v_*) を葉にしない (葉の SysV の関数は red zone を使うが、Windows の例外の配送はそこを壊す) */
__attribute__((noinline)) i64 vdso_time(i64 t)
{
	/* Linux の time() は粗い時計の秒 (ファイルの時刻と同じ時計)。LKL の CLOCK_REALTIME_COARSE を聞く */
	i64 ns;
	i64 s = coarse_ns(5 /* CLOCK_REALTIME_COARSE */, &ns) ? (real_ns() + rt_off) / 1000000000 : ns / 1000000000;
	if (t && uc_copy((void *)t, &s, 8) < 0)
		return -LX_EFAULT;
	return s;
}

/* noinline: SysV の関数 (v_*) を葉にしない (葉の SysV の関数は red zone を使うが、Windows の例外の配送はそこを壊す) */
__attribute__((noinline)) i64 vdso_clock_getres(i64 clk, i64 res)
{
	i64 r;
	switch (clk) {
	case 0: case 1: case 4: case 7: case 8: case 9:
		r = 1;
		break;
	case 2: case 3:
		r = cyc_mult() ? 1 : 100; /* cpu_ns */
		break;
	case 5: case 6:
		r = 10000000; /* LKL の HZ = 100 */
		break;
	default:
		return LK2(__lkl__NR_clock_getres, clk, res);
	}
	struct lx_timespec t = {0, r};
	if (res && uc_copy((void *)res, &t, sizeof t) < 0)
		return -LX_EFAULT;
	return 0;
}

/* noinline: SysV の関数 (v_*) を葉にしない (葉の SysV の関数は red zone を使うが、Windows の例外の配送はそこを壊す) */
__attribute__((noinline)) i64 vdso_getcpu(i64 cpu, i64 node)
{
	/* いま動いている Windows の論理プロセッサ (sched_setaffinity で固定すれば集合の中。NUMA のノードは 0) */
	u32 c = GetCurrentProcessorNumber(), z = 0;
	if ((cpu && uc_copy((void *)cpu, &c, 4) < 0) || (node && uc_copy((void *)node, &z, 4) < 0))
		return -LX_EFAULT;
	return 0;
}

/* --- vDSO の関数 (SysV の呼び出し規約。Linux のコードから呼ばれる) ------------------------ */
/* Windows の API を呼ぶ間に Windows がスレッドを切り替えると FS base が消えるので、戻る前に入れ直す */
static inline void restore_fs(void)
{
	u64 fs = trap_get_fsbase();
	if (fs)
		__asm__ volatile("wrfsbase %0" : : "r"(fs) : "memory");
}

#define SYSV __attribute__((sysv_abi))

static SYSV long v_clock_gettime(long clk, void *ts)
{
	i64 r = vdso_clock_gettime(clk, (i64)ts);
	restore_fs();
	return r;
}

static SYSV long v_gettimeofday(void *tv, void *tz)
{
	i64 r = vdso_gettimeofday((i64)tv, (i64)tz);
	restore_fs();
	return r;
}

static SYSV long v_time(void *t)
{
	i64 r = vdso_time((i64)t);
	restore_fs();
	return r;
}

static SYSV long v_clock_getres(long clk, void *res)
{
	i64 r = vdso_clock_getres(clk, (i64)res);
	restore_fs();
	return r;
}

static SYSV long v_getcpu(void *cpu, void *node, void *cache)
{
	(void)cache;
	return vdso_getcpu((i64)cpu, (i64)node);
}

/* --- ELF のイメージ ------------------------------------------------------------------------ */
struct e_ehdr {
	u8 ident[16];
	u16 type, machine;
	u32 version;
	u64 entry, phoff, shoff;
	u32 flags;
	u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct e_phdr {
	u32 type, flags;
	u64 offset, vaddr, paddr, filesz, memsz, align;
};
struct e_sym {
	u32 name;
	u8 info, other;
	u16 shndx;
	u64 value, size;
};
struct e_dyn {
	i64 tag;
	u64 val;
};

static const struct {
	const char *name;
	void *fn;
} syms[] = {
	{"__vdso_clock_gettime", v_clock_gettime}, {"clock_gettime", v_clock_gettime},
	{"__vdso_gettimeofday", v_gettimeofday},   {"gettimeofday", v_gettimeofday},
	{"__vdso_time", v_time},                   {"time", v_time},
	{"__vdso_clock_getres", v_clock_getres},   {"clock_getres", v_clock_getres},
	{"__vdso_getcpu", v_getcpu},               {"getcpu", v_getcpu},
};
#define NSYM (int)(sizeof syms / sizeof syms[0] + 1) /* 0 番は空 */

/* 版の定義 (Elf64_Verdef / Elf64_Verdaux) */
struct e_verdef {
	u16 version, flags, ndx, cnt;
	u32 hash, aux, next;
};
struct e_verdaux {
	u32 name, next;
};

static u32 elf_hash(const char *s)
{
	u32 h = 0, g;
	for (; *s; s++) {
		h = (h << 4) + (u8)*s;
		g = h & 0xf0000000;
		if (g)
			h ^= g >> 24;
		h &= ~g;
	}
	return h;
}

static u8 *image;

u64 vdso_image(void)
{
	if (image)
		return (u64)image;
	u8 *p = aslr_alloc(4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!p)
		return 0;
	/* 配置: ヘッダ、プログラムヘッダ 2つ、動的セクション、ハッシュ、版の番号 (記号ごと)、版の定義、
	 * 記号表、文字列表 */
	u64 off_ph = sizeof(struct e_ehdr);
	u64 off_dyn = off_ph + 2 * sizeof(struct e_phdr);
	u64 ndyn = 11;
	u64 off_hash = off_dyn + ndyn * sizeof(struct e_dyn);
	u64 off_versym = off_hash + (2 + 1 + NSYM) * 4;
	u64 off_verdef = (off_versym + NSYM * 2 + 7) & ~7ull;
	u64 off_sym = (off_verdef + 2 * (sizeof(struct e_verdef) + sizeof(struct e_verdaux)) + 7) & ~7ull;
	u64 off_str = off_sym + NSYM * sizeof(struct e_sym);

	char *str = (char *)p + off_str;
	u64 slen = 1; /* 0 番は空文字列 */
	str[0] = 0;
	u64 soname = slen;
	strcpy(str + slen, "linux-vdso.so.1");
	slen += strlen("linux-vdso.so.1") + 1;
	u64 vername = slen;
	strcpy(str + slen, "LINUX_2.6");
	slen += strlen("LINUX_2.6") + 1;

	/* 版: 本物の vDSO と同じく、1 番が基底 (soname)、2 番が LINUX_2.6 で、記号はすべて LINUX_2.6。
	 * Go のランタイム (vdsoFindVersion) は DT_VERDEF があるものとしてたどるので、無いと NULL を読んで落ちる */
	u16 *versym = (u16 *)(p + off_versym);
	versym[0] = 0;
	for (int i = 1; i < NSYM; i++)
		versym[i] = 2;
	u64 vd = sizeof(struct e_verdef), va = sizeof(struct e_verdaux);
	struct e_verdef *v1 = (struct e_verdef *)(p + off_verdef);
	struct e_verdaux *a1 = (struct e_verdaux *)((u8 *)v1 + vd);
	struct e_verdef *v2 = (struct e_verdef *)((u8 *)a1 + va);
	struct e_verdaux *a2 = (struct e_verdaux *)((u8 *)v2 + vd);
	*v1 = (struct e_verdef){1, 1 /* VER_FLG_BASE */, 1, 1, elf_hash("linux-vdso.so.1"), (u32)vd, (u32)(vd + va)};
	*a1 = (struct e_verdaux){(u32)soname, 0};
	*v2 = (struct e_verdef){1, 0, 2, 1, elf_hash("LINUX_2.6"), (u32)vd, 0};
	*a2 = (struct e_verdaux){(u32)vername, 0};

	struct e_sym *sym = (struct e_sym *)(p + off_sym);
	memset(sym, 0, sizeof *sym);
	for (int i = 1; i < NSYM; i++) {
		sym[i].name = (u32)slen;
		strcpy(str + slen, syms[i - 1].name);
		slen += strlen(syms[i - 1].name) + 1;
		sym[i].info = 1 << 4 | 2; /* STB_GLOBAL, STT_FUNC */
		sym[i].other = 0;
		sym[i].shndx = 1;         /* SHN_UNDEF でも SHN_ABS でもない */
		sym[i].value = (u64)syms[i - 1].fn - (u64)p;
		sym[i].size = 16;
	}
	u64 total = off_str + slen;

	/* DT_HASH: バケット 1 つに全部をつなぐ (どの名前のハッシュでも同じ鎖をたどる) */
	u32 *h = (u32 *)(p + off_hash);
	h[0] = 1;              /* nbucket */
	h[1] = NSYM;           /* nchain */
	h[2] = NSYM - 1;       /* bucket[0] */
	u32 *chain = h + 3;
	chain[0] = 0;
	for (int i = 1; i < NSYM; i++)
		chain[i] = i - 1;

	struct e_dyn *d = (struct e_dyn *)(p + off_dyn);
	d[0] = (struct e_dyn){4, off_hash};          /* DT_HASH */
	d[1] = (struct e_dyn){5, off_str};           /* DT_STRTAB */
	d[2] = (struct e_dyn){6, off_sym};           /* DT_SYMTAB */
	d[3] = (struct e_dyn){10, slen};             /* DT_STRSZ */
	d[4] = (struct e_dyn){11, sizeof(struct e_sym)}; /* DT_SYMENT */
	d[5] = (struct e_dyn){14, soname};           /* DT_SONAME */
	d[6] = (struct e_dyn){0x6ffffff0, off_versym}; /* DT_VERSYM */
	d[7] = (struct e_dyn){0x6ffffffc, off_verdef}; /* DT_VERDEF */
	d[8] = (struct e_dyn){0x6ffffffd, 2};          /* DT_VERDEFNUM */
	d[9] = (struct e_dyn){0, 0};                 /* DT_NULL */
	d[10] = (struct e_dyn){0, 0};

	struct e_ehdr *eh = (struct e_ehdr *)p;
	memcpy(eh->ident, "\177ELF\2\1\1", 7); /* ELFCLASS64, LSB, EV_CURRENT, ELFOSABI_SYSV */
	eh->type = 3;     /* ET_DYN */
	eh->machine = 62; /* EM_X86_64 */
	eh->version = 1;
	eh->phoff = off_ph;
	eh->ehsize = sizeof *eh;
	eh->phentsize = sizeof(struct e_phdr);
	eh->phnum = 2;
	struct e_phdr *ph = (struct e_phdr *)(p + off_ph);
	ph[0] = (struct e_phdr){1, 5, 0, 0, 0, total, total, 4096};                      /* PT_LOAD, R|X */
	ph[1] = (struct e_phdr){2, 4, off_dyn, off_dyn, off_dyn, ndyn * sizeof(struct e_dyn),
				ndyn * sizeof(struct e_dyn), 8};                             /* PT_DYNAMIC */
	DWORD old;
	VirtualProtect(p, 4096, PAGE_READONLY, &old);
	image = p;
	return (u64)image;
}
