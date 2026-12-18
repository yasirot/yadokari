/*
 * プロセスをまたいで共有するメモリ (Phase 3)。
 *
 * MAP_SHARED の匿名メモリ、ファイルの MAP_SHARED、SysV の共有メモリ (shmat) は、どれも ydkd が作る
 * ページファイル裏付けの区画 (Windows のセクション) を写して表す (lk_shm_get)。
 * - 匿名: 写した区画は fork で子にも共有のまま引き継がれる (RtlCloneUserProcess)
 * - ファイル: ydkd がファイル (デバイスと i ノード) ごとに区画を作り、最初に作ったときにファイルの中身を
 *   読み込む。同じファイルを写すプロセスどうしは同じ区画を共有する。ファイルへの write などは ydkd が
 *   区画にもコピーする (bbolt のように写像で読んで pwrite で書くものが動く)。書き込める写像に書き込んだ内容は、
 *   msync と munmap のとき (と、どのプロセスも写さなくなったとき。ydkd) にファイルへ書き戻す (ydkd が
 *   区画とファイルを比べ、違うページだけを書く)。Linux と違い、それまでは read からは見えない
 * - SysV: ydkd が shmid ごとに区画を持ち (LKL が区画を消すまで)、shmget / shmctl は LKL が扱う。写している間は
 *   ydkd が LKL に attach を数えさせるので、shmdt と munmap で外したら知らせる (lk_shm_detached)
 *
 * Windows の写像は 64KB 境界からしか置けないので、ファイルの位置が 64KB の倍数でなければ手前から写し、
 * 途中の番地を返す。MAP_FIXED は空いている範囲か、丸ごと外せる範囲か、placeholder の予約の中 (ph.c) か、PROT_NONE の
 * 写像の予約 (ph_reserve_split) の途中 (shm_mmap_split。ここは 4KB 境界でよい) だけ。
 *
 * 共有の写像の上の futex (FUTEX_PRIVATE_FLAG なし) は、区画の番号と位置を鍵にして ydkd で待つ
 * (futex.c)。
 */
#include <windows.h>
#include <string.h>
#include "runtime.h"

#define E(x) (-(i64)(x))
#define EINVAL_ 22
#define ENOMEM_ 12
#define EACCES_ 13
#define ENOSYS_ 38
#define MAP_FIXED_ 0x10
#define MAP_ANONYMOUS_ 0x20
#define MAP_FIXED_NOREPLACE_ 0x100000
#define GRAN 0x10000ull
/* 読むだけのファイルの MAP_PRIVATE を共有の区画で写したもの (shm_mmap_private)。表の kind だけに使う */
#define SHM_PRIV 100

struct shmap {
	u64 addr, len;   /* Linux から見える範囲 */
	u64 base;        /* 写像の先頭 (UnmapViewOfFile に渡す) */
	u64 gid, goff;   /* 区画の番号と、addr の区画の中の位置 */
	int kind;
	/* ファイルと SysV の区画のハンドル。写している間は持つ (継承可能にしてあるので fork した子も持つ)。
	 * ydkd はハンドルの数で、写しているプロセスが残っているかを見る (ファイルは同じファイルを写すプロセスに
	 * 同じ区画を渡すため、SysV は LKL に attach を数えさせるため) */
	HANDLE h;
	int w; /* ファイルの写像で、書き込める (書き戻す) */
	/* SHM_PRIV: 区画を作ったときのファイルの大きさ (区画の中のその先は 0)。書き込み時コピーにしたことのある範囲
	 * (そのプロセスの私有になったページがあるかもしれない。nw 個、入り切らなければ wall) */
	u64 fsize;
	u64 wlo[8], whi[8];
	int nw, wall;
	/* 共有の写像で、後から書けるようにできない (Linux の VM_MAYWRITE が無い。読むだけの fd か、書き込みを封印した
	 * memfd。sys.c の do_mmap が shm_set_nowrite で立て、do_mprotect が shm_nowrite で見る) */
	int nowrite;
	/* 私有の予約の途中を placeholder に戻して置いたビュー (SHM_PRIV は shm_mmap_private_split、共有の写像は
	 * shm_mmap_split)。base は addr と同じで、64KB 境界とは限らない。外すときと私有のメモリに替えるときは、範囲を私有の
	 * 予約に戻す (ph_unsplit_view)。戻す長さは置いたときの長さ phlen (mremap で縮めても len だけが変わる) */
	int phv;
	u64 phlen;
	/* same_view で途中を実行できるようにした範囲 (ART の JIT のコード。jit.c が同じ区画の書けるビューと組にする) */
	u64 xlo, xhi;
	/* 予約だけで作った区画 (ydkd/shm.c の new_section の lazy) のビュー。範囲は遅延の範囲 (sys.c の mem_lazy_view) で、
	 * 触ったページを Linux の保護でコミットする。同じ区画のほかのビューやプロセスがコミットしたページは、このビューを写した
	 * ときの保護 (読み書き実行) で現れる (Windows の動き。exp/secres.c)。Linux なら読むだけの写像への書き込みは SIGSEGV
	 * だが、そのページがほかから先にコミットされていると書けてしまう (互換性を優先して受け入れている) */
	int lazy;
	int dph;   /* lazy == 2 で placeholder 予約 + 4 KiB 単位 MapViewOfFile3 を使ったビュー */
	int hnext; /* map_ht ハッシュ鎖 (addr での O(1) 検索) */
};

/* 予約の途中に置いたビューを私有の予約に戻す長さ */
static u64 ph_len(const struct shmap *m)
{
	return m->phlen ? m->phlen : m->len;
}

/* 実行できる範囲 [xlo, xhi) を持つビュー x と、同じ区画の書けるビュー w が区画の同じ位置を写していれば、jit.c に組を
 * 知らせる (lock の下) */
static void jit_match(const struct shmap *x, const struct shmap *w)
{
	if (x->xhi <= x->xlo || !w->w || w->gid != x->gid)
		return;
	u64 xoff = x->goff + (x->xlo - x->addr);
	if (w->goff < xoff + (x->xhi - x->xlo) && xoff < w->goff + w->len)
		jit_pair(x->xlo, x->xhi - x->xlo, xoff, x->addr, w->addr, w->len, w->goff);
}

/*
 * 表は Linux の vm.max_map_count の既定 (65530) まで持てる。前は 4096 個の静的な配列で、Go の runtime の
 * TestMemmoveOverflow (同じファイルの 64KB を 49152 回 MAP_SHARED で写す) が 4094 個目で ENOMEM になった。
 * 静的な配列のまま広げると ydkproc ごとに 13MB をコミットするので、アドレスだけを予約して使う分だけコミットする
 * (配列は動かないので、指している所はそのまま使える。fork の子はメモリの複製で同じものを持つ)
 */
#define MAX_MAPS 65536
#define MAP_HT_SIZE 4096
static struct shmap *maps;
static u64 maps_committed; /* コミット済みのバイト数 */
static int nmaps;
static int npriv; /* kind == SHM_PRIV の個数 */
static int map_ht[MAP_HT_SIZE];
static int map_ht_init;
static SRWLOCK lock = SRWLOCK_INIT;

static unsigned map_ht_bucket(u64 addr)
{
	u64 h = (addr >> 12) * 11400714819323198485ull;
	return (unsigned)(h >> 52) & (MAP_HT_SIZE - 1);
}

static void map_ht_ensure(void)
{
	if (!map_ht_init) {
		for (int i = 0; i < MAP_HT_SIZE; i++)
			map_ht[i] = -1;
		map_ht_init = 1;
	}
}

static void map_ht_add(int idx)
{
	map_ht_ensure();
	unsigned b = map_ht_bucket(maps[idx].addr);
	maps[idx].hnext = map_ht[b];
	map_ht[b] = idx;
}

static void map_ht_del(int idx, u64 addr)
{
	if (!map_ht_init)
		return;
	int *pp = &map_ht[map_ht_bucket(addr)];
	while (*pp >= 0) {
		if (*pp == idx) {
			*pp = maps[idx].hnext;
			return;
		}
		pp = &maps[*pp].hnext;
	}
}

static int map_ht_find(u64 addr, u64 len)
{
	if (!map_ht_init)
		return -1;
	for (int i = map_ht[map_ht_bucket(addr)]; i >= 0; i = maps[i].hnext)
		if (maps[i].addr == addr && maps[i].len == len)
			return i;
	return -1;
}

/* maps[n] を使えるようにする (lock を排他で持って)。できなければ 0 */
static int maps_room(int n)
{
	u64 need = (u64)(n + 1) * sizeof(struct shmap);
	if (!maps) {
		maps = VirtualAlloc(NULL, (u64)MAX_MAPS * sizeof(struct shmap), MEM_RESERVE, PAGE_READWRITE);
		if (!maps)
			return 0;
	}
	if (need <= maps_committed)
		return 1;
	u64 to = (need + 0xffff) & ~0xffffull;
	if (!VirtualAlloc((u8 *)maps + maps_committed, to - maps_committed, MEM_COMMIT, PAGE_READWRITE))
		return 0;
	maps_committed = to;
	return 1;
}

static void forget(int i)
{
	if (maps[i].kind == SHM_PRIV)
		npriv--;
	map_ht_del(i, maps[i].addr);
	if (maps[i].h)
		CloseHandle(maps[i].h);
	int last = --nmaps;
	if (i != last) {
		map_ht_del(last, maps[last].addr);
		maps[i] = maps[last];
		map_ht_add(i);
	}
}

/* placeholder の中のビュー (ph.c) は placeholder に戻す */
static void unmap_view(u64 base)
{
	if (!ph_unmap_view(base))
		UnmapViewOfFile((void *)base);
}

/* MAP_FIXED で placeholder の中に置く前に、[p, p+len) に収まるビューを外す */
static void ph_room(u64 p, u64 len)
{
	for (int i = 0; i < nmaps;)
		if (maps[i].base >= p && maps[i].addr + maps[i].len <= p + len) {
			unmap_view(maps[i].base);
			jit_forget(maps[i].addr, maps[i].len);
			elf_forget(maps[i].addr, maps[i].len);
			forget(i);
		} else {
			i++;
		}
}

/* MAP_FIXED: [p, p+len) を空ける。外せなければ -1 */
static int make_room(u64 p, u64 len)
{
	for (int i = 0; i < nmaps; i++)
		if (maps[i].base == p) {
			/* 予約の途中に置いたビューは私有の予約に戻す (その割り当てが範囲の中なら下で解放する) */
			if (maps[i].phv)
				ph_unsplit_view(p, ph_len(&maps[i]));
			else
				UnmapViewOfFile((void *)p);
			jit_forget(maps[i].addr, maps[i].len);
			elf_forget(maps[i].addr, maps[i].len);
			forget(i);
			break;
		}
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery((void *)p, &mi, sizeof mi))
		return -1;
	if (mi.State == MEM_FREE)
		return 0;
	if ((u64)mi.AllocationBase != p || mi.Type != MEM_PRIVATE)
		return -1;
	/* 割り当て全体が範囲の中にあれば解放する */
	u64 q = p;
	while (VirtualQuery((void *)q, &mi, sizeof mi) && (u64)mi.AllocationBase == p && mi.State != MEM_FREE)
		q += mi.RegionSize;
	if (q > p + len)
		return -1;
	elf_forget(p, q - p);
	mem_lazy_forget(p, q - p); /* 遅延コミットの範囲 (sys.c) だったら外す */
	return VirtualFree((void *)p, 0, MEM_RELEASE) ? 0 : -1;
}

/* 区画を写して表に入れる。返り値は Linux から見える番地か負のエラー */
static int writable(DWORD wprot)
{
	return wprot == PAGE_READWRITE || wprot == PAGE_EXECUTE_READWRITE;
}

static int exec_prot(DWORD wprot)
{
	return wprot == PAGE_EXECUTE || wprot == PAGE_EXECUTE_READ || wprot == PAGE_EXECUTE_READWRITE ||
	       wprot == PAGE_EXECUTE_WRITECOPY;
}

static i64 map_section(HANDLE h, u64 gid, u64 size, u64 off, u64 len, u64 want, DWORD wprot, int kind, u64 fsize)
{
	int lazy = (int)lk_shm_lazy(); /* 0: 通常、1: 予約のみ (0 埋め)、2: オンデマンド読み込み (LK_SHM_FAULT) */
	int nowrite = (kind == LK_SHM_FILE) ? (int)lk_shm_nowrite() : 0;
	/* オンデマンド区画 (lazy == 2): placeholder 予約 + 4 KiB MapViewOfFile3 でゼロページ競合を完全に防ぐ */
	if (lazy == 2 && !want && kind == LK_SHM_FILE && !writable(wprot) && !exec_prot(wprot) &&
	    !(off & (PAGE_SZ - 1)) && off + len <= size && ph_demand_ok()) {
		u8 *p = ph_demand_reserve(len);
		if (p) {
			AcquireSRWLockExclusive(&lock);
			if (nmaps == MAX_MAPS || !maps_room(nmaps)) {
				ReleaseSRWLockExclusive(&lock);
				ph_demand_unmap((u64)p, len);
				CloseHandle(h);
				return E(ENOMEM_);
			}
			int idx = nmaps++;
			maps[idx] = (struct shmap){(u64)p, len, (u64)p, gid, off, kind, h, 0, fsize};
			maps[idx].lazy = 2;
			maps[idx].dph = 1;
			maps[idx].nowrite = nowrite;
			map_ht_add(idx);
			ReleaseSRWLockExclusive(&lock);
			if (off == 0 && len >= PAGE_SZ && wprot != PAGE_NOACCESS)
				ph_demand_map(h, (u64)p, 0, PAGE_SZ, wprot);
			mem_demand_view((u64)p, (u64)p + len, wprot, gid, off, h);
			return (i64)p;
		}
	}
	u64 voff = off & ~(GRAN - 1), delta = off - voff, vlen = delta + len;
	if (voff + vlen > size) {
		/* Windows のファイルのまま写す区画 (ydkd の hfile_section) は大きさがファイルの大きさちょうどで、ビューも
		 * それを越えて写せない。最後のページの途中で終わるなら、そこまで写す (ビューはページの終わりまであり、
		 * ファイルの終わりより先は 0) */
		if (!(size & (PAGE_SZ - 1)) || voff + vlen > PAGE_UP(size) || voff >= size) {
			CloseHandle(h);
			return E(ENOMEM_);
		}
		vlen = size - voff;
	}
	void *at = NULL;
	/* placeholder の予約の中 (ph.c) はページ境界でよい */
	int inph = want && ph_overlaps(want - delta, delta + len);
	if (want) {
		if ((want - delta) & ((inph ? PAGE_SZ : GRAN) - 1)) {
			lkr_log("共有のマップを 64KB 境界でない番地 0x%llx に置けません", (unsigned long long)want);
			CloseHandle(h);
			return E(ENOMEM_);
		}
		at = (void *)(want - delta);
	}
	if (inph && vlen != delta + len) {
		/* placeholder の中は丸ごと置き換えるので、ページの途中までのビューは置けない (MAP_FIXED には LK_SHM_DIRECT を
		 * 付けないので来ない) */
		CloseHandle(h);
		return E(ENOMEM_);
	}
	AcquireSRWLockExclusive(&lock);
	if (inph)
		ph_room((u64)at, delta + len);
	else if (at && make_room((u64)at, delta + len) < 0) {
		ReleaseSRWLockExclusive(&lock);
		lkr_log("共有のマップを 0x%llx に置けません (使われています)", (unsigned long long)want);
		CloseHandle(h);
		return E(ENOMEM_);
	}
	int ph_ro = 0;
	int hfile_ro = !inph && (((gid >> 60) == 4 /* GID_HFILE */) || lazy == 2 || (kind == LK_SHM_FILE && nowrite)) &&
		       !writable(wprot) && !exec_prot(wprot);
	u8 *p;
	int ro_only = 0;
	/* 番地の指定が無ければ ASLR の下限より上に置く (ph.c の aslr_pick。置けなければ Windows に任せてやり直す) */
	void *pick = at ? NULL : aslr_pick(vlen);
again:
	if (pick)
		at = pick;
	if (hfile_ro) {
		p = MapViewOfFileEx(h, FILE_MAP_READ, (DWORD)(voff >> 32), (DWORD)voff, vlen, at);
		ro_only = p != NULL;
	} else {
		p = inph ? ph_map_view(h, voff, (u64)at, delta + len, &ph_ro)
			 : MapViewOfFileEx(h, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, (DWORD)(voff >> 32), (DWORD)voff,
					   vlen, at);
		/* 読むだけで開いたファイルと、書けない SysV の共有メモリは、ydkd が読むだけのハンドルをくれる */
		if (!p && !inph && GetLastError() == ERROR_ACCESS_DENIED) {
			p = MapViewOfFileEx(h, FILE_MAP_READ | FILE_MAP_EXECUTE, (DWORD)(voff >> 32), (DWORD)voff, vlen, at);
			/* 実行できない区画 (Windows のファイルを実行の権限で開き直せなかったとき。hostfs.c の h_map)。読むと実行で写すと
			 * ERROR_INVALID_PARAMETER (87) になる (ERROR_ACCESS_DENIED ではない) */
			if (!p && !exec_prot(wprot))
				p = MapViewOfFileEx(h, FILE_MAP_READ, (DWORD)(voff >> 32), (DWORD)voff, vlen, at);
			ro_only = p != NULL;
		} else if (p && inph) {
			ro_only = ph_ro;
		}
	}
	if (!p && pick) {
		pick = NULL;
		at = NULL;
		goto again;
	}
	DWORD err = GetLastError();
	if (ro_only && writable(wprot)) {
		/* 書く写像を頼んだのに書けない (Linux の shmat も、書く権限が無ければ EACCES) */
		unmap_view((u64)p);
		CloseHandle(h);
		ReleaseSRWLockExclusive(&lock);
		return E(EACCES_);
	}
	HANDLE keep = (kind != LK_SHM_ANON && !(kind == LK_SHM_FILE && (gid >> 60) == 4 /* GID_HFILE */)) ? h : NULL;
	if (!keep)
		CloseHandle(h);
	if (!p || nmaps == MAX_MAPS || !maps_room(nmaps)) {
		if (p)
			unmap_view((u64)p);
		if (keep)
			CloseHandle(keep);
		ReleaseSRWLockExclusive(&lock);
		lkr_log("セクションをマップできません (err %lu)", err);
		return E(ENOMEM_);
	}
	DWORD old;
	if (!lazy) {
		if (delta)
			VirtualProtect(p, delta, PAGE_NOACCESS, &old);
		if (!(hfile_ro && wprot == PAGE_READONLY))
			VirtualProtect(p + delta, len, wprot, &old);
	}
	int idx = nmaps++;
	maps[idx] = (struct shmap){(u64)p + delta, len, (u64)p, gid, off, kind, keep,
				   kind == LK_SHM_FILE && writable(wprot), fsize};
	maps[idx].lazy = lazy;
	maps[idx].nowrite = nowrite;
	if (kind == SHM_PRIV)
		npriv++;
	map_ht_add(idx);
	ReleaseSRWLockExclusive(&lock);
	if (lazy == 2) {
		/* オンデマンド読み込みのファイル区画 (placeholder 非対応環境向けのフォールバック) */
		if (delta)
			mem_protect_range((u64)p, (u64)p + delta, PAGE_NOACCESS);
		mem_demand_view((u64)p + delta, (u64)p + delta + len, wprot, gid, off, NULL);
	} else if (lazy) {
		/* 予約だけのページには保護を付けられないので、遅延の範囲にする (sys.c。lazy_cs はこの lock の外で取る)。
		 * 読むだけのファイルの MAP_PRIVATE (SHM_PRIV) は、書き込み時コピーや私有のメモリへの置き換え (privatize) が
		 * 中身を読むので全部コミットする */
		if (delta)
			mem_protect_range((u64)p, (u64)p + delta, PAGE_NOACCESS);
		mem_lazy_view((u64)p + delta, (u64)p + delta + len, wprot, kind == SHM_PRIV);
	}
	if (kind == LK_SHM_FILE && writable(wprot)) {
		int matched = 0;
		AcquireSRWLockExclusive(&lock);
		for (int i = 0; i < nmaps; i++)
			if (maps[i].base == (u64)p && maps[i].w) {
				for (int j = 0; j < nmaps; j++)
					if (j != i) {
						jit_match(&maps[j], &maps[i]);
						matched = 1;
					}
				break;
			}
		ReleaseSRWLockExclusive(&lock);
		if (matched)
			jit_pair_flush();
	}
	return (i64)(p + delta);
}

/*
 * MAP_FIXED で、同じ区画を写しているビューの途中に、同じ区画の位置をそのまま写し直すとき (中身は同じ)。ART の JIT の
 * 置き場 (JitMemoryRegion::Initialize) は、memfd のデータとコードの全体を読むだけで写してから、後ろ半分 (コード) に
 * 同じファイルの位置のまま MAP_SHARED | MAP_FIXED で RX を重ねる (MemMap::RemapAtEnd)。ビューの途中は置き換えられない
 * ので、保護だけを変える。できたら 1 (表は前のビューのまま。後で一部だけを munmap しても外さない)
 */
static int same_view(u64 want, u64 len, u64 gid, u64 off, DWORD wprot)
{
	int r = 0;
	/* 予約だけの区画のビューは、保護を遅延の表を通して変える (コミット済みの所は今。lazy_cs は lock の外で取る) */
	int lazy = 0;
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nmaps && !lazy; i++) {
		struct shmap *m = &maps[i];
		lazy = m->lazy && m->kind == LK_SHM_FILE && m->gid == gid && want >= m->addr && want + len <= m->addr + m->len &&
		       m->goff + (want - m->addr) == off;
	}
	ReleaseSRWLockShared(&lock);
	if (lazy)
		mem_protect_range(want, want + len, wprot);
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps; i++) {
		struct shmap *m = &maps[i];
		if (m->kind != LK_SHM_FILE || m->gid != gid || want < m->addr || want + len > m->addr + m->len ||
		    m->goff + (want - m->addr) != off)
			continue;
		DWORD old;
		if (lazy || VirtualProtect((void *)want, len, wprot, &old)) {
			if (writable(wprot))
				m->w = 1;
			if (exec_prot(wprot) && !writable(wprot)) {
				m->xlo = want;
				m->xhi = want + len;
				for (int j = 0; j < nmaps; j++)
					if (j != i)
						jit_match(m, &maps[j]);
			}
			r = 1;
		}
		break;
	}
	ReleaseSRWLockExclusive(&lock);
	jit_pair_flush();
	return r;
}

i64 shm_mmap(u64 addr, u64 len, DWORD wprot, i64 flags, i64 fd, i64 off)
{
	int anon = (flags & MAP_ANONYMOUS_) != 0;
	if (!anon && (off & (PAGE_SZ - 1)))
		return E(EINVAL_);
	HANDLE h;
	u64 gid, size;
	u64 want = (flags & (MAP_FIXED_ | MAP_FIXED_NOREPLACE_)) ? addr : 0;
	/* 読むだけのデータの写像は、hostfs のファイルなら Windows のファイルのまま写してよい (LK_SHM_DIRECT) */
	int kind = writable(wprot) ? LK_SHM_FILE_W : LK_SHM_FILE;
	if (kind == LK_SHM_FILE && !exec_prot(wprot) && !want)
		kind |= LK_SHM_DIRECT;
	i64 r = anon ? lk_shm_get(LK_SHM_ANON, (i64)len, 0, &h, &gid, &size)
		     : lk_shm_get(kind, fd, off + (i64)len, &h, &gid, &size);
	if (r < 0)
		return r;
	if ((flags & MAP_FIXED_NOREPLACE_) && want) {
		MEMORY_BASIC_INFORMATION mi;
		if (VirtualQuery((void *)want, &mi, sizeof mi) && mi.State != MEM_FREE) {
			CloseHandle(h);
			return E(17); /* EEXIST */
		}
	}
	if (want && !anon && (flags & MAP_FIXED_) && same_view(want, len, gid, (u64)off, wprot)) {
		CloseHandle(h);
		return (i64)want;
	}
	return map_section(h, gid, size, anon ? 0 : (u64)off, len, want, wprot, anon ? LK_SHM_ANON : LK_SHM_FILE, 0);
}

/*
 * 読むだけのファイルの MAP_PRIVATE (sys.c の do_mmap が選ぶ: 書き込みも実行も無く、MAP_FIXED でなく、大きいもの)。
 * いままでは中身を読み込んだ私有のコピーで、プロセスごと (fork の子も) にコミットを数えていた (Firefox の omni.ja は
 * 2 つで 108MB、タブのプロセスごと)。ydkd のファイルの区画 (MAP_SHARED と同じもの。ファイルへの write も写る) を、
 * fd が O_RDWR でも読むだけのハンドル (LK_SHM_FILE_RO) で写す。読むだけのハンドルのビューは VirtualProtect で
 * 書けるようにできない (乗っ取られたプロセスでも区画を書き換えられない)。mprotect で書けるようにしたら書き込み時
 * コピー (PAGE_WRITECOPY) にし、書いたページだけをそのプロセスの私有にする (shm_priv_prot)。書き戻しはしない。
 * 失敗したら負を返し、呼んだ側が今まで通り私有のコピーを作る。direct なら (ELF でも実行でもないデータ)、hostfs の
 * ファイルは Windows のファイルのまま写してよい (LK_SHM_DIRECT。hostfs のファイルはほかの区画にはしない)
 */
static DWORD cow_prot(DWORD w);
static int priv_find(u64 addr, u64 len);

i64 shm_mmap_private(u64 len, DWORD wprot, i64 fd, i64 off, int direct)
{
	if (off & (PAGE_SZ - 1))
		return E(EINVAL_);
	/* 書ける写像 (sys.c はデータのファイルだけを渡す。hostfs なら Windows のファイルのまま、ほかはコピーの区画) は
	 * 書き込み時コピーにする */
	int cow = writable(wprot);
	if (cow && !direct)
		return E(ENOSYS_);
	HANDLE h;
	u64 gid, size;
	i64 r = lk_shm_get(LK_SHM_FILE_RO | (direct && !exec_prot(wprot) ? LK_SHM_DIRECT : 0), fd, off + (i64)len, &h,
			   &gid, &size);
	if (r < 0)
		return r;
	r = map_section(h, gid, size, (u64)off, len, 0, cow ? cow_prot(wprot) : wprot, SHM_PRIV, lk_shm_fsize());
	if (r >= 0 && cow) {
		/* 全体が私有になりうる (shm_priv_overlay は中身が区画と同じとみなさない)。書き込み時コピーにできなかった
		 * (コミットが足りないなど) なら、書くと落ちるので外して断る (呼んだ側が私有のコピーにする) */
		MEMORY_BASIC_INFORMATION mi;
		AcquireSRWLockExclusive(&lock);
		int i = priv_find((u64)r, len);
		if (i >= 0)
			maps[i].wall = 1;
		ReleaseSRWLockExclusive(&lock);
		if (!VirtualQuery((void *)r, &mi, sizeof mi) || mi.Protect != cow_prot(wprot)) {
			shm_munmap((u64)r, len);
			return E(ENOMEM_);
		}
	}
	return r;
}

/* shm_mmap_private を空いている番地 addr (64KB 境界) に置く (elf.c が ET_EXEC の実行ファイルを写す。sys.c の sys_mmap_view_at) */
i64 shm_mmap_private_at(u64 addr, u64 len, DWORD wprot, i64 fd, i64 off)
{
	if ((off & (PAGE_SZ - 1)) || !addr)
		return E(EINVAL_);
	HANDLE h;
	u64 gid, size;
	i64 r = lk_shm_get(LK_SHM_FILE_RO, fd, off + (i64)len, &h, &gid, &size);
	if (r < 0)
		return r;
	return map_section(h, gid, size, (u64)off, len, addr, wprot, SHM_PRIV, lk_shm_fsize());
}

/*
 * shm_mmap_private を、私有の割り当て (sys.c が PROT_NONE の写像に作る ph_reserve_split の予約) の途中の
 * [addr, addr+len) に置く (sys.c の seg_view)。Android の linker (bionic) はライブラリの全体を PROT_NONE で予約してから
 * 各セグメントを MAP_FIXED で写し、ART も oat と vdex を予約の中に写す。ふつうのビューは予約の途中に置けないので、
 * その範囲だけを placeholder に戻して (ph_split) ビューに置き換える (ph_split_view)。範囲の前と後ろは別の割り当てに
 * なる。区画をもらってから戻すので、戻してから置くまでの間は短い (その間に fork すると、子は範囲を placeholder のまま
 * 受け継ぐ)。置き換えられない割り当て (ふつうの VirtualAlloc の予約) などで何も変えなかったときは -ENOSYS、戻した
 * けれど置けなかったときはほかの負 (範囲は私有の予約に戻り、中身は無くなっている。呼んだ側は今まで通り読み込むので
 * 構わない)
 */
i64 shm_mmap_private_split(u64 addr, u64 len, DWORD wprot, i64 fd, i64 off)
{
	if (((u64)off | addr | len) & (PAGE_SZ - 1))
		return E(ENOSYS_);
	HANDLE h;
	u64 gid, size;
	if (lk_shm_get(LK_SHM_FILE_RO, fd, off + (i64)len, &h, &gid, &size) < 0)
		return E(ENOSYS_);
	u64 fsize = lk_shm_fsize();
	int lazy = lk_shm_lazy() != 0;
	if ((u64)off + len > size) {
		CloseHandle(h);
		return E(ENOSYS_);
	}
	AcquireSRWLockExclusive(&lock);
	int split = nmaps < MAX_MAPS && maps_room(nmaps) && ph_split(addr, len);
	void *p = split ? ph_split_view(h, addr, (u64)off, len, exec_prot(wprot)) : NULL;
	DWORD old;
	/* 予約だけの区画 (memfd) は、私有のコピーの代わりなので全部コミットする (保護は予約だけのページに付けられない) */
	if (p && lazy && !VirtualAlloc(p, len, MEM_COMMIT, PAGE_READONLY)) {
		ph_unsplit_view(addr, len);
		p = NULL;
	}
	if (p && !VirtualProtect(p, len, wprot, &old)) {
		ph_unsplit_view(addr, len);
		p = NULL;
	}
	if (!p) {
		ReleaseSRWLockExclusive(&lock);
		CloseHandle(h);
		return split ? E(ENOMEM_) : E(ENOSYS_);
	}
	int idx = nmaps++;
	maps[idx] = (struct shmap){.addr = addr, .len = len, .base = addr, .gid = gid, .goff = (u64)off,
				   .kind = SHM_PRIV, .h = h, .fsize = fsize, .phv = 1, .phlen = len};
	npriv++;
	map_ht_add(idx);
	ReleaseSRWLockExclusive(&lock);
	return (i64)addr;
}

/*
 * MAP_SHARED | MAP_FIXED を、私有の割り当て (sys.c が PROT_NONE の写像に作る ph_reserve_split の予約) の途中の
 * [addr, addr+len) に置く (sys.c の seg_shared)。JIT やデータベースは大きな範囲を PROT_NONE で予約してから、その中に
 * memfd やファイルを MAP_SHARED | MAP_FIXED で写す (同じ memfd を書ける写像と実行できる写像の 2 か所に写す JIT など)。
 * ふつうのビューは予約の途中に置けず ENOMEM になっていた。shm_mmap_private_split と同じく、その範囲だけを placeholder に
 * 戻して (ph_split) 区画のビューに置き換える。placeholder のビューは番地もファイルの位置も 4KB 境界でよい。何も変えずに
 * 断ったら -ENOSYS (呼んだ側がふつうの道に回す)、戻したが置けなかったらほかの負 (範囲は私有の予約に戻る)
 */
i64 shm_mmap_split(u64 addr, u64 len, DWORD wprot, i64 flags, i64 fd, i64 off, int *lazy_out)
{
	int anon = (flags & MAP_ANONYMOUS_) != 0;
	*lazy_out = 0;
	if (((anon ? 0 : (u64)off) | addr | len) & (PAGE_SZ - 1))
		return E(ENOSYS_);
	HANDLE h;
	u64 gid, size;
	i64 r = anon ? lk_shm_get(LK_SHM_ANON, (i64)len, 0, &h, &gid, &size)
		     : lk_shm_get(writable(wprot) ? LK_SHM_FILE_W : LK_SHM_FILE, fd, off + (i64)len, &h, &gid, &size);
	if (r < 0)
		return E(ENOSYS_); /* EACCES など: ふつうの道が同じに断る */
	int lazy = (int)lk_shm_lazy();
	int nowrite = anon ? 0 : (int)lk_shm_nowrite();
	u64 goff = anon ? 0 : (u64)off;
	/* 区画がファイルの終わりより短い (最後のページの途中で終わる Windows のファイルの区画など) か、触ったときに読む区画
	 * (MAP_FIXED には LK_SHM_DIRECT を付けないので来ないはず) なら、ふつうの道に任せる */
	if (goff + len > size || lazy == 2) {
		CloseHandle(h);
		return E(ENOSYS_);
	}
	AcquireSRWLockExclusive(&lock);
	int split = nmaps < MAX_MAPS && maps_room(nmaps) && ph_split(addr, len);
	int ro = 0;
	void *p = split ? ph_split_view_rw(h, addr, goff, len, &ro) : NULL;
	DWORD old;
	if (p && ro && writable(wprot)) {
		/* 書く写像を頼んだのに書けない (ふつうの道と同じく EACCES) */
		ph_unsplit_view(addr, len);
		ReleaseSRWLockExclusive(&lock);
		CloseHandle(h);
		return E(EACCES_);
	}
	if (p && !lazy && !VirtualProtect(p, len, wprot, &old)) {
		ph_unsplit_view(addr, len);
		p = NULL;
	}
	if (!p) {
		ReleaseSRWLockExclusive(&lock);
		CloseHandle(h);
		return split ? E(ENOMEM_) : E(ENOSYS_);
	}
	int kind = anon ? LK_SHM_ANON : LK_SHM_FILE;
	HANDLE keep = (kind != LK_SHM_ANON && (gid >> 60) != 4 /* GID_HFILE */) ? h : NULL;
	if (!keep)
		CloseHandle(h);
	int idx = nmaps++;
	maps[idx] = (struct shmap){.addr = addr, .len = len, .base = addr, .gid = gid, .goff = goff, .kind = kind,
				   .h = keep, .w = kind == LK_SHM_FILE && writable(wprot), .lazy = lazy, .nowrite = nowrite,
				   .phv = 1, .phlen = len};
	map_ht_add(idx);
	int jit = kind == LK_SHM_FILE && writable(wprot);
	ReleaseSRWLockExclusive(&lock);
	/* 予約だけの区画 (memfd など) は、ふつうの道と同じく触ったページをコミットする遅延の範囲にする (呼んだ側が、前の
	 * 遅延の範囲を忘れてから mem_lazy_view する) */
	*lazy_out = lazy;
	if (jit) {
		/* ART の JIT と同じ組 (書ける写像と実行できる写像) を jit.c に知らせる (map_section と同じ) */
		int matched = 0;
		AcquireSRWLockExclusive(&lock);
		int i = map_ht_find(addr, len);
		for (int j = 0; i >= 0 && j < nmaps; j++)
			if (j != i) {
				jit_match(&maps[j], &maps[i]);
				matched = 1;
			}
		ReleaseSRWLockExclusive(&lock);
		if (matched)
			jit_pair_flush();
	}
	return (i64)addr;
}

/* [addr, addr+len) の中にすっかり収まる、予約の途中に置いた共有のビュー (shm_mmap_split) を外し、私有の予約に戻す */
void shm_split_release(u64 addr, u64 len)
{
	if (!nmaps)
		return;
	int ns = 0;
	struct {
		u64 gid, off, len;
	} sv[16];
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps;) {
		struct shmap *m = &maps[i];
		if (m->phv && m->kind != SHM_PRIV && addr <= m->addr && m->addr + m->len <= addr + len) {
			if (m->w && ns < 16) {
				sv[ns].gid = m->gid;
				sv[ns].off = m->goff;
				sv[ns++].len = m->len;
			}
			ph_unsplit_view(m->base, ph_len(m));
			jit_forget(m->addr, m->len);
			elf_forget(m->addr, m->len);
			forget(i);
			continue;
		}
		i++;
	}
	ReleaseSRWLockExclusive(&lock);
	for (int i = 0; i < ns; i++)
		lk_shm_sync(sv[i].gid, sv[i].off, sv[i].len);
}

/* 書き込み時コピーにした範囲を覚える (lock を排他で持って) */
static void wr_note(struct shmap *m, u64 lo, u64 hi)
{
	for (int k = 0; k < m->nw; k++)
		if (m->wlo[k] <= lo && hi <= m->whi[k])
			return;
	if (m->nw < 8) {
		m->wlo[m->nw] = lo;
		m->whi[m->nw++] = hi;
	} else {
		m->wall = 1;
	}
}

static int wr_hit(const struct shmap *m, u64 lo, u64 hi)
{
	if (m->wall)
		return 1;
	for (int k = 0; k < m->nw; k++)
		if (m->wlo[k] < hi && lo < m->whi[k])
			return 1;
	return 0;
}

/* [addr, addr+len) を全部含む SHM_PRIV のビューの番号 (lock を持って)。無ければ -1 */
static int priv_find(u64 addr, u64 len)
{
	for (int i = 0; i < nmaps; i++)
		if (maps[i].kind == SHM_PRIV && maps[i].addr <= addr && addr + len <= maps[i].addr + maps[i].len)
			return i;
	return -1;
}

/* 2 つのハンドルが同じ区画か (CompareObjectHandles。無い Windows では番号だけで見る) */
static int same_section(HANDLE a, HANDLE b)
{
	typedef BOOL(WINAPI * cmp_t)(HANDLE, HANDLE);
	static cmp_t cmp;
	static int tried;
	if (!tried) {
		cmp = (cmp_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "CompareObjectHandles");
		tried = 1;
	}
	return !cmp || cmp(a, b);
}

/*
 * ELF の読み込み (ld.so) の MAP_FIXED。ld.so はライブラリのファイル全体を写してから (shm_mmap_private のビューになる)、
 * 各セグメントを同じファイルの同じ位置の対応に MAP_FIXED で重ね、bss のページを匿名の MAP_FIXED で置く。ビューの中身は
 * もうその通り (ファイルの中身か、ファイルの終わりより先の 0) なので、替えずに保護だけを変える。前はここでビュー
 * 全体を私有のメモリに替えていた (libc は全体と各セグメントで 2 回読み、1 回の exec で約 4MB をコピーしていた)。
 * GNU ld のライブラリのデータのセグメントは、ファイルの位置より 1 ページ先の番地に置かれることが多く、ビューの対応と
 * ずれる。そういうもの (と、書き込み時コピーにしたことのある範囲: 私有になって中身が変わったページがあるかもしれない)
 * は、その範囲だけを書き込み時コピーにして 1 を返し、呼んだ側がファイルから読み込む (そのページだけ私有になる。データは
 * 小さく、再配置でどのみち書かれる)。匿名のもの (bss) は、ファイルの中身があるページ (セクションヘッダなど、ファイルの
 * 終わりの近く) だけを 0 にする。ビューに収まらなければ負を返し、呼んだ側が今まで通りビュー全体を替える
 */
static DWORD cow_prot(DWORD w)
{
	return w == PAGE_READWRITE ? PAGE_WRITECOPY : w == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_WRITECOPY : w;
}

i64 shm_priv_overlay(u64 addr, u64 len, DWORD wprot, int anon, i64 fd, i64 off)
{
	if (!npriv)
		return E(ENOSYS_);
	AcquireSRWLockShared(&lock);
	int i = priv_find(addr, len);
	struct shmap m = i >= 0 ? maps[i] : (struct shmap){0};
	ReleaseSRWLockShared(&lock);
	if (i < 0)
		return E(ENOSYS_);
	u64 foff = m.goff + (addr - m.addr); /* その番地に写っているファイルの位置 */
	int same = 0;
	if (!anon && (u64)off == foff && !wr_hit(&m, addr, addr + len)) {
		HANDLE h;
		u64 gid, size;
		if (lk_shm_get(LK_SHM_FILE_RO, fd, off + (i64)len, &h, &gid, &size) >= 0) {
			same = gid == m.gid && same_section(h, m.h);
			CloseHandle(h);
		}
	}
	AcquireSRWLockExclusive(&lock);
	i = priv_find(addr, len);
	if (i < 0 || maps[i].base != m.base) {
		ReleaseSRWLockExclusive(&lock);
		return E(ENOSYS_);
	}
	struct shmap *mm = &maps[i];
	DWORD old;
	i64 r = 0;
	if (same && !wr_hit(mm, addr, addr + len)) {
		/* 同じファイルの同じ位置: 保護だけ */
		DWORD w = cow_prot(wprot);
		if (!VirtualProtect((void *)addr, len, w, &old))
			r = E(ENOSYS_);
		else if (w != wprot)
			wr_note(mm, addr, addr + len);
	} else if (anon) {
		/* 区画の中身が 0 でないかもしれないページ (ファイルの中身があるか、書いたことがある) だけ 0 にする */
		u64 zhi = addr;
		if (foff < PAGE_UP(m.fsize))
			zhi = addr + (PAGE_UP(m.fsize) - foff < len ? PAGE_UP(m.fsize) - foff : len);
		if (wr_hit(mm, addr, addr + len))
			zhi = addr + len; /* 書いたことがある: 全部 (bss に重ね直すのはまれ) */
		if (zhi > addr) {
			if (!VirtualProtect((void *)addr, zhi - addr, PAGE_WRITECOPY, &old)) {
				ReleaseSRWLockExclusive(&lock);
				return E(ENOSYS_);
			}
			memset((void *)addr, 0, zhi - addr);
			wr_note(mm, addr, zhi);
		}
		DWORD w = cow_prot(wprot);
		if (!VirtualProtect((void *)addr, len, w, &old))
			r = E(ENOSYS_);
		else if (w != wprot)
			wr_note(mm, addr, addr + len);
	} else {
		/* 中身は呼んだ側が読み込む */
		if (!VirtualProtect((void *)addr, len, PAGE_WRITECOPY, &old))
			r = E(ENOSYS_);
		else {
			wr_note(mm, addr, addr + len);
			r = 1;
		}
	}
	ReleaseSRWLockExclusive(&lock);
	return r;
}

/*
 * [addr, addr+len) の、shm_mmap_private で写した範囲に、書ける保護を付けるときの保護 (書き込み時コピーにする)。
 * 範囲が全部そのビューの中なら *wprot を変えて 1。かからなければ 0。一部だけかかるなら -1 (領域ごとに付ける)
 */
int shm_priv_prot(u64 addr, u64 len, DWORD *wprot)
{
	if (!writable(*wprot) || !npriv)
		return 0;
	int r = 0;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps; i++) {
		struct shmap *m = &maps[i];
		if (m->kind != SHM_PRIV || m->addr >= addr + len || addr >= m->addr + m->len)
			continue;
		r = addr >= m->addr && addr + len <= m->addr + m->len ? 1 : -1;
		/* 書き込み時コピーにする範囲を覚える (shm_priv_overlay が、私有になったかもしれないページに重ねない) */
		if (r == 1)
			wr_note(m, addr, addr + len);
		else
			m->wall = 1;
		break;
	}
	ReleaseSRWLockExclusive(&lock);
	if (r == 1)
		*wprot = *wprot == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_WRITECOPY : PAGE_WRITECOPY;
	return r;
}

/*
 * shm_mmap_private のビュー maps[i] を、同じ番地の私有のメモリに替える (lock を持って)。Windows のビューは途中を
 * 外したり置き換えたりできないので、一部の munmap と、上からの MAP_FIXED の前に呼ぶ (それからは今まで通りの私有の
 * コピーとして扱う)。中身 (書き込み時コピーで書いたページを含む) とページの保護をコピーする。ビューを外してから同じ番地を
 * 取るまでの間に、ほかのスレッドの確保がそこを取ると替えられない (ログを出して負を返す)
 */
static int privatize(int i)
{
	struct shmap *m = &maps[i];
	u64 b = m->base, a = m->addr, len = m->len, vlen = a + len - b;
	u8 *tmp = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!tmp)
		return -1;
	struct {
		u64 a, n;
		DWORD p;
	} pr[64];
	int npr = 0;
	DWORD old;
	for (u64 q = a; q < a + len;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)q, &mi, sizeof mi))
			break;
		u64 e = (u64)mi.BaseAddress + mi.RegionSize;
		if (e > a + len)
			e = a + len;
		DWORD p = mi.Protect & 0xff;
		if (p == PAGE_WRITECOPY)
			p = PAGE_READWRITE;
		else if (p == PAGE_EXECUTE_WRITECOPY)
			p = PAGE_EXECUTE_READWRITE;
		if (p == PAGE_NOACCESS) /* PROT_NONE にした所も中身は残っている (後で戻せる) */
			VirtualProtect((void *)q, e - q, PAGE_READONLY, &old);
		memcpy(tmp + (q - a), (void *)q, e - q);
		if (npr < 64)
			pr[npr++] = (typeof(pr[0])){q, e - q, p};
		q = e;
	}
	u8 *p = NULL;
	if (m->phv) {
		/* 予約の途中に置いたビュー: placeholder を通して同じ範囲を私有の予約に戻す (番地を取られる間が無い) */
		if (ph_unsplit_view(b, ph_len(m)))
			p = (u8 *)b;
	} else {
		UnmapViewOfFile((void *)b);
		for (int tries = 0; tries < 8 && p != (u8 *)b; tries++) {
			p = VirtualAlloc((void *)b, vlen, MEM_RESERVE, PAGE_NOACCESS);
			if (p != (u8 *)b) {
				if (p)
					VirtualFree(p, 0, MEM_RELEASE);
				SwitchToThread();
			}
		}
	}
	int ok = p == (u8 *)b && VirtualAlloc((void *)a, len, MEM_COMMIT, PAGE_READWRITE);
	if (ok) {
		memcpy((void *)a, tmp, len);
		for (int k = 0; k < npr; k++)
			VirtualProtect((void *)pr[k].a, pr[k].n, pr[k].p, &old);
	} else {
		lkr_log("読むだけのファイルのマップ 0x%llx+0x%llx をプライベートメモリに替えられません (番地が取られました)",
			(unsigned long long)a, (unsigned long long)len);
	}
	VirtualFree(tmp, 0, MEM_RELEASE);
	forget(i);
	return ok ? 0 : -1;
}

/*
 * [lo, hi) にかかる shm_mmap_private のビューを私有のメモリに替える。all なら全部、そうでなければ範囲が一部
 * だけ覆うものだけ (全部覆うものは shm_munmap が外す)。替えた数。all は上から MAP_FIXED で置く前 (sys.c の do_mmap) で、
 * 範囲が全部覆う予約の途中のビュー (phv) は中身を写さずに私有の予約に戻す (どのみち上書きされる)
 */
int shm_priv_privatize(u64 lo, u64 hi, int all)
{
	if (!npriv)
		return 0;
	int n = 0;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps;) {
		struct shmap *m = &maps[i];
		int whole = lo <= m->addr && m->addr + m->len <= hi;
		if (all && whole && m->kind == SHM_PRIV && m->phv) {
			ph_unsplit_view(m->base, ph_len(m));
			forget(i);
			n++;
			continue;
		}
		if (m->kind == SHM_PRIV && m->addr < hi && lo < m->addr + m->len && (all || !whole)) {
			privatize(i); /* maps[i] は表から外れる (最後のものが入る) */
			n++;
			continue;
		}
		i++;
	}
	ReleaseSRWLockExclusive(&lock);
	return n;
}

/* a が shm_mmap_private で写した範囲か (/proc/self/maps の 'p') */
int shm_is_priv(u64 a)
{
	if (!npriv)
		return 0;
	int r = 0;
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nmaps && !r; i++)
		r = maps[i].kind == SHM_PRIV && a >= maps[i].base && a < maps[i].addr + maps[i].len;
	ReleaseSRWLockShared(&lock);
	return r;
}

/* 書き戻す範囲 (lock を放してから ydkd に頼む) */
struct sync_req {
	u64 gid, off, len;
};

static void sync_all(const struct sync_req *v, int n)
{
	for (int i = 0; i < n; i++)
		lk_shm_sync(v[i].gid, v[i].off, v[i].len);
}

int shm_munmap(u64 addr, u64 len)
{
	if (!nmaps)
		return 0;
	int hit = 0, ns = 0, sysv = 0;
	struct sync_req sv[16];
	AcquireSRWLockExclusive(&lock);
	/* 単一ビューの完全一致 (大半の munmap) はハッシュで O(1) に外す (ビュー同士は仮想アドレス空間で重ならない) */
	int ei = map_ht_find(addr, len);
	if (ei >= 0) {
		struct shmap *m = &maps[ei];
		hit = 1;
		if (m->w)
			sv[ns++] = (struct sync_req){m->gid, m->goff, m->len};
		sysv = m->kind == LK_SHM_SYSV;
		if (m->phv) {
			ph_unsplit_view(m->base, ph_len(m));
			hit = 2;
		} else if (m->dph) {
			ph_demand_unmap(m->base, m->len);
		} else {
			unmap_view(m->base);
		}
		jit_forget(m->addr, m->len);
		elf_forget(m->addr, m->len);
		forget(ei);
		ReleaseSRWLockExclusive(&lock);
		sync_all(sv, ns);
		if (sysv)
			lk_shm_detached();
		return hit;
	}
	for (int i = 0; i < nmaps;) {
		struct shmap *m = &maps[i];
		if (m->addr < addr + len && addr < m->addr + m->len) {
			if (!hit)
				hit = 1;
			/* 写像の一部だけを外すことはできないので、全体が範囲に入るときだけ外す */
			if (addr <= m->addr && m->addr + m->len <= addr + len) {
				/* 区画は ydkd も写しているので、外した後で書き戻せる */
				if (m->w && ns < 16)
					sv[ns++] = (struct sync_req){m->gid, m->goff, m->len};
				sysv |= m->kind == LK_SHM_SYSV;
				/* 予約の途中に置いたビューは私有の予約に戻す (穴にするか解放するかは sys.c の do_munmap が決める) */
				if (m->phv) {
					ph_unsplit_view(m->base, ph_len(m));
					hit = 2;
				} else if (m->dph) {
					ph_demand_unmap(m->base, m->len);
				} else {
					unmap_view(m->base);
				}
				jit_forget(m->addr, m->len);
				elf_forget(m->addr, m->len);
				forget(i);
				continue;
			}
		}
		i++;
	}
	ReleaseSRWLockExclusive(&lock);
	sync_all(sv, ns);
	if (sysv)
		lk_shm_detached();
	return hit;
}

i64 shm_msync(u64 addr, u64 len)
{
	int ns = 0;
	struct sync_req sv[16];
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nmaps && ns < 16; i++) {
		struct shmap *m = &maps[i];
		if (!m->w || m->addr >= addr + len || addr >= m->addr + m->len)
			continue;
		u64 from = addr > m->addr ? addr : m->addr;
		u64 to = addr + len < m->addr + m->len ? addr + len : m->addr + m->len;
		sv[ns++] = (struct sync_req){m->gid, m->goff + (from - m->addr), to - from};
	}
	ReleaseSRWLockShared(&lock);
	sync_all(sv, ns);
	return 0;
}

/*
 * 共有の写像の mremap。Wayland のサーバー (weston など) は、クライアントが wl_shm のプールを大きくすると
 * (memfd を ftruncate して写し直してから wl_shm_pool.resize)、そのプールの写像を mremap(MREMAP_MAYMOVE) で
 * 大きくする。ファイルの区画は大きくできないので、同じファイルの十分大きい区画 (クライアントが写し直したとき
 * に ydkd が作った次の世代) を ydkd にもらって新しく写し、前の写像を外す。小さくするときは記録の長さだけ
 * 縮める (写像の一部は外せない)
 */
i64 shm_mremap(u64 addr, u64 old_len, u64 new_len, int maymove)
{
	AcquireSRWLockShared(&lock);
	int i;
	for (i = 0; i < nmaps; i++)
		if (maps[i].addr == addr)
			break;
	struct shmap m = i < nmaps ? maps[i] : (struct shmap){0};
	ReleaseSRWLockShared(&lock);
	if (i < nmaps && m.kind == LK_SHM_ANON && old_len <= m.len) {
		/*
		 * 共有の匿名の写像 (Python の mmap.resize など)。縮めるときと、区画の写像 (64KB 単位) の中で広げるときは
		 * 記録の長さだけ変える。越えるときは新しい区画に写して中身をコピーする (fork した子と共有していた写像とは
		 * 別になる)
		 */
		MEMORY_BASIC_INFORMATION mi;
		u64 room = VirtualQuery((void *)addr, &mi, sizeof mi) ? (u64)mi.BaseAddress + mi.RegionSize - addr : m.len;
		if (m.lazy) {
			/* 予約とコミットの境目で領域が切れるので、ビュー (同じ AllocationBase) の終わりまでたどる */
			u64 q = addr;
			MEMORY_BASIC_INFORMATION mq;
			while (VirtualQuery((void *)q, &mq, sizeof mq) && (u64)mq.AllocationBase == m.base && mq.State != MEM_FREE)
				q = (u64)mq.BaseAddress + mq.RegionSize;
			room = q - addr;
		}
		if (new_len <= room) {
			AcquireSRWLockExclusive(&lock);
			for (int k = 0; k < nmaps; k++)
				if (maps[k].addr == addr)
					maps[k].len = new_len;
			ReleaseSRWLockExclusive(&lock);
			return (i64)addr;
		}
		if (!maymove)
			return E(ENOMEM_);
		i64 na = shm_mmap(0, new_len, mi.Protect ? mi.Protect : PAGE_READWRITE, 0x01 | MAP_ANONYMOUS_, -1, 0);
		if (na < 0)
			return na;
		if (m.lazy) /* 予約だけの所は 0 のまま (触ってコミットしない) */
			mem_copy_committed((void *)na, addr, m.len < new_len ? m.len : new_len);
		else
			memcpy((void *)na, (void *)addr, m.len < new_len ? m.len : new_len);
		if (m.nowrite)
			shm_set_nowrite((u64)na, new_len);
		shm_munmap(addr, m.len);
		return na;
	}
	if (i < nmaps && m.kind == SHM_PRIV && old_len <= m.len) {
		/* 読むだけのファイルの MAP_PRIVATE (shm_mmap_private): 縮めるときは記録の長さだけ。広げるのは扱わない */
		if (new_len > m.len)
			return E(ENOMEM_);
		AcquireSRWLockExclusive(&lock);
		for (int k = 0; k < nmaps; k++)
			if (maps[k].addr == addr)
				maps[k].len = new_len;
		ReleaseSRWLockExclusive(&lock);
		return (i64)addr;
	}
	if (i == nmaps || m.kind != LK_SHM_FILE || old_len > m.len)
		return E(EINVAL_);
	if (new_len <= m.len) {
		AcquireSRWLockExclusive(&lock);
		for (int k = 0; k < nmaps; k++)
			if (maps[k].addr == addr)
				maps[k].len = new_len;
		ReleaseSRWLockExclusive(&lock);
		return (i64)addr;
	}
	if (!maymove)
		return E(ENOMEM_);
	MEMORY_BASIC_INFORMATION mi;
	/* mem_query: 予約だけの区画のビューの予約だけのページは、遅延の表の保護 */
	DWORD wprot = mem_query(addr, &mi) && mi.Protect ? mi.Protect : PAGE_READWRITE;
	HANDLE h;
	u64 gid, size;
	i64 r = lk_shm_remap(m.gid, m.goff + new_len, m.h, &h, &gid, &size);
	if (r < 0)
		return r;
	i64 na = map_section(h, gid, size, m.goff, new_len, 0, wprot, LK_SHM_FILE, 0);
	if (na < 0)
		return na;
	if (m.w)
		shm_mprotect((u64)na, new_len, PAGE_READWRITE);
	if (m.nowrite)
		shm_set_nowrite((u64)na, new_len);
	/* 前の写像を外す (書き込める写像なら外す前の内容を書き戻してもらう) */
	shm_munmap(addr, m.len);
	return na;
}

void shm_set_nowrite(u64 addr, u64 len)
{
	AcquireSRWLockExclusive(&lock);
	int i = map_ht_find(addr, len);
	if (i >= 0)
		maps[i].nowrite = 1;
	ReleaseSRWLockExclusive(&lock);
}

int shm_nowrite(u64 addr, u64 len)
{
	int r = 0;
	AcquireSRWLockShared(&lock);
	for (int i = 0; i < nmaps && !r; i++)
		r = maps[i].nowrite && maps[i].addr < addr + len && addr < maps[i].addr + maps[i].len;
	ReleaseSRWLockShared(&lock);
	return r;
}

void shm_mprotect(u64 addr, u64 len, DWORD wprot)
{
	if (!writable(wprot))
		return;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps; i++)
		if (maps[i].kind == LK_SHM_FILE && maps[i].addr < addr + len && addr < maps[i].addr + maps[i].len)
			maps[i].w = 1;
	ReleaseSRWLockExclusive(&lock);
}

i64 shm_attach(i64 id, i64 addr, i64 flags)
{
	HANDLE h;
	u64 gid, size;
	i64 r = lk_shm_get(LK_SHM_SYSV, id, 0, &h, &gid, &size);
	if (r < 0)
		return r;
	if (addr && (flags & 020000)) /* SHM_RND */
		addr &= ~(i64)(PAGE_SZ - 1);
	DWORD prot = (flags & 010000) ? PAGE_READONLY : PAGE_READWRITE; /* SHM_RDONLY */
	if (flags & 0100000) /* SHM_EXEC */
		prot = (flags & 010000) ? PAGE_EXECUTE_READ : PAGE_EXECUTE_READWRITE;
	return map_section(h, gid, size, 0, PAGE_UP(size), (u64)addr, prot, LK_SHM_SYSV, 0);
}

i64 shm_detach(i64 addr)
{
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps; i++)
		if (maps[i].kind == LK_SHM_SYSV && maps[i].addr == (u64)addr) {
			unmap_view(maps[i].base);
			forget(i);
			ReleaseSRWLockExclusive(&lock);
			lk_shm_detached();
			return 0;
		}
	ReleaseSRWLockExclusive(&lock);
	return E(EINVAL_);
}

/*
 * プロセスの終わり (exit_group と、シグナルによる終了) の前に呼ぶ。Linux は写像を外してから親に終わりを知らせるので、
 * 親の wait が返った時点で子の attach は無い。ydkd は写しているかをハンドルの数で見るが、終わったプロセスのハンドルは
 * Windows が少し後で閉じるので、閉じずに終わると、親が子の終わりを受け取ってから shmdt と IPC_RMID をしても区画が
 * 残り、id で shmat できてしまう (fork で受け継いだ写像)。ファイルの区画も同じで、閉じずに終わると、親が子の終わりを
 * 受け取ってから F_SEAL_WRITE を足しても、子の書き込める写像が残っているとみなされて EBUSY になる (ydkd の
 * seal_write_busy)。写像は外さない (ほかのスレッドがまだ触るかもしれない)
 */
void shm_exit(void)
{
	int sysv = 0;
	AcquireSRWLockExclusive(&lock);
	for (int i = 0; i < nmaps; i++)
		if (maps[i].h) {
			CloseHandle(maps[i].h);
			maps[i].h = NULL;
			if (maps[i].kind == LK_SHM_SYSV)
				sysv = 1;
		}
	ReleaseSRWLockExclusive(&lock);
	if (sysv)
		lk_shm_detached();
}

static int lookup_locked(u64 addr, u64 *gid, u64 *off)
{
	for (int i = 0; i < nmaps; i++)
		if (addr >= maps[i].addr && addr < maps[i].addr + maps[i].len) {
			*gid = maps[i].gid;
			*off = maps[i].goff + (addr - maps[i].addr);
			return 1;
		}
	return 0;
}

int shm_lookup(u64 addr, u64 *gid, u64 *off)
{
	AcquireSRWLockShared(&lock);
	int r = lookup_locked(addr, gid, off);
	ReleaseSRWLockShared(&lock);
	return r;
}

int shm_lookup_try(u64 addr, u64 *gid, u64 *off, unsigned ms)
{
	for (ULONGLONG t0 = GetTickCount64(); !TryAcquireSRWLockShared(&lock);) {
		if (GetTickCount64() - t0 > ms)
			return -1;
		Sleep(0);
	}
	int r = lookup_locked(addr, gid, off);
	ReleaseSRWLockShared(&lock);
	return r;
}
