/*
 * 実行時に作られたコード (Android の ART の JIT) の %gs の命令を書き換える (internal/gs.md の「JIT」)。
 *
 * ART (JitMemoryRegion) は memfd を 4 つの写像で開く。データとコードの全体を読むだけで写し、その後ろ半分 (コード) に
 * 同じファイルの位置のまま MAP_SHARED | MAP_FIXED で RX を重ね (X。shm.c の same_view)、書き込み用の RW の写像を
 * 別の番地に 2 つ作る (コードの W と、データ)。JIT はメソッドを W にヘッダごと書き、X からそのまま実行する
 * (リリースのビルドでは mprotect も無い)。読み込むときに書き換える今までの形 (gs.c) では書き換えるきっかけが無い。
 * ART は書いた後、公開する前に必ず membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE) を呼ぶ (CommitCode)。
 *
 * そこで、X と同じ区画の位置を写した W を、Windows の側で読むだけにしておく。書き込みの例外でそのページに印を付けて
 * 書けるようにし (jit_write_fault。trap.c)、membarrier が来たら印のあるページに始まるメソッドを探して %gs の命令を
 * 書き換え (gs_patch_code)、そのページをまた読むだけに戻す (jit_commit)。
 *
 * メソッドの見分け (ヘッダに見えるだけの 4 バイトを本物と取り違えると、命令の途中を書き換えて壊す):
 * - ART はコードの置き場を dlmalloc (mspace。土台は W) で割り当てる。使用中のチャンクは、頭 (チャンクの +8) に大きさと
 *   CINUSE (2) があり、次のチャンクの頭に PINUSE (1) がある。中身はチャンクの +16 から
 * - 中身の先頭 16 バイトがヘッダの枠 (x86-64 の命令の境界は 16)。最後の 4 バイトが OatQuickMethodHeader
 *   (0x40000000 | CodeInfo までの距離。0x80000000 は should_deoptimize の印)。コードはその後ろ (中身の +16)
 * - ヘッダの距離の先 (CodeInfo) が、同じ memfd のデータの部分 (X の前の、読むだけの写像) を指す。CodeInfo の中身
 *   (code_size) は membarrier の後で書かれる (JitCodeCache::Commit の CommitData) ので読まない
 * 3 つがそろうものを、チャンクの終わりまで走査して書き換える (コードの後ろの余りは実行されない)。書き換えたメソッドは、
 * ART の %gs の命令 (どれも 5 バイト以上) が jmp になっているので、走査し直しても何もしない。解放したところに別の
 * メソッドが置かれても、そのまま走査し直せばよい。
 */
#include <windows.h>
#include <string.h>
#include "runtime.h"

#define MAX_PAIRS 16

struct pair {
	u64 wlo, whi; /* W の中の、X と同じ区画の位置を写した範囲 (ページ境界) */
	u64 xlo, xhi; /* それに当たる X の範囲 */
	u64 dlo;      /* X を重ねたビューの先頭 (データの部分の始まり。CodeInfo はここから xlo の間) */
	int lw;       /* Linux から見て W は書ける (mprotect で読むだけにされたら印を付けない) */
	u8 *dirty;    /* ページごとの印 (1 ページ 1 バイト) */
};

static struct pair pairs[MAX_PAIRS];
static int npairs;
static SRWLOCK lock = SRWLOCK_INIT;
/* jit_pair で見つけて、まだ読むだけにしていない W (jit_pair_flush) */
static struct range {
	u64 lo, hi;
} pend[MAX_PAIRS];
static int npend;
/* jit_commit を走らせているスレッドと、その間に遅延コミットされた範囲 (jit_lazy_committed) */
static volatile DWORD commit_owner;
static struct range late[MAX_PAIRS * 4];
static int nlate;

void jit_pair_flush(void)
{
	if (!__atomic_load_n(&npend, __ATOMIC_RELAXED))
		return;
	struct range r[MAX_PAIRS];
	AcquireSRWLockExclusive(&lock);
	int n = npend;
	memcpy(r, pend, n * sizeof *r);
	npend = 0;
	ReleaseSRWLockExclusive(&lock);
	for (int i = 0; i < n; i++)
		mem_protect_range(r[i].lo, r[i].hi, PAGE_READONLY);
}
static volatile LONG logged;

static void protect_ro(u64 a, u64 len)
{
	DWORD old;
	VirtualProtect((void *)a, len, PAGE_READONLY, &old);
}

/*
 * shm.c: X (実行できる共有の写像を、区画 gid の位置 goff のまま [xaddr, xaddr+len) に重ねた。dlo はそのビューの先頭) と、
 * W (同じ区画の書ける写像 [waddr, waddr+wlen)、位置 woff) の組を見つけた。%gs を使うプロセスだけ見張る
 */
void jit_pair(u64 xaddr, u64 len, u64 goff, u64 dlo, u64 waddr, u64 wlen, u64 woff)
{
	if (!gs_is_active())
		return;
	u64 lo = goff > woff ? goff : woff, hi = goff + len < woff + wlen ? goff + len : woff + wlen;
	if (lo >= hi || ((lo | hi) & (PAGE_SZ - 1)))
		return;
	u64 npg = (hi - lo) / PAGE_SZ;
	u8 *d = VirtualAlloc(NULL, npg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!d)
		return;
	AcquireSRWLockExclusive(&lock);
	if (npairs == MAX_PAIRS) {
		ReleaseSRWLockExclusive(&lock);
		VirtualFree(d, 0, MEM_RELEASE);
		lkr_log("JIT の置き場が多すぎます (%d 個)。それより後の置き場の %%gs の命令は書き換えません", MAX_PAIRS);
		return;
	}
	struct pair *p = &pairs[npairs++];
	*p = (struct pair){waddr + (lo - woff), waddr + (hi - woff), xaddr + (lo - goff), xaddr + (hi - goff), dlo, 1, d};
	struct pair q = *p;
	/* 読むだけにするのは、呼んだ shm.c が錠を放してから (jit_pair_flush)。予約だけの区画 (memfd) のビューは、コミット済みの
	 * 所は今、残りは触ってコミットするときに読むだけにする (sys.c の mem_protect_range が lazy_cs を取る。順番は
	 * lazy_cs → shm.c の lock もあるので、shm.c の lock の下では取らない) */
	if (npend < MAX_PAIRS)
		pend[npend++] = (struct range){q.wlo, q.whi};
	ReleaseSRWLockExclusive(&lock);
	if (lkr_verbose)
		lkr_log("JIT の置き場を見張ります: 書く側 0x%llx-0x%llx、実行する側 0x%llx-0x%llx", (unsigned long long)q.wlo,
			(unsigned long long)q.whi, (unsigned long long)q.xlo, (unsigned long long)q.xhi);
}

/* VEH: 書き込みのアクセス違反 (kind 1) が見張っている W のページなら、印を付けて書けるようにして 1 */
int jit_write_fault(u64 addr, u64 kind)
{
	if (kind != 1 || !npairs)
		return 0;
	int r = 0;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < npairs; i++) {
		struct pair *p = &pairs[i];
		if (addr < p->wlo || addr >= p->whi || !p->lw)
			continue;
		u64 pg = addr & ~(u64)(PAGE_SZ - 1);
		DWORD old;
		if (VirtualProtect((void *)pg, PAGE_SZ, PAGE_READWRITE, &old)) {
			p->dirty[(pg - p->wlo) / PAGE_SZ] = 1;
			r = 1;
		}
		break;
	}
	ReleaseSRWLockExclusive(&lock);
	return r;
}

/*
 * [a, a + n) が読めるか (コミット済み)。予約だけの区画 (memfd) のビューの、まだ誰も書いていないページは予約だけで、読むと
 * 遅延コミットの例外になる。その中から jit_lazy_committed がこの lock を取ろうとして止まるので、読まない (書かれていない
 * ページにメソッドの頭は無い)
 */
static int readable(u64 a, u64 n)
{
	for (u64 p = a & ~(u64)(PAGE_SZ - 1); p < a + n;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
			return 0;
		p = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}

/* c (X の番地) に始まるメソッドなら、コードの長さ。でなければ 0 */
static u64 method_at(const struct pair *p, u64 c)
{
	if (c < p->xlo + 32 || c >= p->xhi)
		return 0;
	u64 chunk = c - 32, head, size;
	if (!readable(chunk + 8, 8) || !readable(c - 4, 4))
		return 0;
	memcpy(&head, (const void *)(chunk + 8), 8);
	size = head & ~7ull;
	if (!(head & 2) || (size & 15) || size < 48 || size > p->xhi - chunk)
		return 0;
	if (chunk + size + 16 <= p->xhi) {
		u64 next;
		if (!readable(chunk + size + 8, 8))
			return 0;
		memcpy(&next, (const void *)(chunk + size + 8), 8);
		if (!(next & 1))
			return 0;
	}
	u32 hdr;
	memcpy(&hdr, (const void *)(c - 4), 4);
	u64 off = hdr & 0x3fffffffu;
	if (!(hdr & 0x40000000u) || !off || off > c - p->dlo)
		return 0;
	u64 ci = c - off;
	if (ci < p->dlo || ci >= p->xlo)
		return 0;
	/* コードの長さはチャンクの終わりまで (使用中のチャンクの中身は、次のチャンクの prev_foot の 8 バイトまで)。CodeInfo
	 * (code_size を持つ) は membarrier の後で書かれる (JitCodeCache::Commit の CommitData) ので、まだ読めない。
	 * コードの後ろの余りも走査するが、そこは実行されない */
	return chunk + size + 8 - c;
}

/* membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE): 書かれたページに始まるメソッドの %gs の命令を書き換える */
void jit_commit(void)
{
	if (!npairs)
		return;
	size_t pages = 0, methods = 0, done = 0;
	/* 順番は lock → patch_lock (gs.c の書き換えとトランポリンの置き場。patch_lock の中から lock は取らない) */
	AcquireSRWLockExclusive(&lock);
	__atomic_store_n(&commit_owner, GetCurrentThreadId(), __ATOMIC_RELEASE);
	elf_fork_lock(1);
	for (int i = 0; i < npairs; i++) {
		struct pair *p = &pairs[i];
		u64 npg = (p->whi - p->wlo) / PAGE_SZ;
		for (u64 k = 0; k < npg; k++) {
			if (!p->dirty[k])
				continue;
			pages++;
			u64 x = p->xlo + k * PAGE_SZ;
			for (u64 c = x; c < x + PAGE_SZ; c += 16) {
				u64 cs = method_at(p, c);
				if (cs) {
					methods++;
					done += gs_patch_code(c, cs);
				}
			}
			p->dirty[k] = 0;
			if (p->lw)
				protect_ro(p->wlo + k * PAGE_SZ, PAGE_SZ);
		}
	}
	/* 調べもの (ydkd -v -v): チャンクを頭から全部たどり、使用中のメソッドに書き換えていない %gs の命令が残っていないか。
	 * メソッドと見なかった使用中のチャンクに %gs の命令に見えるものがあれば、それも出す (見分けの漏れ) */
	for (int i = 0; i < npairs && lkr_verbose >= 2; i++) {
		struct pair *p = &pairs[i];
		size_t nch = 0, nmeth = 0, left = 0;
		for (u64 ch = p->xlo; ch + 16 <= p->xhi;) {
			u64 head;
			if (!readable(ch + 8, 8))
				break;
			memcpy(&head, (const void *)(ch + 8), 8);
			u64 sz = head & ~7ull;
			if (!sz || (sz & 15) || ch + sz > p->xhi)
				break;
			nch++;
			u64 c = ch + 32, cs = (head & 2) ? method_at(p, c) : 0;
			if ((head & 2) && !cs && ch > p->xlo && sz > 16) {
				/* 使用中なのにメソッドと見なかったチャンク: 中身に %gs の命令に見えるものがあるか */
				u64 first = 0;
				size_t n = gs_count_code(ch + 16, sz - 8, &first);
				static volatile LONG nu;
				if (n && InterlockedIncrement(&nu) <= 20) {
					u32 h;
					memcpy(&h, (const void *)(c - 4), 4);
					lkr_log("JIT の調べ: メソッドと見なかった使用中のチャンク 0x%llx (大きさ 0x%llx、ヘッダ %08x) に %%gs に見えるものが %zu 個",
						(unsigned long long)ch, (unsigned long long)sz, h, n);
				}
			}
			if (cs) {
				nmeth++;
				u64 first = 0;
				size_t n = gs_count_code(c, cs, &first);
				if (n) {
					left += n;
					static volatile LONG nl;
					if (InterlockedIncrement(&nl) <= 20)
						lkr_log("JIT の調べ: 書き換えていない %%gs が %zu 個 (メソッド 0x%llx、大きさ 0x%llx、最初 +0x%llx、印 %d)", n,
							(unsigned long long)c, (unsigned long long)cs, (unsigned long long)(first - c),
							(int)p->dirty[(c - p->xlo) / PAGE_SZ]);
				}
			}
			ch += sz;
		}
		static volatile LONG na;
		if (InterlockedIncrement(&na) <= 30 || left)
			lkr_log("JIT の調べ: チャンク %zu、メソッド %zu、残り %zu", nch, nmeth, left);
	}
	elf_fork_lock(0);
	__atomic_store_n(&commit_owner, 0, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&lock);
	/* jit_commit の中で遅延コミットされた範囲 (readable で避けているので、ふつうは無い) を、lock を放してから扱う */
	for (;;) {
		u64 lo, hi;
		AcquireSRWLockExclusive(&lock);
		int n = nlate;
		if (n) {
			nlate--;
			lo = late[nlate].lo, hi = late[nlate].hi;
		}
		ReleaseSRWLockExclusive(&lock);
		if (!n)
			break;
		jit_lazy_committed(lo, hi);
	}
	if (lkr_verbose >= 2 || (lkr_verbose && InterlockedIncrement(&logged) <= 8))
		lkr_log("JIT: 書かれたページ %zu、メソッド %zu、%%gs の命令 %zu 個を書き換えました", pages, methods, done);
}

/* do_mprotect: W を Linux から見て書けるか読むだけかにした。書けるなら、見張りのため Windows の側は読むだけに戻す */
void jit_mprotect(u64 addr, u64 len, DWORD wprot)
{
	if (!npairs)
		return;
	int w = wprot == PAGE_READWRITE || wprot == PAGE_EXECUTE_READWRITE;
	u64 rlo[MAX_PAIRS], rhi[MAX_PAIRS];
	int nr = 0;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < npairs; i++) {
		struct pair *p = &pairs[i];
		if (addr >= p->whi || addr + len <= p->wlo)
			continue;
		p->lw = w;
		if (w)
			rlo[nr] = p->wlo, rhi[nr++] = p->whi;
	}
	ReleaseSRWLockExclusive(&lock);
	for (int i = 0; i < nr; i++)
		mem_protect_range(rlo[i], rhi[i], PAGE_READONLY);
}

/*
 * sys.c の mem_lazy_fault: 予約だけの区画のビューで [lo, hi) をコミットした。同じ区画を写す W にも、そのページが W を写した
 * ときの保護 (書ける) で現れ、見張りが外れる。X か W にかかる組の W のページを読むだけに戻し、印を付ける (コミットから
 * 戻すまでの間に W に書かれていても、membarrier で走査する)
 */
void jit_lazy_committed(u64 lo, u64 hi)
{
	if (!npairs)
		return;
	if (__atomic_load_n(&commit_owner, __ATOMIC_ACQUIRE) == GetCurrentThreadId()) {
		/* jit_commit が lock を持ったまま読んだ所 (SRW は同じスレッドでも取り直せない): 後で扱う。lock は持っている */
		if (nlate < MAX_PAIRS * 4)
			late[nlate++] = (struct range){lo, hi};
		return;
	}
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < npairs; i++) {
		struct pair *p = &pairs[i];
		if (!p->lw)
			continue;
		u64 a = 0, b = 0; /* W の中の範囲 */
		if (lo < p->xhi && p->xlo < hi) {
			a = p->wlo + ((lo > p->xlo ? lo : p->xlo) - p->xlo);
			b = p->wlo + ((hi < p->xhi ? hi : p->xhi) - p->xlo);
		} else if (lo < p->whi && p->wlo < hi) {
			a = lo > p->wlo ? lo : p->wlo;
			b = hi < p->whi ? hi : p->whi;
		}
		a &= ~(u64)(PAGE_SZ - 1);
		for (u64 pg = a; pg < b; pg += PAGE_SZ) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery((void *)pg, &mi, sizeof mi) || mi.State != MEM_COMMIT)
				continue;
			protect_ro(pg, PAGE_SZ);
			p->dirty[(pg - p->wlo) / PAGE_SZ] = 1;
		}
	}
	ReleaseSRWLockExclusive(&lock);
}

/* shm.c: [addr, addr+len) のビューを外した。それにかかる組を忘れる */
void jit_forget(u64 addr, u64 len)
{
	if (!npairs)
		return;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < npairs;) {
		struct pair *p = &pairs[i];
		if ((addr < p->whi && p->wlo < addr + len) || (addr < p->xhi && p->xlo < addr + len)) {
			VirtualFree(p->dirty, 0, MEM_RELEASE);
			pairs[i] = pairs[--npairs];
		} else {
			i++;
		}
	}
	ReleaseSRWLockExclusive(&lock);
}
