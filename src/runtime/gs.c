/*
 * arch_prctl(ARCH_SET_GS) と、%gs を付けた命令の書き換え (internal/gs.md)。
 *
 * Windows では %gs はスレッドの TEB を指し、ntdll と ydkproc のコードが使うので、Linux のプログラムが決めた %gs の
 * ベースを入れられない (Windows はスレッドの切り替えで TEB に戻すので、入れても知らないうちに TEB を読み書きする)。
 * そこで値は TEB の TLS の枠に覚え、%gs の命令をトランポリンへの jmp に書き換える。トランポリンは枠の値を足した番地を
 * 普通のメモリとして読み書きする (gsseg.c)。
 *
 * 書き換えるのは、プロセスが最初に ARCH_SET_GS を呼んだときから (それまでに読み込んだコードをそこで走査する。その後に
 * mmap(PROT_EXEC) したものは読み込んだとき)。呼ばないプロセスは何も変わらない。Firefox の RLBox (wasm2c の segue) が
 * 使う。
 *
 * jmp rel32 は 5 バイトなので、3〜4 バイトの命令は後ろの命令を jmp の下に隠してトランポリンへ移す。隠した命令の先頭に
 * 当たる jmp の変位のバイトが #UD になる値 (gsseg.h の GS_PUN_*) になるよう、トランポリンの番地を選ぶ。ほかからその
 * 命令へ飛んできたら #UD になり、VEH (gs_redirect) がトランポリンの中の同じ命令へ送る。移せない命令 (RIP 相対など)
 * の後ろにあるものと、jmp の届く ±2GB に置き場が無いものは int3 にして、VEH がトランポリンへ送る (例外の記録が
 * red zone を壊すので、数が少ないときだけの逃げ道。install_trap)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"
#include "gsseg.h"
#include "x86dec.h"

static DWORD tls_gs = TLS_OUT_OF_INDEXES;
u32 lkr_gs_teb;
static volatile LONG active;
static SRWLOCK act_lock = SRWLOCK_INIT;

int gs_tls_init(void)
{
	if (tls_gs == TLS_OUT_OF_INDEXES) {
		tls_gs = TlsAlloc();
		if (tls_gs < 64)
			lkr_gs_teb = 0x1480 + 8 * tls_gs;
	}
	return lkr_gs_teb != 0;
}

u64 gs_get(void)
{
	return tls_gs == TLS_OUT_OF_INDEXES ? 0 : (u64)TlsGetValue(tls_gs);
}

void gs_set_thread(u64 v)
{
	if (tls_gs != TLS_OUT_OF_INDEXES)
		TlsSetValue(tls_gs, (void *)v);
}

/* --- VEH の送り先の表 ------------------------------------------------------------- */
struct redir {
	u64 from, to;
};
static struct redir *rd;
static size_t nrd, caprd;
static SRWLOCK rd_lock = SRWLOCK_INIT;

static int cmp_redir(const void *a, const void *b)
{
	u64 x = ((const struct redir *)a)->from, y = ((const struct redir *)b)->from;
	return x < y ? -1 : x > y;
}

/* VEH が読むので排他ロックの中で足す。並べ直すのは finish (それまでに足した分の飛び先はまだ実行されない) */
static void rd_add(u64 from, u64 to)
{
	AcquireSRWLockExclusive(&rd_lock);
	if (nrd == caprd) {
		caprd = caprd ? caprd * 2 : 1024;
		rd = realloc(rd, caprd * sizeof *rd);
	}
	rd[nrd++] = (struct redir){from, to};
	ReleaseSRWLockExclusive(&rd_lock);
}

u64 gs_redirect(u64 ip)
{
	if (!active)
		return 0;
	struct redir key = {ip, 0}, *p;
	AcquireSRWLockShared(&rd_lock);
	p = nrd ? bsearch(&key, rd, nrd, sizeof *rd, cmp_redir) : NULL;
	u64 to = p ? p->to : 0;
	ReleaseSRWLockShared(&rd_lock);
	return to;
}

/* 書き換えの時間の内訳 (計測用。activate の最後に出す) */
static struct {
	u64 vq, vq_busy, rsv, rsv_fail, commits, walked, tries_b3, tries_nob3, tries_max, near_hit, long_walked;
	i64 t_sweep, t_long, t_b3, t_nob3, t_trap, t_finish, t_prot, t_prot2, t_flush;
	u64 n_b3, n_nob3, pages, runs, rpages; /* 書き換える命令のあるページ、その連なり、範囲のページ */
} pf;

static i64 qpc(void)
{
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return c.QuadPart;
}

static i64 qpc_ms(i64 d)
{
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	return d * 1000 / f.QuadPart;
}

/* --- トランポリンの置き場: 64KB の塊を予約し、使うページだけをコミットする ----------------- */
#define CHUNK 0x10000ull
struct chunk {
	u64 base;
	u32 used;  /* CHUNK なら使えない (予約できなかった) */
	u16 pages; /* コミットしたページ (1 ビットが 4KB) */
	u8 open;   /* この回の書き換えで書けるようにした (finish で実行だけに戻す) */
};
static struct chunk *ch;
static size_t nch, capch;
static u64 *opened; /* この回で書けるようにした塊の base */
static size_t nopened, capopened;

static struct chunk *chunk_find(u64 base)
{
	size_t lo = 0, hi = nch;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (ch[mid].base < base)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < nch && ch[lo].base == base ? &ch[lo] : NULL;
}

static struct chunk *chunk_add(u64 base, u32 used)
{
	if (nch == capch) {
		capch = capch ? capch * 2 : 256;
		ch = realloc(ch, capch * sizeof *ch);
	}
	size_t i = nch;
	while (i > 0 && ch[i - 1].base > base) {
		ch[i] = ch[i - 1];
		i--;
	}
	ch[i] = (struct chunk){base, used, 0, 0};
	nch++;
	return &ch[i];
}

/* 塊 k のコミットしたページを、連なりごとに prot にする */
static void chunk_protect(const struct chunk *k, DWORD prot)
{
	DWORD old;
	for (int i = 0; i < 16;) {
		if (!(k->pages >> i & 1)) {
			i++;
			continue;
		}
		int j = i;
		while (j < 16 && (k->pages >> j & 1))
			j++;
		VirtualProtect((void *)(k->base + (u64)i * 0x1000), (SIZE_T)(j - i) * 0x1000, prot, &old);
		i = j;
	}
}

/*
 * 塊 k の [a, a+size) に書けるようにする。この回で初めて使う塊なら、前の回にコミットして finish で実行だけにした
 * ページを書けるように戻す (前の回の続きのページに次のトランポリンを置くため)。まだコミットしていないページは
 * コミットする。前はトランポリンごとにそのページを VirtualAlloc でコミットし直し (Firefox の libxul で 1 プロセスに
 * 約 3.7 万回)、finish でもその回数だけ VirtualProtect していた
 */
static int chunk_prepare(struct chunk *k, u64 a, size_t size)
{
	if (!k->open) {
		if (k->pages)
			chunk_protect(k, PAGE_EXECUTE_READWRITE);
		k->open = 1;
		if (nopened == capopened) {
			capopened = capopened ? capopened * 2 : 64;
			opened = realloc(opened, capopened * sizeof *opened);
		}
		opened[nopened++] = k->base;
	}
	for (u64 pg = a & ~0xfffull; pg < a + size; pg += 0x1000) {
		u16 bit = (u16)(1u << ((pg - k->base) >> 12));
		if (k->pages & bit)
			continue;
		pf.commits++;
		if (!VirtualAlloc((void *)pg, 0x1000, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
			return -1;
		k->pages |= bit;
	}
	return 0;
}

/*
 * VirtualQuery でふさがっていた範囲 (重ならないように並べる)。命令ごとに同じ所を問い合わせ直すと、画面つきの Firefox
 * で 1 プロセスに数百万回になる。後で空いても使わないだけで、予約できるかは VirtualAlloc が決める。書き換え 1 回分
 * だけ覚える (finish で捨てる)
 */
struct busy {
	u64 b, e;
};
static struct busy *bz;
static size_t nbz, capbz;

/* c を含むふさがった範囲の終わり。無ければ 0 */
static u64 busy_end(u64 c)
{
	size_t lo = 0, hi = nbz;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (bz[mid].b <= c)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo && c < bz[lo - 1].e ? bz[lo - 1].e : 0;
}

static void busy_add(u64 b, u64 e)
{
	if (nbz == capbz) {
		capbz = capbz ? capbz * 2 : 256;
		bz = realloc(bz, capbz * sizeof *bz);
	}
	size_t i = nbz;
	while (i > 0 && bz[i - 1].b > b) {
		bz[i] = bz[i - 1];
		i--;
	}
	bz[i] = (struct busy){b, e};
	nbz++;
	/* 前後と重なればまとめる (問い合わせの間にメモリの使われ方が変わることがある) */
	while (i > 0 && bz[i - 1].e >= bz[i].b) {
		if (bz[i].e > bz[i - 1].e)
			bz[i - 1].e = bz[i].e;
		memmove(&bz[i], &bz[i + 1], (nbz - i - 1) * sizeof *bz);
		nbz--;
		i--;
	}
	while (i + 1 < nbz && bz[i].e >= bz[i + 1].b) {
		if (bz[i + 1].e > bz[i].e)
			bz[i].e = bz[i + 1].e;
		memmove(&bz[i + 1], &bz[i + 2], (nbz - i - 2) * sizeof *bz);
		nbz--;
	}
}

/*
 * 呼ぶ側ごとに、前に置けた塊。命令は番地の順に来るので、次の命令もたいてい同じ塊に入る。毎回 lo から 64KB ずつ
 * たどり直すと、ふさがった範囲と使い切った塊を何百も見直し、範囲の多いプロセス (Firefox の親) では 1 回の書き換えで
 * 500 万〜640 万回たどっていた (5 バイト以上の命令 2.2 万個で 66〜87 ms)
 */
enum { H_LONG, H_PUN, H_PUN_B3, H_TRAP, H_TRAP_NEG, H_N };
static u64 slot_hint[H_N];

static u64 slot_take(struct chunk *k, u64 lo, u64 hi, size_t size)
{
	u64 c = k->base, a = c + k->used;
	if (a < lo)
		a = lo;
	if (a > hi || a + size > c + CHUNK || chunk_prepare(k, a, size) < 0)
		return 0;
	k->used = (u32)(a + size - c);
	return a;
}

/* [lo, hi] から始まる size バイトの場所。無ければ 0。h は slot_hint の番号 */
static u64 slot_alloc(u64 lo, u64 hi, size_t size, int h)
{
	u64 c0 = slot_hint[h];
	if (c0 && c0 >= (lo & ~(CHUNK - 1)) && c0 <= hi) {
		struct chunk *k = chunk_find(c0);
		u64 a = k && k->used < CHUNK ? slot_take(k, lo, hi, size) : 0;
		if (a)
			return a;
	}
	for (u64 c = lo & ~(CHUNK - 1); c <= hi; c += CHUNK) {
		pf.walked++;
		struct chunk *k = chunk_find(c);
		if (!k) {
			u64 e = busy_end(c);
			if (!e) {
				MEMORY_BASIC_INFORMATION mi;
				pf.vq++;
				if (VirtualQuery((void *)c, &mi, sizeof mi) && mi.State != MEM_FREE) {
					pf.vq_busy++;
					e = (u64)mi.BaseAddress + mi.RegionSize;
					busy_add((u64)mi.BaseAddress, e);
				}
			}
			if (e) {
				/* 使われている領域: その終わりまで飛ばす (wasm のメモリの予約は数 GB ある) */
				e = (e + CHUNK - 1) & ~(CHUNK - 1);
				if (e > c + CHUNK)
					c = e - CHUNK;
				continue;
			}
			pf.rsv++;
			if (!VirtualAlloc((void *)c, CHUNK, MEM_RESERVE, PAGE_NOACCESS)) {
				pf.rsv_fail++;
				chunk_add(c, (u32)CHUNK);
				continue;
			}
			k = chunk_add(c, 0);
		}
		if (k->used >= CHUNK)
			continue;
		u64 a = slot_take(k, lo, hi, size);
		if (a) {
			slot_hint[h] = c;
			return a;
		}
	}
	return 0;
}

/*
 * jmp rel32 の届く所 (a から ±2GB より少し内側) にある、前に置けた塊。5 バイト以上の命令は、探すときは a + 256MB から
 * 始める (大きいライブラリの中は予約できない) が、前に置けた塊は届けばよい (番地が進んで窓の下端より下になっても使う)
 */
static u64 slot_near(u64 a, size_t size, int h)
{
	u64 c = slot_hint[h];
	if (!c || c + CHUNK > a + 0x7f000000ull || c + 0x7f000000ull < a)
		return 0;
	struct chunk *k = chunk_find(c);
	return k && k->used < CHUNK ? slot_take(k, c, c + CHUNK - 1, size) : 0;
}

/* a から [lo, hi] (符号つき) 離れた所。ユーザー空間の外にはみ出す分は削る (番地の小さいコードで回り込まないように) */
static u64 slot_rel(u64 a, i64 lo, i64 hi, size_t size, int hint)
{
	i64 l = (i64)a + lo, h = (i64)a + hi;
	if (l < 0x10000)
		l = 0x10000;
	if (h > (1ll << 47) - 1)
		h = (1ll << 47) - 1;
	return l <= h ? slot_alloc((u64)l, (u64)h, size, hint) : 0;
}

/* a から [lo, hi] 離れた窓の空き (MB) と、いちばん長い空きの連なり (MB) */
static void window_free(u64 a, i64 lo, i64 hi, u64 *free_mb, u64 *run_mb)
{
	i64 l = (i64)a + lo, h = (i64)a + hi;
	if (l < 0x10000)
		l = 0x10000;
	if (h > (1ll << 47) - 1)
		h = (1ll << 47) - 1;
	u64 fr = 0, run = 0;
	for (u64 p = (u64)l; (i64)p < h;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)p, &mi, sizeof mi) || !mi.RegionSize)
			break;
		u64 e = (u64)mi.BaseAddress + mi.RegionSize;
		if (e > (u64)h)
			e = (u64)h;
		if (mi.State == MEM_FREE) {
			fr += e - p;
			if (e - p > run)
				run = e - p;
		}
		p = e;
	}
	*free_mb = fr >> 20;
	*run_mb = run >> 20;
}

/* 置き場で困った %gs の命令の場所と、置き場を探す窓の空きをログに出す (1 プロセスに 8 個まで) */
static void log_site(u64 a, int len, const char *what)
{
	static int logged;
	if (logged >= 8)
		return;
	logged++;
	char nm[64];
	u64 off = 0;
	if (!maps_lookup(a, nm, sizeof nm, &off))
		snprintf(nm, sizeof nm, "?");
	u64 pf, pr, nf, nr, cf, cr2;
	window_free(a, 0x10000000, 0x7f000000, &pf, &pr);
	window_free(a, -0x7f000000, -0x10000000, &nf, &nr);
	window_free(a, -0x10000000, 0x10000000, &cf, &cr2);
	lkr_log("%%gs の命令 0x%llx (%s+0x%llx、長さ %d): %s。窓の空き +256MB〜+2GB %llu MB (連なり %llu)、"
		"-2GB〜-256MB %llu MB (連なり %llu)、±256MB %llu MB (連なり %llu)", (unsigned long long)a, nm,
		(unsigned long long)off, len, what, (unsigned long long)pf, (unsigned long long)pr, (unsigned long long)nf,
		(unsigned long long)nr, (unsigned long long)cf, (unsigned long long)cr2);
}

/* --- 書き換え --------------------------------------------------------------------- */
static struct {
	size_t sites, lng, shrt, trapped, failed;
	size_t outside; /* 関数の範囲の外で書き換えなかった候補 (fde_filter) */
} st;

static void put32(u8 *p, i64 v)
{
	int32_t x = (int32_t)v;
	memcpy(p, &x, 4);
}

/*
 * jmp の下に隠した命令の先頭に置けるバイト: 64 ビットで必ず #UD になるもの (push/pop のセグメント、daa などの BCD、
 * pusha/popa、82、far call、into、aam/aad/salc、far jmp)。rel32 の最上位に使うので、近いものから並べる (負は後ろ)。
 * 画面つきの Firefox は wasm のメモリ (1 つで数 GB) を先に予約するので、近くの窓はふさがっていることがある
 */
static const u8 pun_bytes[] = {GS_PUN_B2, 0x07, 0x0e, 0x16, GS_PUN_HI, 0x1e, 0x1f, 0x27, 0x2f, 0x37, 0x3f, 0xea,
			       0xd6, 0xd5, 0xd4, 0xce, 0x60, 0x61, 0x9a, 0x82};

/* rel32 の最上位を pun_bytes[i]、b3 なら 16..23 ビットを pun_bytes[j] にする場所 (a は jmp の次の番地) */
static u64 pun_slot(u64 a, unsigned i, unsigned j, int b3, size_t size)
{
	i64 lo = (int32_t)((u32)pun_bytes[i] << 24 | (b3 ? (u32)pun_bytes[j] << 16 : 0));
	return slot_rel(a, lo, lo + (b3 ? 0xffff : 0xffffff), size, b3 ? H_PUN_B3 : H_PUN);
}

/*
 * 前に置けた組み合わせ (b3 かどうかで別)。命令は番地の順に来るので、隣の命令もほぼ同じ窓に入る。最初に試すだけで、
 * 窓の範囲は pun_slot が毎回決める (後から読み込んだコードでも rel32 の届く所にしか置かない)
 */
static struct {
	int ok;
	unsigned i, j;
} pun_hint[2];

/*
 * a (len バイトの %gs の命令) を書き換える。書き換えた (隠した命令を含む) 長さを返す。code[] は書き換える前の中身
 * (隠した命令をトランポリンに移すため)。end はコードの範囲の終わり
 */
static int site_kind; /* 計測用: 1 は 5 バイト以上、2 は短く 3 バイト目に命令の先頭、3 は短いほか、4 は int3 */

/*
 * a の %gs の命令を int3 にして、VEH がトランポリンへ送る (移せない命令、または jmp の置き場が無いとき)。トランポリンは
 * RIP 相対を使わないのでどこに置いても動く。jmp rel32 の届く ±2GB がみなふさがっていれば (wasm のメモリの予約などに
 * 挟まれたライブラリ。Firefox の libcrypto.so.3 であった)、その外に置き、戻りを絶対番地の jmp にする
 */
static int install_trap(u64 a, int len, const struct gs_insn *g)
{
	static const i64 near_win[][2] = {
		{0x01000000, 0x7f000000}, {-0x7f000000, -0x01000000}, {0x10000, 0x01000000}, {-0x01000000, -0x10000}};
	u8 buf[8 * GS_EMIT_MAX];
	site_kind = 4;
	size_t k = gs_emit(buf, g, lkr_gs_teb);
	/* 戻りの jmp が届けばよいので、まず 5 バイト以上の命令の前の塊から */
	u64 t = k ? slot_near(a, k + 5, H_LONG) : 0;
	for (unsigned i = 0; k && !t && i < sizeof near_win / sizeof near_win[0]; i++)
		t = slot_rel(a, near_win[i][0], near_win[i][1], k + 5, near_win[i][0] < 0 ? H_TRAP_NEG : H_TRAP);
	int out_of_reach = 0; /* far は windows.h のマクロ */
	if (k && !t) {
		out_of_reach = 1;
		t = slot_rel(a, 0x80000000ll, 1ll << 46, k + 14, H_TRAP);
		if (!t)
			t = slot_rel(a, -(1ll << 46), -0x80000000ll, k + 14, H_TRAP_NEG);
	}
	if (!t) {
		st.failed++;
		log_site(a, len, "書き換えられません");
		return len;
	}
	u8 *q = (u8 *)t;
	memcpy(q, buf, k);
	if (out_of_reach) {
		u64 ret = a + (u64)len;
		memcpy(q + k, "\xff\x25\x00\x00\x00\x00", 6); /* jmp *0(%rip) */
		memcpy(q + k + 6, &ret, 8);
		log_site(a, len, "jmp の届く所に置き場が無いので、int3 と ±2GB の外のトランポリンにしました");
	} else {
		q[k] = 0xe9;
		put32(q + k + 1, (i64)(a + (u64)len) - (i64)(t + k + 5));
	}
	((u8 *)a)[0] = 0xcc;
	rd_add(a, t);
	st.trapped++;
	return len;
}

static int install_site(u64 a, int len, u64 end)
{
	u8 buf[8 * GS_EMIT_MAX];
	struct gs_insn g;
	const u8 *m = (const u8 *)a;
	if (gs_decode(m, (size_t)len, &g) != len)
		return len;
	g.ret = a + (u64)len; /* call *%gs:m の戻り番地 (元の命令の次) */
	st.sites++;
	/* 隠す命令 (5 バイトに足りない分) */
	int cov = len, lens[8], fls[8], nd = 0;
	while (cov < 5) {
		int fl, l = x86_insn_decode(m + cov, end - (a + cov), &fl);
		if (l <= 0 || nd == 8)
			break;
		lens[nd] = l;
		fls[nd++] = fl;
		cov += l;
	}
	/* トランポリンの長さを先に見積もる (番地に依らない) */
	size_t k = gs_emit(buf, &g, lkr_gs_teb);
	int ok = k > 0 && cov >= 5;
	for (int i = 0, o = len; ok && i < nd; o += lens[i++]) {
		int r = gs_reloc(buf + k, a + 0x10000000, m + o, lens[i], fls[i], a + o, lkr_gs_teb);
		if (r < 0)
			ok = 0;
		else
			k += (size_t)r;
	}
	size_t size = k + 5;
	if (!ok)
		return install_trap(a, len, &g); /* 移せない: gs の命令だけを int3 で */
	/* 3 バイト目以降に命令の先頭があるか */
	int b3 = 0, b4 = 0;
	for (int i = 0, o = len; i < nd; o += lens[i++]) {
		if (o == 3)
			b3 = 1;
		if (o == 4)
			b4 = 1;
	}
	u64 t = 0;
	if (len >= 5) {
		site_kind = 1;
		/* 前に置けた塊が届けばそこ。無ければ探す: 大きいライブラリの中は予約できないので、少し離れた所から (短い命令の
		 * ものの近く)。下の窓は a - 1GB から探す (置けた塊は番地が 1GB 進むまで届く。a - 2GB から探すとすぐ届かなく
		 * なって探し直していた。命令のすぐ下から下へ探すと、ライブラリの細かい範囲を 1 つずつ VirtualQuery していた)。
		 * 遠い窓に無ければ近い所 (±64KB〜256MB) */
		t = slot_near(a, size, H_LONG);
		u64 w0 = pf.walked;
		if (t)
			pf.near_hit++;
		if (!t)
			t = slot_rel(a, 0x10000000, 0x7f000000, size, H_LONG);
		if (!t)
			t = slot_rel(a, -0x40000000, -0x10000000, size, H_LONG);
		if (!t)
			t = slot_rel(a, -0x7f000000, -0x40000000, size, H_LONG);
		if (!t)
			t = slot_rel(a, 0x10000, 0x10000000, size, H_LONG);
		if (!t)
			t = slot_rel(a, -0x10000000, -0x10000, size, H_LONG);
		pf.long_walked += pf.walked - w0;
	} else {
		/*
		 * rel32 の最上位のバイト (jmp の 5 バイト目) を pun_bytes の 1 つにする。4 バイト目に命令の先頭があれば
		 * 16..23 ビット (jmp の 4 バイト目) も pun_bytes の 1 つにする (窓は 64KB)、無ければ残りは何でもよい (16MB)。
		 * 5 バイト目に命令の先頭が無いときも最上位を決めるが、害は無い
		 */
		(void)b4;
		site_kind = b3 ? 2 : 3;
		u64 tries = 0;
		if (pun_hint[b3].ok) {
			tries++;
			t = pun_slot(a + 5, pun_hint[b3].i, pun_hint[b3].j, b3, size);
		}
		for (unsigned i = 0; !t && i < sizeof pun_bytes; i++)
			for (unsigned j = 0; !t && j < (b3 ? sizeof pun_bytes : 1); j++) {
				if (pun_hint[b3].ok && i == pun_hint[b3].i && j == pun_hint[b3].j)
					continue;
				tries++;
				if ((t = pun_slot(a + 5, i, j, b3, size)) != 0) {
					pun_hint[b3].ok = 1;
					pun_hint[b3].i = i;
					pun_hint[b3].j = j;
				}
			}
		if (b3)
			pf.tries_b3 += tries;
		else
			pf.tries_nob3 += tries;
		if (tries > pf.tries_max)
			pf.tries_max = tries;
	}
	if (!t)
		return install_trap(a, len, &g); /* jmp の届く所に置き場が無い */
	/* トランポリンを書く */
	u8 *q = (u8 *)t;
	k = gs_emit(q, &g, lkr_gs_teb);
	for (int i = 0, o = len; i < nd; o += lens[i++]) {
		u64 here = t + k;
		int r = gs_reloc(q + k, here, m + o, lens[i], fls[i], a + o, lkr_gs_teb);
		if (r < 0) { /* 見積もりで通ったので起きない */
			st.failed++;
			return len;
		}
		if (o < 5)
			rd_add(a + (u64)o, here); /* jmp の下の命令の先頭 (#UD) */
		k += (size_t)r;
	}
	q[k] = 0xe9;
	put32(q + k + 1, (i64)(a + (u64)cov) - (i64)(t + k + 5));
	/* 元の場所: jmp、残りは int3 */
	u8 *w = (u8 *)a;
	w[0] = 0xe9;
	put32(w + 1, (i64)t - (i64)(a + 5));
	memset(w + 5, 0xcc, (size_t)cov - 5);
	if (len < 5)
		st.shrt++;
	else
		st.lng++;
	return cov;
}

/* 走査: %gs の命令の番地と長さを集める */
struct gscan {
	u64 *a;
	int *l;
	size_t n, cap;
};

/* len バイトの命令の前置きに %gs (0x65) があるか */
static int gs_prefixed(const u8 *p, int len)
{
	for (int i = 0; i < len && i < 14; i++) {
		u8 b = p[i];
		if (b == 0x65)
			return 1;
		if (!(b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
		      b == 0x26 || b == 0x64))
			return 0;
	}
	return 0;
}

static void gscan_push(struct gscan *s, u64 addr, int len)
{
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 1024;
		s->a = realloc(s->a, s->cap * sizeof *s->a);
		s->l = realloc(s->l, s->cap * sizeof *s->l);
	}
	s->a[s->n] = addr;
	s->l[s->n++] = len;
}

static void scan_cb(u64 addr, int len, int fl, void *ctx)
{
	(void)fl;
	if (len > 0 && gs_prefixed((const u8 *)addr, len))
		gscan_push(ctx, addr, len);
}

/*
 * 走査したコードの範囲 (有効にしたときに走査し直す)。ファイルから読み込んだもの (has_id) は、%gs の命令の位置を
 * ydkd の走査のキャッシュ (ファイルの同一性と範囲の鍵ごと) に入れ、2 つ目のプロセスからは走査を省く (libxul の
 * 150MB で 0.5〜1 秒)。要素は「ファイルの中の位置 | 命令の長さ << 56」。走査は syscall と %fs を書き換えた後の
 * メモリをたどるが、その書き換えも同じファイルなら同じ (走査のキャッシュの位置で決まる)。使う前に、位置が範囲に
 * 入り、番地の順に並び、そこに %gs の前置きがあるかを確かめる (合わなければ走査し直す)。install_site は gs_decode
 * でも確かめる。ydkd は同じ uid と名前空間の最初の項目を使う (乗っ取られたプロセスが、ほかのプロセスの入れた正しい
 * 項目を後から上書きすることはできない。まだ誰も入れていないファイルの項目を先に入れることは防げない)
 */
struct crange {
	u64 addr, len;
	u64 id[SCAN_ID_N], off;
	int has_id;
	int pf;         /* activate がまとめて引いた (pfn、pfe が有効) */
	i64 pfn;        /* 要素の数。キャッシュに無ければ -2 */
	const u64 *pfe; /* pf_buf の中 */
	u64 *fde;       /* 関数の範囲 (ファイルの中の位置の [lo, hi) の組、lo の順。fde_filter)。NULL なら絞らない */
	size_t nfde;
	int fde_tried;  /* ensure_fde で読もうとした */
	int oat;        /* fde は ART の oat のメソッドとトランポリンの範囲 (oat_sweep) */
};
static struct crange *cr;
static size_t ncr, capcr;
static size_t ncached; /* 計測用: キャッシュを使った範囲 */
static u64 *pf_buf;    /* activate がまとめて引いた要素 */

/* 形を変えたら下の桁を変える (古いキャッシュを使わない)。速い経路を使わないとき (--no-fast) は syscall の書き換えが
 * 違うので別の鍵 */
static u64 gs_key(u64 off, u64 len)
{
	u64 h = 1469598103934665603ull, v[2] = {off, len};
	const u8 *p = (const u8 *)v;
	for (int j = 0; j < 16; j++)
		h = (h ^ p[j]) * 1099511628211ull;
	/* 02: 関数の範囲の外を捨てる (fde_filter)。03: ART の形 (call *%gs: など) と oat のメソッドごとの走査。
	 * 04: ELF も関数の範囲ごとに走査し直す (fde_sweep) */
	return h ^ 0x47532d7363616e04ull ^ ((u64)(lkr_nofast != 0) << 8);
}

/*
 * 読み込み済みの範囲の項目を、ydkd にまとめて 1 回で問い合わせる (activate の初め)。範囲ごとに問い合わせると、Firefox で
 * 500〜650 回の往復になり 10〜60ms、混んでいると数百 ms かかっていた。取れなかった範囲は gs_from_cache が 1 つずつ問い合わせる
 */
static void gs_prefetch(void)
{
	size_t k = 0;
	for (size_t i = 0; i < ncr; i++)
		k += cr[i].has_id != 0;
	if (!k)
		return;
	u64 *q = malloc(k * 6 * sizeof(u64));
	i64 *cnt = malloc(k * sizeof(i64));
	size_t *idx = malloc(k * sizeof(size_t));
	u64 *ents = NULL;
	if (q && cnt && idx) {
		for (size_t i = 0, j = 0; i < ncr; i++) {
			if (!cr[i].has_id)
				continue;
			memcpy(q + j * 6, cr[i].id, SCAN_ID_N * sizeof(u64));
			q[j * 6 + 5] = gs_key(cr[i].off, cr[i].len);
			idx[j++] = i;
		}
		if (lk_scan_get_many(q, k, cnt, &ents) == 0) {
			u64 pos = 0;
			for (size_t j = 0; j < k; j++) {
				struct crange *c = &cr[idx[j]];
				if (cnt[j] >= 0) {
					c->pf = 1;
					c->pfn = cnt[j];
					c->pfe = ents + pos;
					pos += (u64)cnt[j];
				} else if (cnt[j] == -2) {
					c->pf = 1;
					c->pfn = -2;
				}
			}
			pf_buf = ents;
		}
	}
	free(q);
	free(cnt);
	free(idx);
}

static void gs_prefetch_done(void)
{
	for (size_t i = 0; i < ncr; i++)
		cr[i].pf = 0;
	free(pf_buf);
	pf_buf = NULL;
}

/* キャッシュから s を作る。使えなければ 0 */
static int gs_from_cache(const struct crange *c, struct gscan *s)
{
	u64 *ents;
	i64 cnt;
	int own = !c->pf;
	if (c->pf) {
		cnt = c->pfn;
		ents = (u64 *)c->pfe;
	} else {
		cnt = lk_scan_get_id(c->id, gs_key(c->off, c->len), &ents);
	}
	if (cnt < 0)
		return 0;
	int ok = 1;
	for (i64 i = 0; i < cnt && ok; i++) {
		u64 o = ents[i] & ((1ull << 56) - 1), a = c->addr + (o - c->off);
		int l = (int)(ents[i] >> 56);
		ok = o >= c->off && o - c->off < c->len && l > 0 && l <= 15 && a + (u64)l <= c->addr + c->len &&
		     (!s->n || a > s->a[s->n - 1]) && gs_prefixed((const u8 *)a, l);
		if (ok)
			gscan_push(s, a, l);
	}
	if (own)
		free(ents);
	if (!ok) {
		s->n = 0;
		lkr_log("%%gs のスキャンのキャッシュが中身と合いません。スキャンし直します");
	}
	return ok;
}

static void gs_to_cache(const struct crange *c, const struct gscan *s)
{
	u64 *ents = malloc((s->n + 1) * sizeof(u64));
	if (!ents)
		return;
	for (size_t i = 0; i < s->n; i++)
		ents[i] = (s->a[i] - c->addr + c->off) | (u64)s->l[i] << 56;
	lk_scan_put_id(c->id, gs_key(c->off, c->len), ents, s->n);
	free(ents);
}

/*
 * 関数の範囲 (.eh_frame の FDE) の外の候補を捨てる。線形スイープは .text に置いたデータも命令として読み、%gs の前置き
 * (0x65 は 'e') に見えるものを書き換えてしまう: Android の BoringSSL (libcrypto.so) の vpaes の文字列
 * "Vector Permutation AES ..." の "ector" を movsxd %gs:... と読み、FIPS のモジュールのハッシュが合わなくなって zygote が
 * abort した。コンパイラもアセンブラの CFI も関数ごとに FDE を出すので、データは FDE に入らない
 */
static void fde_filter(const struct crange *c, struct gscan *s)
{
	if (!c->fde)
		return;
	size_t k = 0, j = 0;
	for (size_t i = 0; i < s->n; i++) { /* s も fde も位置の順 */
		u64 o = s->a[i] - c->addr + c->off;
		while (j < c->nfde && c->fde[j * 2 + 1] <= o)
			j++;
		if (j < c->nfde && c->fde[j * 2] <= o) {
			s->a[k] = s->a[i];
			s->l[k++] = s->l[i];
		} else {
			st.outside++;
		}
	}
	s->n = k;
}

/* 関数の範囲 (ファイルの中の位置) のうち、範囲 c にかかるものを写して持つ。写せなければ絞らない */
static void fde_take(struct crange *c, const u64 *fde, size_t nfde)
{
	size_t k = 0;
	for (size_t i = 0; i < nfde; i++)
		k += fde[i * 2 + 1] > c->off && fde[i * 2] < c->off + c->len;
	c->fde = malloc((k ? k : 1) * 2 * sizeof(u64));
	if (!c->fde)
		return;
	for (size_t i = 0; i < nfde; i++)
		if (fde[i * 2 + 1] > c->off && fde[i * 2] < c->off + c->len) {
			c->fde[c->nfde * 2] = fde[i * 2];
			c->fde[c->nfde * 2 + 1] = fde[i * 2 + 1];
			c->nfde++;
		}
}

/*
 * ARCH_SET_GS の前に読み込んだ範囲の関数の範囲を、/proc/self/maps に覚えたパスのファイルから読む (同じファイルかは dev と
 * i ノードで確かめる)。走査のキャッシュに無く、%gs の候補があったときだけ (ふつうのプロセスの exec で .eh_frame を
 * 読まないように、elf.c は ARCH_SET_GS の後でしか読まない)
 */
static int note_fd = -1; /* gs_note_range の間: 範囲の中身のファイル (mmap の途中で、まだ maps に載っていない) */

static void ensure_fde(struct crange *c)
{
	if (c->fde || c->fde_tried || c->off == ~0ull)
		return;
	c->fde_tried = 1;
	char path[512];
	u64 dev, ino, *all = NULL;
	int oat;
	size_t n;
	if (note_fd >= 0)
		n = elf_fde_by_fd(note_fd, &all, &oat);
	else if (maps_file_of(c->addr, path, sizeof path, &dev, &ino))
		n = elf_fde_by_path(path, dev, ino, &all, &oat);
	else
		return;
	if (n) {
		fde_take(c, all, n);
		c->oat = oat && c->fde;
	}
	free(all);
}

static void oat_cb(u64 addr, int len, int fl, void *ctx)
{
	(void)fl;
	struct gs_insn g;
	if (len <= 0 || !gs_prefixed((const u8 *)addr, len))
		return;
	if (gs_decode((const u8 *)addr, (size_t)len, &g) == len && !gs_oat_form_ok(&g)) {
		st.outside++;
		return;
	}
	gscan_push(ctx, addr, len);
}

/*
 * ART の oat: メソッドとトランポリンの範囲 (gs_oat_methods) ごとに、その先頭から走査し直す。線形スイープはメソッドの前の
 * ヘッダや詰め物を命令として読んでずれ、メソッドの最初の命令やトランポリンの jmp *%gs:N を読み落とす。ART のコード生成は
 * %gs:disp32 の形しか使わないので、ほかの形 (メソッドの終わりの定数の領域のデータ) は書き換えない
 */
static void oat_sweep(const struct crange *c, struct gscan *s)
{
	s->n = 0;
	for (size_t i = 0; i < c->nfde; i++) {
		u64 lo = c->fde[i * 2], hi = c->fde[i * 2 + 1];
		if (lo < c->off)
			lo = c->off;
		if (hi > c->off + c->len)
			hi = c->off + c->len;
		if (lo >= hi)
			continue;
		u64 a = c->addr + (lo - c->off);
		x86_sweep((const u8 *)a, hi - lo, a, oat_cb, s);
	}
}

/*
 * ELF: 関数の範囲 (.eh_frame の FDE) ごとに、その先頭から走査し直す。範囲全体の線形スイープは関数の間の詰め物で
 * 区切りがずれる: ART のアセンブリの関数の間は 0xff の詰め物で、最後の ff が次の関数の先頭と組んで正しい命令に
 * 見える (ff 8b 46 04 65 8b = decl disp32(%rsi))。libart.so の art_quick_unlock_object と art_jni_lock_object の
 * mov %gs:0x8 (THREAD_ID) を読み落とし、書き換えられないまま TEB+8 (StackBase の下位 32 ビット) をスレッドの id として
 * 使って、fat の lock word から 0x10000 を引いていた (Waydroid の zygote の MonitorEnter の SIGSEGV と、system_server の
 * ImageReader.nativeInit の MonitorExit。internal/android.md)。範囲の外の候補は fde_filter で数えてから捨てる
 */
static void fde_sweep(const struct crange *c, struct gscan *s)
{
	if (!c->fde)
		return; /* 関数の範囲が無い: 範囲全体の走査のまま */
	fde_filter(c, s);
	s->n = 0;
	for (size_t i = 0; i < c->nfde; i++) {
		u64 lo = c->fde[i * 2], hi = c->fde[i * 2 + 1];
		if (lo < c->off)
			lo = c->off;
		if (hi > c->off + c->len)
			hi = c->off + c->len;
		if (lo >= hi)
			continue;
		u64 a = c->addr + (lo - c->off);
		x86_sweep((const u8 *)a, hi - lo, a, scan_cb, s);
	}
}

int gs_is_active(void)
{
	return active != 0;
}

static void patch_range(struct crange *c)
{
	u64 addr = c->addr, len = c->len;
	struct gscan s = {0};
	i64 t0 = qpc();
	int cached = c->has_id && gs_from_cache(c, &s);
	if (!cached) {
		x86_sweep((const u8 *)addr, len, addr, scan_cb, &s);
		if (s.n) {
			ensure_fde(c);
			if (c->oat)
				oat_sweep(c, &s);
			else
				fde_sweep(c, &s);
		}
		if (c->has_id)
			gs_to_cache(c, &s);
	}
	ncached += cached;
	pf.t_sweep += qpc() - t0;
	if (!s.n)
		return;
	/*
	 * 書き換える命令のあるページの連なりだけを書けるようにする (s.a は番地の順)。1 つの書き換えは命令の先頭から
	 * SITE_SPAN バイトまでに書く (jmp と、隠した命令の残りの int3)。前は範囲全体を書けるようにしていて、libxul の
	 * 3.2 万ページで 50〜70ms かかっていた (命令のあるページは 276、連なりは 19)
	 */
	enum { SITE_SPAN = 20 };
	u64 rend = (addr + len + 0xfff) & ~0xfffull;
	size_t nrun = 0;
	struct prun {
		u64 b, e;
		DWORD old;
	} one = {addr & ~0xfffull, rend, 0}, *run = malloc(s.n * sizeof *run);
	int heap = run != NULL;
	if (!heap) {
		run = &one; /* 足りなければ前と同じく範囲全体 */
		nrun = 1;
	}
	for (size_t i = 0; i < s.n && heap; i++) {
		u64 b = s.a[i] & ~0xfffull, e = (s.a[i] + SITE_SPAN + 0xfff) & ~0xfffull;
		if (e > rend)
			e = rend;
		if (nrun && b <= run[nrun - 1].e) {
			if (e > run[nrun - 1].e)
				run[nrun - 1].e = e;
		} else {
			run[nrun++] = (struct prun){b, e, 0};
		}
	}
	if (lkr_verbose) {
		for (size_t i = 0; i < nrun; i++)
			pf.pages += (run[i].e - run[i].b) >> 12;
		pf.runs += nrun;
		pf.rpages += (len + 0xfff) >> 12;
	}
	i64 tp = qpc();
	for (size_t i = 0; i < nrun; i++) {
		DWORD w = PAGE_EXECUTE_READWRITE;
		/* 読むだけのファイルのビュー (shm.c) なら書き込み時コピーにする (書き換えたページだけが私有になる) */
		shm_priv_prot(run[i].b, run[i].e - run[i].b, &w);
		VirtualProtect((void *)run[i].b, run[i].e - run[i].b, w, &run[i].old);
	}
	pf.t_prot += qpc() - tp;
	u64 done = 0;
	for (size_t i = 0; i < s.n; i++) {
		if (s.a[i] < done)
			continue; /* 前の書き換えが隠した */
		site_kind = 0;
		t0 = qpc();
		done = s.a[i] + (u64)install_site(s.a[i], s.l[i], addr + len);
		i64 d = qpc() - t0;
		switch (site_kind) {
		case 1: pf.t_long += d; break;
		case 2: pf.t_b3 += d; pf.n_b3++; break;
		case 3: pf.t_nob3 += d; pf.n_nob3++; break;
		case 4: pf.t_trap += d; break;
		}
	}
	tp = qpc();
	for (size_t i = 0; i < nrun; i++) {
		DWORD o;
		VirtualProtect((void *)run[i].b, run[i].e - run[i].b, run[i].old, &o);
	}
	if (heap)
		free(run);
	pf.t_prot2 += qpc() - tp;
	tp = qpc();
	FlushInstructionCache(GetCurrentProcess(), (void *)addr, len);
	pf.t_flush += qpc() - tp;
	free(s.a);
	free(s.l);
}

static void finish(void)
{
	i64 t0 = qpc();
	for (size_t i = 0; i < nopened; i++) {
		struct chunk *k = chunk_find(opened[i]);
		if (k) {
			chunk_protect(k, PAGE_EXECUTE_READ);
			k->open = 0;
		}
	}
	nopened = 0;
	nbz = 0; /* 次に読み込んだコードを書き換えるときには、空いているかもしれない */
	AcquireSRWLockExclusive(&rd_lock);
	qsort(rd, nrd, sizeof *rd, cmp_redir);
	ReleaseSRWLockExclusive(&rd_lock);
	pf.t_finish += qpc() - t0;
}

/* elf.c が走査したコードの範囲を知らせる (patch_lock の下)。有効なら書き換える */
void gs_note_range(u64 addr, u64 len, const u64 *id, u64 off, const u64 *fde, size_t nfde, int fd)
{
	if (ncr == capcr) {
		capcr = capcr ? capcr * 2 : 64;
		cr = realloc(cr, capcr * sizeof *cr);
	}
	struct crange *c = &cr[ncr++];
	memset(c, 0, sizeof *c);
	c->addr = addr;
	c->len = len;
	c->off = off;
	if (id) {
		memcpy(c->id, id, sizeof c->id);
		c->has_id = 1;
	}
	/* 関数の範囲 (ARCH_SET_GS の後で写したもの。前のものは ensure_fde が後で読む) */
	if (fde && off != ~0ull)
		fde_take(c, fde, nfde);
	if (active) {
		size_t failed0 = st.failed;
		note_fd = fd;
		patch_range(c);
		note_fd = -1;
		finish();
		if (st.failed > failed0)
			lkr_log("%%gs の命令を書き換えられなかったものがあります (%zu 個。0x%llx+0x%llx まで)。そこは TEB を読み書きします",
				st.failed - failed0, (unsigned long long)addr, (unsigned long long)len);
	}
}

/*
 * jit.c: 実行時に作られたコード [a, a+len) (ART の JIT のメソッド。jit.c がヘッダと CodeInfo で範囲を決めたもの) の %gs の
 * 命令を書き換える (patch_lock の下)。oat と同じく %gs:disp32 の形だけ (gs_oat_form_ok)。範囲は走査のキャッシュにも表 (cr)
 * にも入れない (中身は ART が解放して置き直す)。書き換えたものを走査し直しても、ART の %gs の命令は 5 バイト以上で jmp に
 * なっているので何もしない
 */
size_t gs_patch_code(u64 a, u64 len)
{
	if (!active || !len)
		return 0;
	struct gscan s = {0};
	x86_sweep((const u8 *)a, len, a, oat_cb, &s);
	if (!s.n)
		return 0;
	size_t failed0 = st.failed;
	u64 b = a & ~0xfffull, e = (a + len + 0xfff) & ~0xfffull;
	DWORD old, o;
	VirtualProtect((void *)b, e - b, PAGE_EXECUTE_READWRITE, &old);
	u64 done = 0;
	for (size_t i = 0; i < s.n; i++) {
		if (s.a[i] < done)
			continue;
		site_kind = 0;
		done = s.a[i] + (u64)install_site(s.a[i], s.l[i], a + len);
	}
	VirtualProtect((void *)b, e - b, old, &o);
	FlushInstructionCache(GetCurrentProcess(), (void *)a, len);
	finish();
	if (st.failed > failed0)
		lkr_log("JIT のコードの %%gs の命令を書き換えられなかったものがあります (%zu 個。0x%llx+0x%llx)。そこは TEB を読み書きします",
			st.failed - failed0, (unsigned long long)a, (unsigned long long)len);
	size_t n = s.n;
	free(s.a);
	free(s.l);
	return n;
}

/* jit.c の調べもの: [a, a+len) に残っている、書き換える形の %gs の命令の数 (書き換えない。patch_lock の下) */
size_t gs_count_code(u64 a, u64 len, u64 *first)
{
	struct gscan s = {0};
	x86_sweep((const u8 *)a, len, a, oat_cb, &s);
	size_t n = s.n;
	if (n && first)
		*first = s.a[0];
	free(s.a);
	free(s.l);
	return n;
}

/* [lo, hi) のコードが外された (patch_lock の下) */
void gs_forget(u64 lo, u64 hi)
{
	size_t k = 0;
	for (size_t i = 0; i < ncr; i++) {
		if (cr[i].addr + cr[i].len <= lo || cr[i].addr >= hi)
			cr[k++] = cr[i];
		else
			free(cr[i].fde);
	}
	ncr = k;
	AcquireSRWLockExclusive(&rd_lock);
	k = 0;
	for (size_t i = 0; i < nrd; i++)
		if (rd[i].from < lo || rd[i].from >= hi)
			rd[k++] = rd[i];
	nrd = k;
	ReleaseSRWLockExclusive(&rd_lock);
}

/* 計測用: いちばん大きいコードの範囲の ±2GB の使われ方 (置き場がふさがっているか) */
static void dump_map(void)
{
	u64 lo = 0, len = 0;
	for (size_t i = 0; i < ncr; i++)
		if (cr[i].len > len)
			lo = cr[i].addr, len = cr[i].len;
	if (!len)
		return;
	u64 a = lo > 0x80000000ull + 0x10000 ? lo - 0x80000000ull : 0x10000, e = lo + len + 0x80000000ull;
	size_t nfree = 0, nbusy = 0, shown = 0;
	u64 free_bytes = 0;
	lkr_log("%%gs[%lu]: コード 0x%llx+0x%llx の ±2GB:", GetCurrentProcessId(),
		(unsigned long long)lo, (unsigned long long)len);
	while (a < e) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((void *)a, &mi, sizeof mi))
			break;
		/* 同じ確保 (AllocationBase) の続きはまとめる */
		u64 b = (u64)mi.BaseAddress, n = mi.RegionSize;
		if (mi.State != MEM_FREE) {
			u64 ab = (u64)mi.AllocationBase;
			for (;;) {
				MEMORY_BASIC_INFORMATION m2;
				if (!VirtualQuery((void *)(b + n), &m2, sizeof m2) || m2.State == MEM_FREE ||
				    (u64)m2.AllocationBase != ab)
					break;
				n += m2.RegionSize;
			}
		}
		if (mi.State == MEM_FREE) {
			nfree++;
			free_bytes += n;
		} else {
			nbusy++;
		}
		if (n >= 0x1000000 && shown < 60) {
			shown++;
			lkr_log("%%gs[%lu]:   %+9lld MB %8llu MB %s", GetCurrentProcessId(), (long long)((i64)(b - lo) >> 20),
				(unsigned long long)(n >> 20),
				mi.State == MEM_FREE ? "空き" : mi.State == MEM_RESERVE ? "予約" : "使用");
		}
		a = b + n;
	}
	lkr_log("%%gs[%lu]:   空き %zu 個 (%llu MB)、使用か予約 %zu 個", GetCurrentProcessId(), nfree,
		(unsigned long long)(free_bytes >> 20), nbusy);
}

/* 初めての ARCH_SET_GS: 読み込み済みのコードの %gs の命令を書き換える */
/*
 * 最初の ARCH_SET_GS で、それまでに読み込んだコードを書き換える。失敗を返すのは、その最初の書き換えで置けない命令が
 * あったときだけ (以後もずっと)。後で写したライブラリ (gs_note_range) で置けない命令があっても、ほかのスレッドの
 * ARCH_SET_GS は断らない。前は st.failed をそのまま見ていたので、WebView の 190MB のライブラリで 1 個置けなかった
 * プロセスでは、以後の ARCH_SET_GS がみな EINVAL になって枠が親の値 (clone で受け継いだ) のまま残り、ART の新しい
 * スレッドが別のスレッドの Thread を %gs で読んで abort していた (Thread::InitCpu の self_check == this)
 */
static int act_failed;

static int activate(void)
{
	AcquireSRWLockExclusive(&act_lock);
	if (!active) {
		elf_fork_lock(1);
		if (lkr_verbose)
			dump_map();
		i64 t0 = qpc();
		gs_prefetch();
		pf.t_sweep += qpc() - t0; /* 走査の時間に入れる (キャッシュから取る分) */
		for (size_t i = 0; i < ncr; i++)
			patch_range(&cr[i]);
		gs_prefetch_done();
		finish();
		act_failed = st.failed != 0;
		active = 1;
		elf_fork_lock(0);
		lkr_log("%%gs のベースを使います: %%gs の命令 %zu 個を書き換えました (5 バイト以上 %zu、後ろを隠したもの %zu、int3 %zu、"
			"できなかった %zu、関数の外 %zu。%lld ms、うちスキャン %lld ms (範囲 %zu のうちキャッシュ %zu)。置き場の試行 %llu、VirtualQuery %llu)",
			st.sites, st.lng, st.shrt, st.trapped, st.failed, st.outside, (long long)qpc_ms(qpc() - t0),
			(long long)qpc_ms(pf.t_sweep), ncr, ncached, (unsigned long long)(pf.tries_b3 + pf.tries_nob3),
			(unsigned long long)pf.vq);
		if (lkr_verbose) {
			lkr_log("%%gs[%lu]: 内訳 5 バイト以上 %lld ms、短い (3 バイト目) %llu 個 %lld ms 試行 %llu、"
				"短い (ほか) %llu 個 %lld ms 試行 %llu、試行の最大 %llu、int3 %lld ms、仕上げ %lld ms、"
				"範囲の保護 %lld ms (書けるように %lld、戻す %lld)、命令キャッシュ %lld ms、"
				"命令のあるページ %llu (連なり %llu、範囲 %llu)",
				GetCurrentProcessId(), (long long)qpc_ms(pf.t_long), (unsigned long long)pf.n_b3,
				(long long)qpc_ms(pf.t_b3), (unsigned long long)pf.tries_b3, (unsigned long long)pf.n_nob3,
				(long long)qpc_ms(pf.t_nob3), (unsigned long long)pf.tries_nob3,
				(unsigned long long)pf.tries_max, (long long)qpc_ms(pf.t_trap), (long long)qpc_ms(pf.t_finish),
				(long long)qpc_ms(pf.t_prot + pf.t_prot2), (long long)qpc_ms(pf.t_prot),
				(long long)qpc_ms(pf.t_prot2), (long long)qpc_ms(pf.t_flush), (unsigned long long)pf.pages,
				(unsigned long long)pf.runs, (unsigned long long)pf.rpages);
			lkr_log("%%gs[%lu]: 内訳 塊を見た %llu、VirtualQuery %llu (ふさがり %llu、覚えた範囲 %zu)、"
				"予約 %llu (失敗 %llu)、コミット %llu、塊 %zu、5 バイト以上で前の塊 %llu、たどった %llu",
				GetCurrentProcessId(), (unsigned long long)pf.walked, (unsigned long long)pf.vq,
				(unsigned long long)pf.vq_busy, nbz, (unsigned long long)pf.rsv,
				(unsigned long long)pf.rsv_fail, (unsigned long long)pf.commits, nch,
				(unsigned long long)pf.near_hit, (unsigned long long)pf.long_walked);
		}
	}
	int r = act_failed ? -1 : 0;
	ReleaseSRWLockExclusive(&act_lock);
	return r;
}

i64 gs_arch_prctl_set(u64 v)
{
	if (!gs_tls_init())
		return -22; /* EINVAL: トランポリンが読める枠が無い */
	if (v >= (1ull << 47) - 4096)
		return -1; /* EPERM (ARCH_SET_FS と同じ) */
	if (activate() < 0)
		return -22;
	gs_set_thread(v);
	return 0;
}
