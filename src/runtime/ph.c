/*
 * 大きな PROT_NONE の予約を placeholder (VirtualAlloc2 の MEM_RESERVE_PLACEHOLDER) にして、その途中に私有の
 * 確保や共有の写像 (MAP_SHARED) を MAP_FIXED で置けるようにする。
 *
 * ROCm の WSL 版 (librocdxg) は、CPU と GPU で同じ番地を使うために大きな範囲 (RAM の 2 倍、VRAM の 4 倍) を
 * PROT_NONE で予約し、その中に MAP_FIXED で私有の匿名メモリや memfd の MAP_SHARED を置いていく。Windows の
 * ふつうの予約 (VirtualAlloc の MEM_RESERVE) の途中にはセクションのビューを置けないので、placeholder を
 * 分けて (MEM_PRESERVE_PLACEHOLDER) 置き換える (MEM_REPLACE_PLACEHOLDER)。
 *
 * - /dev/dxg の D3DKMT の ioctl を使うプロセスだけ (ph_enable。dxg.c の dxg_kmt_used)。PH_MIN 以上の PROT_NONE の
 *   匿名の写像を placeholder にする
 * - 範囲は区切り (seg) の表で持つ。区切りは placeholder、私有の確保、ビューのどれか。placeholder はページ単位で
 *   分けられるので、ふつうの写像と違って 64KB 境界でなくてよい (librocdxg は小さな memfd を 4KB 単位で詰めて置く)
 * - munmap した区切りは穴 (SEG_HOLE) の placeholder にする。予約 (ph_reserve 1 回分) の全部が穴になったら
 *   予約ごと解放する。libcuda は cuMemAddressFree で munmap した番地を、次の予約で MAP_FIXED なしの希望として
 *   また使い、希望が外れると GPU の仮想アドレス (1TB より下) に置けずに CUDA_ERROR_OUT_OF_MEMORY になった。
 *   予約の内側の穴は解放しない (ROCm は予約の中に 4KB 単位で MAP_FIXED し直す。解放した所は 64KB 境界で
 *   ないと写せない)
 * - placeholder と穴は /proc/self/maps に ---p で載せる (procmaps.c)。libcuda はここから空いている番地を探して
 *   希望を決める。穴は Linux では空きだが、Windows では予約のままで希望に使えないので載せる
 * - 区切りの一部だけを置き換えることはできない (私有の確保の一部の munmap はコミットを解くだけ)。私有の確保の
 *   内側への MAP_FIXED は、ふつうの確保と同じ道 (sys.c) に任せる (ph_partial_priv)。ph_enable するプロセスは
 *   同時に遅延コミットをやめるので (mem_lazy_off)、その道で遅延の範囲はできない
 * - ld.so も、p_align の大きいライブラリは長さに p_align を足して PROT_NONE で予約し、その中にファイルを MAP_FIXED で
 *   写してから、データのセグメントと bss をその内側に重ねる。cuDNN の libcudnn_engines_precompiled.so (260MB) は
 *   PH_MIN を超えるので、CUDA を初期化した後に dlopen すると placeholder の中に写すことになる
 * - fork の子での扱いは確かめていない (placeholder は fork の子でも分けたり置き換えたりできた。2026-12-01 に確かめた)
 *
 * これとは別に、どのプロセスでも PROT_NONE の予約は placeholder から置き換えた私有の予約にし (ph_reserve_split)、
 * Android の linker がその途中に写すライブラリのセグメントを、ファイルの区画のビューにする (ph_split_view。sys.c の
 * seg_view)。こちらは表に入れず、置いた後はふつうの割り当てとビューとして扱う
 */
#include <windows.h>
#include <string.h>
#include <cpuid.h>
#include <x86intrin.h>
#include "runtime.h"

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

#define GRAN 0x10000ull
#define PH_MIN (256ull << 20)

enum { SEG_PH, SEG_PRIV, SEG_VIEW, SEG_HOLE };

static struct seg {
	u64 lo, hi;
	u64 res; /* 属する予約 (ph_reserve の番地)。予約の区切りは表の中で続いて並ぶ */
	int kind;
} *segs;
static int nsegs, capsegs;
static SRWLOCK ph_lock = SRWLOCK_INIT;
static int ph_on;

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t p_VirtualAlloc2;
static MapViewOfFile3_t p_MapViewOfFile3;
static UnmapViewOfFile2_t p_UnmapViewOfFile2;

/* VirtualAlloc2、MapViewOfFile3、UnmapViewOfFile2 (Windows 10 1803 から) を読み込む。あれば 1 */
static int ph_api(void)
{
	static int state; /* 0 まだ、1 ある、-1 無い */
	int s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
	if (s)
		return s > 0;
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	if (k) {
		p_VirtualAlloc2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
		p_MapViewOfFile3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
		p_UnmapViewOfFile2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	}
	s = k && p_VirtualAlloc2 && p_MapViewOfFile3 && p_UnmapViewOfFile2 ? 1 : -1;
	__atomic_store_n(&state, s, __ATOMIC_RELEASE);
	return s > 0;
}

/*
 * 予備のひな形の複製 (ydkproc の rpc.c の tmpl_serve) で動くプロセスの ASLR。Windows は番地を指定しない確保を、
 * プロセスを作るときにランダムに決めた所から順に置く。複製はその状態ごとひな形を受け継ぐので、同じひな形の子は
 * Linux のプログラムのスタックや mmap の番地が毎回同じになった。そこで複製した子では、Linux から見える確保 (mmap、
 * ELF、brk、vdso、最初のスレッドのスタック) に、子ごとにランダムな下限を VirtualAlloc2 の MEM_ADDRESS_REQUIREMENTS で
 * 渡す。下限が Windows の置く所より下だと Windows は自分の始まりから置く (下限は効かない) ので、下限はいまの Windows の
 * 置く所の 64GB 上から、64KB 単位で 1TB の幅に取る。そこより上は空いていて、下限の番地から順に置かれる (Linux の
 * mmap_base と同じく、始まりだけがランダム)。乱数は、ユーザー側に状態を持つもの (BCryptGenRandom など。複製で写る) を
 * 使わず、RDRAND と TSC と pid から作る。fork の子は下限を受け継ぐ (Linux と同じ)。0 なら Windows に任せる
 */
u64 lkr_aslr_lo;

void lkr_aslr_seed(void)
{
	u64 x = __rdtsc() ^ ((u64)GetCurrentProcessId() << 32);
	unsigned a, b, c, d;
	__cpuid(1, a, b, c, d);
	for (int i = 0; i < 10 && (c & (1u << 30)) /* RDRAND */; i++) {
		u64 r;
		unsigned char ok;
		__asm__ volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok));
		if (ok) {
			x ^= r;
			break;
		}
	}
	x += 0x9e3779b97f4a7c15ull; /* splitmix64 */
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
	x ^= x >> 31;
	void *probe = ph_api() ? VirtualAlloc(NULL, 0x10000, MEM_RESERVE, PAGE_NOACCESS) : NULL;
	if (!probe)
		return;
	VirtualFree(probe, 0, MEM_RELEASE);
	lkr_aslr_lo = (((u64)probe + (64ull << 30)) & ~0xffffull) + ((x & ((1ull << 24) - 1)) << 16);
}

struct va_req { /* MEM_ADDRESS_REQUIREMENTS */
	void *lo, *hi;
	SIZE_T align;
};
struct va_ext { /* MEM_EXTENDED_PARAMETER (Type は下位 8 ビット) */
	DWORD64 type;
	void *ptr;
};

/*
 * 下限 (MEM_ADDRESS_REQUIREMENTS) を渡すと、Windows はプロセスの割り当てを全部たどって空きを探すらしく、mmap 1 回が
 * そのプロセスの写像の数に比例して遅くなった (写像 2 万個で匿名 120µs、ファイル 350µs。ふつうの予備では 1〜2µs と 40µs。
 * 写像を何千も持つ翻訳エンジンで、複製の予備に載った回だけ 1 回の翻訳が 2.5 秒から 13 秒になった。探し始めを前に置いた
 * 所にずらしても変わらなかった)。そこで番地はこちらで決めて、そのまま指定する。前に置いた所の終わり (aslr_next) から、
 * 埋まっていれば VirtualQuery で次の空きへ飛ぶ。aslr_next は上がる一方なので、解いた分も含めた合計が ASLR_SPAN を超えたら
 * 下限に戻して、解いた後の穴を使い直す (戻った後は、生きている割り当てを 1 つずつ飛ばして穴を探し、次はその後ろから
 * 続ける)。一回りしても見つからなければ、前の下限を渡す形に任せ、置かれた所の後ろから続ける。ほかのスレッドと同時に
 * 動くと、選んだ番地を先に取られて指定が失敗するが、次の空きへ進むだけ。呼ぶ側は proc にいつも自分を渡す
 */
#define ASLR_SPAN (16ull << 40)
static u64 aslr_next;

static void *va_alloc_lo(HANDLE proc, u64 len, ULONG type, ULONG prot)
{
	u64 a = __atomic_load_n(&aslr_next, __ATOMIC_RELAXED), need = (len + 0xffff) & ~0xffffull;
	if (a < lkr_aslr_lo || a - lkr_aslr_lo > ASLR_SPAN)
		a = lkr_aslr_lo;
	u64 start = a;
	int wrapped = 0;
	for (;;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQueryEx(proc, (void *)a, &mi, sizeof mi))
			break;
		u64 end = (u64)mi.BaseAddress + mi.RegionSize;
		if (mi.State == MEM_FREE && end - a >= need) {
			void *p = p_VirtualAlloc2(proc, (void *)a, len, type, prot, NULL, 0);
			if (p) {
				__atomic_store_n(&aslr_next, a + need, __ATOMIC_RELAXED);
				return p;
			}
		}
		a = (end + 0xffff) & ~0xffffull; /* 次の割り当ての後ろへ */
		if (a - lkr_aslr_lo > ASLR_SPAN) {
			if (wrapped)
				break;
			wrapped = 1;
			a = lkr_aslr_lo;
		}
		if (wrapped && a >= start)
			break; /* 一回りした */
	}
	struct va_req r = {(void *)lkr_aslr_lo, NULL, 0};
	struct va_ext e = {1 /* MemExtendedParameterAddressRequirements */, &r};
	void *p = p_VirtualAlloc2(proc, NULL, len, type, prot, &e, 1);
	if (p)
		__atomic_store_n(&aslr_next, ((u64)p + need), __ATOMIC_RELAXED);
	return p;
}

/* VirtualAlloc(NULL, ...) の代わり (Linux から見える確保) */
void *aslr_alloc(u64 len, DWORD type, DWORD prot)
{
	void *p = lkr_aslr_lo ? va_alloc_lo(GetCurrentProcess(), len, type, prot) : NULL;
	return p ? p : VirtualAlloc(NULL, len, type, prot);
}

/* 番地を指定しないビュー (MapViewOfFileEx) に渡す番地: 下限より上の空き。予約して確かめてから解くので、ほかのスレッドが
 * 先に使うことがある (そのときは呼ぶ側が NULL でやり直す)。下限が無ければ NULL */
void *aslr_pick(u64 len)
{
	void *p = lkr_aslr_lo ? va_alloc_lo(GetCurrentProcess(), len, MEM_RESERVE, PAGE_NOACCESS) : NULL;
	if (p)
		VirtualFree(p, 0, MEM_RELEASE);
	return p;
}

void ph_enable(void)
{
	if (ph_on)
		return;
	if (ph_api())
		ph_on = 1;
	else
		lkr_log("placeholder の API (VirtualAlloc2 など) がありません");
}

/*
 * 途中を後からファイルのビューに置き換えられる予約 (sys.c の PROT_NONE の写像。shm.c の shm_mmap_private_split が
 * 置き換える)。placeholder を予約して、すぐ同じ大きさの私有の予約に置き換える。ふつうの VirtualAlloc の予約と同じに
 * 使え (コミット、確保を解く、大きさ 0 の解放、fork の子への複製)、途中の範囲を VirtualFree(MEM_RELEASE |
 * MEM_PRESERVE_PLACEHOLDER) で placeholder に戻せる (ふつうの予約は ERROR_INVALID_ADDRESS で戻せない)。戻した範囲の
 * 前と後ろは別の割り当てになり、範囲の中のコミットしたページは中身ごと無くなる。fork の子でも同じに使える
 * (2026-12-01、Windows 11 26300 で確かめた)。ph.c の表 (segs) には入れない。API が無いか失敗したら NULL
 */
void *ph_reserve_split(u64 at, u64 len)
{
	if (!ph_api())
		return NULL;
	HANDLE me = GetCurrentProcess();
	void *p = !at && lkr_aslr_lo ? va_alloc_lo(me, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS) : NULL;
	if (!p)
		p = p_VirtualAlloc2(me, (void *)at, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
	if (!p)
		return NULL;
	if (!p_VirtualAlloc2(me, p, len, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0)) {
		VirtualFree(p, 0, MEM_RELEASE);
		return NULL;
	}
	return p;
}

/*
 * 私有の割り当て (ph_reserve_split で作ったもの) の途中 [addr, addr + len) を placeholder に戻す (ph_split)。範囲の
 * 中身は無くなる。ふつうの予約なら何も変えずに 0。ph_unsplit は placeholder を私有の予約に戻す (割り当ては分かれた
 * まま)。どちらもできなければ 0
 */
int ph_split(u64 addr, u64 len)
{
	return ph_api() && VirtualFree((void *)addr, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

int ph_unsplit(u64 addr, u64 len)
{
	if (p_VirtualAlloc2(GetCurrentProcess(), (void *)addr, len, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS,
			    NULL, 0))
		return 1;
	lkr_log("placeholder を予約に戻せません (0x%llx、err %lu)", (unsigned long long)addr, GetLastError());
	return 0;
}

/*
 * ph_split で戻した placeholder [addr, addr + len) に、区画 h の off からのビューを置く。placeholder に置くビューは、
 * ファイルの位置も番地も 4KB 境界でよい (ふつうのビューは 64KB 境界)。後で mprotect で実行できるようにできるよう、
 * なるべく実行できる形で写す。置けなければ私有の予約に戻して NULL
 */
void *ph_split_view(HANDLE h, u64 addr, u64 off, u64 len, int exec)
{
	HANDLE me = GetCurrentProcess();
	void *p = p_MapViewOfFile3(h, me, (void *)addr, off, len, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READ, NULL, 0);
	/* 実行できない区画 (hostfs のファイルを実行の権限で開き直せなかったときなど) */
	if (!p && !exec)
		p = p_MapViewOfFile3(h, me, (void *)addr, off, len, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0);
	if (p)
		return p;
	DWORD err = GetLastError();
	ph_unsplit(addr, len);
	if (lkr_verbose)
		lkr_log("予約の途中 0x%llx+0x%llx にビューを置けません (err %lu)", (unsigned long long)addr,
			(unsigned long long)len, err);
	return NULL;
}

/*
 * ph_split で戻した placeholder に、共有の写像 (MAP_SHARED | MAP_FIXED。shm.c の shm_mmap_split) のビューを置く。
 * ふつうの共有の写像と同じく、なるべく読み書き実行の形で写し (後の mprotect で変えられるように)、読むだけのハンドル
 * (読むだけの fd、書き込みを封印した memfd) なら読むだけで写して *ro を立てる。置けなければ私有の予約に戻して NULL
 */
void *ph_split_view_rw(HANDLE h, u64 addr, u64 off, u64 len, int *ro)
{
	static const ULONG prot[] = {PAGE_EXECUTE_READWRITE, PAGE_READWRITE, PAGE_EXECUTE_READ, PAGE_READONLY};
	HANDLE me = GetCurrentProcess();
	void *p = NULL;
	DWORD err = 0;
	*ro = 0;
	for (int i = 0; i < 4 && !p; i++) {
		p = p_MapViewOfFile3(h, me, (void *)addr, off, len, MEM_REPLACE_PLACEHOLDER, prot[i], NULL, 0);
		if (p)
			*ro = i >= 2;
		else
			err = GetLastError();
	}
	if (p)
		return p;
	ph_unsplit(addr, len);
	if (lkr_verbose)
		lkr_log("予約の途中 0x%llx+0x%llx に共有のビューを置けません (err %lu)", (unsigned long long)addr,
			(unsigned long long)len, err);
	return NULL;
}

/* ph_split_view のビューを外し、同じ範囲を私有の予約に戻す (割り当ては分かれたまま)。できなければ 0 */
int ph_unsplit_view(u64 addr, u64 len)
{
	if (!p_UnmapViewOfFile2(GetCurrentProcess(), (void *)addr, MEM_PRESERVE_PLACEHOLDER)) {
		lkr_log("ビューを placeholder に戻せません (0x%llx、err %lu)", (unsigned long long)addr, GetLastError());
		UnmapViewOfFile((void *)addr);
		return 0;
	}
	return ph_unsplit(addr, len);
}

/* 区切りの表を広げる (ph_lock を持って) */
static int grow(int add)
{
	if (nsegs + add <= capsegs)
		return 0;
	int nc = capsegs ? capsegs * 2 : 64;
	while (nc < nsegs + add)
		nc *= 2;
	void *n = realloc(segs, nc * sizeof *segs);
	if (!n)
		return -1;
	segs = n;
	capsegs = nc;
	return 0;
}

/* hi が a より後ろの最初の区切りの添字 (ph_lock を持って) */
static int seg_index(u64 a)
{
	int l = 0, h = nsegs;
	while (l < h) {
		int m = (l + h) / 2;
		if (segs[m].hi <= a)
			l = m + 1;
		else
			h = m;
	}
	return l;
}

static int overlaps(u64 lo, u64 hi)
{
	int i = seg_index(lo);
	return i < nsegs && segs[i].lo < hi;
}

int ph_overlaps(u64 addr, u64 len)
{
	if (!__atomic_load_n(&nsegs, __ATOMIC_RELAXED))
		return 0;
	AcquireSRWLockShared(&ph_lock);
	int r = overlaps(addr, addr + len);
	ReleaseSRWLockShared(&ph_lock);
	return r;
}

/* [addr, addr+len) が1つの私有の確保の内側にあり、その全体ではないなら 1 (carve では置き換えられない) */
int ph_partial_priv(u64 addr, u64 len)
{
	if (!__atomic_load_n(&nsegs, __ATOMIC_RELAXED))
		return 0;
	u64 lo = PAGE_DOWN(addr), hi = PAGE_UP(addr + len);
	AcquireSRWLockShared(&ph_lock);
	int i = seg_index(lo);
	int r = i < nsegs && segs[i].kind == SEG_PRIV && segs[i].lo <= lo && hi <= segs[i].hi &&
		(segs[i].lo < lo || hi < segs[i].hi);
	ReleaseSRWLockShared(&ph_lock);
	return r;
}

/* [lo, hi) が続いた穴だけか (ph_lock を持って) */
static int all_holes(u64 lo, u64 hi)
{
	u64 at = lo;
	for (int i = seg_index(lo); i < nsegs && segs[i].lo < hi; i++) {
		if (segs[i].lo > at || segs[i].kind != SEG_HOLE)
			return 0;
		at = segs[i].hi;
	}
	return at >= hi;
}

static int carve(u64 lo, u64 hi);

/* hint は空いていれば置く番地 (64KB 境界。0 なら任意) */
void *ph_reserve(u64 hint, u64 len)
{
	if (!ph_on || (len < PH_MIN && !(hint && __atomic_load_n(&nsegs, __ATOMIC_RELAXED))))
		return NULL;
	AcquireSRWLockExclusive(&ph_lock);
	void *p = NULL;
	/* munmap した穴の placeholder を使い直す (小さな写像も。穴は Windows では予約のままでほかに置けない) */
	if (hint && all_holes(hint, hint + PAGE_UP(len)) && carve(hint, hint + PAGE_UP(len)) == 0) {
		p = (void *)hint;
	} else if (len >= PH_MIN && grow(1) == 0) {
		len = (len + GRAN - 1) & ~(GRAN - 1);
		if (hint)
			p = p_VirtualAlloc2(GetCurrentProcess(), (void *)hint, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
					    PAGE_NOACCESS, NULL, 0);
		if (!p && lkr_aslr_lo)
			p = va_alloc_lo(GetCurrentProcess(), len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS);
		if (!p)
			p = p_VirtualAlloc2(GetCurrentProcess(), NULL, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
					    PAGE_NOACCESS, NULL, 0);
		if (p) {
			int i = seg_index((u64)p);
			memmove(&segs[i + 1], &segs[i], (nsegs - i) * sizeof *segs);
			segs[i] = (struct seg){(u64)p, (u64)p + len, (u64)p, SEG_PH};
			nsegs++;
		} else {
			lkr_log("placeholder を予約できません (%llu バイト、err %lu)", (unsigned long long)len, GetLastError());
		}
	}
	ReleaseSRWLockExclusive(&ph_lock);
	return p;
}

/* 私有の確保を placeholder に戻す。大きさは 0 ではなく確保全体を渡す (0 だと ERROR_INVALID_PARAMETER) */
static int to_placeholder(const struct seg *s)
{
	return VirtualFree((void *)s->lo, s->hi - s->lo, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
}

/*
 * [lo, hi) (ページ境界) を1つの placeholder にする。中の私有の確保は捨てて placeholder に戻す。ビューが残って
 * いる、区切りが範囲からはみ出す、表の外にかかるなら -1 (ph_lock を持って)
 */
static int carve(u64 lo, u64 hi)
{
	int i = seg_index(lo), j = i;
	u64 at = lo;
	for (; j < nsegs && segs[j].lo < hi; j++) {
		struct seg *s = &segs[j];
		if (s->lo > at)
			return -1; /* 表の外 (別の予約) がはさまる */
		at = s->hi;
		if (s->kind == SEG_PH || s->kind == SEG_HOLE)
			continue;
		if (s->kind == SEG_VIEW || s->lo < lo || s->hi > hi)
			return -1;
		if (!to_placeholder(s)) {
			lkr_log("placeholder に戻せません (0x%llx、err %lu)", (unsigned long long)s->lo, GetLastError());
			return -1;
		}
		s->kind = SEG_PH;
	}
	if (i == j || at < hi)
		return -1;
	u64 L = segs[i].lo, H = segs[j - 1].hi, res = segs[i].res;
	/* 範囲からはみ出すのは最初と最後の区切りだけ。はみ出す所は前の種類 (placeholder か穴) のまま */
	int kl = segs[i].kind, kh = segs[j - 1].kind;
	if (j - i > 1) {
		if (!VirtualFree((void *)L, H - L, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
			lkr_log("placeholder をまとめられません (0x%llx〜0x%llx、err %lu)", (unsigned long long)L,
				(unsigned long long)H, GetLastError());
			return -1;
		}
		/* 隣り合う別の予約をまとめたら、1 つの予約として扱う */
		for (int k = i + 1; k < j; k++) {
			u64 other = segs[k].res;
			if (other != res)
				for (int m = 0; m < nsegs; m++)
					if (segs[m].res == other)
						segs[m].res = res;
		}
		memmove(&segs[i + 1], &segs[j], (nsegs - j) * sizeof *segs);
		nsegs -= j - i - 1;
		segs[i] = (struct seg){L, H, res, SEG_PH};
	}
	if (L == lo && H == hi) {
		segs[i].kind = SEG_PH;
		return 0;
	}
	if (grow(2) < 0)
		return -1;
	if (!VirtualFree((void *)lo, hi - lo, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
		lkr_log("placeholder を分けられません (0x%llx〜0x%llx、err %lu)", (unsigned long long)lo,
			(unsigned long long)hi, GetLastError());
		return -1;
	}
	struct seg ins[3];
	int n = 0;
	if (L < lo)
		ins[n++] = (struct seg){L, lo, res, kl};
	ins[n++] = (struct seg){lo, hi, res, SEG_PH};
	if (hi < H)
		ins[n++] = (struct seg){hi, H, res, kh};
	memmove(&segs[i + n], &segs[i + 1], (nsegs - i - 1) * sizeof *segs);
	memcpy(&segs[i], ins, n * sizeof *ins);
	nsegs += n - 1;
	return 0;
}

static struct seg *seg_at(u64 lo)
{
	int i = seg_index(lo);
	return i < nsegs && segs[i].lo == lo ? &segs[i] : NULL;
}

/* MAP_FIXED の私有の匿名の写像。prot が PAGE_NOACCESS なら placeholder のまま */
i64 ph_fixed_private(u64 addr, u64 len, DWORD prot)
{
	u64 lo = PAGE_DOWN(addr), hi = PAGE_UP(addr + len);
	i64 r = -12; /* ENOMEM */
	AcquireSRWLockExclusive(&ph_lock);
	if (carve(lo, hi) < 0)
		goto out;
	if (prot == PAGE_NOACCESS) {
		r = (i64)addr;
		goto out;
	}
	if (!p_VirtualAlloc2(GetCurrentProcess(), (void *)lo, hi - lo, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
			     PAGE_NOACCESS, NULL, 0)) {
		lkr_log("placeholder を確保に置き換えられません (0x%llx、err %lu)", (unsigned long long)lo, GetLastError());
		goto out;
	}
	seg_at(lo)->kind = SEG_PRIV;
	if (!VirtualAlloc((void *)addr, len, MEM_COMMIT, prot)) {
		lkr_log("placeholder の中をコミットできません (0x%llx、err %lu)", (unsigned long long)addr, GetLastError());
		goto out;
	}
	r = (i64)addr;
out:
	ReleaseSRWLockExclusive(&ph_lock);
	return r;
}

/* 区画 h の voff から need バイトを at (ページ境界) に写す。placeholder とビューの大きさは同じにする */
void *ph_map_view(HANDLE h, u64 voff, u64 at, u64 need, int *ro)
{
	u64 env = PAGE_UP(need);
	void *p = NULL;
	*ro = 0;
	AcquireSRWLockExclusive(&ph_lock);
	if (carve(at, at + env) == 0) {
		p = p_MapViewOfFile3(h, GetCurrentProcess(), (void *)at, voff, env, MEM_REPLACE_PLACEHOLDER,
				     PAGE_EXECUTE_READWRITE, NULL, 0);
		/* 読むだけのハンドル (読むだけで開いたファイルなど) */
		if (!p && GetLastError() == ERROR_ACCESS_DENIED) {
			p = p_MapViewOfFile3(h, GetCurrentProcess(), (void *)at, voff, env, MEM_REPLACE_PLACEHOLDER,
					     PAGE_EXECUTE_READ, NULL, 0);
			*ro = p != NULL;
		}
		if (p)
			seg_at(at)->kind = SEG_VIEW;
		else
			lkr_log("placeholder にセクションをマップできません (0x%llx、%llu バイト、err %lu)", (unsigned long long)at,
				(unsigned long long)env, GetLastError());
	}
	ReleaseSRWLockExclusive(&ph_lock);
	return p;
}

int ph_unmap_view(u64 base)
{
	if (!__atomic_load_n(&nsegs, __ATOMIC_RELAXED))
		return 0;
	int r = 0;
	AcquireSRWLockExclusive(&ph_lock);
	struct seg *s = seg_at(base);
	if (s && s->kind == SEG_VIEW) {
		if (p_UnmapViewOfFile2(GetCurrentProcess(), (void *)base, MEM_PRESERVE_PLACEHOLDER))
			s->kind = SEG_PH;
		else
			lkr_log("ビューを placeholder に戻せません (0x%llx、err %lu)", (unsigned long long)base, GetLastError());
		r = 1;
	}
	ReleaseSRWLockExclusive(&ph_lock);
	return r;
}

/*
 * mprotect。範囲が1つの私有の確保かビューの中なら 1 (ふつうの処理に任せる)。placeholder だけなら、触れない
 * ようにするときは何もせず、使えるようにするときは私有の確保に置き換えてコミットして 0。混ざっていれば -ENOMEM
 */
i64 ph_mprotect(u64 addr, u64 len, DWORD prot)
{
	u64 end = addr + len;
	AcquireSRWLockShared(&ph_lock);
	int i = seg_index(addr), all_ph = 1, one = 0;
	if (i < nsegs && segs[i].lo <= addr && end <= segs[i].hi && (segs[i].kind == SEG_PRIV || segs[i].kind == SEG_VIEW))
		one = 1;
	for (int j = i; j < nsegs && segs[j].lo < end; j++)
		all_ph &= segs[j].kind == SEG_PH;
	ReleaseSRWLockShared(&ph_lock);
	if (one)
		return 1;
	if (!all_ph) {
		lkr_log("placeholder の予約の中の mprotect が区切りをまたいでいます (0x%llx)", (unsigned long long)addr);
		return -12;
	}
	if (prot == PAGE_NOACCESS)
		return 0;
	i64 r = ph_fixed_private(addr, len, prot);
	return r < 0 ? r : 0;
}

/* a が placeholder か穴の区切りの途中なら、a で 2 つに分ける (ph_lock を持って) */
static void split_at(u64 a)
{
	int i = seg_index(a);
	if (i >= nsegs || segs[i].lo >= a || (segs[i].kind != SEG_PH && segs[i].kind != SEG_HOLE) || grow(1) < 0)
		return;
	if (!VirtualFree((void *)segs[i].lo, a - segs[i].lo, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
		lkr_log("placeholder を分けられません (0x%llx、err %lu)", (unsigned long long)a, GetLastError());
		return;
	}
	memmove(&segs[i + 1], &segs[i], (nsegs - i) * sizeof *segs);
	nsegs++;
	segs[i].hi = a;
	segs[i + 1].lo = a;
}

/* 区切り i の属する予約が全部穴なら、予約ごと解放して表から外す (ph_lock を持って) */
static void release_if_empty(int i)
{
	u64 res = segs[i].res;
	int a = i, b = i + 1;
	while (a > 0 && segs[a - 1].res == res)
		a--;
	while (b < nsegs && segs[b].res == res)
		b++;
	for (int k = a; k < b; k++)
		if (segs[k].kind != SEG_HOLE)
			return;
	u64 L = segs[a].lo, H = segs[b - 1].hi;
	if (b - a > 1 && !VirtualFree((void *)L, H - L, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
		lkr_log("placeholder をまとめられません (0x%llx〜0x%llx、err %lu)", (unsigned long long)L, (unsigned long long)H,
			GetLastError());
		return;
	}
	if (b - a > 1) {
		memmove(&segs[a + 1], &segs[b], (nsegs - b) * sizeof *segs);
		nsegs -= b - a - 1;
		segs[a] = (struct seg){L, H, res, SEG_HOLE};
		b = a + 1;
	}
	if (!VirtualFree((void *)L, 0, MEM_RELEASE)) {
		lkr_log("placeholder を解放できません (0x%llx、err %lu)", (unsigned long long)L, GetLastError());
		return;
	}
	memmove(&segs[a], &segs[b], (nsegs - b) * sizeof *segs);
	nsegs--;
}

/*
 * munmap: 範囲が覆う区切りは穴にする (私有の確保は placeholder に戻す)。私有の確保の一部だけならコミットを
 * 解く。予約の全部が穴になったら解放する。範囲にかかれば 1
 */
int ph_munmap(u64 addr, u64 len)
{
	u64 end = addr + len;
	if (!ph_overlaps(addr, len))
		return 0;
	AcquireSRWLockExclusive(&ph_lock);
	split_at(addr);
	split_at(end);
	for (int i = seg_index(addr); i < nsegs && segs[i].lo < end; i++) {
		struct seg *s = &segs[i];
		int whole = addr <= s->lo && s->hi <= end;
		if (s->kind == SEG_PRIV && whole) {
			if (to_placeholder(s))
				s->kind = SEG_HOLE;
			else
				lkr_log("placeholder に戻せません (0x%llx、err %lu)", (unsigned long long)s->lo, GetLastError());
		} else if (s->kind == SEG_PRIV) {
			u64 a = addr > s->lo ? addr : s->lo, b = end < s->hi ? end : s->hi;
			VirtualFree((void *)a, b - a, MEM_DECOMMIT);
		} else if (s->kind == SEG_PH && whole) {
			s->kind = SEG_HOLE;
		}
	}
	for (u64 at = addr;;) {
		int i = seg_index(at);
		if (i >= nsegs || segs[i].lo >= end)
			break;
		at = segs[i].hi;
		release_if_empty(i);
	}
	ReleaseSRWLockExclusive(&ph_lock);
	return 1;
}

/* オンデマンド読み込みのファイル区画 (lazy == 2): 全体を placeholder として予約し、ydkd が中身を
 * コピーし終えた 4 KiB ページだけを MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) で原子的に公開する */
int ph_demand_ok(void)
{
	return ph_api();
}

void *ph_demand_reserve(u64 len)
{
	if (!ph_api())
		return NULL;
	void *p = lkr_aslr_lo ? va_alloc_lo(GetCurrentProcess(), len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS) : NULL;
	return p ? p
		 : p_VirtualAlloc2(GetCurrentProcess(), NULL, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
				   NULL, 0);
}

/* 同じ placeholder から別々のスレッドが同時にページを切り出すと、VirtualFree (MEM_PRESERVE_PLACEHOLDER) がときどき
 * ERROR_INVALID_ADDRESS で失敗して切り出せず、MapViewOfFile3 も失敗する (ページは予約のまま残り、触ったスレッドに
 * SIGSEGV が行く)。Go のリンカが並列に入力の .a を読むときに起きた。切り出しと写しをプロセスの中で1つずつにする
 * (どちらも ydkd に読ませた後の短い呼び出しなので、待ちは小さい) */
static SRWLOCK demand_map_lock = SRWLOCK_INIT;

int ph_demand_map(HANDLE h, u64 addr, u64 off, u64 len, DWORD prot)
{
	AcquireSRWLockExclusive(&demand_map_lock);
	/* 既に len ちょうどの placeholder なら切り出す所が無く失敗するが、そのまま写せる */
	VirtualFree((void *)addr, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
	int ok = p_MapViewOfFile3(h, GetCurrentProcess(), (void *)addr, off, len, MEM_REPLACE_PLACEHOLDER, prot, NULL,
				  0) != NULL;
	ReleaseSRWLockExclusive(&demand_map_lock);
	return ok;
}

void ph_demand_unmap(u64 base, u64 len)
{
	for (u64 p = base, end = base + len; p < end;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi))
			break;
		u64 rs = mi.RegionSize;
		if (mi.State == MEM_COMMIT)
			UnmapViewOfFile((void *)p);
		else if (mi.State == MEM_RESERVE)
			VirtualFree((void *)p, 0, MEM_RELEASE);
		p += rs;
	}
}

/* a を含む placeholder か穴の区切りの範囲 (/proc/self/maps の ---p)。無ければ 0 */
int ph_span(u64 a, u64 *lo, u64 *hi)
{
	if (!__atomic_load_n(&nsegs, __ATOMIC_RELAXED))
		return 0;
	AcquireSRWLockShared(&ph_lock);
	int i = seg_index(a), r = 0;
	if (i < nsegs && segs[i].lo <= a && (segs[i].kind == SEG_PH || segs[i].kind == SEG_HOLE)) {
		*lo = segs[i].lo;
		*hi = segs[i].hi;
		r = 1;
	}
	ReleaseSRWLockShared(&ph_lock);
	return r;
}
