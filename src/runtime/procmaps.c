/*
 * /proc/self/maps。LKL のタスクにはメモリの写像 (mm) が無く、カーネルの /proc/<pid>/maps は空になる。
 * pthread_getattr_np (最初のスレッドのスタックを探す)、JVM、Boehm GC、Rust の std などが読むので、
 * 自分のプロセスの分は ydkproc が答える: open を横取りし、Windows のメモリの状態 (VirtualQuery) と、
 * 覚えておいたファイルの写像 (実行ファイル、mmap したファイル) から中身を作り、memfd に書いて返す。
 * Windows の DLL (MEM_IMAGE) と予約だけの範囲は載せない。ただし ph.c の placeholder (D3DKMT の ioctl を使うプロセスの
 * 大きな PROT_NONE の写像。ph_enable) は ---p で載せる。libcuda は maps から空いている番地を探して mmap の希望にするので、
 * 載せないと自分の予約の上を希望し、外れて GPU に置けない番地 (1TB より上) になる (internal/history/cuda-log.md)。binder の写像
 * (binder.c。受け取ったページだけをコミットする) も、Linux と同じく全体を r--p で載せる。
 * ほかの予約 (Windows のヒープやスタックの予約) は載せない (pthread_getattr_np は最初のスレッドのスタックを
 * 1 つ前の行の終わりまでとみなす)
 */
#include <windows.h>
#include <psapi.h>
#include <cpuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"

struct fmap {
	u64 start, end, off, dev, ino;
	char *path;
};

static struct fmap *maps;
static size_t nmaps, capmaps;
static SRWLOCK lock = SRWLOCK_INIT;
static u64 stack_lo, stack_hi, heap_lo, vdso_lo;

int maps_in_main_stack(u64 addr)
{
	return addr >= stack_lo && addr < stack_hi;
}

void maps_note_special(u64 stack_low, u64 stack_high, u64 heap, u64 vdso)
{
	stack_lo = stack_low;
	stack_hi = stack_high;
	heap_lo = heap;
	vdso_lo = vdso;
}

/* [start, end) から外す (重なる部分を切り詰める。中を抜くときは2つに分ける) */
static void forget_locked(u64 start, u64 end)
{
	for (size_t i = 0; i < nmaps;) {
		struct fmap *m = &maps[i];
		if (m->end <= start || m->start >= end) {
			i++;
			continue;
		}
		if (m->start < start && m->end > end) {
			if (nmaps == capmaps) {
				capmaps = capmaps ? capmaps * 2 : 64;
				maps = realloc(maps, capmaps * sizeof *maps);
				m = &maps[i];
			}
			struct fmap tail = *m;
			tail.off += end - m->start;
			tail.start = end;
			tail.path = strdup(m->path);
			m->end = start;
			maps[nmaps++] = tail;
			i++;
			continue;
		}
		if (m->start < start) {
			m->end = start;
			i++;
		} else if (m->end > end) {
			m->off += end - m->start;
			m->start = end;
			i++;
		} else {
			free(m->path);
			maps[i] = maps[--nmaps];
		}
	}
}

void maps_forget(u64 start, u64 len)
{
	if (!nmaps)
		return;
	AcquireSRWLockExclusive(&lock);
	forget_locked(start, start + len);
	ReleaseSRWLockExclusive(&lock);
}

void maps_note(u64 start, u64 len, const char *path, u64 off, u64 dev, u64 ino)
{
	AcquireSRWLockExclusive(&lock);
	forget_locked(start, start + len);
	if (nmaps == capmaps) {
		capmaps = capmaps ? capmaps * 2 : 64;
		maps = realloc(maps, capmaps * sizeof *maps);
	}
	maps[nmaps++] = (struct fmap){start, start + len, off, dev, ino, strdup(path)};
	ReleaseSRWLockExclusive(&lock);
}

/* addr を含むファイルの写像のパス (プロセスから見たもの) と、ファイルの同一性。無ければ 0 (gs.c が .eh_frame を読み直す) */
int maps_file_of(u64 addr, char *path, size_t n, u64 *dev, u64 *ino)
{
	int found = 0;
	AcquireSRWLockShared(&lock);
	for (size_t i = 0; i < nmaps && !found; i++)
		if (addr >= maps[i].start && addr < maps[i].end && maps[i].path[0] == '/') {
			snprintf(path, n, "%s", maps[i].path);
			*dev = maps[i].dev;
			*ino = maps[i].ino;
			found = strlen(maps[i].path) < n;
		}
	ReleaseSRWLockShared(&lock);
	return found;
}

/* addr を含むファイルの写像の名前 (最後の / の後) とファイルの中の位置。無ければ 0 (調べるときのログ用) */
int maps_lookup(u64 addr, char *name, size_t n, u64 *off)
{
	int found = 0;
	AcquireSRWLockShared(&lock);
	for (size_t i = 0; i < nmaps && !found; i++)
		if (addr >= maps[i].start && addr < maps[i].end) {
			const char *s = strrchr(maps[i].path, '/');
			snprintf(name, n, "%s", s ? s + 1 : maps[i].path);
			*off = maps[i].off + (addr - maps[i].start);
			found = 1;
		}
	ReleaseSRWLockShared(&lock);
	return found;
}

/* [start, end) に重なるファイルの写像のうち、いちばん前のものの重なる範囲を [*s, *e) に入れる。無ければ 0 */
int maps_file_overlap(u64 start, u64 end, u64 *s, u64 *e)
{
	int found = 0;
	if (!nmaps)
		return 0;
	AcquireSRWLockShared(&lock);
	for (size_t i = 0; i < nmaps; i++) {
		if (maps[i].end <= start || maps[i].start >= end)
			continue;
		u64 a = maps[i].start > start ? maps[i].start : start;
		if (!found || a < *s) {
			*s = a;
			*e = maps[i].end < end ? maps[i].end : end;
			found = 1;
		}
	}
	ReleaseSRWLockShared(&lock);
	return found;
}

/* fd のファイルの写像を覚える (mmap から) */
void maps_note_fd(u64 start, u64 len, int fd, u64 off)
{
	char link[32], path[512];
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	i64 n = LK4(__lkl__NR_readlinkat, LKL_AT_FDCWD, link, path, sizeof path - 1);
	if (n <= 0)
		return;
	path[n] = 0;
	struct lkl_stat st;
	memset(&st, 0, sizeof st);
	LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH);
	maps_note(start, len, path, off, st.st_dev, st.st_ino);
}

static const struct fmap *find(u64 a)
{
	for (size_t i = 0; i < nmaps; i++)
		if (a >= maps[i].start && a < maps[i].end)
			return &maps[i];
	return NULL;
}

static void perms(DWORD p, int shared, char *out)
{
	p &= 0xff;
	out[0] = (p & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
		       PAGE_EXECUTE_WRITECOPY)) ? 'r' : '-';
	out[1] = (p & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? 'w' : '-';
	out[2] = (p & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? 'x' : '-';
	out[3] = shared ? 's' : 'p';
	out[4] = 0;
}

struct buf {
	char *p;
	size_t n, cap;
};

static void put(struct buf *b, const char *s, size_t n)
{
	if (b->n + n > b->cap) {
		b->cap = (b->n + n) * 2 + 4096;
		b->p = realloc(b->p, b->cap);
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
}

static void line(struct buf *b, u64 s, u64 e, const char *pr, const struct fmap *f, const char *name)
{
	char tmp[700];
	int n;
	if (f)
		n = snprintf(tmp, sizeof tmp, "%08llx-%08llx %s %08llx %02llx:%02llx %llu", (unsigned long long)s,
			     (unsigned long long)e, pr, (unsigned long long)(f->off + (s - f->start)),
			     (unsigned long long)(f->dev >> 8) & 0xfff, (unsigned long long)f->dev & 0xff,
			     (unsigned long long)f->ino);
	else
		n = snprintf(tmp, sizeof tmp, "%08llx-%08llx %s 00000000 00:00 0", (unsigned long long)s,
			     (unsigned long long)e, pr);
	const char *nm = f ? f->path : name;
	if (nm && *nm) {
		/* Linux (show_map_vma の seq_pad) と同じく 72 桁まで空白で埋め、空白1つの後に名前 */
		while (n < 72 && n < (int)sizeof tmp - 1)
			tmp[n++] = ' ';
		n += snprintf(tmp + n, sizeof tmp - n, " %s", nm);
	}
	if (n > (int)sizeof tmp - 2)
		n = sizeof tmp - 2;
	tmp[n++] = '\n';
	put(b, tmp, n);
}
/* 中身を作る */
static void build(struct buf *b)
{
	u64 a = 0x10000;
	/* 続く範囲を同じ保護・同じ名前ならまとめる */
	u64 cs = 0, ce = 0;
	char cpr[5] = "";
	const struct fmap *cf = NULL;
	const char *cname = NULL;
	AcquireSRWLockShared(&lock);
	for (;;) {
		MEMORY_BASIC_INFORMATION mi;
		/* 遅延コミット (sys.c) のまだ触っていない範囲は、覚えた保護でコミット済みに見える */
		if (a >= 0x800000000000ull || !mem_query(a, &mi))
			break;
		u64 s = (u64)mi.BaseAddress, e = s + mi.RegionSize;
		a = e;
		u64 plo, phi;
		if (mi.State == MEM_RESERVE && ph_span(s, &plo, &phi)) {
			if (phi < e)
				e = phi, a = e;
			mi.Protect = PAGE_NOACCESS;
			mi.Type = MEM_PRIVATE;
		} else if (mi.State == MEM_RESERVE && binder_span(s, &plo, &phi)) {
			/* binder の写像 (binder.c) のまだ受け取っていないページ。Linux では写像の全体が r--p */
			if (phi < e)
				e = phi, a = e;
			mi.Protect = PAGE_READONLY;
			mi.Type = MEM_PRIVATE;
		} else if (mi.State != MEM_COMMIT || mi.Type == MEM_IMAGE) {
			continue;
		}
		/* ydkd とのスロット (受け渡し領域) は Linux のプログラムのものではない */
		if (s >= LKP_SLOT_BASE_ && s < LKP_SLOT_BASE_ + LKP_SLOT_SPAN_)
			continue;
		char pr[5];
		/* 読むだけのファイルの MAP_PRIVATE を共有の区画で写したもの (shm.c) と、fork の子と書き込み時コピーで共有している
		 * 私有のメモリ (sys.c の cow。保護は Linux のもの) は Linux では私有 */
		DWORD cp = mi.Type == MEM_MAPPED ? mem_cow_prot(s) : 0;
		perms(cp ? cp : mi.Protect, mi.Type == MEM_MAPPED && !cp && !shm_is_priv(s), pr);
		const struct fmap *f = find(s);
		const char *name = NULL;
		if (!f) {
			if (s >= stack_lo && s < stack_hi)
				name = "[stack]";
			else if (heap_lo && s >= heap_lo && s < (heap_lo + (256ull << 20)))
				name = "[heap]";
			else if (s == vdso_lo)
				name = "[vdso]";
		}
		/* ファイルの写像の境目で分ける */
		if (f && e > f->end)
			e = f->end, a = e;
		if (ce == s && !strcmp(pr, cpr) && f == cf && name == cname) {
			ce = e;
			continue;
		}
		if (ce)
			line(b, cs, ce, cpr, cf, cname);
		cs = s;
		ce = e;
		strcpy(cpr, pr);
		cf = f;
		cname = name;
	}
	if (ce)
		line(b, cs, ce, cpr, cf, cname);
	ReleaseSRWLockShared(&lock);
	/* Linux と同じく最後に vsyscall の行 (x86-64 の固定の番地) */
	static const char vs[] = "ffffffffff600000-ffffffffff601000 --xp 00000000 00:00 0                  [vsyscall]\n";
	put(b, vs, sizeof vs - 1);
}

/* path が自分の maps か。/proc/self/maps、/proc/thread-self/maps、/proc/<自分の pid>/maps */
static int is_maps(const char *p, long pid)
{
	if (!strcmp(p, "/proc/self/maps") || !strcmp(p, "/proc/thread-self/maps"))
		return 1;
	char mine[48];
	snprintf(mine, sizeof mine, "/proc/%ld/maps", pid);
	return !strcmp(p, mine);
}

typedef LONG(NTAPI *query_sys_fn)(int cls, void *buf, ULONG len, ULONG *ret);
typedef LONG(NTAPI *query_sys_ex_fn)(int cls, void *in, ULONG inlen, void *buf, ULONG len, ULONG *ret);

static query_sys_fn query_sys(void)
{
	static query_sys_fn f;
	if (!f)
		f = (query_sys_fn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
	return f;
}

/*
 * ページファイル (SystemPageFileInformation) の大きさと使っている量 (バイト)。Linux の swap にあたる。前は「コミットの
 * 上限 - 物理メモリ」を総量、「コミットの残り - 物理メモリの空き」を空きにしていて、物理メモリの空きの方が大きいと
 * 空きがいつも 0 (全部使っている) になった。コミットはページファイルに書き出した量ではない
 */
static int win_pagefile(u64 *total, u64 *used)
{
	query_sys_fn q = query_sys();
	ULONG len = 0;
	static __thread char buf[4096];
	if (!q || q(18 /* SystemPageFileInformation */, buf, sizeof buf, &len) < 0)
		return -1;
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	*total = *used = 0;
	for (ULONG off = 0; len && off + 16 <= len;) {
		/* NextEntryOffset、TotalSize、TotalInUse、PeakUsage (ページ数)、PageFileName */
		const ULONG *e = (const ULONG *)(buf + off);
		*total += (u64)e[1] * si.dwPageSize;
		*used += (u64)e[2] * si.dwPageSize;
		if (!e[0])
			break;
		off += e[0];
	}
	return 0;
}

/*
 * Windows のメモリの量 (バイト)。Linux のプロセスのメモリは ydkproc の VirtualAlloc で、LKL の mem= (カーネルの
 * メモリ) とは別に Windows から使った分だけ取るので、プログラムに見せる総量と空きは Windows のものにする。
 * swap はページファイル (読めなければ 0)
 */
void win_meminfo(u64 *total, u64 *avail, u64 *swap_total, u64 *swap_free)
{
	MEMORYSTATUSEX ms;
	ms.dwLength = sizeof ms;
	u64 pt, pu;
	if (win_pagefile(&pt, &pu) < 0)
		pt = pu = 0;
	*swap_total = pt;
	*swap_free = pt > pu ? pt - pu : 0;
	if (!GlobalMemoryStatusEx(&ms)) {
		*total = *avail = 0;
		return;
	}
	*total = ms.ullTotalPhys;
	*avail = ms.ullAvailPhys;
}

/*
 * memfd に中身を書いて、読むだけの fd にして返す。Linux のこれらのファイルは書けないので、書く syscall は
 * EBADF になる (O_RDWR の memfd のままだと、空のパイプからの splice が、書ける先として待ち続ける。LTP の splice07)。
 * /proc/self/fd から O_RDONLY で開き直し、dup3 で memfd の番号に置く (open と同じく空いている一番小さい番号を
 * 返す)。開き直せなければ (chroot の中に /proc が無いなど) memfd のまま
 */
static i64 memfd_with(const char *name, const char *data, size_t n, i64 flags)
{
	i64 fd = LK2(__lkl__NR_memfd_create, name, (flags & 02000000) ? 1 /* MFD_CLOEXEC */ : 0);
	if (fd < 0)
		return fd;
	for (size_t done = 0; done < n;) {
		i64 w = LK3(__lkl__NR_write, fd, data + done, n - done);
		if (w <= 0)
			break;
		done += w;
	}
	char path[40];
	snprintf(path, sizeof path, "/proc/self/fd/%lld", (long long)fd);
	i64 ro = LK4(__lkl__NR_openat, LKL_AT_FDCWD, path, flags & (02000000 /* O_CLOEXEC */ | 04000 /* O_NONBLOCK */), 0);
	if (ro < 0 || LK3(__lkl__NR_dup3, ro, fd, flags & 02000000 /* O_CLOEXEC */) < 0) {
		if (ro >= 0)
			LK1(__lkl__NR_close, ro);
		LK3(__lkl__NR_lseek, fd, 0, 0);
		return fd;
	}
	LK1(__lkl__NR_close, ro);
	return fd;
}

/*
 * 中身を作り直せる /proc のファイル (/proc/stat と /proc/meminfo)。procps の top は開いたままにして、先頭に戻して
 * 読み直すので、開いたときの中身のままだと、CPU の使用率がいつも 0 (差が無い) で、メモリの空きも変わらなかった。
 * memfd の名前で見分け (ほかのプログラムの memfd を書き換えないよう、ydkproc だけが使う名前)、lseek / pread で
 * 先頭に戻したときに作り直す (sys.c)
 */
#define PROCFILE_STAT "ydk-proc-stat"
#define PROCFILE_MEMINFO "ydk-proc-meminfo"
static volatile int procfile_used; /* このプロセスが開いた (それまでは lseek を調べない) */

/* /proc/meminfo: LKL のものの MemTotal、MemFree、MemAvailable、SwapTotal、SwapFree を Windows の値にする
 * (lxcfs と同じ考え。free、top、JVM などがマシンのメモリを 256MB と見積もらないように) */
static char *meminfo_build(size_t *len)
{
	char *in = malloc(16384), *out = malloc(16384);
	if (!in || !out) {
		free(in);
		free(out);
		return NULL;
	}
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, "/proc/meminfo", 0, 0), n = 0;
	if (fd >= 0) {
		for (i64 r; n < 16383 && (r = LK3(__lkl__NR_read, fd, in + n, 16383 - n)) > 0;)
			n += r;
		LK1(__lkl__NR_close, fd);
	}
	in[n] = 0;
	u64 total, avail, st, sf;
	win_meminfo(&total, &avail, &st, &sf);
	static const char *const keys[5] = {"MemTotal:", "MemFree:", "MemAvailable:", "SwapTotal:", "SwapFree:"};
	u64 vals[5] = {total, avail, avail, st, sf};
	size_t o = 0;
	for (char *line = in; *line && o < 16000;) {
		char *end = line + strcspn(line, "\n");
		int k = -1;
		for (int i = 0; i < 5; i++)
			if (!strncmp(line, keys[i], strlen(keys[i])))
				k = i;
		if (k >= 0 && total)
			o += snprintf(out + o, 16384 - o, "%-16s%8llu kB\n", keys[k], (unsigned long long)(vals[k] >> 10));
		else
			o += snprintf(out + o, 16384 - o, "%.*s\n", (int)(end - line), line);
		line = *end ? end + 1 : end;
	}
	free(in);
	*len = o;
	return out;
}

static i64 procfile_open(const char *name, char *data, size_t len, i64 flags)
{
	if (!data)
		return -12; /* ENOMEM */
	i64 r = memfd_with(name, data, len, flags);
	free(data);
	if (r >= 0)
		procfile_used = 1;
	return r;
}

static i64 meminfo_open(i64 flags)
{
	if (flags & 3)
		return -13; /* EACCES */
	size_t len;
	char *data = meminfo_build(&len);
	return procfile_open(PROCFILE_MEMINFO, data, len, flags);
}

/*
 * CPU の数 (sys.c の ncpu_count)。LKL は CPU 1つだが、Linux のスレッドは Windows の全部の CPU で動くので、
 * glibc の get_nprocs (sysconf(_SC_NPROCESSORS_ONLN)、Python の os.cpu_count) が読む
 * /sys/devices/system/cpu/{online,possible,present} と /proc/cpuinfo を Windows の数にそろえる
 */
static i64 cpulist_open(const char *name, i64 flags)
{
	/* kernel_max (NR_CPUS - 1) は、sys.c の sched_setaffinity が覚える CPU の数 (1024) に合わせる。LKL のものは 0 で、
	 * CPU の集合の大きさを決めるのに使うプログラム (LTP の tst_ncpus_max) がそれより大きな番号を使えなくなる */
	int kmax = !strcmp(name, "kernel_max");
	if (!kmax && strcmp(name, "online") && strcmp(name, "possible") && strcmp(name, "present"))
		return MAPS_NOT;
	if (flags & 3)
		return -13; /* EACCES */
	char s[32];
	int n = ncpu_count();
	int len = kmax ? snprintf(s, sizeof s, "1023\n") :
		  n > 1 ? snprintf(s, sizeof s, "0-%d\n", n - 1) : snprintf(s, sizeof s, "0\n");
	return memfd_with(name, s, len, flags);
}

/*
 * /proc/cpuinfo: LKL のものは CPU 0 の1組だけで、項目もほとんど無い。x86 の Linux と同じ項目を CPUID から
 * 組み立て、CPU の数だけ並べる (lscpu、psutil、flags の avx2 などを grep するスクリプトが読む)
 */
struct cpuflag {
	u8 leaf;  /* 0: 1.edx 1: 1.ecx 2: 7.ebx 3: 7.ecx 4: 7.edx 5: 0x80000001.edx 6: 0x80000001.ecx 7: 0xd(1).eax */
	u8 bit;
	const char *name;
};
static const struct cpuflag cpuflags[] = {
	{0, 0, "fpu"}, {0, 1, "vme"}, {0, 2, "de"}, {0, 3, "pse"}, {0, 4, "tsc"}, {0, 5, "msr"}, {0, 6, "pae"},
	{0, 7, "mce"}, {0, 8, "cx8"}, {0, 9, "apic"}, {0, 11, "sep"}, {0, 12, "mtrr"}, {0, 13, "pge"}, {0, 14, "mca"},
	{0, 15, "cmov"}, {0, 16, "pat"}, {0, 17, "pse36"}, {0, 19, "clflush"}, {0, 23, "mmx"}, {0, 24, "fxsr"},
	{0, 25, "sse"}, {0, 26, "sse2"}, {0, 27, "ss"}, {0, 28, "ht"}, {5, 11, "syscall"}, {5, 20, "nx"},
	{5, 26, "pdpe1gb"}, {5, 27, "rdtscp"}, {5, 29, "lm"}, {1, 0, "pni"}, {1, 1, "pclmulqdq"}, {1, 5, "vmx"}, {1, 9, "ssse3"},
	{1, 12, "fma"}, {1, 13, "cx16"}, {1, 19, "sse4_1"}, {1, 20, "sse4_2"}, {1, 21, "x2apic"}, {1, 22, "movbe"},
	{1, 23, "popcnt"}, {1, 25, "aes"}, {1, 26, "xsave"}, {1, 28, "avx"}, {1, 29, "f16c"}, {1, 30, "rdrand"},
	{1, 31, "hypervisor"}, {6, 0, "lahf_lm"}, {6, 2, "svm"}, {6, 5, "abm"}, {6, 8, "3dnowprefetch"}, {2, 0, "fsgsbase"},
	{2, 3, "bmi1"}, {2, 5, "avx2"}, {2, 7, "smep"}, {2, 8, "bmi2"}, {2, 9, "erms"}, {2, 10, "invpcid"},
	{2, 16, "avx512f"}, {2, 17, "avx512dq"}, {2, 18, "rdseed"}, {2, 19, "adx"}, {2, 20, "smap"},
	{2, 21, "avx512ifma"}, {2, 23, "clflushopt"}, {2, 24, "clwb"}, {2, 28, "avx512cd"}, {2, 29, "sha_ni"},
	{2, 30, "avx512bw"}, {2, 31, "avx512vl"}, {7, 0, "xsaveopt"}, {7, 1, "xsavec"}, {7, 2, "xgetbv1"},
	{7, 3, "xsaves"}, {3, 1, "avx512vbmi"}, {3, 2, "umip"}, {3, 5, "waitpkg"}, {3, 6, "avx512_vbmi2"},
	{3, 8, "gfni"}, {3, 9, "vaes"}, {3, 10, "vpclmulqdq"}, {3, 11, "avx512_vnni"}, {3, 12, "avx512_bitalg"},
	{3, 14, "avx512_vpopcntdq"}, {3, 22, "rdpid"}, {4, 4, "fsrm"}, {4, 14, "serialize"}, {4, 18, "pconfig"},
	{4, 23, "avx512_fp16"},
};

static i64 cpuinfo_open(i64 flags)
{
	if (flags & 3)
		return MAPS_NOT; /* 書き込みで開くのは LKL に任せる (root は開けて、書き込みが失敗する) */
	unsigned a, b, c, d, regs[8] = {0};
	char vendor[13] = {0}, brand[49] = {0};
	__cpuid(0, a, b, c, d);
	unsigned maxleaf = a;
	memcpy(vendor, &b, 4);
	memcpy(vendor + 4, &d, 4);
	memcpy(vendor + 8, &c, 4);
	__cpuid(1, a, b, c, d);
	unsigned sig = a;
	regs[0] = d, regs[1] = c;
	if (maxleaf >= 7) {
		__cpuid_count(7, 0, a, b, c, d);
		regs[2] = b, regs[3] = c, regs[4] = d;
	}
	if (maxleaf >= 0xd) {
		__cpuid_count(0xd, 1, a, b, c, d);
		regs[7] = a;
	}
	__cpuid(0x80000000, a, b, c, d);
	unsigned maxext = a;
	if (maxext >= 0x80000001) {
		__cpuid(0x80000001, a, b, c, d);
		regs[5] = d, regs[6] = c;
	}
	if (maxext >= 0x80000004)
		for (unsigned i = 0; i < 3; i++) {
			__cpuid(0x80000002 + i, a, b, c, d);
			memcpy(brand + i * 16, &a, 4);
			memcpy(brand + i * 16 + 4, &b, 4);
			memcpy(brand + i * 16 + 8, &c, 4);
			memcpy(brand + i * 16 + 12, &d, 4);
		}
	unsigned phys = 48, virt = 48;
	if (maxext >= 0x80000008) {
		__cpuid(0x80000008, a, b, c, d);
		phys = a & 0xff, virt = (a >> 8) & 0xff;
	}
	const char *bp = brand;
	while (*bp == ' ')
		bp++;
	unsigned fam = (sig >> 8) & 0xf, model = (sig >> 4) & 0xf, step = sig & 0xf;
	if (fam == 0xf)
		fam += (sig >> 20) & 0xff;
	if (fam == 6 || fam >= 0xf)
		model |= ((sig >> 16) & 0xf) << 4;
	/* クロック (MHz)。Windows のレジストリの ~MHz。閉じ込めた ydkproc は読めないので、ydkd が読んで渡したもの */
	DWORD mhz = 0, sz = sizeof mhz;
	char ev[16];
	DWORD en = GetEnvironmentVariableA("YDK_CPU_MHZ", ev, sizeof ev);
	if (en > 0 && en < sizeof ev)
		mhz = (DWORD)strtoul(ev, NULL, 10);
	if (!mhz)
		RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz", RRF_RT_REG_DWORD,
			     NULL, &mhz, &sz);
	/* /dev/kvm (kvm = true): Windows のハイパーバイザーの上では CPUID に VMX と SVM が出ないが、WSL2 の入れ子の
	 * 仮想化と同じく出す (libvirt の virt-host-validate などが flags の vmx / svm で KVM を使えるか見る) */
	if (kvm_on()) {
		if (!strcmp(vendor, "AuthenticAMD") || !strcmp(vendor, "HygonGenuine"))
			regs[6] |= 1u << 2;
		else
			regs[1] |= 1u << 5;
	}
	char fl[2048];
	size_t fo = 0;
	for (size_t i = 0; i < sizeof cpuflags / sizeof cpuflags[0]; i++)
		if (regs[cpuflags[i].leaf] & (1u << cpuflags[i].bit))
			fo += snprintf(fl + fo, sizeof fl - fo, "%s%s", fo ? " " : "", cpuflags[i].name);
	int cpus = ncpu_count();
	size_t cap = (size_t)cpus * 3072 + 64, o = 0;
	char *out = malloc(cap);
	if (!out)
		return -12;
	for (int i = 0; i < cpus; i++)
		o += snprintf(out + o, cap - o,
			      "processor\t: %d\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\n"
			      "stepping\t: %u\nmicrocode\t: 0xffffffff\ncpu MHz\t\t: %lu.000\ncache size\t: 0 KB\n"
			      "physical id\t: 0\nsiblings\t: %d\ncore id\t\t: %d\ncpu cores\t: %d\napicid\t\t: %d\n"
			      "initial apicid\t: %d\nfpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: %u\nwp\t\t: yes\n"
			      "flags\t\t: %s\nbugs\t\t:\nbogomips\t: %lu.00\nclflush size\t: 64\ncache_alignment\t: 64\n"
			      "address sizes\t: %u bits physical, %u bits virtual\npower management:\n\n",
			      i, vendor, fam, model, *bp ? bp : vendor, step, (unsigned long)mhz, cpus, i, cpus, i, i,
			      maxleaf, fl, (unsigned long)mhz * 2, phys, virt);
	i64 r = memfd_with("cpuinfo", out, o, flags);
	free(out);
	return r;
}

/* /proc/sys の、MMU の無い LKL に無い値 (固定) */
static i64 fixed_open(const char *name, const char *val, i64 flags)
{
	if (flags & 3)
		return -13;
	return memfd_with(name, val, strlen(val), flags);
}

/* NtQuerySystemInformation(SystemProcessorPerformanceInformation) の 1 つの CPU の分 (100ns) */
struct cpu_perf {
	i64 idle, kernel, user, dpc, irq;
	ULONG irqs;
};

/*
 * Windows の CPU ごとの時間 (起動からの累計。kernel は idle と DPC と割り込みを含む)。グループごとに聞く
 * (NtQuerySystemInformation はいまのスレッドのグループの分だけ)。ncpu_count の数だけ埋めたら 0
 */
static int win_cpu_times(struct cpu_perf *out, int cpus)
{
	static query_sys_ex_fn qx;
	static int looked;
	if (!looked) {
		qx = (query_sys_ex_fn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformationEx");
		looked = 1;
	}
	int n = 0;
	WORD groups = GetActiveProcessorGroupCount();
	for (WORD g = 0; g < groups && n < cpus; g++) {
		DWORD in_group = GetActiveProcessorCount(g);
		ULONG len = 0;
		if (in_group > (DWORD)(cpus - n))
			in_group = (DWORD)(cpus - n);
		LONG st = qx ? qx(8 /* SystemProcessorPerformanceInformation */, &g, sizeof g, out + n,
				  in_group * (ULONG)sizeof *out, &len)
			     : groups == 1 ? query_sys()(8, out + n, in_group * (ULONG)sizeof *out, &len) : -1;
		if (st < 0 || len < in_group * sizeof *out)
			return -1;
		n += (int)in_group;
	}
	return n == cpus ? 0 : -1;
}

/* Linux の /proc/stat の cpu の行 (USER_HZ = 100 の刻み)。nice、iowait、steal、guest は Windows に無い */
static size_t cpu_line(char *o, size_t cap, const char *name, const struct cpu_perf *c)
{
	i64 sys = c->kernel - c->idle - c->dpc - c->irq;
	return (size_t)snprintf(o, cap, "%s %lld 0 %lld %lld 0 %lld %lld 0 0 0\n", name, (long long)(c->user / 100000),
				(long long)((sys > 0 ? sys : 0) / 100000), (long long)(c->idle / 100000),
				(long long)(c->irq / 100000), (long long)(c->dpc / 100000));
}

/*
 * /proc/stat: cpu の行は Windows の CPU ごとの時間にする (top、mpstat、psutil が使用率を出す)。LKL は CPU 1 つで、
 * Linux のプログラムは Windows の全部の CPU で動くので、LKL の cpu0 の時間はプログラムの使った CPU ではない (LKL の
 * CPU が空いていた時間は steal に出る)。/proc/meminfo と同じく、マシン全体の値 (ほかの Windows のプログラムの分も
 * 含む。タスクマネージャーの CPU 使用率と同じ)。ほかの行 (ctxt、btime、processes、procs_running など) は LKL のもの。
 * Windows の時間を読めなければ LKL の行のまま (cpu0 だけ)
 */
static char *stat_build(size_t *len)
{
	int cpus = ncpu_count();
	size_t cap = 65536 + (size_t)cpus * 128;
	char *in = malloc(65536), *out = malloc(cap);
	struct cpu_perf *perf = calloc((size_t)cpus + 1, sizeof *perf);
	if (!in || !out || !perf) {
		free(in);
		free(out);
		free(perf);
		return NULL;
	}
	int win = win_cpu_times(perf, cpus) == 0;
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, "/proc/stat", 0, 0), n = 0;
	if (fd >= 0) {
		for (i64 r; n < 65535 && (r = LK3(__lkl__NR_read, fd, in + n, 65535 - n)) > 0;)
			n += r;
		LK1(__lkl__NR_close, fd);
	}
	in[n] = 0;
	size_t o = 0;
	if (win) {
		struct cpu_perf *sum = &perf[cpus];
		for (int c = 0; c < cpus; c++) {
			sum->idle += perf[c].idle, sum->kernel += perf[c].kernel, sum->user += perf[c].user;
			sum->dpc += perf[c].dpc, sum->irq += perf[c].irq;
		}
		o += cpu_line(out + o, cap - o, "cpu ", sum);
		for (int c = 0; c < cpus; c++) {
			char name[16];
			snprintf(name, sizeof name, "cpu%d", c);
			o += cpu_line(out + o, cap - o, name, &perf[c]);
		}
	}
	for (char *line = in; *line && o < cap - 256;) {
		char *e = line + strcspn(line, "\n");
		if (!win || strncmp(line, "cpu", 3))
			o += snprintf(out + o, cap - o, "%.*s\n", (int)(e - line), line);
		line = *e ? e + 1 : e;
	}
	free(in);
	free(perf);
	*len = o;
	return out;
}

static i64 stat_open(i64 flags)
{
	if (flags & 3)
		return -13;
	size_t len;
	char *data = stat_build(&len);
	return procfile_open(PROCFILE_STAT, data, len, flags);
}

void procfile_rewind(i64 fd)
{
	if (!procfile_used || fd < 0)
		return;
	char path[40], link[64];
	snprintf(path, sizeof path, "/proc/self/fd/%lld", (long long)fd);
	i64 n = LK4(__lkl__NR_readlinkat, LKL_AT_FDCWD, path, link, sizeof link - 1);
	if (n <= 0)
		return;
	link[n] = 0;
	int stat = !strcmp(link, "/memfd:" PROCFILE_STAT " (deleted)");
	if (!stat && strcmp(link, "/memfd:" PROCFILE_MEMINFO " (deleted)"))
		return;
	size_t len;
	char *data = stat ? stat_build(&len) : meminfo_build(&len);
	if (!data)
		return;
	/* fd は読むだけで開き直したもの。書ける形で開き直して中身を替える (同じ i ノード) */
	i64 w = LK4(__lkl__NR_openat, LKL_AT_FDCWD, path, 2 /* O_RDWR */, 0);
	if (w >= 0) {
		LK2(__lkl__NR_ftruncate, w, 0);
		for (size_t done = 0; done < len;) {
			i64 r = LK4(__lkl__NR_pwrite64, w, data + done, len - done, (i64)done);
			if (r <= 0)
				break;
			done += r;
		}
		LK1(__lkl__NR_close, w);
	}
	free(data);
}

/*
 * 自分の /proc/self/stat。LKL のホストタスクの mm はカーネルの共有のもので、28 番目の startstack (メインスレッドの
 * スタックが始まる番地) が 0 になる。bionic の pthread_getattr_np はこの番地を含む行を /proc/self/maps から探し、
 * 無ければ abort する (「Stack not found in /proc/self/maps」。Android の zygote)。glibc は __libc_stack_end を
 * 使うので読まない。カーネルの中身を読み、startstack だけを maps の [stack] の中の番地にする
 */
static i64 self_stat_open(const char *path, i64 flags)
{
	if (flags & 3)
		return -13;
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, path, 02000000 /* O_CLOEXEC */, 0);
	if (fd < 0)
		return fd;
	char in[1024], out[1100];
	i64 n = LK3(__lkl__NR_read, fd, in, sizeof in - 1);
	LK1(__lkl__NR_close, fd);
	if (n <= 0)
		return n < 0 ? n : -5; /* EIO */
	in[n] = 0;
	/* (名前) の後ろの 3 番目からの値。名前には空白や ) が入りうるので、最後の ) から数える */
	char *rp = strrchr(in, ')');
	if (!rp || !stack_hi)
		return memfd_with("stat", in, (size_t)n, flags);
	char *p = rp + 1, *f28 = NULL, *f28e = NULL;
	for (int field = 2; *p && field < 28;) {
		if (*p == ' ') {
			field++;
			if (field == 28)
				f28 = p + 1;
		}
		p++;
	}
	if (f28)
		for (f28e = f28; *f28e && *f28e != ' ' && *f28e != '\n'; f28e++)
			;
	if (!f28 || !f28e)
		return memfd_with("stat", in, (size_t)n, flags);
	int m = snprintf(out, sizeof out, "%.*s%llu%s", (int)(f28 - in), in, (unsigned long long)(stack_hi - 16), f28e);
	return memfd_with("stat", out, (size_t)m < sizeof out ? (size_t)m : sizeof out - 1, flags);
}

i64 maps_open(i64 upath, i64 flags)
{
	char p[48];
	i64 n = uc_strnlen((const char *)upath, sizeof p);
	if (n < 0 || n >= (i64)sizeof p || n < 10 || uc_copy(p, (void *)upath, n + 1) < 0)
		return MAPS_NOT;
	if (!strncmp(p, "/sys/devices/system/cpu/", 24))
		return cpulist_open(p + 24, flags);
	if (strncmp(p, "/proc/", 6))
		return MAPS_NOT;
	if (!strcmp(p, "/proc/cpuinfo"))
		return cpuinfo_open(flags);
	if (!strcmp(p, "/proc/stat"))
		return stat_open(flags);
	if (!strcmp(p, "/proc/sys/kernel/arch"))
		return fixed_open("arch", "x86_64\n", flags); /* uname の machine と同じ (LKL は lkl) */
	if (!strcmp(p, "/proc/sys/vm/max_map_count"))
		return fixed_open("max_map_count", "65530\n", flags);
	if (!strcmp(p, "/proc/sys/vm/mmap_min_addr"))
		return fixed_open("mmap_min_addr", "65536\n", flags);
	if (!strcmp(p, "/proc/sys/kernel/randomize_va_space")) {
		/* MMU の無い LKL には無い。ydkproc の写像の番地は Windows が決める (ASLR がある) */
		if (flags & 3)
			return -13;
		return memfd_with("randomize_va_space", "2\n", 2, flags);
	}
	if (!strcmp(p + n - 5, "/auxv") && lkr_auxv_len) {
		/* LKL のタスクは auxv を知らない。ydkproc が積んだものを答える */
		char mine[48];
		snprintf(mine, sizeof mine, "/proc/%lld/auxv", (long long)LK1(__lkl__NR_getpid, 0));
		if (!strcmp(p, "/proc/self/auxv") || !strcmp(p, "/proc/thread-self/auxv") || !strcmp(p, mine)) {
			if (flags & 3)
				return -13;
			return memfd_with("auxv", (const char *)lkr_auxv, lkr_auxv_len, flags);
		}
	}
	if (!strcmp(p, "/proc/meminfo"))
		return meminfo_open(flags);
	if (!strcmp(p + n - 5, "/stat") && strcmp(p, "/proc/stat")) {
		/* 自分の stat だけ (startstack を直す。self_stat_open)。ほかのプロセスのものは LKL が答える */
		char mine[48];
		snprintf(mine, sizeof mine, "/proc/%lld/stat", (long long)LK1(__lkl__NR_getpid, 0));
		if (!strcmp(p, "/proc/self/stat") || !strcmp(p, "/proc/thread-self/stat") || !strcmp(p, mine))
			return self_stat_open(p, flags);
		return MAPS_NOT;
	}
	/* /proc/<pid>/exe は LKL が開く (execve のときに LKL がプロセスの実行ファイルにしたもの。patches/lkl/0026) */
	if (strcmp(p + n - 5, "/maps"))
		return MAPS_NOT;
	if (!is_maps(p, (long)LK1(__lkl__NR_getpid, 0)))
		return MAPS_NOT;
	if (flags & 3)
		return -13; /* EACCES (書き込みは Linux も不可) */
	struct buf b = {0};
	build(&b);
	i64 fd = memfd_with("maps", b.p, b.n, flags);
	free(b.p);
	return fd;
}

/*
 * openat(dirfd, path)。dirfd が /proc の根 (procfs の i ノード 1) で path が相対なら "/proc/<path>" として
 * maps_open に渡す (chroot の前に開いた /proc から self/maps を開くもの。gVisor の chroot_test)。dirfd を調べる
 * のは、最後の要素が maps_open の扱う名前のときだけ
 */
i64 maps_openat(i64 dirfd, i64 upath, i64 flags)
{
	if ((int)dirfd == LKL_AT_FDCWD)
		return maps_open(upath, flags);
	char rel[40];
	i64 n = uc_strnlen((const char *)upath, sizeof rel);
	if (n <= 0 || n >= (i64)sizeof rel || uc_copy(rel, (void *)upath, n + 1) < 0)
		return MAPS_NOT;
	if (rel[0] == '/')
		return maps_open(upath, flags);
	const char *last = strrchr(rel, '/');
	last = last ? last + 1 : rel;
	static const char *const names[] = {"maps", "stat", "auxv", "exe", "cpuinfo", "meminfo"};
	int known = 0;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
		known |= !strcmp(last, names[i]);
	if (!known)
		return MAPS_NOT;
	u64 sf[15], st[16];
	if (LK2(__lkl__NR_fstatfs, dirfd, sf) < 0 || sf[0] != 0x9fa0 /* PROC_SUPER_MAGIC */)
		return MAPS_NOT;
	if (LK4(__lkl__NR_newfstatat, dirfd, "", st, 0x1000 /* AT_EMPTY_PATH */) < 0 || st[1] != 1)
		return MAPS_NOT;
	char p[48];
	snprintf(p, sizeof p, "/proc/%s", rel);
	return maps_open((i64)p, flags);
}
