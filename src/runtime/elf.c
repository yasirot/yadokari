/*
 * x86-64 の ELF を LKL のファイルシステムから読み込んでメモリに配置し、syscall 命令を書き換える。
 *
 * - ET_EXEC は指定どおりのアドレスに、ET_DYN (PIE、static-pie、ld.so) は空いている場所に置く
 * - イメージ全体 (実行ファイルなら brk 用の範囲も) を1回の VirtualAlloc(MEM_RESERVE) で予約する
 *   (予約の先頭は 64KB 境界でなければならない)
 * - PT_INTERP があればインタプリタ (ld.so) も読み込み、そちらのエントリから始める。共有ライブラリは
 *   ld.so が mmap で写すので、mmap(PROT_EXEC) のときに elf_scan_mapping で同じ書き換えをする
 * - 実行可能部分を x86dec でデコードして syscall 命令を探し、`0f 05` を `cc 90` (int3; nop) に
 *   書き換える。直前が `mov $imm32,%eax` なら、その mov をトランポリンへの jmp にして
 *   VEH を通らない速い経路にする (fast.c)
 * - 書き換えた位置は「コード領域」(読み込んだイメージ、mmap した範囲) ごとに覚え、VEH が int3 を
 *   syscall と見分けるのに使う。munmap や上書きの mmap で消す
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "runtime.h"
#include "x86dec.h"
#include "gsseg.h"

#define BRK_RESERVE (256ull << 20)

struct elf64_ehdr {
	u8 ident[16];
	uint16_t type, machine;
	u32 version;
	u64 entry, phoff, shoff;
	u32 flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf64_phdr {
	u32 type, flags;
	u64 offset, vaddr, paddr, filesz, memsz, align;
};

struct elf64_shdr {
	u32 name, type;
	u64 flags, addr, offset, size;
	u32 link, info;
	u64 addralign, entsize;
};

#define SHT_PROGBITS 1
#define SHF_EXECINSTR 4
#define PT_LOAD 1
#define PT_INTERP 3
#define PT_PHDR 6
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define lsys(nr, a, b, c, d) LK4(nr, a, b, c, d)

static i64 pread_all(int fd, void *buf, u64 len, u64 off)
{
	u64 done = 0;
	while (done < len) {
		i64 r = lsys(__lkl__NR_pread64, fd, (i64)((char *)buf + done), len - done, off + done);
		if (r <= 0)
			return r < 0 ? r : (i64)done;
		done += r;
	}
	return done;
}

static int cmp_u64(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? -1 : x > y;
}

/* --- コード領域の表 ------------------------------------------------------------ */
/*
 * 領域は重ならず、lo の順に並べる。VEH が読む (共有ロック) ので、書き換えは排他ロックの中で
 * 新しい配列を作って差し替える。patch_lock は走査と書き換え (トランポリンの割り当てを含む) を
 * 1つずつにするためのもので、fork の間も持つ (子に途中の状態を残さないように)
 */
struct region {
	u64 lo, hi;
	u64 *sites; /* 書き換えた syscall 命令の番地 (昇順) */
	size_t n;
};

static struct region *regs;
static size_t nregs;
static SRWLOCK reg_lock = SRWLOCK_INIT;
static SRWLOCK patch_lock = SRWLOCK_INIT;

static struct region *find_region(u64 addr)
{
	size_t lo = 0, hi = nregs;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (addr < regs[mid].lo)
			hi = mid;
		else if (addr >= regs[mid].hi)
			lo = mid + 1;
		else
			return &regs[mid];
	}
	return NULL;
}

int elf_is_syscall_site(u64 addr)
{
	int found = 0;
	AcquireSRWLockShared(&reg_lock);
	struct region *r = find_region(addr);
	if (r)
		found = bsearch(&addr, r->sites, r->n, sizeof(u64), cmp_u64) != NULL;
	ReleaseSRWLockShared(&reg_lock);
	return found;
}

int elf_in_code(u64 addr)
{
	AcquireSRWLockShared(&reg_lock);
	int found = find_region(addr) != NULL;
	ReleaseSRWLockShared(&reg_lock);
	return found;
}

/* [lo, hi) の部分を切り出した領域を out に足す (空なら足さない) */
static void push_piece(struct region *out, size_t *nout, const struct region *r, u64 lo, u64 hi)
{
	if (lo >= hi)
		return;
	struct region p = {lo, hi, NULL, 0};
	for (size_t i = 0; i < r->n; i++)
		if (r->sites[i] >= lo && r->sites[i] < hi)
			p.n++;
	if (p.n) {
		p.sites = malloc(p.n * sizeof(u64));
		size_t k = 0;
		for (size_t i = 0; i < r->n; i++)
			if (r->sites[i] >= lo && r->sites[i] < hi)
				p.sites[k++] = r->sites[i];
	}
	out[(*nout)++] = p;
}

/* [lo, hi) を表から除き、add があれば足す。排他ロックの中で新しい配列を作る */
static void regions_update(u64 lo, u64 hi, const struct region *add)
{
	AcquireSRWLockExclusive(&reg_lock);
	struct region *out = malloc((nregs * 2 + 1) * sizeof *out);
	size_t nout = 0;
	struct region *old = regs;
	size_t nold = nregs;
	for (size_t i = 0; i < nold; i++) {
		struct region *r = &old[i];
		if (r->hi <= lo || r->lo >= hi) {
			out[nout++] = *r;
			r->sites = NULL; /* 持ち主を移した */
			continue;
		}
		push_piece(out, &nout, r, r->lo, lo < r->lo ? r->lo : lo);
		push_piece(out, &nout, r, hi > r->hi ? r->hi : hi, r->hi);
	}
	if (add)
		out[nout++] = *add;
	/* lo の順に並べ直す (重なりは無い) */
	for (size_t i = 1; i < nout; i++) {
		struct region t = out[i];
		size_t j = i;
		while (j > 0 && out[j - 1].lo > t.lo) {
			out[j] = out[j - 1];
			j--;
		}
		out[j] = t;
	}
	regs = out;
	nregs = nout;
	ReleaseSRWLockExclusive(&reg_lock);
	for (size_t i = 0; i < nold; i++)
		free(old[i].sites);
	free(old);
}

void elf_forget(u64 addr, u64 len)
{
	/* i386: int3 にした %gs の命令の表から、外した範囲の行を消す (gs32.c) */
	if (lkr_ia32)
		gs32_forget((u32)addr, addr + len > 0x100000000ull ? 0x100000000ull - addr : len);
	/* ほとんどの mmap / munmap はコード領域に重ならないので、先に共有ロックで確かめる */
	int hit = 0;
	AcquireSRWLockShared(&reg_lock);
	for (size_t i = 0; i < nregs && !hit; i++)
		hit = regs[i].lo < addr + len && regs[i].hi > addr;
	ReleaseSRWLockShared(&reg_lock);
	if (!hit)
		return;
	AcquireSRWLockExclusive(&patch_lock);
	regions_update(addr, addr + len, NULL);
	fast_forget(addr, addr + len);
	gs_forget(addr, addr + len);
	ReleaseSRWLockExclusive(&patch_lock);
}

void elf_fork_lock(int lock)
{
	if (lock) {
		AcquireSRWLockExclusive(&patch_lock);
		if (lkr_ia32)
			gs32_fork_lock(1); /* i386 の %gs の書き換え (gs32.c)。順番は patch_lock → gs32 */
	} else {
		if (lkr_ia32)
			gs32_fork_lock(0);
		ReleaseSRWLockExclusive(&patch_lock);
	}
}

/* --- syscall 命令の検出と書き換え -------------------------------------------- */
/*
 * 速い経路の候補 (fast.c) は「syscall 命令の番地 | 前からコピーする長さ << 56 | 2つ目の命令の長さ << 48」で表す。
 * コピーする命令は、直前の mov $imm32,%eax (b8、5バイト)、または別の番地にコピーできる (X86_F_MOVABLE) 直前の1命令か
 * 2命令で、合わせて 5 バイト以上 (jmp rel32 が入る) のもの。2命令のときは、2つ目の命令に直接の分岐で
 * 飛んでくるコードがあると壊れるので、走査で集めた分岐先と照合して除く
 */
#define FC_SITE(c) ((c) & ((1ull << 48) - 1))
#define FC_DISP(c) ((int)((c) >> 56))
#define FC_LAST(c) ((int)(((c) >> 48) & 0xff))

struct scan {
	u64 p1, p2;     /* 直前とその前の命令 */
	int l1, l2;     /* 長さ (0 なら無い) */
	int m1, m2;     /* コピーできる命令か */
	size_t bad;     /* デコードできなかったバイト数 */
	u64 *sites;     /* syscall 命令 */
	size_t nsites, capsites;
	u64 *fast;      /* 速い経路の候補 (FC_*) */
	size_t nfast, capfast;
	u64 *targets;   /* 直接の分岐の飛び先 */
	size_t ntargets, captargets;
	u64 *fsites;    /* Go の g の読み出し (FS_*) */
	size_t nfs, capfs;
	u64 f5;         /* 形 5 の途中 (%fs の命令の番地と、ここまでの長さ) */
	int f5len;
};

/*
 * Go の g の読み書き (fast.c の fs_install が書き換える)。「最初の命令の番地 | 形 << 56」で表す。
 *   形 1: mov %fs:0xfffffffffffffff8,%reg              (64 REX.W 8b modrm=00 reg 100 sib=25 f8 ff ff ff、9 バイト)
 *   形 2: mov $-8,%base; mov %fs:(%base),%reg          (REX.W c7 c0+base f8 ff ff ff、64 REX.W 8b modrm=00 reg base、11 バイト。
 *         base が r12 なら SIB 24 が付いて 12 バイト)
 *   形 3、4: 形 1、2 の書き込み (8b の代わりに 89。mov %reg,%fs:...)。形 4 は reg と base が違うものだけ
 *   形 5: base を前のどこかで -8 にした mov %fs:(%base) の読み書き (4 か 5 バイト) と、後ろのコピーできる命令 (fs_movbase)
 * Go のランタイムは g を TLS (%fs:-8) に置き、ABI の切り替えのたびに読み、systemstack / mcall / gogo で書く
 * (ゴルーチンのスタックの上にいるうちに)。Windows はスレッドの切り替えで FS base を 0 に戻すので、次の読み書きは
 * アクセス違反になり VEH で直していた (trap.c)。そのとき Windows は例外の記録 (2KB 以上) をその時点の rsp の下に
 * 積み、ゴルーチンのスタック (下端の近くで動いていることがある) からはみ出す
 */
#define FS_SITE(c) ((c) & ((1ull << 48) - 1))
#define FS_KIND(c) ((int)((c) >> 56))
#define FS_LEN5(c) ((int)(((c) >> 48) & 0xff)) /* 形 5 のコピーする長さ */

/* 形 1 (読み) か 3 (書き) ならその番号、違えば 0 */
static int fs_form1(const u8 *p, int len)
{
	if (len != 9 || p[0] != 0x64 || (p[1] & 0xfb) != 0x48 || (p[2] != 0x8b && p[2] != 0x89) ||
	    (p[3] & 0xc7) != 0x04 || p[4] != 0x25 || memcmp(p + 5, "\xf8\xff\xff\xff", 4))
		return 0;
	return p[2] == 0x8b ? 1 : 3;
}

int fs_movbase(const u8 *p, int *reg, int *base, int *store)
{
	/* REX.X は無いこと (SIB の index が無い形だけ) */
	if (p[0] != 0x64 || (p[1] & 0xfa) != 0x48 || (p[2] != 0x8b && p[2] != 0x89) || (p[3] & 0xc0) != 0)
		return 0;
	int rm = p[3] & 7, len = 4;
	if (rm == 5) /* RIP 相対 */
		return 0;
	if (rm == 4) {
		/* SIB。index なし、base が r12 のものだけ (Go の cgo の入口などで mov $-8,%r12 の後に出る) */
		if (p[4] != 0x24 || !(p[1] & 1))
			return 0;
		len = 5;
	}
	if (reg)
		*reg = ((p[1] >> 2) & 1) << 3 | ((p[3] >> 3) & 7);
	if (base)
		*base = (p[1] & 1) << 3 | rm;
	if (store)
		*store = p[2] == 0x89;
	return len;
}

/* p が形 2 (読み) か 4 (書き) の1つ目 (7 バイト)、p + 7 が2つ目 (4 か 5 バイト) ならその番号、違えば 0 */
static int fs_form2(const u8 *p)
{
	if ((p[0] & 0xfe) != 0x48 || p[1] != 0xc7 || (p[2] & 0xf8) != 0xc0 || memcmp(p + 3, "\xf8\xff\xff\xff", 4))
		return 0;
	int base = (p[0] & 1) << 3 | (p[2] & 7), reg, b, store;
	if (!fs_movbase(p + 7, &reg, &b, &store) || b != base)
		return 0;
	if (store)
		return reg != base ? 4 : 0; /* base を作業用に使うので、書く値が base のものは扱わない */
	return 2;
}

/* 形 5: base を前のどこかで -8 にしておいた %fs:(%base) の読み書き (fs_movbase、4 か 5 バイト)。
 * Go の systemstack (gosave の呼び出しの後の g の書き込み) や mcall がこの形。4 バイトでは jmp が入らないので、
 * 後ろのコピーできる命令と合わせて 5 バイト以上をコピーする (長さは site の 48〜55 ビット目) */
static int fs_form(u64 addr, int kind)
{
	if (kind == 5)
		return fs_movbase((const u8 *)addr, NULL, NULL, NULL) ? 5 : 0;
	return kind == 1 || kind == 3 ? fs_form1((const u8 *)addr, 9) : fs_form2((const u8 *)addr);
}

static void push(u64 **v, size_t *n, size_t *cap, u64 x)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 256;
		*v = realloc(*v, *cap * sizeof **v);
	}
	(*v)[(*n)++] = x;
}

static void scan_cb(u64 addr, int len, int fl, void *ctx)
{
	struct scan *sc = ctx;
	if (len < 0) {
		sc->bad++;
		sc->l1 = sc->l2 = 0;
		return;
	}
	if (fl & (X86_F_REL8 | X86_F_REL32)) {
		i64 rel;
		if (fl & X86_F_REL8) {
			rel = *(int8_t *)(addr + len - 1);
		} else {
			int32_t r32;
			memcpy(&r32, (void *)(addr + len - 4), 4);
			rel = r32;
		}
		push(&sc->targets, &sc->ntargets, &sc->captargets, addr + len + rel);
	}
	if (fl & X86_F_SYSCALL) {
		push(&sc->sites, &sc->nsites, &sc->capsites, addr);
		if (sc->l1 && sc->p1 + sc->l1 == addr) {
			u64 c = 0;
			if (sc->l1 == 5 && *(u8 *)sc->p1 == 0xb8)
				c = addr | 5ull << 56;
			else if (sc->m1 && sc->l1 >= 5)
				c = addr | (u64)sc->l1 << 56;
			else if (sc->m1 && sc->m2 && sc->l2 && sc->p2 + sc->l2 == sc->p1 && sc->l1 + sc->l2 >= 5)
				c = addr | (u64)(sc->l1 + sc->l2) << 56 | (u64)sc->l1 << 48;
			if (c)
				push(&sc->fast, &sc->nfast, &sc->capfast, c);
		}
	}
	int fk;
	/* 形 5 の続き: コピーできる命令を足していき、5 バイトになったら候補にする */
	if (sc->f5 && addr == sc->f5 + sc->f5len) {
		if (len > 0 && (fl & X86_F_MOVABLE) && !(fl & X86_F_SYSCALL) && sc->f5len + len <= 20) {
			sc->f5len += len;
			if (sc->f5len >= 5) {
				push(&sc->fsites, &sc->nfs, &sc->capfs, sc->f5 | 5ull << 56 | (u64)sc->f5len << 48);
				sc->f5 = 0;
			}
		} else {
			sc->f5 = 0;
		}
	}
	if (len == 9 && (fk = fs_form1((const u8 *)addr, len)))
		push(&sc->fsites, &sc->nfs, &sc->capfs, addr | (u64)fk << 56);
	else if ((len == 4 || len == 5) && sc->l1 == 7 && sc->p1 + 7 == addr && (fk = fs_form2((const u8 *)sc->p1)))
		push(&sc->fsites, &sc->nfs, &sc->capfs, sc->p1 | (u64)fk << 56);
	else if ((len == 4 || len == 5) && fs_movbase((const u8 *)addr, NULL, NULL, NULL) == len) {
		sc->f5 = addr;
		sc->f5len = len;
	}
	sc->p2 = sc->p1;
	sc->l2 = sc->l1;
	sc->m2 = sc->m1;
	sc->p1 = addr;
	sc->l1 = len;
	sc->m1 = (fl & X86_F_MOVABLE) != 0;
}

/* 走査する範囲 (番地と長さ、ファイルの中の位置。off が ~0 ならファイルに対応しない) */
struct range {
	u64 addr, len, off;
};

static int cmp_fc(const void *a, const void *b)
{
	u64 x = FC_SITE(*(const u64 *)a), y = FC_SITE(*(const u64 *)b);
	return x < y ? -1 : x > y;
}

/* 2命令をコピーする候補のうち、2つ目の命令が分岐先になっているものを除く */
static void drop_targeted(struct scan *sc)
{
	qsort(sc->targets, sc->ntargets, sizeof(u64), cmp_u64);
	size_t k = 0;
	for (size_t i = 0; i < sc->nfast; i++) {
		u64 c = sc->fast[i];
		if (FC_LAST(c)) {
			u64 second = FC_SITE(c) - FC_LAST(c);
			if (bsearch(&second, sc->targets, sc->ntargets, sizeof(u64), cmp_u64))
				continue;
		}
		sc->fast[k++] = c;
	}
	sc->nfast = k;
	/* 形 2 の2つ目の命令 (7 バイト目) に飛んでくるものも除く */
	k = 0;
	for (size_t i = 0; i < sc->nfs; i++) {
		u64 c = sc->fsites[i];
		if (FS_KIND(c) == 2 || FS_KIND(c) == 4) {
			u64 second = FS_SITE(c) + 7;
			if (bsearch(&second, sc->targets, sc->ntargets, sizeof(u64), cmp_u64))
				continue;
		}
		if (FS_KIND(c) == 5) {
			/* コピーする範囲の中 (先頭の %fs の命令の後ろ) に飛んでくる分岐があれば除く */
			u64 lo = FS_SITE(c) + 1, hi = FS_SITE(c) + FS_LEN5(c);
			size_t a = 0, b = sc->ntargets;
			while (a < b) {
				size_t mid = (a + b) / 2;
				if (sc->targets[mid] < lo)
					a = mid + 1;
				else
					b = mid;
			}
			if (a < sc->ntargets && sc->targets[a] < hi)
				continue;
			/* syscall の速い経路がコピーする範囲 (syscall 命令の前の命令) と重なるものも除く */
			int clash = 0;
			for (size_t j = 0; j < sc->nfast && !clash; j++) {
				u64 s = FC_SITE(sc->fast[j]);
				clash = s - FC_DISP(sc->fast[j]) < FS_SITE(c) + FS_LEN5(c) && s + 2 > FS_SITE(c);
			}
			if (clash)
				continue;
		}
		sc->fsites[k++] = c;
	}
	sc->nfs = k;
}

/* キャッシュの FS の場所: syscall のものとは別の鍵で、要素は「ファイルの中の位置 | 形 << 56」 */
#define FS_KEY(key) ((key) ^ 0x46532d6720000001ull) /* 形を変えたら下の桁を変える (古いキャッシュを使わない) */
static int off_to_addr(const struct range *rg, int n, u64 off, u64 *addr);
static int addr_to_off(const struct range *rg, int n, u64 addr, u64 *off);

static int scan_fs_from_cache(int fd, u64 key, const struct range *rg, int n, struct scan *sc)
{
	u64 *ents;
	i64 cnt = lk_scan_get(fd, FS_KEY(key), &ents, NULL);
	if (cnt < 0)
		return 0;
	int ok = 1;
	for (i64 i = 0; i < cnt && ok; i++) {
		u64 e = ents[i], addr;
		if (!off_to_addr(rg, n, FS_SITE(e), &addr) || fs_form(addr, FS_KIND(e)) != FS_KIND(e)) {
			ok = 0;
			break;
		}
		push(&sc->fsites, &sc->nfs, &sc->capfs, addr | (e & ~((1ull << 48) - 1)));
	}
	free(ents);
	if (!ok)
		sc->nfs = 0;
	return ok;
}

static void scan_fs_to_cache(int fd, u64 key, const struct range *rg, int n, const struct scan *sc)
{
	u64 *ents = malloc((sc->nfs + 1) * sizeof(u64));
	for (size_t i = 0; i < sc->nfs; i++) {
		u64 off;
		if (!addr_to_off(rg, n, FS_SITE(sc->fsites[i]), &off)) {
			free(ents);
			return;
		}
		ents[i] = off | (sc->fsites[i] & ~((1ull << 48) - 1));
	}
	lk_scan_put(fd, FS_KEY(key), ents, sc->nfs, NULL);
	free(ents);
}

/*
 * 走査の結果のキャッシュ (ydkd がファイルごとに持つ。lk_scan_get / lk_scan_put)。要素は
 * 「ファイルの中の位置 | 前からコピーする長さ << 56 | 2つ目の命令の長さ << 48」で、コピーする長さ 0 は int3 だけの syscall。
 * 鍵は範囲 (ファイルの中の位置と長さ) の並びの FNV ハッシュ (ファイルの同一性は ydkd が fstat で見る)
 */
static u64 ranges_key(const struct range *rg, int n)
{
	u64 h = 1469598103934665603ull;
	for (int i = 0; i < n; i++) {
		u64 v[2] = {rg[i].off, rg[i].len};
		const u8 *p = (const u8 *)v;
		for (int j = 0; j < 16; j++)
			h = (h ^ p[j]) * 1099511628211ull;
	}
	/* 走査の版 (x86dec.c が変わったら変える)。1: FF /7 と FE /2〜7 を無効な命令にした */
	h ^= 1;
	return h ? h : 1;
}

static int off_to_addr(const struct range *rg, int n, u64 off, u64 *addr)
{
	for (int i = 0; i < n; i++)
		if (off >= rg[i].off && off < rg[i].off + rg[i].len) {
			*addr = rg[i].addr + (off - rg[i].off);
			return 1;
		}
	return 0;
}

static int addr_to_off(const struct range *rg, int n, u64 addr, u64 *off)
{
	for (int i = 0; i < n; i++)
		if (addr >= rg[i].addr && addr < rg[i].addr + rg[i].len) {
			*off = rg[i].off + (addr - rg[i].addr);
			return 1;
		}
	return 0;
}

/* コピーする命令が、今のメモリの中身でもコピーできる命令か (キャッシュの検証) */
static int check_disp(u64 site, int disp, int last)
{
	u8 *m = (u8 *)(site - disp);
	if (disp == 5 && m[0] == 0xb8)
		return 1;
	int fl, l = x86_insn_decode(m, disp, &fl);
	if (!last)
		return l == disp && (fl & X86_F_MOVABLE);
	if (l != disp - last || !(fl & X86_F_MOVABLE))
		return 0;
	l = x86_insn_decode(m + disp - last, last, &fl);
	return l == last && (fl & X86_F_MOVABLE);
}

/* キャッシュから sc を作る。使えなければ 0。id にファイルの同一性 (gs.c に渡す) */
static int scan_from_cache(int fd, u64 key, const struct range *rg, int n, struct scan *sc, u64 *id)
{
	u64 *ents;
	i64 cnt = lk_scan_get(fd, key, &ents, id);
	if (cnt < 0)
		return 0;
	int ok = 1;
	for (i64 i = 0; i < cnt && ok; i++) {
		u64 e = ents[i], addr;
		if (!off_to_addr(rg, n, FC_SITE(e), &addr) || *(u8 *)addr != 0x0f || *(u8 *)(addr + 1) != 0x05) {
			ok = 0;
			break;
		}
		push(&sc->sites, &sc->nsites, &sc->capsites, addr);
		if (FC_DISP(e)) {
			if (!check_disp(addr, FC_DISP(e), FC_LAST(e)))
				ok = 0;
			push(&sc->fast, &sc->nfast, &sc->capfast, addr | (e & ~((1ull << 48) - 1)));
		}
	}
	free(ents);
	if (!ok) {
		sc->nsites = sc->nfast = 0;
		lkr_log("スキャンのキャッシュが中身と合いません。スキャンし直します");
	}
	return ok;
}

static void scan_to_cache(int fd, u64 key, const struct range *rg, int n, const struct scan *sc, u64 *id)
{
	u64 *ents = malloc((sc->nsites + 1) * sizeof(u64));
	size_t k = 0, j = 0;
	/* sites と fast はどちらも番地の順 */
	for (size_t i = 0; i < sc->nsites; i++) {
		u64 off;
		if (!addr_to_off(rg, n, sc->sites[i], &off)) {
			free(ents);
			return;
		}
		u64 e = off;
		while (j < sc->nfast && FC_SITE(sc->fast[j]) < sc->sites[i])
			j++;
		if (j < sc->nfast && FC_SITE(sc->fast[j]) == sc->sites[i])
			e |= sc->fast[j] & ~((1ull << 48) - 1);
		ents[k++] = e;
	}
	lk_scan_put(fd, key, ents, k, id);
	free(ents);
}

/*
 * [lo, hi) のコード領域の中の、ranges の範囲をデコードして syscall 命令を書き換え、領域を表に登録する
 * (前にあった [lo, hi) の領域は除く)。メモリは書き込める状態であること。fd が 0 以上なら、範囲はそのファイルの
 * 中身で、走査の結果をキャッシュする
 */
static void patch_ranges(const struct range *rg, int n, u64 lo, u64 hi, const char *what, int fd, int go,
			 const u64 *fde, size_t nfde)
{
	struct scan sc = {0};
	u64 bytes = 0;
	int cached = 0;
	u64 key = 0, id[SCAN_ID_N] = {0};
	if (fd >= 0) {
		for (int i = 0; i < n; i++)
			if (rg[i].off == ~0ull)
				fd = -1;
	}
	/*
	 * g の読み書き (FS_*) を書き換えるのは Go のコードだけ (go が 0 でないもの)。glibc の libc.so.6 にも同じ形 (%fs:-8 の
	 * TLS) が 300 個ほどあるが、ほかの %fs の命令 (スタック保護の %fs:0x28 など) と同じく、FS base が消えていれば
	 * VEH が入れ直す (trap.c) ので書き換えなくてよい。書き換えると exec のたびに 0.2ms ほど (キャッシュの確かめと
	 * スタブの書き込み、そのページの書き込み時コピー) かかっていた
	 */
	if (fd >= 0) {
		key = ranges_key(rg, n);
		cached = scan_from_cache(fd, key, rg, n, &sc, id);
		if (cached && go != 0 && !scan_fs_from_cache(fd, key, rg, n, &sc)) {
			sc.nsites = sc.nfast = sc.nfs = 0;
			cached = 0;
		}
	}
	if (!cached) {
		for (int i = 0; i < n; i++) {
			sc.l1 = sc.l2 = 0;
			x86_sweep((const u8 *)rg[i].addr, rg[i].len, rg[i].addr, scan_cb, &sc);
			bytes += rg[i].len;
		}
		drop_targeted(&sc);
		qsort(sc.sites, sc.nsites, sizeof(u64), cmp_u64);
		qsort(sc.fast, sc.nfast, sizeof(u64), cmp_fc);
		if (go == 0)
			sc.nfs = 0;
		if (fd >= 0) {
			scan_to_cache(fd, key, rg, n, &sc, id);
			if (go != 0)
				scan_fs_to_cache(fd, key, rg, n, &sc);
		}
	}
	free(sc.targets);
	if (lkr_verbose)
		lkr_log("%s: %s", what, cached ? "スキャンのキャッシュを使いました" : "スキャンしました");
	AcquireSRWLockExclusive(&patch_lock);
	for (size_t i = 0; i < sc.nsites; i++) {
		u8 *p = (u8 *)sc.sites[i];
		p[0] = 0xcc; /* int3 */
		p[1] = 0x90; /* nop */
	}
	qsort(sc.sites, sc.nsites, sizeof(u64), cmp_u64);
	size_t nfast = fast_install(lo, hi, sc.fast, sc.nfast);
	size_t nfs = fs_install(lo, hi, sc.fsites, sc.nfs);
	struct region r = {lo, hi, sc.sites, sc.nsites};
	regions_update(lo, hi, &r);
	/* ARCH_SET_GS を使い始めたプロセスなら %gs の命令も書き換える。まだなら範囲を覚えておく (gs.c) */
	gs_forget(lo, hi);
	int has_id = fd >= 0 && (id[0] | id[1]);
	for (int i = 0; i < n; i++)
		gs_note_range(rg[i].addr, rg[i].len, has_id ? id : NULL, rg[i].off, fde, nfde, fd);
	ReleaseSRWLockExclusive(&patch_lock);
	/* Go のコード (g の読み書きがある): nil 参照などの例外をデバッガに受けてもらう (trap.c)。セクション名で Go でないと
	 * わかったもの (glibc など) は頼まない。わからなければ (go < 0) 今まで通り頼む */
	if (sc.nfs && go != 0)
		trap_debug_request();
	if (lkr_verbose)
		lkr_log("%s: syscall 命令 %zu 個 (ファストパス %zu、int3 %zu)、g の読み出し %zu 個、デコードできないバイト %zu",
			what, sc.nsites, nfast, sc.nsites - nfast, nfs, sc.bad);
	free(sc.fast);
	free(sc.fsites);
}

/*
 * Go のバイナリか (セクション名で見る: .go.buildinfo、.gopclntab、.note.go.buildid)。名前の表が読めなければ -1。
 * g の読み書きの形 (fs_form) だけでは決めない: glibc の libc.so.6 の TLS の読み書きにも同じ形が 306 個あり、
 * ほぼすべてのプロセスがデバッガを頼んで、例外と int3 の syscall のたびに ydkd を往復していた
 */
static int elf_is_go(int fd, const struct elf64_ehdr *eh, const struct elf64_shdr *sh)
{
	if (eh->shstrndx >= eh->shnum)
		return -1;
	const struct elf64_shdr *st = &sh[eh->shstrndx];
	if (!st->size || st->size > (16u << 20))
		return -1;
	char *names = malloc(st->size + 1);
	int go = -1;
	if (names && pread_all(fd, names, st->size, st->offset) == (i64)st->size) {
		names[st->size] = 0;
		go = 0;
		for (int i = 0; i < eh->shnum && !go; i++) {
			const char *nm = sh[i].name < st->size ? names + sh[i].name : "";
			go = !strcmp(nm, ".go.buildinfo") || !strcmp(nm, ".gopclntab") || !strcmp(nm, ".note.go.buildid");
		}
	}
	free(names);
	return go;
}

/* --- .eh_frame の関数の範囲 (gs.c の fde_filter) ---------------------------------------- */
static u64 eh_uleb(const u8 **p, const u8 *e)
{
	u64 v = 0;
	for (int s = 0; *p < e && s < 64; s += 7) {
		u8 b = *(*p)++;
		v |= (u64)(b & 0x7f) << s;
		if (!(b & 0x80))
			break;
	}
	return v;
}

static i64 eh_sleb(const u8 **p, const u8 *e)
{
	i64 v = 0;
	int s = 0;
	u8 b = 0;
	while (*p < e && s < 64) {
		b = *(*p)++;
		v |= (i64)(b & 0x7f) << s;
		s += 7;
		if (!(b & 0x80))
			break;
	}
	if (s < 64 && (b & 0x40))
		v |= -((i64)1 << s);
	return v;
}

/* DW_EH_PE の形 enc の値を読む。pcrel (0x10) は at (その値の番地) からの相対。読めない形なら *ok を 0 */
static u64 eh_read(const u8 **p, const u8 *e, u8 enc, u64 at, int *ok)
{
	const u8 *q = *p;
	u64 v = 0;
	int n;
	switch (enc & 0x0f) {
	case 0x00: case 0x04: case 0x0c: n = 8; break;
	case 0x02: case 0x0a: n = 2; break;
	case 0x03: case 0x0b: n = 4; break;
	case 0x01: v = eh_uleb(&q, e); n = 0; break;
	case 0x09: v = (u64)eh_sleb(&q, e); n = 0; break;
	default: *ok = 0; return 0;
	}
	if (n) {
		if (e - q < n) {
			*ok = 0;
			return 0;
		}
		u64 raw = 0;
		memcpy(&raw, q, (size_t)n);
		q += n;
		v = raw;
		if ((enc & 0x08) && n < 8) /* sdata2 / sdata4 は符号を広げる */
			v = (u64)((i64)(raw << (64 - n * 8)) >> (64 - n * 8));
	}
	if ((enc & 0x70) == 0x10)
		v += at;
	else if (enc & 0x70) /* datarel などは使われない */
		*ok = 0;
	*p = q;
	return v;
}

static int cmp_u64pair(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? -1 : x > y;
}

/*
 * ART の oat (.rodata が "oat\n" で始まる) のメソッドとトランポリンの範囲 (gs_oat_methods) を、ファイルの中の位置の
 * [lo, hi) の組にする。oat でないか見つからなければ 0
 */
static size_t elf_oat_ranges(int fd, const struct elf64_shdr *tx, const struct elf64_shdr *ro, u64 **out)
{
	char magic[4];
	if (!tx->size || tx->size > (512u << 20) || ro->size < 4 || ro->size > (512u << 20) ||
	    pread_all(fd, magic, 4, ro->offset) != 4 || memcmp(magic, "oat\n", 4))
		return 0;
	u8 *t = malloc(tx->size), *r = malloc(ro->size);
	u64 *m = NULL;
	size_t n = 0;
	if (t && r && pread_all(fd, t, tx->size, tx->offset) == (i64)tx->size &&
	    pread_all(fd, r, ro->size, ro->offset) == (i64)ro->size)
		n = gs_oat_methods(t, tx->addr, tx->size, r, ro->addr, ro->size, &m);
	free(t);
	free(r);
	for (size_t i = 0; i < n * 2; i++)
		m[i] = m[i] - tx->addr + tx->offset;
	*out = m;
	return n;
}

/*
 * .eh_frame の FDE (関数の範囲) を、ファイルの中の位置の [lo, hi) の組の表にする (lo の順、重なりはまとめる)。
 * %gs の命令の書き換え (gs.c) はこの中の候補だけを書き換え、.text に置いたデータ (BoringSSL の vpaes の文字列など)
 * を壊さない。.eh_frame が無いか読めなければ 0 (*out は NULL で、絞らない)。oat が NULL でなく、.eh_frame の無い
 * ART の oat なら、メソッドの範囲 (elf_oat_ranges) を返して *oat を 1 にする (.text と .rodata を読むので、走査の
 * キャッシュに無いときだけ: gs.c の ensure_fde)
 */
static size_t elf_fde_ranges(int fd, const struct elf64_ehdr *eh, const struct elf64_shdr *sh, u64 **out, int *oat)
{
	*out = NULL;
	if (oat)
		*oat = 0;
	if (eh->shstrndx >= eh->shnum)
		return 0;
	const struct elf64_shdr *ss = &sh[eh->shstrndx];
	if (!ss->size || ss->size > (16u << 20))
		return 0;
	char *names = malloc(ss->size + 1);
	const struct elf64_shdr *ef = NULL, *tx = NULL, *ro = NULL;
	if (names && pread_all(fd, names, ss->size, ss->offset) == (i64)ss->size) {
		names[ss->size] = 0;
		for (int i = 0; i < eh->shnum; i++) {
			if (sh[i].type != SHT_PROGBITS || sh[i].name >= ss->size)
				continue;
			const char *nm = names + sh[i].name;
			if (!strcmp(nm, ".eh_frame"))
				ef = &sh[i];
			else if (!strcmp(nm, ".text") && (sh[i].flags & SHF_EXECINSTR))
				tx = &sh[i];
			else if (!strcmp(nm, ".rodata"))
				ro = &sh[i];
		}
	}
	free(names);
	if (!ef && oat && tx && ro) {
		size_t n = elf_oat_ranges(fd, tx, ro, out);
		*oat = n != 0;
		return n;
	}
	if (!ef || ef->size < 8 || ef->size > (64u << 20))
		return 0;
	u8 *buf = malloc(ef->size);
	if (!buf || pread_all(fd, buf, ef->size, ef->offset) != (i64)ef->size) {
		free(buf);
		return 0;
	}
	struct {
		u64 off;
		u8 enc;
	} cie[64];
	size_t ncie = 0, nr = 0, cap = 0;
	u64 *r = NULL;
	const u8 *b = buf, *end = buf + ef->size, *p = buf;
	while (end - p >= 4) {
		const u8 *ent = p;
		u32 l32;
		u64 len;
		memcpy(&l32, p, 4);
		p += 4;
		if (!l32)
			break; /* 終わりの印 */
		if (l32 == 0xffffffffu) {
			if (end - p < 8)
				break;
			memcpy(&len, p, 8);
			p += 8;
		} else {
			len = l32;
		}
		if (len > (u64)(end - p) || len < 4)
			break;
		const u8 *next = p + len, *idpos = p;
		u32 id;
		memcpy(&id, p, 4);
		p += 4;
		if (!id) {
			/* CIE: 拡張の文字列の R が FDE の番地の形 (無ければ absptr) */
			u8 enc = 0, ver = p < next ? *p++ : 0;
			const char *aug = (const char *)p;
			size_t al = strnlen(aug, (size_t)(next - p));
			if (al < (size_t)(next - p)) {
				p += al + 1;
				eh_uleb(&p, next);
				eh_sleb(&p, next);
				if (ver == 1)
					p++;
				else
					eh_uleb(&p, next);
				if (al && aug[0] == 'z') {
					eh_uleb(&p, next);
					for (size_t k = 1; k < al && p < next; k++) {
						int ok = 1;
						if (aug[k] == 'R')
							enc = *p++;
						else if (aug[k] == 'L')
							p++;
						else if (aug[k] == 'P') {
							u8 pe = *p++;
							eh_read(&p, next, pe & 0x0f, 0, &ok); /* 個人の関数の番地は飛ばすだけ */
						} else if (aug[k] != 'S' && aug[k] != 'B' && aug[k] != 'G')
							break;
						if (!ok)
							break;
					}
				}
				if (ncie < sizeof cie / sizeof cie[0])
					cie[ncie++] = (typeof(cie[0])){(u64)(ent - b), enc};
			}
		} else if ((u64)(idpos - b) >= id) {
			/* FDE: CIE は id のある所から id バイト前 */
			u64 coff = (u64)(idpos - b) - id;
			int found = 0, ok = 1;
			u8 enc = 0;
			for (size_t k = 0; k < ncie && !found; k++)
				if (cie[k].off == coff)
					enc = cie[k].enc, found = 1;
			u64 pc = found ? eh_read(&p, next, enc, ef->addr + (u64)(p - b), &ok) : 0;
			u64 range = found && ok ? eh_read(&p, next, enc & 0x0f, 0, &ok) : 0;
			for (int i = 0; ok && pc && range && i < eh->shnum; i++) {
				if (sh[i].type != SHT_PROGBITS || !(sh[i].flags & SHF_EXECINSTR) || pc < sh[i].addr ||
				    pc >= sh[i].addr + sh[i].size)
					continue;
				u64 lo = pc - sh[i].addr + sh[i].offset, hi = lo + range;
				if (hi > sh[i].offset + sh[i].size)
					hi = sh[i].offset + sh[i].size;
				if (nr == cap) {
					cap = cap ? cap * 2 : 256;
					u64 *nrr = realloc(r, cap * 2 * sizeof(u64));
					if (!nrr) {
						free(r);
						free(buf);
						return 0;
					}
					r = nrr;
				}
				r[nr * 2] = lo;
				r[nr * 2 + 1] = hi;
				nr++;
				break;
			}
		}
		p = next;
	}
	free(buf);
	if (!nr) {
		free(r);
		return 0;
	}
	qsort(r, nr, 2 * sizeof(u64), cmp_u64pair);
	size_t k = 0;
	for (size_t i = 0; i < nr; i++) {
		if (k && r[i * 2] <= r[(k - 1) * 2 + 1]) {
			if (r[i * 2 + 1] > r[(k - 1) * 2 + 1])
				r[(k - 1) * 2 + 1] = r[i * 2 + 1];
		} else {
			r[k * 2] = r[i * 2];
			r[k * 2 + 1] = r[i * 2 + 1];
			k++;
		}
	}
	*out = r;
	return k;
}

/*
 * 実行可能なセクション (SHF_EXECINSTR) のうち、ファイルの [off, off+len) に入る部分を、addr に写した
 * ときの範囲として返す。セクションヘッダが無ければ -1。*go に elf_is_go の結果、*fde に関数の範囲 (elf_fde_ranges)。
 * base は ELF の先頭のファイルの中の位置 (ふつうは 0。APK の中に置いたライブラリならその位置)。セクションの位置に
 * 足してから使うので、下の関数 (名前の表、.eh_frame、oat の範囲) も、返す範囲と関数の範囲もファイルの中の位置になる
 */
static int exec_sections(int fd, const struct elf64_ehdr *eh, u64 base, u64 off, u64 len, u64 addr,
			 struct range **out, int *go, u64 **fde, size_t *nfde)
{
	if (!eh->shoff || !eh->shnum || eh->shentsize != sizeof(struct elf64_shdr))
		return -1;
	struct elf64_shdr *sh = calloc(eh->shnum, sizeof *sh);
	if (pread_all(fd, sh, (u64)eh->shnum * sizeof *sh, base + eh->shoff) != (i64)(eh->shnum * sizeof *sh)) {
		free(sh);
		return -1;
	}
	for (int i = 0; i < eh->shnum; i++)
		sh[i].offset += base;
	*go = elf_is_go(fd, eh, sh);
	/* 関数の範囲は %gs を書き換えるプロセスだけが要る。まだなら gs.c が ARCH_SET_GS のときに読み直す
	 * (elf_fde_by_path。ふつうのプロセスの exec と mmap で .eh_frame を読まない) */
	*nfde = gs_is_active() ? elf_fde_ranges(fd, eh, sh, fde, NULL) : 0;
	struct range *rg = calloc(eh->shnum, sizeof *rg);
	int n = 0;
	for (int i = 0; i < eh->shnum; i++) {
		if (sh[i].type != SHT_PROGBITS || !(sh[i].flags & SHF_EXECINSTR))
			continue;
		u64 s = sh[i].offset, e = sh[i].offset + sh[i].size;
		if (s < off)
			s = off;
		if (e > off + len)
			e = off + len;
		if (s >= e)
			continue;
		rg[n].addr = addr + (s - off);
		rg[n].len = e - s;
		rg[n].off = s;
		n++;
	}
	free(sh);
	*out = rg;
	return n;
}

static int read_ehdr_at(int fd, struct elf64_ehdr *eh, u64 at)
{
	return pread_all(fd, eh, sizeof *eh, at) == sizeof *eh && !memcmp(eh->ident, "\177ELF", 4) &&
	       eh->ident[4] == 2 && eh->machine == 62;
}

static int read_ehdr(int fd, struct elf64_ehdr *eh)
{
	return read_ehdr_at(fd, eh, 0);
}

size_t elf_fde_by_fd(int fd, u64 **out, int *oat)
{
	*out = NULL;
	*oat = 0;
	size_t n = 0;
	struct elf64_ehdr eh;
	if (read_ehdr(fd, &eh) && eh.shoff && eh.shnum && eh.shentsize == sizeof(struct elf64_shdr)) {
		struct elf64_shdr *sh = calloc(eh.shnum, sizeof *sh);
		if (sh && pread_all(fd, sh, (u64)eh.shnum * sizeof *sh, eh.shoff) == (i64)(eh.shnum * sizeof *sh))
			n = elf_fde_ranges(fd, &eh, sh, out, oat);
		free(sh);
	}
	return n;
}

size_t elf_fde_by_path(const char *path, u64 dev, u64 ino, u64 **out, int *oat)
{
	*out = NULL;
	*oat = 0;
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, path, 02000000 /* O_CLOEXEC */, 0);
	if (fd < 0)
		return 0;
	size_t n = 0;
	struct lkl_stat st;
	if (LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH) == 0 && st.st_dev == dev && st.st_ino == ino)
		n = elf_fde_by_fd((int)fd, out, oat);
	LK1(__lkl__NR_close, fd);
	return n;
}

static void scan_mapping32(int fd, u64 addr, u64 len, u64 off);

void elf_scan_mapping(int fd, u64 addr, u64 len, u64 off)
{
	/* i386 のプロセス: syscall 命令の書き換えは無く、%gs の命令を書き換える (gs32.c) */
	if (lkr_ia32) {
		scan_mapping32(fd, addr, len, off);
		return;
	}
	struct elf64_ehdr eh;
	struct range *rg = NULL;
	int n = -1, go = -1;
	u64 *fde = NULL;
	size_t nfde = 0;
	if (read_ehdr(fd, &eh))
		n = exec_sections(fd, &eh, 0, off, len, addr, &rg, &go, &fde, &nfde);
	else if (off && read_ehdr_at(fd, &eh, off))
		/* APK の中に圧縮せずに置いたライブラリ (Android の linker が APK から直に写す)。ファイルの先頭は ZIP の頭。
		 * 写したのが ELF の最初の PT_LOAD なら、その位置に ELF の頭がある。WebView (libwebviewchromium.so) は
		 * 最初の PT_LOAD が R E で .dynstr や .rodata も入るので、全部をたどると文字列を %gs の命令と読んで
		 * 書き換え、シンボルの名前が壊れて dlopen が失敗した (「ASystemFontIterator_close」の "e\0AS" が
		 * add %al,%gs:0x53(%rcx) に見える) */
		n = exec_sections(fd, &eh, off, off, len, addr, &rg, &go, &fde, &nfde);
	if (n < 0) {
		/* ELF でないか、セクションヘッダが無い: 写した範囲を全部たどる */
		struct range whole = {addr, len, off};
		patch_ranges(&whole, 1, addr, addr + len, "mmap", fd, -1, NULL, 0);
		return;
	}
	char what[64];
	snprintf(what, sizeof what, "mmap 0x%llx+0x%llx", (unsigned long long)addr, (unsigned long long)len);
	patch_ranges(rg, n, addr, addr + len, what, fd, go, fde, nfde);
	free(rg);
	free(fde);
}

static DWORD win_prot(u32 f)
{
	if (f & PF_X)
		return (f & PF_W) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
	if (f & PF_W)
		return PAGE_READWRITE;
	if (f & PF_R)
		return PAGE_READONLY;
	return PAGE_NOACCESS;
}

/* 1つの ELF を読み込んだ結果 */
struct loaded {
	u64 bias, entry, phdr, phnum, lo, hi, brk_start, brk_max;
	char interp[256]; /* PT_INTERP (無ければ空) */
};

/* path を開く。xfd が 0 以上なら開かずにその fd を複製する (ydkd が LKL の持つ実行ファイルから作ったもの。/proc を
 * たどらず、実行だけ許されたファイルも読める) */
static int open_elf(const char *path, int xfd)
{
	if (xfd >= 0)
		return lsys(__lkl__NR_fcntl, xfd, 1030 /* F_DUPFD_CLOEXEC */, 0, 0);
	return lsys(__lkl__NR_openat, LKL_AT_FDCWD, (i64)path, LKL_O_RDONLY, 0);
}

/* ELF を1つ読み込む。with_brk なら brk 用の範囲も予約する */
static int load_one(const char *path, int xfd, struct loaded *L, int with_brk)
{
	struct elf64_phdr *ph = NULL;
	struct range *rg = NULL;
	int fd = open_elf(path, xfd);
	if (fd < 0) {
		lkr_log("%s を開けません (%lld)", path, (long long)fd);
		return -1;
	}
	memset(L, 0, sizeof *L);
	struct elf64_ehdr eh;
	if (!read_ehdr(fd, &eh) || (eh.type != 2 && eh.type != 3)) {
		/* i386 の ELF なら呼んだ側が 32 ビットの読み込みに回す (-2) */
		if (!memcmp(eh.ident, "\177ELF", 4) && eh.ident[4] == 1 && eh.machine == 3) {
			lsys(__lkl__NR_close, fd, 0, 0, 0);
			return -2;
		}
		lkr_log("%s は x86-64 の ELF 実行ファイルではありません", path);
		goto fail;
	}
	ph = calloc(eh.phnum, sizeof *ph);
	if (pread_all(fd, ph, (u64)eh.phnum * sizeof *ph, eh.phoff) != (i64)(eh.phnum * sizeof *ph))
		goto fail;

	u64 lo = ~0ull, hi = 0;
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type == PT_INTERP) {
			u64 n = ph[i].filesz < sizeof L->interp ? ph[i].filesz : sizeof L->interp - 1;
			if (pread_all(fd, L->interp, n, ph[i].offset) != (i64)n)
				goto fail;
			L->interp[n] = 0;
		}
		if (ph[i].type != PT_LOAD)
			continue;
		if (ph[i].vaddr < lo)
			lo = ph[i].vaddr;
		if (ph[i].vaddr + ph[i].memsz > hi)
			hi = ph[i].vaddr + ph[i].memsz;
	}
	if (hi == 0) {
		lkr_log("%s に PT_LOAD がありません", path);
		goto fail;
	}

	u64 res_lo = lo & ~0xffffull;
	u64 res_size = PAGE_UP(hi) - res_lo + (with_brk ? BRK_RESERVE : 0);
	u64 bias = 0;
	void *base;
	if (eh.type == 2) {
		base = VirtualAlloc((void *)res_lo, res_size, MEM_RESERVE, PAGE_NOACCESS);
	} else {
		base = VirtualAlloc(NULL, res_size, MEM_RESERVE, PAGE_NOACCESS);
		bias = (u64)base - res_lo;
	}
	if (!base) {
		lkr_log("0x%llx から 0x%llx バイトを予約できません (err %lu)",
			(unsigned long long)res_lo, (unsigned long long)res_size, GetLastError());
		goto fail;
	}

	/* まず全部 RW で確保して中身を読み込む */
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type != PT_LOAD)
			continue;
		u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP(ph[i].vaddr + ph[i].memsz + bias);
		if (!VirtualAlloc((void *)s, e - s, MEM_COMMIT, PAGE_READWRITE)) {
			lkr_log("セグメントを確保できません (err %lu)", GetLastError());
			goto fail;
		}
		if (ph[i].filesz &&
		    pread_all(fd, (void *)(ph[i].vaddr + bias), ph[i].filesz, ph[i].offset) != (i64)ph[i].filesz) {
			lkr_log("セグメントを読めません");
			goto fail;
		}
	}

	if (lkr_verbose)
		lkr_log("%s: 読み込みました", path);
	/* /proc/self/maps に載せる (procmaps.c) */
	{
		struct lkl_stat st;
		memset(&st, 0, sizeof st);
		lsys(__lkl__NR_newfstatat, fd, (i64) "", (i64)&st, LKL_AT_EMPTY_PATH);
		char abs[512];
		if (path[0] != '/' && lsys(__lkl__NR_getcwd, (i64)abs, sizeof abs - 256, 0, 0) > 0)
			snprintf(abs + strlen(abs), 256, "/%s", path);
		else
			snprintf(abs, sizeof abs, "%s", path);
		for (int i = 0; i < eh.phnum; i++) {
			if (ph[i].type != PT_LOAD)
				continue;
			u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP(ph[i].vaddr + ph[i].filesz + bias);
			if (e > s)
				maps_note(s, e - s, abs, PAGE_DOWN(ph[i].offset), st.st_dev, st.st_ino);
		}
	}
	L->bias = bias;
	L->entry = eh.entry + bias;
	L->phnum = eh.phnum;
	for (int i = 0; i < eh.phnum; i++)
		if (ph[i].type == PT_PHDR)
			L->phdr = ph[i].vaddr + bias;
	if (!L->phdr) {
		for (int i = 0; i < eh.phnum; i++)
			if (ph[i].type == PT_LOAD && ph[i].offset <= eh.phoff &&
			    eh.phoff < ph[i].offset + ph[i].filesz)
				L->phdr = ph[i].vaddr - ph[i].offset + eh.phoff + bias;
	}
	L->lo = lo + bias;
	L->hi = hi + bias;
	L->brk_start = PAGE_UP(hi + bias);
	L->brk_max = res_lo + bias + res_size;

	/* 実行可能なセクションを走査する。セクションヘッダが無ければ PF_X のセグメント */
	int n = -1, go = -1;
	u64 *fde = NULL;
	size_t nfde = 0;
	if (eh.shoff && eh.shnum && eh.shentsize == sizeof(struct elf64_shdr)) {
		struct elf64_shdr *sh = calloc(eh.shnum, sizeof *sh);
		if (pread_all(fd, sh, (u64)eh.shnum * sizeof *sh, eh.shoff) == (i64)(eh.shnum * sizeof *sh)) {
			go = elf_is_go(fd, &eh, sh);
			/* exec した直後は ARCH_SET_GS の前なので読まない (使うなら gs.c が elf_fde_by_path で読む) */
			rg = calloc(eh.shnum, sizeof *rg);
			n = 0;
			for (int i = 0; i < eh.shnum; i++) {
				if (sh[i].type != SHT_PROGBITS || !(sh[i].flags & SHF_EXECINSTR))
					continue;
				u64 a = sh[i].addr + bias;
				if (a < L->lo || a + sh[i].size > L->hi)
					continue;
				rg[n++] = (struct range){a, sh[i].size, sh[i].offset};
			}
		}
		free(sh);
	}
	if (n <= 0) {
		free(rg);
		rg = calloc(eh.phnum, sizeof *rg);
		n = 0;
		for (int i = 0; i < eh.phnum; i++)
			if (ph[i].type == PT_LOAD && (ph[i].flags & PF_X))
				rg[n++] = (struct range){ph[i].vaddr + bias, ph[i].filesz, ph[i].offset};
	}
	/* トランポリンは brk の範囲の外に置く (fast.c は hi の上から探す) */
	patch_ranges(rg, n, L->lo, with_brk ? L->brk_max : L->hi, path, fd, go, fde, nfde);
	free(fde);

	/* 最後に各セグメントの保護属性を付ける。ページを共有するときは後のものが勝つ */
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type != PT_LOAD)
			continue;
		u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP(ph[i].vaddr + ph[i].memsz + bias);
		DWORD old;
		VirtualProtect((void *)s, e - s, win_prot(ph[i].flags), &old);
	}
	FlushInstructionCache(GetCurrentProcess(), (void *)L->lo, L->hi - L->lo);

	lsys(__lkl__NR_close, fd, 0, 0, 0);
	free(ph);
	free(rg);
	if (lkr_verbose)
		lkr_log("%s: 0x%llx-0x%llx entry=0x%llx%s%s", path, (unsigned long long)L->lo,
			(unsigned long long)L->hi, (unsigned long long)L->entry, *L->interp ? " interp=" : "",
			L->interp);
	return 0;
fail:
	lsys(__lkl__NR_close, fd, 0, 0, 0);
	free(ph);
	free(rg);
	return -1;
}

/*
 * 大きな実行ファイル (動的リンクのものも静的なものも) と ld.so を、ld.so がライブラリを写すのと同じ順の mmap で写す
 * (glibc の _dl_map_segments)。sys.c の mmap の道を通るので、読むだけのファイルの区画のビュー (shm.c) になってプロセスの
 * 間で共有され、exec のたびにファイル全体を私有のメモリに読み込む手間 (1MB で 0.4〜0.75ms ほど。perl 4MB で 2.5ms) が
 * 無くなる。実行できるセグメントの syscall 命令 (Go なら g の読み書きも) は、セグメントを重ねるときに sys.c が書き換え
 * (view_scan)、書き換えたページだけがそのプロセスの私有になる。with_brk なら brk の範囲も予約する。LM_MIN より小さい
 * もの、ET_EXEC で番地が空いていないもの、hostfs のファイル (ydkd が読むだけの区画を作らない)、写せなかったものは 0 を
 * 返し、呼ぶ側が今まで通り読み込む (load_one)。1 なら写した
 */
#define LM_PROT_NONE 0
#define LM_PROT_READ 1
#define LM_PROT_WRITE 2
#define LM_PROT_EXEC 4
#define LM_MAP_PRIVATE 0x02
#define LM_MAP_FIXED 0x10
#define LM_MAP_ANONYMOUS 0x20

static int lm_prot(u32 f)
{
	return ((f & PF_R) ? LM_PROT_READ : 0) | ((f & PF_W) ? LM_PROT_WRITE : 0) | ((f & PF_X) ? LM_PROT_EXEC : 0);
}

/* これより小さいファイルは今まで通り読み込む (ビューにならず、mmap の手間のほうが大きい) */
#define LM_MIN (256ull << 10)

static int load_mmap(const char *path, int xfd, struct loaded *L, int with_brk)
{
	int fd = open_elf(path, xfd);
	if (fd < 0)
		return 0;
	struct elf64_ehdr eh;
	struct elf64_phdr *ph = NULL;
	int ok = 0, nl = 0;
	u64 base = 0, maplen = 0;
	void *brk = NULL;
	char interp[sizeof L->interp] = "";
	struct lkl_stat st;
	memset(&st, 0, sizeof st);
	if (lsys(__lkl__NR_newfstatat, fd, (i64) "", (i64)&st, LKL_AT_EMPTY_PATH) < 0 || st.st_size < LM_MIN)
		goto out;
	if (!read_ehdr(fd, &eh) || (eh.type != 2 && eh.type != 3) || !eh.phnum || eh.phentsize != sizeof *ph ||
	    eh.phnum > 64)
		goto out;
	ph = calloc(eh.phnum, sizeof *ph);
	if (pread_all(fd, ph, (u64)eh.phnum * sizeof *ph, eh.phoff) != (i64)(eh.phnum * sizeof *ph))
		goto out;
	/* PT_LOAD は vaddr の順 (ELF の決まり)。glibc と同じく、ファイルの位置と番地のページの中の位置が同じであること */
	struct elf64_phdr *ld[64];
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type == PT_INTERP) {
			u64 n = ph[i].filesz < sizeof interp ? ph[i].filesz : sizeof interp - 1;
			if (pread_all(fd, interp, n, ph[i].offset) != (i64)n)
				goto out;
			interp[n] = 0;
		}
		if (ph[i].type != PT_LOAD)
			continue;
		if ((ph[i].vaddr & (PAGE_SZ - 1)) != (ph[i].offset & (PAGE_SZ - 1)) || ph[i].filesz > ph[i].memsz ||
		    (nl && ph[i].vaddr < ld[nl - 1]->vaddr + ld[nl - 1]->memsz))
			goto out;
		ld[nl++] = &ph[i];
	}
	if (!nl)
		goto out;
	/* ファイルの位置と番地の対応が最初のセグメントとずれたセグメント (GNU ld はデータを 1 ページ先に置くことがある。
	 * python3 は 1.5MB) は、ビューの書き込み時コピーに読み込むことになり、全体を読み込むより遅い (1KB あたり 4µs ほど。
	 * 全体を読み込むのは 0.7µs ほど)。それが大きければ今まで通り読み込む */
	u64 skew = 0;
	for (int i = 1; i < nl; i++)
		if (ld[i]->vaddr - ld[i]->offset != ld[0]->vaddr - ld[0]->offset)
			skew += ld[i]->filesz;
	if (skew * 6 > (u64)st.st_size)
		goto out;
	u64 start = PAGE_DOWN(ld[0]->vaddr);
	/* ページに切り上げる: bss をページの終わりまで匿名で重ねるとき、ビューの範囲 (shm.c が覚える長さ) に収まるように。
	 * はみ出すと shm.c はビュー全体を私有のメモリに替えた (cc1 の 30MB で 22ms) */
	maplen = PAGE_UP(ld[nl - 1]->vaddr + ld[nl - 1]->memsz) - start;
	/* 最初のセグメントが実行できるもの (Go など) も、全体は読むだけで写し、そのセグメントは下で重ねるときに syscall 命令を
	 * 書き換える。全体を実行できるように写すと、書き換えのために全体を書き込み時コピーにし (shm.c はそこを書いたかも
	 * しれない範囲として覚える)、後ろのセグメントを重ねるときにファイルから読み直した (go コマンドの 5.4MB で 4.5ms) */
	int prot0 = lm_prot(ld[0]->flags), first = (prot0 & LM_PROT_EXEC) ? LM_PROT_READ : prot0;
	/* ET_EXEC は決まった番地 (空いていて 64KB 境界のときだけ。だめなら今まで通り読み込む) */
	i64 r = eh.type == 2 ? sys_mmap_view_at(start, maplen, first, fd, PAGE_DOWN(ld[0]->offset))
			     : sys_mmap_raw(0, maplen, first, LM_MAP_PRIVATE, fd, PAGE_DOWN(ld[0]->offset));
	if (r < 0 || (eh.type == 2 && (u64)r != start))
		goto out;
	base = (u64)r;
	u64 bias = base - start;
	/* 実行ファイルの brk: 写した範囲の後ろの 64KB 境界から予約する (使えなければどこでも)。セグメントを重ねる前に
	 * 予約して、トランポリン (fast.c) がそこに置かれないようにする。Linux の brk も bss の直後ではない (ずらす) */
	if (with_brk) {
		u64 want = (base + PAGE_UP(maplen) + 0xffff) & ~0xffffull;
		brk = VirtualAlloc((void *)want, BRK_RESERVE, MEM_RESERVE, PAGE_NOACCESS);
		if (!brk)
			brk = VirtualAlloc(NULL, BRK_RESERVE, MEM_RESERVE, PAGE_NOACCESS);
		if (!brk)
			goto out;
	}
	/* セグメントのページが続いていなければ、間を触れないようにする (glibc の has_holes と同じ) */
	int holes = 0;
	for (int i = 1; i < nl; i++)
		if (PAGE_DOWN(ld[i]->vaddr) != PAGE_UP(ld[i - 1]->vaddr + ld[i - 1]->filesz))
			holes = 1;
	u64 end0 = PAGE_UP(ld[0]->vaddr + ld[0]->filesz);
	if (holes && PAGE_DOWN(ld[nl - 1]->vaddr) > end0 &&
	    sys_mprotect_raw(bias + end0, PAGE_DOWN(ld[nl - 1]->vaddr) - end0, LM_PROT_NONE) < 0)
		goto out;
	for (int i = 0; i < nl; i++) {
		struct elf64_phdr *c = ld[i];
		int prot = lm_prot(c->flags);
		u64 ms = PAGE_DOWN(c->vaddr), me = PAGE_UP(c->vaddr + c->filesz);
		if ((i > 0 || prot != first) && me > ms &&
		    sys_mmap_raw(bias + ms, me - ms, prot, LM_MAP_PRIVATE | LM_MAP_FIXED, fd, PAGE_DOWN(c->offset)) < 0)
			goto out;
		/* bss: Linux のカーネルが interp を読み込むときと同じく (elf_load の padzero)、ファイルの終わりからその
		 * ページの終わりまでを 0 にし、その先は匿名の写像。ld.so は _end の後ろのページの残りを最初のメモリの確保に
		 * 使い、0 だと思っている (glibc の dl-minimal-malloc。glibc がライブラリにするように bss の終わりまでしか 0 に
		 * しないと、ページの残りにファイルの中身が残って起動の途中で落ちた) */
		u64 zero = bias + c->vaddr + c->filesz, zend = PAGE_UP(bias + c->vaddr + c->memsz);
		if (c->memsz > c->filesz) {
			u64 zpage = PAGE_UP(zero);
			if (zpage > zero) {
				if (!(prot & LM_PROT_WRITE) && sys_mprotect_raw(PAGE_DOWN(zero), PAGE_SZ, prot | LM_PROT_WRITE) < 0)
					goto out;
				memset((void *)zero, 0, zpage - zero);
				if (!(prot & LM_PROT_WRITE))
					sys_mprotect_raw(PAGE_DOWN(zero), PAGE_SZ, prot);
			}
			if (zend > zpage &&
			    sys_mmap_raw(zpage, zend - zpage, prot, LM_MAP_PRIVATE | LM_MAP_FIXED | LM_MAP_ANONYMOUS, -1, 0) < 0)
				goto out;
		}
	}
	memset(L, 0, sizeof *L);
	L->bias = bias;
	L->entry = eh.entry + bias;
	L->phnum = eh.phnum;
	for (int i = 0; i < eh.phnum; i++)
		if (ph[i].type == PT_PHDR)
			L->phdr = ph[i].vaddr + bias;
	if (!L->phdr && ld[0]->offset <= eh.phoff && eh.phoff < ld[0]->offset + ld[0]->filesz)
		L->phdr = ld[0]->vaddr - ld[0]->offset + eh.phoff + bias;
	L->lo = ld[0]->vaddr + bias;
	L->hi = ld[nl - 1]->vaddr + ld[nl - 1]->memsz + bias;
	if (brk) {
		L->brk_start = (u64)brk;
		L->brk_max = (u64)brk + BRK_RESERVE;
	}
	memcpy(L->interp, interp, sizeof interp);
	ok = 1;
	if (lkr_verbose)
		lkr_log("%s: mmap でマップしました (0x%llx-0x%llx、entry=0x%llx)", path, (unsigned long long)L->lo,
			(unsigned long long)L->hi, (unsigned long long)L->entry);
out:
	if (!ok && base)
		sys_munmap_raw(base, maplen);
	if (!ok && brk)
		VirtualFree(brk, 0, MEM_RELEASE);
	lsys(__lkl__NR_close, fd, 0, 0, 0);
	free(ph);
	return ok;
}

/* --- i386 (internal/ia32.md) ------------------------------------------------------ */
struct elf32_ehdr {
	u8 ident[16];
	uint16_t type, machine;
	u32 version, entry, phoff, shoff, flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf32_phdr {
	u32 type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

/*
 * i386 の ELF を 1 つ読み込む (load_one の 32 ビットの版)。番地はみな 4GB より下: ET_EXEC は指定どおり、ET_DYN の
 * 実行ファイルは Linux の i386 と同じ 0x56555000 のあたり (空いていなければ上から探す)、インタプリタは上から探す。
 * syscall 命令の書き換えは無い (int $0x80 は VEH が受ける)
 */
static int load_one32(const char *path, int xfd, struct loaded *L, int with_brk)
{
	struct elf32_phdr *ph = NULL;
	int fd = open_elf(path, xfd);
	if (fd < 0) {
		lkr_log("%s を開けません (%lld)", path, (long long)fd);
		return -1;
	}
	memset(L, 0, sizeof *L);
	struct elf32_ehdr eh;
	if (pread_all(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF", 4) || eh.ident[4] != 1 ||
	    eh.machine != 3 || (eh.type != 2 && eh.type != 3) || eh.phentsize != sizeof *ph || !eh.phnum) {
		lkr_log("%s は i386 の ELF 実行ファイルではありません", path);
		goto fail;
	}
	ph = calloc(eh.phnum, sizeof *ph);
	if (pread_all(fd, ph, (u64)eh.phnum * sizeof *ph, eh.phoff) != (i64)(eh.phnum * sizeof *ph))
		goto fail;
	u64 lo = ~0ull, hi = 0;
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type == PT_INTERP) {
			u64 n = ph[i].filesz < sizeof L->interp ? ph[i].filesz : sizeof L->interp - 1;
			if (pread_all(fd, L->interp, n, ph[i].offset) != (i64)n)
				goto fail;
			L->interp[n] = 0;
		}
		if (ph[i].type != PT_LOAD)
			continue;
		if (ph[i].vaddr < lo)
			lo = ph[i].vaddr;
		if ((u64)ph[i].vaddr + ph[i].memsz > hi)
			hi = (u64)ph[i].vaddr + ph[i].memsz;
	}
	if (hi == 0) {
		lkr_log("%s に PT_LOAD がありません", path);
		goto fail;
	}
	u64 res_lo = lo & ~0xffffull;
	u64 brk_size = with_brk ? (64ull << 20) : 0;
	u64 res_size = PAGE_UP(hi) - res_lo + brk_size;
	u64 bias = 0;
	void *base = NULL;
	if (eh.type == 2) {
		if (res_lo + res_size > IA32_TOP)
			goto fail;
		base = VirtualAlloc((void *)res_lo, res_size, MEM_RESERVE, PAGE_NOACCESS);
	} else {
		/* 実行ファイル (with_brk) は 0x56555000 から、インタプリタは上から */
		if (with_brk && res_lo == 0)
			base = VirtualAlloc((void *)0x56550000ull, res_size, MEM_RESERVE, PAGE_NOACCESS);
		for (int tries = 0; !base && tries < 4; tries++) {
			u64 at = ia32_find_free(res_size, IA32_MMAP_TOP);
			if (!at)
				break;
			base = VirtualAlloc((void *)at, res_size, MEM_RESERVE, PAGE_NOACCESS);
		}
		if (base)
			bias = (u64)base - res_lo;
	}
	if (!base) {
		lkr_log("i386: 0x%llx バイトを 4GB より下に予約できません (err %lu)", (unsigned long long)res_size,
			GetLastError());
		goto fail;
	}
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type != PT_LOAD)
			continue;
		u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP((u64)ph[i].vaddr + ph[i].memsz + bias);
		if (!VirtualAlloc((void *)s, e - s, MEM_COMMIT, PAGE_READWRITE)) {
			lkr_log("セグメントを確保できません (err %lu)", GetLastError());
			goto fail;
		}
		if (ph[i].filesz &&
		    pread_all(fd, (void *)(ph[i].vaddr + bias), ph[i].filesz, ph[i].offset) != (i64)ph[i].filesz) {
			lkr_log("セグメントを読めません");
			goto fail;
		}
	}
	{
		struct lkl_stat st;
		memset(&st, 0, sizeof st);
		lsys(__lkl__NR_newfstatat, fd, (i64) "", (i64)&st, LKL_AT_EMPTY_PATH);
		char abs[512];
		if (path[0] != '/' && lsys(__lkl__NR_getcwd, (i64)abs, sizeof abs - 256, 0, 0) > 0)
			snprintf(abs + strlen(abs), 256, "/%s", path);
		else
			snprintf(abs, sizeof abs, "%s", path);
		for (int i = 0; i < eh.phnum; i++) {
			if (ph[i].type != PT_LOAD)
				continue;
			u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP((u64)ph[i].vaddr + ph[i].filesz + bias);
			if (e > s)
				maps_note(s, e - s, abs, PAGE_DOWN(ph[i].offset), st.st_dev, st.st_ino);
		}
	}
	/* %gs の命令を書き換える (gs32.c)。実行できるセクションごと (無ければ PF_X のセグメント)。いまは RW */
	{
		int done = 0;
		struct elf32_shdr {
			u32 name, type, flags, addr, offset, size, link, info, addralign, entsize;
		};
		if (eh.shoff && eh.shnum && eh.shentsize == sizeof(struct elf32_shdr)) {
			struct elf32_shdr *sh = calloc(eh.shnum, sizeof *sh);
			if (sh && pread_all(fd, sh, (u64)eh.shnum * sizeof *sh, eh.shoff) == (i64)(eh.shnum * sizeof *sh)) {
				for (int i = 0; i < eh.shnum; i++) {
					if (sh[i].type != SHT_PROGBITS || !(sh[i].flags & SHF_EXECINSTR) || !sh[i].size)
						continue;
					u64 a = sh[i].addr + bias;
					if (a < lo + bias || a + sh[i].size > hi + bias)
						continue;
					gs32_patch((u8 *)a, (u32)a, sh[i].size);
					done = 1;
				}
			}
			free(sh);
		}
		if (!done)
			for (int i = 0; i < eh.phnum; i++)
				if (ph[i].type == PT_LOAD && (ph[i].flags & PF_X) && ph[i].filesz)
					gs32_patch((u8 *)(ph[i].vaddr + bias), (u32)(ph[i].vaddr + bias), ph[i].filesz);
	}
	L->bias = bias;
	L->entry = eh.entry + bias;
	L->phnum = eh.phnum;
	for (int i = 0; i < eh.phnum; i++)
		if (ph[i].type == PT_PHDR)
			L->phdr = ph[i].vaddr + bias;
	if (!L->phdr)
		for (int i = 0; i < eh.phnum; i++)
			if (ph[i].type == PT_LOAD && ph[i].offset <= eh.phoff && eh.phoff < ph[i].offset + ph[i].filesz)
				L->phdr = ph[i].vaddr - ph[i].offset + eh.phoff + bias;
	L->lo = lo + bias;
	L->hi = hi + bias;
	L->brk_start = PAGE_UP(hi + bias);
	L->brk_max = res_lo + bias + res_size;
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type != PT_LOAD)
			continue;
		u64 s = PAGE_DOWN(ph[i].vaddr + bias), e = PAGE_UP((u64)ph[i].vaddr + ph[i].memsz + bias);
		DWORD old;
		VirtualProtect((void *)s, e - s, win_prot(ph[i].flags), &old);
	}
	FlushInstructionCache(GetCurrentProcess(), (void *)L->lo, L->hi - L->lo);
	lsys(__lkl__NR_close, fd, 0, 0, 0);
	free(ph);
	if (lkr_verbose)
		lkr_log("%s: i386 0x%llx-0x%llx entry=0x%llx%s%s", path, (unsigned long long)L->lo,
			(unsigned long long)L->hi, (unsigned long long)L->entry, *L->interp ? " interp=" : "", L->interp);
	return 0;
fail:
	lsys(__lkl__NR_close, fd, 0, 0, 0);
	free(ph);
	return -1;
}

/* i386 のプロセスの mmap(PROT_EXEC): 写した範囲に入る実行できるセクションの %gs の命令を書き換える。ELF32 でないか
 * セクションヘッダが無ければ範囲全部 */
static void scan_mapping32(int fd, u64 addr, u64 len, u64 off)
{
	struct elf32_shdr {
		u32 name, type, flags, addr, offset, size, link, info, addralign, entsize;
	};
	struct elf32_ehdr eh;
	int done = 0;
	u64 at = 0;
	if (!(pread_all(fd, &eh, sizeof eh, 0) == sizeof eh && !memcmp(eh.ident, "\177ELF", 4) && eh.ident[4] == 1)) {
		/* APK の中に圧縮せずに置いたライブラリ: 写した位置に ELF の頭がある */
		at = off;
		if (!(off && pread_all(fd, &eh, sizeof eh, off) == sizeof eh && !memcmp(eh.ident, "\177ELF", 4) &&
		      eh.ident[4] == 1))
			at = ~0ull;
	}
	if (at != ~0ull && eh.shoff && eh.shnum && eh.shentsize == sizeof(struct elf32_shdr)) {
		struct elf32_shdr *sh = calloc(eh.shnum, sizeof *sh);
		if (sh && pread_all(fd, sh, (u64)eh.shnum * sizeof *sh, at + eh.shoff) == (i64)(eh.shnum * sizeof *sh)) {
			/*
			 * ART の oat (.rodata が "oat\n" で始まる) の .text は書き換えない。x86 の ART は Thread を %fs で指し、
			 * コンパイルしたコードに %gs の命令は無い。一方で .text にはデータが混ざる: メソッドの前のヘッダ
			 * (CodeInfo への距離、4 バイト) と、メソッドの終わりの定数の領域 (switch の飛び先の表など)。線形スイープは
			 * それを %gs の命令と読んで書き換え、メソッドの先頭や飛び先の表を壊した (Waydroid の 32 ビットの zygote が
			 * boot.oat の中で 0 番地を呼び、boot-framework.oat の switch で 基準 + 0xcc0003e9 に飛んだ)
			 */
			int itx = -1;
			if (eh.shstrndx < eh.shnum && sh[eh.shstrndx].size && sh[eh.shstrndx].size <= (16u << 20)) {
				const struct elf32_shdr *ss = &sh[eh.shstrndx];
				char *names = malloc(ss->size + 1);
				int iro = -1;
				if (names && pread_all(fd, names, ss->size, at + ss->offset) == (i64)ss->size) {
					names[ss->size] = 0;
					for (int i = 0; i < eh.shnum; i++) {
						if (sh[i].type != SHT_PROGBITS || sh[i].name >= ss->size)
							continue;
						if (!strcmp(names + sh[i].name, ".text") && (sh[i].flags & SHF_EXECINSTR))
							itx = i;
						else if (!strcmp(names + sh[i].name, ".rodata"))
							iro = i;
					}
				}
				free(names);
				char magic[4];
				if (!(itx >= 0 && iro >= 0 && sh[iro].size >= 4 && pread_all(fd, magic, 4, at + sh[iro].offset) == 4 &&
				      !memcmp(magic, "oat\n", 4)))
					itx = -1;
			}
			for (int i = 0; i < eh.shnum; i++) {
				if (sh[i].type != SHT_PROGBITS || !(sh[i].flags & SHF_EXECINSTR) || !sh[i].size)
					continue;
				u64 s = at + sh[i].offset, e = s + sh[i].size;
				if (e <= off || s >= off + len)
					continue;
				done = 1;
				if (i == itx)
					continue;
				if (s < off)
					s = off;
				if (e > off + len)
					e = off + len;
				u64 a = addr + (s - off);
				gs32_patch((u8 *)a, (u32)a, e - s);
			}
		}
		free(sh);
		if (done || eh.shnum)
			return;
	}
	gs32_patch((u8 *)addr, (u32)addr, len);
}

static int elf_load32(const char *path, int xfd, int ifd, struct linux_image *img)
{
	struct loaded exe, ld;
	if (gs32_init() < 0)
		return -1;
	if (load_one32(path, xfd, &exe, 1) < 0)
		return -1;
	img->entry = img->at_entry = exe.entry;
	img->base = 0;
	img->phdr = exe.phdr;
	img->phnum = exe.phnum;
	img->lo = exe.lo;
	img->hi = exe.hi;
	img->brk_start = exe.brk_start;
	img->brk_max = exe.brk_max;
	if (*exe.interp) {
		if (load_one32(exe.interp, ifd, &ld, 0) < 0)
			return -1;
		img->entry = ld.entry;
		img->base = ld.bias;
	}
	lkr_ia32 = 1;
	return 0;
}

int elf_load(const char *path, struct linux_image *img)
{
	return elf_load_fd(path, -1, -1, img);
}

int elf_load_fd(const char *path, int xfd, int ifd, struct linux_image *img)
{
	struct loaded exe, ld;
	if (!load_mmap(path, xfd, &exe, 1)) {
		int r = load_one(path, xfd, &exe, 1);
		if (r == -2) {
			/* i386: TEB が 4GB より下の ydkproc32.exe でだけ動かせる。ほかなら呼んだ側が execve し直す (ydkd が選ぶ) */
			if (!ia32_capable())
				return -2;
			return elf_load32(path, xfd, ifd, img);
		}
		if (r < 0)
			return -1;
	}
	img->entry = img->at_entry = exe.entry;
	img->base = 0;
	img->phdr = exe.phdr;
	img->phnum = exe.phnum;
	img->lo = exe.lo;
	img->hi = exe.hi;
	img->brk_start = exe.brk_start;
	img->brk_max = exe.brk_max;
	if (*exe.interp) {
		/* 動的リンク: ld.so から始める。ld.so は AT_PHDR / AT_ENTRY で実行ファイルを、AT_BASE で自分の
		 * 置き場所を知る。ifd が 0 以上なら名前で開かずにそこから (ydkd が LKL の持つインタプリタから作ったもの) */
		if (!load_mmap(exe.interp, ifd, &ld, 0) && load_one(exe.interp, ifd, &ld, 0) < 0)
			return -1;
		img->entry = ld.entry;
		img->base = ld.bias;
	}
	if (lkr_verbose)
		lkr_log("%s: brk=0x%llx", path, (unsigned long long)img->brk_start);
	return 0;
}
