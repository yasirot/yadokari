/*
 * 共有メモリの区画と、プロセスをまたぐ futex (Phase 3。src/runtime/shm.c の ydkd 側)。
 *
 * 区画はページファイル裏付けの Windows のセクションで、ydkd が作って ydkproc にハンドルを複製する。
 * - 匿名 (MAP_SHARED | MAP_ANONYMOUS): 毎回新しく作る。ydkd は持たない (写したプロセスが無くなれば消える)
 * - ファイル: (デバイス, i ノード, 作成時刻, 世代) ごとの区画。無ければ作ってファイルの中身を読み込む。
 *   写しているプロセスがある間は同じ区画を共有し、ファイルへの書き込みは区画にもコピーする (下の「ファイル」)
 * - SysV: (IPC の名前空間, shmid) ごとに ydkd が持ち、LKL が区画を消したら手放す。写している ydkproc が
 *   ある間は LKL に attach を数えさせる (下の「SysV」)
 *
 * futex: 鍵 (区画の番号, 位置) ごとの待ち行列。待つサーバースレッドはイベントで眠り、10ms ごとと
 * 知らされたときに保留中のシグナルを見る (あれば -ERESTARTSYS で戻り、いつもの経路で配送される)。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define LX_EBADF 9
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EBUSY 16
#define LX_EINVAL 22
#define LX_ENODEV 19
#define LX_ENOSYS 38
#define LX_EINTR 4
#define LX_ETIMEDOUT 110
#define LX_ERESTARTSYS 512
#define LX_EIDRM 43
#define GRAN 0x10000ull
#define FD_PATH_LEN 40 /* "/proc/self/fd/" と long long の 20 桁 */

#define GID_ANON (1ull << 60)
#define GID_FILE (2ull << 60)
#define GID_SYSV (3ull << 60)
#define GID_HFILE (4ull << 60) /* Windows のファイルのまま写す hostfs のファイル (hfile_section) */

static long long S6(long nr, long long a, long long b, long long c, long long d, long long e, long long f)
{
	long long p[6] = {a, b, c, d, e, f};
	return lkl_syscall(nr, p);
}

static u64 round_gran(u64 n)
{
	return (n + GRAN - 1) & ~(GRAN - 1);
}

/* ページファイルを裏付けにした区画は、作るときに大きさの分をコミットする。残りが少なければ作らない (呼ぶ側は ENOMEM) */
static HANDLE new_section(u64 size, const char *name)
{
	if (commit_low(size, "共有メモリの区画を作りません (ENOMEM)"))
		return NULL;
	return CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, (DWORD)(size >> 32),
				  (DWORD)size, name);
}

/* 区画の大きさ (写して調べる) */
static u64 section_size(HANDLE h)
{
	void *p = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
	if (!p)
		return 0;
	MEMORY_BASIC_INFORMATION mi;
	u64 n = VirtualQuery(p, &mi, sizeof mi) ? mi.RegionSize : 0;
	UnmapViewOfFile(p);
	return n;
}

/* --- ファイル ------------------------------------------------------------------ */
/*
 * ファイルの区画は ydkd が覚えておき (fsec)、自分でも写しておく。ファイルへの書き込み (write、pwrite、
 * ftruncate など。どのプロセスからでも LKL の syscall は ydkd を通る) の後で、区画にも同じ内容をコピーする
 * (shm_file_written)。これで read / write と MAP_SHARED の写像が一致する (bbolt (containerd、dockerd) は
 * DB を PROT_READ で写して読み、pwrite で書く。一致しないと古いページを読んで「page already freed」で落ちた)。
 * 書き込める写像 (LK_SHM_FILE_W) への書き込みは、msync と munmap のとき (ydkproc が LK_SHM_SYNC で頼む) と、
 * どの ydkproc も写さなくなって区画を捨てるときに、ファイルへ書き戻す (fsec_writeback)。区画とファイルを
 * ページごとに比べ、違うページだけを書く。書き込める写像があった区画は、LKL にファイルを開いたまま持たせ
 * (host_file。patches/lkl/0017。Linux の写像もファイルを開いたまま持つ)、それを通して書く。持てないもの
 * (hostfs。Windows のファイルを開いたままにすると、消せない・名前を変えられない) は、区画を作ったときの
 * パスで開き直し、同じファイルか (デバイスと i ノード) を確かめる (消された・置き換えられたファイルには
 * 書かない)。書くのは最後の世代からだけ (古い世代は新しい世代に引き継がれている)。
 *
 * 区画は大きくできないので、先に作ったものより大きく写すときは次の世代を作る (前の世代の中身を引き継ぎ、
 * その先はファイルから読む)。書き込みは同じファイルの全部の世代にコピーする。ydkproc が誰も持たなくなった区画
 * (ハンドルが ydkd の分だけ) は、次に区画を作るときに捨てる
 */
struct fkey {
	u64 dev, ino;
	long long bt;
	u32 btn;
};

struct fsec {
	struct fsec *next;
	struct fkey k;
	int gen;
	HANDLE h;
	u8 *view;
	u64 size;
	char *path;   /* 区画を作ったときのファイルのパス (参照が無いときに書き戻しで開き直す) */
	int writable; /* 書き込める写像があった (捨てるときに書き戻す) */
	int maywrite; /* 書けるハンドルを MAP_SHARED に渡した (Linux の VM_MAYWRITE の写像。F_SEAL_WRITE の EBUSY) */
	long long ref; /* LKL が開いたまま持つファイルの参照 (host_file。0 なら無い) */
	int ref_w;     /* ref は書ける fd から持った (読むだけの fd の参照では HOST_FILE_PWRITE が EBADF になる) */
	u64 kept;     /* 誰も写していないが書き戻せなかったので残した順番 (0 なら残していない。fsec_gc) */
	u64 checked;  /* 残した区画を最後に書き戻そうとした時刻 (GetTickCount64) */
	/*
	 * MAP_SHARED で写されたことがある (LK_SHM_FILE / LK_SHM_FILE_W)。読むだけの MAP_PRIVATE (LK_SHM_FILE_RO) にしか
	 * 使われていない区画は、ファイルへの write などをコピーしない (shm_file_written は shared の区画があるときだけ動く。
	 * 区画が常にあると write のたびに statx する分が重い)。代わりに、区画を作ったときのファイルの更新時刻と大きさ
	 * (mt、fsz) を覚え、次に写すときに変わっていたら作り直す。すでに写している MAP_PRIVATE は後の write を映さない
	 * (前の私有のコピーと同じ)
	 */
	int shared;
	long long mt_s;
	u32 mt_ns;
	u64 fsz;
	/* 作ったときにファイルの更新時刻が今から 2 秒以内だった。LKL はファイルの時刻に粗い時計 (jiffies) を使うので、
	 * その刻みの中で書き換えられても時刻が変わらないことがある。こういう区画は MAP_PRIVATE にも使い回さない (git の
	 * racy な時刻と同じ考え方。古いファイルなら、後で書き換えれば必ず時刻が進む) */
	int racy;
	u64 cached;   /* 誰も写していないが使い回すために残し始めた時刻 (GetTickCount64。0 なら残していない。FCACHE) */
	/* 作ったときに読んだファイル全体の中身のハッシュ (shm_file_hash)。書き込める写像や MAP_SHARED に使われたら捨てる */
	u64 ch[2];
	int ch_ok;
	/*
	 * 写しを file-cache のディレクトリのファイルに置いた (fc_create)。h はそのファイルを写す区画で、ydkd はビューを
	 * 持たない (view は NULL)。読むだけの MAP_PRIVATE にだけ使い、書き込みはコピーしない: ファイルが書き換えられたら
	 * dstale にして、これから写すものには使わない (今の写像は前の中身のまま。MAP_PRIVATE の写像が後の write を映さない
	 * のは、前の私有のコピーと同じ)
	 */
	int disk;
	HANDLE file;
	volatile LONG dstale;
	/*
	 * 作ってリストに入れたが、まだ中身を読んでいる (file_section がロックの外で読む)。同じファイルを写す file_section は
	 * 読み終わるのを待ち (fsec_cv)、fsec_gc と file_remap は触らない。読む間のファイルへの write は shm_file_written が
	 * ビューにコピーする (file-cache の写しなら dstale にする)
	 */
	int loading;
	/*
	 * ロックの外で使っている数 (fsec_writeback が I/O の間、書き戻す区画と、借りた参照の持ち主に付ける)。付いている間は
	 * 捨てず (fsec_gc、shm_file_cache_flush)、ref も手放さない (差し替えた古い参照は drop に積み、外れたときに手放す)
	 */
	int pin;
	long long *drop;
	int ndrop;
	/* 誰も写していないときに全部書き戻せた (fsec_gc が同じ区画を書き戻し直さないため)。ハンドルを渡したら 0 */
	int wbdone;
};
/*
 * fsec_lock を持ったまま、ユーザーのファイルに LKL の syscall (読み書き、開き直し、statfs) を出さない。FUSE のファイルなら
 * その syscall は FUSE のデーモン (Linux のプロセス) の返事を待つが、デーモンの read や write も shm_file_reading と
 * shm_file_written でこのロックを取るので、待ち合って止まる (fuse-overlayfs のコンテナで exec すると全体が止まった)。
 * 読み書きの間は、区画に loading か pin を付けてロックを手放す
 */
static struct fsec *fsecs;
static SRWLOCK fsec_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE fsec_cv = CONDITION_VARIABLE_INIT; /* loading が外れた */
/* 区画の数、そのうち書き込める写像があったものの数、ファイルの参照を持つものの数、MAP_SHARED で写されたものの数 */
static volatile LONG nfsec, nwfsec, nfref, nsfsec;
/*
 * shm_file_written が走った回数を、ファイルの鍵で 64 の組に分けて数える。ロックの外でファイルを読んで区画に入れるもの
 * (file_section の読み込み、shm_file_written の読み直し) は、読む間にその組の write が走ったら読み直す (読んだ古い中身が、
 * 後の write のコピーより後に入らないように。FUSE の READ の返事は、後から来た WRITE より遅れることがある)
 */
static volatile LONG64 fsec_wseq[64];

static volatile LONG64 *wseq_of(const struct fkey *k)
{
	return &fsec_wseq[(k->ino ^ (k->ino >> 6) ^ k->dev) & 63];
}

#define HOST_FILE_HOLD 0
#define HOST_FILE_RELEASE 1
#define HOST_FILE_PREAD 2
#define HOST_FILE_PWRITE 3
#define HOST_FILE_SIZE 4
#define HOST_FILE_MAP 5
#define HOSTFS_MAGIC 0x00c0ffee

static long long host_file(int op, long long arg, void *buf, u64 len, u64 pos)
{
	return S6(__lkl__NR_host_file, op, arg, (long long)buf, (long long)len, (long long)pos, 0);
}

/* 区画に書き込める写像があったことを覚える。fsec_lock (排他) の下で */
static void fsec_set_writable(struct fsec *f)
{
	f->ch_ok = 0;
	f->wbdone = 0;
	if (!f->writable) {
		f->writable = 1;
		InterlockedIncrement(&nwfsec);
	}
}

/*
 * ファイルの中身のハッシュ (128 ビット)。走査の結果をディスクに残すときの鍵 (scancache.c) で、ydkd を起動し直した後も
 * 同じ中身のファイルにだけ古い結果を使うためのもの。xxh64 の 4 つのレーンの回し方で読み、まとめ方を 2 通りにする。
 * 暗号のハッシュではない (項目を入れられるのは、もともとその uid のプロセスで、ぶつけても自分の項目しか変わらない)
 */
struct chash {
	u64 v[4], len;
	u8 buf[32];
	unsigned nbuf;
};
#define CH_P1 11400714785074694791ull
#define CH_P2 14029467366897019727ull
#define CH_P3 1609587929392839161ull
#define CH_P4 9650029242287828579ull
#define CH_P5 2870177450012600261ull

static inline u64 ch_rotl(u64 x, int r)
{
	return (x << r) | (x >> (64 - r));
}

static inline u64 ch_round(u64 acc, u64 w)
{
	return ch_rotl(acc + w * CH_P2, 31) * CH_P1;
}

static u64 ch_mix(u64 h)
{
	h ^= h >> 33;
	h *= CH_P2;
	h ^= h >> 29;
	h *= CH_P3;
	return h ^ (h >> 32);
}

static void ch_init(struct chash *c)
{
	c->v[0] = CH_P1 + CH_P2;
	c->v[1] = CH_P2;
	c->v[2] = 0;
	c->v[3] = 0 - CH_P1;
	c->len = 0;
	c->nbuf = 0;
}

/* n は 32 の倍数 */
static void ch_stripes(struct chash *c, const u8 *p, u64 n)
{
	u64 v0 = c->v[0], v1 = c->v[1], v2 = c->v[2], v3 = c->v[3];
	for (; n; n -= 32, p += 32) {
		u64 w[4];
		memcpy(w, p, 32);
		v0 = ch_round(v0, w[0]);
		v1 = ch_round(v1, w[1]);
		v2 = ch_round(v2, w[2]);
		v3 = ch_round(v3, w[3]);
	}
	c->v[0] = v0;
	c->v[1] = v1;
	c->v[2] = v2;
	c->v[3] = v3;
}

static void ch_update(struct chash *c, const u8 *p, u64 n)
{
	c->len += n;
	if (c->nbuf) {
		unsigned t = 32 - c->nbuf;
		if (t > n)
			t = (unsigned)n;
		memcpy(c->buf + c->nbuf, p, t);
		c->nbuf += t;
		p += t;
		n -= t;
		if (c->nbuf < 32)
			return;
		ch_stripes(c, c->buf, 32);
		c->nbuf = 0;
	}
	ch_stripes(c, p, n & ~31ull);
	memcpy(c->buf, p + (n & ~31ull), n & 31);
	c->nbuf = (unsigned)(n & 31);
}

static void ch_final(struct chash *c, u64 out[2])
{
	u64 v[4] = {c->v[0], c->v[1], c->v[2], c->v[3]};
	if (c->nbuf) {
		/* 残りは 0 で埋めて回す (長さは最後に混ぜるので、本当に 0 が続くファイルとは別になる) */
		u64 w[4] = {0};
		memcpy(w, c->buf, c->nbuf);
		for (int i = 0; i < 4; i++)
			v[i] = ch_round(v[i], w[i]);
	}
	u64 h1 = ch_rotl(v[0], 1) + ch_rotl(v[1], 7) + ch_rotl(v[2], 12) + ch_rotl(v[3], 18);
	for (int i = 0; i < 4; i++)
		h1 = (h1 ^ ch_round(0, v[i])) * CH_P1 + CH_P4;
	out[0] = ch_mix(h1 + c->len);
	u64 h2 = c->len * CH_P5;
	for (int i = 0; i < 4; i++)
		h2 = ch_mix(h2 ^ v[(i + 2) & 3] ^ ch_rotl(v[i], 29)) + CH_P3;
	out[1] = ch_mix(h2 ^ out[0]);
}

/* fd (path が NULL のとき) か path のファイルの鍵と大きさ。通常のファイルでなければ負 */
/* 最後に file_key で見たファイルの更新時刻 (statx の stx_mtime。file_section が区画に覚える) */
static __thread long long last_mt_s;
static __thread u32 last_mt_ns;

static long long file_key(long long fd, const char *path, struct fkey *k, u64 *fsize)
{
	u8 stx[256];
	memset(stx, 0, sizeof stx);
	long long r = S6(__lkl__NR_statx, path ? LKL_AT_FDCWD : fd, (long long)(path ? path : ""),
			 path ? 0 : LKL_AT_EMPTY_PATH, 0x7ff | 0x800 /* BTIME */, (long long)stx, 0);
	if (r < 0)
		return r;
	u32 mask = *(u32 *)stx;
	u16 mode = *(u16 *)(stx + 0x1c);
	if ((mode & 0170000) != 0100000)
		return -LX_ENODEV;
	k->ino = *(u64 *)(stx + 0x20);
	*fsize = *(u64 *)(stx + 0x28);
	k->bt = (mask & 0x800) ? *(long long *)(stx + 0x50) : 0;
	k->btn = (mask & 0x800) ? *(u32 *)(stx + 0x58) : 0;
	k->dev = ((u64)*(u32 *)(stx + 0x88) << 20) | *(u32 *)(stx + 0x8c);
	last_mt_s = *(long long *)(stx + 0x70);
	last_mt_ns = *(u32 *)(stx + 0x78);
	return 0;
}

static int same_key(const struct fkey *a, const struct fkey *b)
{
	return a->dev == b->dev && a->ino == b->ino && a->bt == b->bt && a->btn == b->btn;
}

/* ハンドルの数 (NtQueryObject の ObjectBasicInformation) */
static ULONG handle_count(HANDLE h)
{
	typedef LONG(NTAPI * qo_t)(HANDLE, int, void *, ULONG, ULONG *);
	static qo_t qo;
	if (!qo)
		qo = (qo_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	ULONG info[14] = {0}, got;
	if (!qo || qo(h, 0, info, sizeof info, &got) < 0)
		return 2; /* 分からなければ使われているとみなす */
	return info[2]; /* Attributes、GrantedAccess、HandleCount */
}

static int fsec_writeback(struct fsec *f, u64 off, u64 len);

/* 同じファイルのより新しい世代があるか。fsec_lock の下で */
static int fsec_newer(const struct fsec *f)
{
	for (struct fsec *g = fsecs; g; g = g->next)
		if (g != f && same_key(&g->k, &f->k) && g->gen > f->gen)
			return 1;
	return 0;
}

/*
 * 誰も写していないのに書き戻せなかった区画 (写像に書いた内容はここにしか無い) は捨てずに残し、同じファイルを
 * 写すときに使い回す (file_section)。Linux ではその内容はページキャッシュに残り、後で写した人から見える。
 * ファイルの参照があれば書き戻せないのは F_SEAL_WRITE か ENOSPC のときだけで、ほとんどは参照の無い hostfs の
 * ファイル (パスで開けない、書けない)。KEPT_CHECK_MS ごとに書き戻し直し、合計の大きさの上限を超えたら古いものから
 * 捨てる。前は参照を持たず、どのタスクも fd を持たないかを全部のタスクの fd を見て確かめていたが、SCM_RIGHTS で
 * 送っている途中の fd はどの fd 表にも出ず、Firefox の共有メモリの内容が消えた (tests/linux/memfdtest.c)
 */
#define KEPT_MAX (256ull << 20)
#define KEPT_CHECK_MS 5000
static u64 kept_bytes, kept_seq;

static void shm_gc_start(void);

/*
 * 読むだけの区画のキャッシュ。ydkproc が誰も写さなくなった読むだけの区画 (LK_SHM_FILE_RO にしか使われていない、MAP_PRIVATE の
 * 共有のビュー) を、FCACHE_MS の間 (合計 FCACHE_MAX まで) 残して、同じファイルをまた写すときに使い回す。区画を作るとき
 * ydkd はファイル全体を読むので、親が写していない大きな実行ファイル (perl 4MB、cc1 など) を続けて exec すると、そのたびに
 * 全体を読み直していた。残す間もファイルは LKL に開いたまま持つ (fsec_hold。i ノードが使い回されないので、同じ鍵の別の
 * ファイルに古い中身を渡さない)。そのファイルのあるファイルシステムは umount できないので、umount の前に捨てる
 * (shm_file_cache_flush)。消したファイルは残す間だけ場所を使う
 */
#define FCACHE_MAX (256ull << 20)
#define FCACHE_MS 30000
#define FCACHE_MIN (256ull << 10)
static u64 fcache_bytes;

/* ファイルに置いた写し (disk) は上限に数えない (物理メモリは Windows が捨てられる。残す時間の決まりは同じ) */
static void fsec_uncache(struct fsec *f)
{
	if (f->cached) {
		if (!f->disk)
			fcache_bytes -= f->size;
		f->cached = 0;
	}
}

/* 誰も写していない f を残すか (残すなら 1)。fsec_lock (排他) の下で */
static int fcache_keep(struct fsec *f, u64 now)
{
	/* 書ける fd から持った参照 (ref_w) は残さない: ファイルを書くために開いたままになり、そのファイルの execve が
	 * ETXTBSY になる (patches/lkl/0025) */
	if (f->writable || f->shared || f->racy || !f->ref || f->ref_w || f->size < FCACHE_MIN)
		return 0;
	if (!f->cached) {
		if (!f->disk && fcache_bytes + f->size > FCACHE_MAX)
			return 0;
		f->cached = now ? now : 1;
		if (!f->disk)
			fcache_bytes += f->size;
		return 1;
	}
	return now - f->cached < FCACHE_MS;
}

static void fsec_free(struct fsec **p)
{
	struct fsec *f = *p;
	*p = f->next;
	fsec_uncache(f);
	if (f->kept)
		kept_bytes -= f->size;
	if (f->ref) {
		/* 同じファイルの参照の無い世代 (mremap で書けるようになったもの) があれば渡す */
		struct fsec *g = fsecs;
		while (g && !(same_key(&g->k, &f->k) && !g->ref))
			g = g->next;
		if (g) {
			g->ref = f->ref;
			g->ref_w = f->ref_w;
		} else {
			host_file(HOST_FILE_RELEASE, f->ref, NULL, 0, 0);
			InterlockedDecrement(&nfref);
		}
	}
	if (f->view)
		UnmapViewOfFile(f->view);
	CloseHandle(f->h);
	if (f->file) {
		/* どの ydkproc も区画を持たない (ハンドルは継承するので fork の子の写像も数えた) ので、ファイルを消してよい */
		FILE_DISPOSITION_INFO di = {TRUE};
		SetFileInformationByHandle(f->file, FileDispositionInfo, &di, sizeof di);
		CloseHandle(f->file);
	}
	if (f->writable)
		InterlockedDecrement(&nwfsec);
	if (f->shared)
		InterlockedDecrement(&nsfsec);
	free(f->drop); /* pin の無いものしか捨てないので空 */
	free(f->path);
	free(f);
	InterlockedDecrement(&nfsec);
}

/* 残した区画をまた使う。fsec_lock (排他) の下で */
static void fsec_unkeep(struct fsec *f)
{
	if (f->kept) {
		kept_bytes -= f->size;
		f->kept = 0;
	}
}

/* 区画 f の参照 r を手放す。f に pin が付いていれば (ロックの外で使っているかもしれない)、外れるまで延ばす。
 * fsec_lock (排他) の下で */
static void fsec_release_ref(struct fsec *f, long long r)
{
	if (f->pin) {
		long long *d = realloc(f->drop, (size_t)(f->ndrop + 1) * sizeof *d);
		if (d) {
			f->drop = d;
			d[f->ndrop++] = r;
		}
		return; /* 積めなければ漏らす (使っている途中で手放すよりよい) */
	}
	host_file(HOST_FILE_RELEASE, r, NULL, 0, 0);
}

/* fsec_lock (排他) の下で */
static void fsec_unpin(struct fsec *f)
{
	if (--f->pin || !f->ndrop)
		return;
	for (int i = 0; i < f->ndrop; i++)
		host_file(HOST_FILE_RELEASE, f->drop[i], NULL, 0, 0);
	free(f->drop);
	f->drop = NULL;
	f->ndrop = 0;
}

/*
 * 区画を渡すときに、fd のファイルを LKL に開いたまま持たせる (まだ持っていなければ。file_section)。hostfs は除く
 * (上の「ファイル」)。古い lkl.dll (host_file が無い) では持たず、パスで書き戻す。w は fd が書ける (O_RDWR) か。
 * 読むだけの fd から持った参照は、書ける fd が来たらその参照に替える (HOST_FILE_HOLD は fd と同じ開き方で開くので、
 * 読むだけの参照では書き戻せない。Python の test_mmap は読むだけの写像を残したまま書ける写像を作る)。
 * 持つかどうかを fsec_need_ref で見て (ロックの下)、fsec_take_ref で取り (ロックの外。LKL がファイルを開き直すので、
 * FUSE なら OPEN を頼む)、fsec_set_ref で区画に付ける (ロックの下)
 */
static int fsec_need_ref(const struct fsec *f, int w)
{
	return !f->ref || (w && !f->ref_w);
}

static long long fsec_take_ref(long long fd, int hostfs)
{
	if (hostfs)
		return 0;
	long long r = host_file(HOST_FILE_HOLD, fd, NULL, 0, 0);
	if (r <= 0) {
		static volatile LONG warned;
		if (!InterlockedExchange(&warned, 1))
			lkr_log("ファイルの参照を持てません (%lld)。書き戻しはパスで開き直します", r);
		return 0;
	}
	return r;
}

/* fsec_lock (排他) の下で。要らなくなった r (ほかのスレッドが先に付けた) は手放す */
static void fsec_set_ref(struct fsec *f, long long r, int w)
{
	if (!r)
		return;
	if (!fsec_need_ref(f, w)) {
		host_file(HOST_FILE_RELEASE, r, NULL, 0, 0);
		return;
	}
	if (f->ref)
		fsec_release_ref(f, f->ref);
	else if (InterlockedIncrement(&nfref) == 1)
		shm_gc_start();
	f->ref = r;
	f->ref_w = w;
}

/*
 * ydkproc が誰も持っていない区画を捨てる (書き込める写像があったなら先に書き戻す)。区画を作るとき、munmap で
 * 最後の写像が外れたとき (file_sync)、ファイルの参照がある間は 1 秒ごと (shm_gc_thread) に走る。参照を早く
 * 手放さないと、ファイルのあるファイルシステムを umount できない。fsec_lock (排他) の下で。書き戻す間はロックを手放す
 * (fsec_writeback) ので、その後は頭からたどり直す (書き戻した区画は wbdone か kept になり、次は書き戻さない)
 */
static void fsec_gc(void)
{
	u64 now = GetTickCount64();
again:
	for (struct fsec **p = &fsecs; *p;) {
		struct fsec *f = *p;
		if (f->loading || f->pin) {
			p = &f->next;
			continue;
		}
		if (handle_count(f->h) > 1) {
			fsec_unkeep(f);
			fsec_uncache(f);
			p = &f->next;
			continue;
		}
		if (f->writable && !f->wbdone && !fsec_newer(f)) {
			if (f->kept && now - f->checked < KEPT_CHECK_MS) {
				p = &f->next;
				continue;
			}
			f->checked = now;
			if (fsec_writeback(f, 0, f->size) != 1 && !f->kept) {
				f->kept = ++kept_seq;
				kept_bytes += f->size;
			}
			goto again;
		}
		/* 読むだけの区画は少しの間残す (FCACHE) */
		if (fcache_keep(f, now)) {
			p = &f->next;
			continue;
		}
		fsec_free(p);
	}
	while (kept_bytes > KEPT_MAX) {
		struct fsec **old = NULL;
		for (struct fsec **p = &fsecs; *p; p = &(*p)->next)
			if ((*p)->kept && !(*p)->pin && !(*p)->loading && (!old || (*p)->kept < (*old)->kept))
				old = p;
		if (!old)
			break;
		lkr_log("写像に書いた内容を書き戻せないまま区画を捨てます (i ノード %llu、%llu バイト。残した区画が %llu MB を超えました)",
			(unsigned long long)(*old)->k.ino, (unsigned long long)(*old)->size,
			(unsigned long long)(KEPT_MAX >> 20));
		fsec_free(old);
	}
}

/*
 * 誰も写していない区画を今片付ける (fsec_gc)。終わったプロセスのハンドルが閉じられた後、shm_gc_thread が次に回る
 * (1 秒ごと) のを待たない。呼ぶ側は先に server_wait_exited で、終わったプロセスが終わりきるのを待つ
 */
void shm_file_settle(void)
{
	if (!__atomic_load_n(&nfref, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&fsec_lock);
	fsec_gc();
	ReleaseSRWLockExclusive(&fsec_lock);
}

/*
 * umount の前に、誰も写していない区画を片付け、残しておいた読むだけの区画 (FCACHE) も捨てる (ファイルを開いたまま
 * 持っているので EBUSY になる)
 */
void shm_file_cache_flush(void)
{
	if (!__atomic_load_n(&nfref, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&fsec_lock);
	fsec_gc();
	for (struct fsec **p = &fsecs; *p;) {
		if ((*p)->cached && !(*p)->pin && !(*p)->loading && handle_count((*p)->h) <= 1)
			fsec_free(p);
		else
			p = &(*p)->next;
	}
	ReleaseSRWLockExclusive(&fsec_lock);
}

/*
 * fd のファイルの [off, off + n) を dst に読む (fd が書き込み専用でも読めるように開き直す)。ch が NULL でなければ、
 * 読んだ中身をハッシュに足す。全部読めたら 1 (途中で終わったら、残りを 0 にして 0)
 */
static int read_file(long long fd, u8 *dst, u64 off, u64 n, struct chash *ch)
{
	char path[FD_PATH_LEN];
	snprintf(path, sizeof path, "/proc/self/fd/%lld", fd);
	long long rfd = S6(__lkl__NR_openat, LKL_AT_FDCWD, (long long)path, LKL_O_RDONLY | 02000000 /* CLOEXEC */,
			   0, 0, 0);
	long long use = rfd >= 0 ? rfd : fd;
	int full = 1;
	for (u64 done = 0; done < n;) {
		u64 c = n - done > (1u << 20) ? (1u << 20) : n - done;
		long long k = S6(__lkl__NR_pread64, use, (long long)(dst + done), (long long)c, (long long)(off + done), 0, 0);
		if (k <= 0) {
			memset(dst + done, 0, n - done); /* ファイルの終わりより先は 0 */
			full = 0;
			break;
		}
		if (ch)
			ch_update(ch, dst + done, (u64)k);
		done += k;
	}
	if (rfd >= 0)
		S6(__lkl__NR_close, rfd, 0, 0, 0, 0, 0);
	return full;
}

/*
 * file-cache (shm_set_file_cache): 読むだけの MAP_PRIVATE に写すファイルの写しを、ページファイルの区画でなく Windows の
 * ディレクトリのファイルに置き、そのファイルを写す区画を渡す。ページファイルの区画は作るときにファイル全体を書くので
 * 全部が常駐し、Windows は捨てられない (ページファイルに書き出すしかない)。ファイルを写す区画なら、どこかのプロセスが
 * 触ったページだけが常駐し、ほかは Windows のキャッシュ (捨てられる) になる。Linux のページキャッシュと同じ扱い
 * (Waydroid のフォント、APK、oat はファイル全体を写して一部しか触らない)。代わりに、写すファイルを一度ディスクに書く。
 * 使うのはディスクのファイルシステムの、作ったばかりでない (racy でない) 大きめのファイルだけ。同じファイルに
 * MAP_SHARED や書ける写像の区画があれば今まで通り (書き込みを区画にコピーする道に乗せる)
 */
#define FC_MIN (256ull << 10)
#define FC_BUF (1u << 20) /* 読んだ中身を書くまでの置き場の大きさ */
static char fc_dir[MAX_PATH];

void shm_set_file_cache(const char *dir)
{
	snprintf(fc_dir, sizeof fc_dir, "%s", dir ? dir : "");
	if (!fc_dir[0])
		return;
	/* 落ちた ydkd が残したもの (fsec_free が消さなかった) を消す。動いているほかの ydkd のものは共有の消去を許して
	 * いないので消えない */
	char pat[MAX_PATH + 16];
	snprintf(pat, sizeof pat, "%s\\ydkd-fc-*", fc_dir);
	WIN32_FIND_DATAA wf;
	HANDLE fh = FindFirstFileA(pat, &wf);
	if (fh == INVALID_HANDLE_VALUE)
		return;
	int n = 0;
	do {
		char p[MAX_PATH + 300];
		if (!(wf.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
		    snprintf(p, sizeof p, "%s\\%s", fc_dir, wf.cFileName) < (int)sizeof p && DeleteFileA(p))
			n++;
	} while (FindNextFileA(fh, &wf));
	FindClose(fh);
	if (n)
		lkr_log("file-cache の前の写しを %d 個消しました (%s)", n, fc_dir);
}

/* ディスクのファイルシステムか (statfs の f_type。取れなければ 0)。ramfs (memfd、tmpfs)、/proc、FUSE などの写しは置かない */
static int fc_fs_ok(u32 fstype)
{
	switch (fstype) {
	case 0xEF53:     /* ext2、ext3、ext4 */
	case 0x794c7630: /* overlayfs */
	case 0xE0F5E1E2: /* erofs */
	case 0x73717368: /* squashfs */
	case 0x58465342: /* xfs */
	case 0x9123683E: /* btrfs */
	case 0xF2F52010: /* f2fs */
		return 1;
	}
	return 0;
}

/* f (鍵と racy は決めたもの) の写しを file-cache に置くか。fsec_lock (排他) の下で */
static int fc_usable(const struct fsec *f, u32 fstype, u64 fsize)
{
	if (!fc_dir[0] || split_is_kernel() || f->racy || fsize < FC_MIN)
		return 0;
	for (const struct fsec *g = fsecs; g; g = g->next)
		if (same_key(&g->k, &f->k) && (g->shared || g->writable))
			return 0;
	return fc_fs_ok(fstype);
}

/*
 * f の写しを file-cache のファイルに作る: fd のファイルの [0, fsize) を読んで書き、want バイトに延ばし (先は 0)、そのファイルを
 * 写す区画を返す (*file はそのファイル)。ch が NULL でなければ読んだ中身をハッシュに足す。*full は全部読めたら 1、途中で
 * 終わったら 0 (残りは 0)。作れなければ NULL (何も残さない。呼ぶ側はページファイルの区画にする)。fsec_lock の外で
 * (f は loading で、鍵と世代は変わらない)
 */
static HANDLE fc_create(const struct fsec *f, long long fd, u64 want, u64 fsize, struct chash *ch, HANDLE *file,
			int *full)
{
	char path[MAX_PATH + 96];
	if (snprintf(path, sizeof path, "%s\\ydkd-fc-%lu-%llx-%llx-%llx-%x-%d", fc_dir, GetCurrentProcessId(),
		     (unsigned long long)f->k.dev, (unsigned long long)f->k.ino, (unsigned long long)f->k.bt, f->k.btn,
		     f->gen) >= (int)sizeof path)
		return NULL;
	u8 *buf = malloc(FC_BUF);
	if (!buf)
		return NULL;
	/* 実行の権限は ydkproc が実行で写すため。FILE_ATTRIBUTE_TEMPORARY は付けない (書いたページがディスクに書かれず、
	 * 捨てられないまま残る)。FILE_FLAG_DELETE_ON_CLOSE も使わない (写している区画があるうちに消すことになる。消すのは
	 * fsec_free で、どの ydkproc も区画を持たなくなってから) */
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | DELETE, FILE_SHARE_READ, NULL,
			       CREATE_ALWAYS, FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 5)
			lkr_log("file-cache に写しを作れません (%s、err %lu)。ページファイルの区画にします", path, GetLastError());
		free(buf);
		return NULL;
	}
	u64 done = 0;
	int ok = 1;
	while (done < fsize) {
		u64 c = fsize - done < FC_BUF ? fsize - done : FC_BUF;
		long long k = S6(__lkl__NR_pread64, fd, (long long)buf, (long long)c, (long long)done, 0, 0);
		if (k <= 0)
			break; /* 縮んだ: 残りは 0 (下で延ばす) */
		if (ch)
			ch_update(ch, buf, (u64)k);
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)done;
		ov.OffsetHigh = (DWORD)(done >> 32);
		DWORD wr = 0;
		if (!WriteFile(h, buf, (DWORD)k, &wr, &ov) || wr != (DWORD)k) {
			ok = 0;
			break;
		}
		done += (u64)k;
	}
	free(buf);
	FILE_END_OF_FILE_INFO eof;
	eof.EndOfFile.QuadPart = (LONGLONG)want;
	HANDLE s = NULL;
	if (ok && SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof))
		s = CreateFileMappingA(h, NULL, PAGE_EXECUTE_WRITECOPY, 0, 0, NULL);
	if (!s) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 5)
			lkr_log("file-cache の写しを区画にできません (%s、err %lu)。ページファイルの区画にします", path,
				GetLastError());
		FILE_DISPOSITION_INFO di = {TRUE};
		SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof di);
		CloseHandle(h);
		return NULL;
	}
	static volatile LONG told;
	if (!InterlockedExchange(&told, 1))
		lkr_log("読むだけの MAP_PRIVATE に写すファイルの写しを %s に置きます (file-cache)", fc_dir);
	*file = h;
	*full = done == fsize;
	return s;
}

static u64 fsec_gid(const struct fsec *f)
{
	u64 hash = 1469598103934665603ull;
	const u8 *kp = (const u8 *)&f->k;
	for (size_t i = 0; i < sizeof f->k; i++)
		hash = (hash ^ kp[i]) * 1099511628211ull;
	hash = (hash ^ (u64)f->gen) * 1099511628211ull;
	return GID_FILE | (hash & ((1ull << 60) - 1));
}

/*
 * 呼んだタスクの fd から、鍵 k のファイルを flags で開き直す (無ければ負)。ファイルの参照が無く、区画を作ったときの
 * パスが使えないとき (一時ファイルを写してから link と unlink で名前を変える localedef) に使う
 */
static long long reopen_by_key(const struct fkey *k, int flags)
{
	u8 buf[8192]; /* getdents64 の作業場所 */
	long long dfd = S6(__lkl__NR_openat, LKL_AT_FDCWD, (long long)"/proc/self/fd",
			   LKL_O_RDONLY | 0200000 /* DIRECTORY */ | 02000000, 0, 0, 0);
	if (dfd < 0)
		return -1;
	long long found = -1;
	for (long long n; found < 0 && (n = S6(__lkl__NR_getdents64, dfd, (long long)buf, sizeof buf, 0, 0, 0)) > 0;) {
		for (long long pos = 0; pos < n && found < 0;) {
			u16 reclen = *(u16 *)(buf + pos + 16);
			const char *name = (const char *)buf + pos + 19;
			pos += reclen;
			if (name[0] < '0' || name[0] > '9')
				continue;
			char lpath[64];
			snprintf(lpath, sizeof lpath, "/proc/self/fd/%s", name);
			struct fkey fk;
			u64 sz;
			if (file_key(-1, lpath, &fk, &sz) < 0 || !same_key(&fk, k))
				continue;
			found = S6(__lkl__NR_openat, LKL_AT_FDCWD, (long long)lpath, flags | 02000000, 0, 0, 0);
			if (found < 0)
				break;
		}
	}
	S6(__lkl__NR_close, dfd, 0, 0, 0, 0, 0);
	return found >= 0 ? found : -1;
}

/* path を flags で開き、鍵 k のファイルなら fd と大きさを返す (違えば負) */
static long long open_same(const char *path, int flags, const struct fkey *k, u64 *fsize)
{
	long long fd = S6(__lkl__NR_openat, LKL_AT_FDCWD, (long long)path, flags | 02000000 /* CLOEXEC */, 0, 0, 0);
	struct fkey fk;
	if (fd >= 0 && (file_key(fd, NULL, &fk, fsize) < 0 || !same_key(&fk, k))) {
		S6(__lkl__NR_close, fd, 0, 0, 0, 0, 0);
		fd = -1;
	}
	return fd;
}

/* 書き戻す先: LKL が持つファイルの参照か、開き直した fd */
struct wb_io {
	long long ref, fd;
};

static long long wb_pread(const struct wb_io *io, void *buf, u64 n, u64 pos)
{
	return io->ref ? host_file(HOST_FILE_PREAD, io->ref, buf, n, pos)
		       : S6(__lkl__NR_pread64, io->fd, (long long)buf, (long long)n, (long long)pos, 0, 0);
}

static long long wb_pwrite(const struct wb_io *io, const void *buf, u64 n, u64 pos)
{
	return io->ref ? host_file(HOST_FILE_PWRITE, io->ref, (void *)buf, n, pos)
		       : S6(__lkl__NR_pwrite64, io->fd, (long long)buf, (long long)n, (long long)pos, 0, 0);
}

/*
 * 参照の無いファイル (hostfs) を開き直す。区画を作ったときのパスか、呼んだサーバースレッドのタスクの fd から
 * (そのタスクの権限で)。書くためには開けなければ、読めるなら比べるだけ (*ro)。開けなければ負。fd から見つけたときは、
 * 次から使う名前を *newpath に返す (区画の path に入れるのは呼ぶ側がロックの下で)。fsec_lock の外で
 */
static long long fsec_reopen(const struct fkey *key, const char *path, u64 *fsize, int *ro, char **newpath)
{
	long long fd = path ? open_same(path, LKL_O_RDWR, key, fsize) : -1;
	if (fd >= 0)
		return fd;
	/* パスが無い・消えた・別のファイルになった: fd から探す。見つかったら、次からはその名前を使う */
	fd = reopen_by_key(key, LKL_O_RDWR);
	if (fd < 0) {
		*ro = 1;
		fd = path ? open_same(path, LKL_O_RDONLY, key, fsize) : -1;
		if (fd >= 0)
			return fd;
		fd = reopen_by_key(key, LKL_O_RDONLY);
	}
	struct fkey k;
	if (fd < 0 || file_key(fd, NULL, &k, fsize) < 0) {
		if (fd >= 0)
			S6(__lkl__NR_close, fd, 0, 0, 0, 0, 0);
		return -1;
	}
	char lpath[FD_PATH_LEN], target[LKP_PATH_MAX];
	snprintf(lpath, sizeof lpath, "/proc/self/fd/%lld", fd);
	long long tl = S6(__lkl__NR_readlinkat, LKL_AT_FDCWD, (long long)lpath, (long long)target, sizeof target - 1, 0, 0);
	if (tl > 0 && target[0] == '/') {
		target[tl] = 0;
		if (!strstr(target, " (deleted)"))
			*newpath = _strdup(target);
	}
	return fd;
}

/* 書き戻したページの範囲 (fsec_writeback がロックを取り直してから、ほかの世代にコピーする) */
struct wb_span {
	u64 pos, len;
};

/*
 * 区画 f の [off, off + len) で、ファイルと違うページをファイルに書く (ファイルの終わりより先は書かない。
 * Linux でもファイルの終わりを越えた写像への書き込みは残らない)。書いたページは同じファイルのほかの世代にも
 * コピーする。ファイルの参照は f のものか、同じファイルのほかの世代のもの (mremap で書けるようになった世代は持たない)。
 * 戻り値: 書き戻した後、[off, off + len) のファイルの中身が区画と同じなら 1。開けない、または書けないページが
 * あれば 0 (写像に書いた内容は区画にしか無い)。
 * fsec_lock (排他) を持って呼ぶ。ファイルの読み書きの間はロックを手放す (上の fsec_lock の注釈) ので、戻ったときには
 * ほかの区画が増えたり消えたりしているかもしれない (f は pin を付けているので残る)。その間も、f と借りた参照の持ち主には
 * pin を付けておき、捨てられず参照も手放されない
 */
static int fsec_writeback(struct fsec *f, u64 off, u64 len)
{
	/* 同じファイルの世代の中で書ける参照を先に使う (読むだけの参照しか無ければ、書けずに比べるだけになる) */
	struct fsec *rf = f->ref && f->ref_w ? f : NULL;
	for (int pass = 0; pass < 2 && !rf; pass++)
		for (struct fsec *g = fsecs; g && !rf; g = g->next)
			if (g->ref && (pass || g->ref_w) && same_key(&g->k, &f->k))
				rf = g;
	struct wb_io io = {rf ? rf->ref : 0, -1};
	struct fkey key = f->k;
	char *path = f->path ? _strdup(f->path) : NULL, *newpath = NULL;
	u8 *view = f->view;
	u64 size = f->size;
	/* 誰も写していない (ydkproc はビューに書けない) ときに全部書き戻せたら、もう書き戻さなくてよい (wbdone) */
	int idle = handle_count(f->h) <= 1;
	f->pin++;
	if (rf && rf != f)
		rf->pin++;
	ReleaseSRWLockExclusive(&fsec_lock);

	u64 fsize = 0;
	int ro = 0; /* 書けない (読んで比べるだけ) */
	u64 written = 0, failed = 0;
	struct wb_span *spans = NULL;
	size_t nspan = 0, cap = 0;
	u64 lo = ~0ull, hi = 0;
	int over = 0;
	u8 *buf = malloc(1 << 16);
	long long sz = io.ref ? host_file(HOST_FILE_SIZE, io.ref, NULL, 0, 0) : -1;
	if (sz >= 0) {
		fsize = (u64)sz;
	} else {
		io.ref = 0;
		io.fd = fsec_reopen(&key, path, &fsize, &ro, &newpath);
	}
	if (!buf || (!io.ref && io.fd < 0)) {
		if (lkr_verbose)
			lkr_log("書き戻せません: %s を%s", path ? path : "(パス無し)", buf ? "開けません" : "書き戻す場所がありません");
		failed = 1;
	} else {
		u64 end = off + len;
		if (end > fsize)
			end = fsize;
		if (end > size)
			end = size;
		off &= ~(u64)4095;
		for (u64 pos = off; pos < end;) {
			u64 n = end - pos < (1 << 16) ? end - pos : (1 << 16);
			long long got = wb_pread(&io, buf, n, pos);
			if (got < 0) {
				failed += end - pos;
				break;
			}
			if ((u64)got < n)
				memset(buf + got, 0, n - got);
			for (u64 q = 0; q < n; q += 4096) {
				u64 c = n - q < 4096 ? n - q : 4096;
				if (!memcmp(buf + q, view + pos + q, c))
					continue;
				if (ro || wb_pwrite(&io, view + pos + q, c, pos + q) != (long long)c) {
					failed += c;
					continue;
				}
				written += c;
				if (pos + q < lo)
					lo = pos + q;
				hi = pos + q + c;
				if (nspan && spans[nspan - 1].pos + spans[nspan - 1].len == pos + q) {
					spans[nspan - 1].len += c;
					continue;
				}
				if (nspan == cap && !over) {
					size_t nc = cap ? cap * 2 : 16;
					struct wb_span *ns = realloc(spans, nc * sizeof *ns);
					if (ns) {
						spans = ns;
						cap = nc;
					} else {
						over = 1; /* 覚えきれない: [lo, hi) を全部コピーする */
					}
				}
				if (!over) {
					spans[nspan].pos = pos + q;
					spans[nspan].len = c;
					nspan++;
				}
			}
			pos += n;
		}
	}
	struct wb_span one = {lo, hi - lo}, *use = spans;
	if (over) {
		use = &one;
		nspan = written ? 1 : 0;
	}
	free(buf);
	if (io.fd >= 0)
		S6(__lkl__NR_close, io.fd, 0, 0, 0, 0, 0);
	if (lkr_verbose && (written || failed))
		lkr_log("写像への書き込みを %s に書き戻しました (%llu バイト、書けなかった %llu バイト)",
			path ? path : "(パス無し)", (unsigned long long)written, (unsigned long long)failed);
	free(path);

	AcquireSRWLockExclusive(&fsec_lock);
	if (newpath) {
		free(f->path);
		f->path = newpath;
	}
	/* 書いたページを同じファイルのほかの世代にもコピーする (今の f のビューから) */
	for (size_t i = 0; i < nspan; i++)
		for (struct fsec *g = fsecs; g; g = g->next) {
			if (g == f || !same_key(&g->k, &f->k))
				continue;
			if (g->disk) {
				__atomic_store_n(&g->dstale, 1, __ATOMIC_RELAXED);
			} else if (use[i].pos < g->size) {
				u64 c = use[i].len < g->size - use[i].pos ? use[i].len : g->size - use[i].pos;
				memcpy(g->view + use[i].pos, f->view + use[i].pos, c);
			}
		}
	free(spans);
	if (rf && rf != f)
		fsec_unpin(rf);
	fsec_unpin(f);
	if (!failed && idle && off == 0 && len >= size)
		f->wbdone = 1;
	return failed == 0;
}

static long long file_sync(u64 gid, u64 off, u64 len)
{
	AcquireSRWLockExclusive(&fsec_lock);
	for (struct fsec *f = fsecs; f; f = f->next)
		if (fsec_gid(f) == gid) {
			/* file-cache の写しには書ける写像が無い (区画が書き込み時コピーしか許さない)。ydkproc が頼んでも書き戻さない
			 * (ydkd はビューを持たない)。読んでいる途中の世代も書き戻さない (まだ渡していないので、捨てた前の世代と鍵と
			 * 世代が同じものへの遅れた知らせ。ビューの残りは 0) */
			if (f->disk || f->loading)
				break;
			fsec_set_writable(f);
			if (!fsec_newer(f))
				fsec_writeback(f, off, len);
			/* munmap で最後の写像が外れた (ydkproc は外してから頼む): ファイルの参照を早く手放す */
			if (handle_count(f->h) <= 1)
				fsec_gc();
			break;
		}
	ReleaseSRWLockExclusive(&fsec_lock);
	return 0;
}

/*
 * mremap で写像を大きくする (LK_SHM_REMAP): 区画 gid と同じファイルの、need バイト以上ある一番新しい世代を返す。
 * ファイルの fd は無いので、新しい世代は作れない (Wayland のクライアントは大きくしたファイルを先に写し直すので、
 * 次の世代がもうある)。無ければ ENOMEM
 */
/* h の権限 (ObjectBasicInformation の GrantedAccess)。取れなければ 0 */
static ACCESS_MASK granted_access(HANDLE h)
{
	typedef LONG(NTAPI * QueryObjectFn)(HANDLE, int, void *, ULONG, ULONG *);
	static QueryObjectFn query;
	if (!query)
		query = (QueryObjectFn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
	struct {
		ULONG attributes;
		ACCESS_MASK granted;
		ULONG rest[12];
	} bi;
	return query && query(h, 0 /* ObjectBasicInformation */, &bi, sizeof bi, NULL) >= 0 ? bi.granted : 0;
}

/* a と b が同じものを指すか (CompareObjectHandles は mingw の取り込みライブラリに無いので実行時に引く) */
static int same_object(HANDLE a, HANDLE b)
{
	typedef BOOL(WINAPI * CompareFn)(HANDLE, HANDLE);
	static CompareFn cmp;
	if (!cmp)
		cmp = (CompareFn)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "CompareObjectHandles");
	return cmp && cmp(a, b);
}

/*
 * have は ydkproc が持っているという今の区画のハンドル (ydkproc の中の値)。gid だけで応じると、gid (ファイルの
 * 鍵のハッシュ) を計算できるどのプロセスにも区画を渡してしまうので、そのハンドルを複製して同じ区画であることを
 * 確かめ、同じ権限で次の世代を渡す
 */
static long long file_remap(struct server *s, u64 gid, u64 need, u64 have, HANDLE *out, u64 *ngid, u64 *size)
{
	HANDLE mine = NULL;
	if (!have || !DuplicateHandle(s->proc, (HANDLE)(uintptr_t)have, GetCurrentProcess(), &mine, 0, FALSE,
				      DUPLICATE_SAME_ACCESS))
		return -LX_EACCES;
	ACCESS_MASK acc = granted_access(mine);
	AcquireSRWLockShared(&fsec_lock);
	struct fsec *cur = NULL, *best = NULL;
	for (struct fsec *f = fsecs; f; f = f->next)
		if (!f->loading && fsec_gid(f) == gid && same_object(mine, f->h))
			cur = f;
	CloseHandle(mine);
	/* file-cache の写しは書ける写像には渡さない (区画も書き込み時コピーしか許さない)。書き換えを知った写しも使わない。
	 * 読んでいる途中の世代も渡さない */
	if (cur)
		for (struct fsec *f = fsecs; f; f = f->next)
			if (!f->loading && same_key(&f->k, &cur->k) && f->size >= need && (!best || f->gen > best->gen) &&
			    !(f->disk && ((acc & SECTION_MAP_WRITE) || __atomic_load_n(&f->dstale, __ATOMIC_RELAXED))))
				best = f;
	long long r = cur ? -LX_ENOMEM : -LX_EACCES;
	if (best && acc) {
		HANDLE p = GetCurrentProcess();
		if (DuplicateHandle(p, best->h, p, out, acc, FALSE, 0)) {
			best->wbdone = 0;
			if (cur->writable && (acc & SECTION_MAP_WRITE))
				fsec_set_writable(best);
			if (acc & SECTION_MAP_WRITE)
				best->maywrite = 1;
			*ngid = fsec_gid(best);
			*size = best->size;
			r = 0;
		}
	} else if (lkr_verbose) {
		lkr_log("mremap: 区画を %llu バイトにできません (同じファイルの大きい区画がありません)", (unsigned long long)need);
	}
	ReleaseSRWLockShared(&fsec_lock);
	return r;
}

/* 読むだけの区画のハンドルの権限 (書き込みの無い MapViewOfFile と、写しての実行に要るもの) */
#define SECTION_RO (SECTION_QUERY | SECTION_MAP_READ | SECTION_MAP_EXECUTE)

/*
 * hostfs のファイル (Windows のファイル) を、Windows のファイルを写す区画のまま渡す (パッチ 0024 の HOST_FILE_MAP。
 * ydkd/../boot/hostfs.c の h_map)。下のコピーの区画と違い、写すときにファイル全体を読み込まず、触ったページだけを
 * Windows が読む。前は数 GB のモデル (safetensors) のヘッダーを見るだけの mmap でも、そのたびに全体を LKL を通して
 * 4KB ずつ読み、同じ大きさのコミットを取っていた (起動のときにモデルを 1 本ずつ写すアプリが、ポートを開く前に止まった)。
 * Windows がファイルと写像を一致させるので、write のコピーも、区画を覚えておくことも要らない (ydkd は区画を持たず、
 * 渡したら閉じる。写したままでも POSIX の意味の削除と名前の変更はできる。小さく切り詰めるのは断られる)。
 * 使うのは ydkproc が LK_SHM_DIRECT を付けた読むだけのデータの写像で、MAP_SHARED なら fd が読むだけのもの (O_RDWR の
 * fd の MAP_SHARED は後から mprotect で書けるようにできるが、この区画には書けない)。同じファイルのコピーの区画が
 * あれば (書ける写像があるなど)、それと揃えるためにコピーにする
 */
#define HFILE_MIN (256ull << 10)

static u64 hfile_gid(const struct fkey *k)
{
	u64 hash = 1469598103934665603ull;
	const u8 *kp = (const u8 *)k;
	for (size_t i = 0; i < sizeof *k; i++)
		hash = (hash ^ kp[i]) * 1099511628211ull;
	return GID_HFILE | (hash & ((1ull << 60) - 1));
}

static long long hfile_section(long long fd, const struct fkey *k, u64 fsize, HANDLE *out, u64 *gid, u64 *size,
			       u64 *fsz)
{
	int copied = 0;
	AcquireSRWLockShared(&fsec_lock);
	for (struct fsec *f = fsecs; f && !copied; f = f->next)
		copied = same_key(&f->k, k);
	ReleaseSRWLockShared(&fsec_lock);
	if (copied) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 5)
			lkr_log("hostfs のファイル (%llu バイト) は同じファイルのコピーの区画があるので、全体を読み込んで写します",
				(unsigned long long)fsize);
		return -LX_EBUSY;
	}
	u64 sec = 0;
	long long r = host_file(HOST_FILE_MAP, fd, &sec, 0, 0);
	if (r < 0 || !sec) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 5)
			lkr_log("hostfs のファイル (%llu バイト) を Windows のファイルのまま写せません (%lld)。全体を読み込みます",
				(unsigned long long)fsize, r);
		return r < 0 ? r : -LX_ENOMEM;
	}
	HANDLE hs = (HANDLE)(uintptr_t)sec, cur = GetCurrentProcess();
	/* 書ける権限は渡さない (この区画の書ける写像は、ファイルに直に書いてしまう) */
	BOOL ok = DuplicateHandle(cur, hs, cur, out, SECTION_RO, FALSE, 0);
	CloseHandle(hs);
	if (!ok)
		return -LX_ENOMEM;
	static volatile LONG told;
	if (!InterlockedExchange(&told, 1))
		lkr_log("hostfs の大きなファイルの読むだけの写像は、Windows のファイルのまま写します (全体を読み込みません)");
	if (lkr_verbose)
		lkr_log("hostfs のファイルをそのまま写します (%llu バイト)", (unsigned long long)fsize);
	*gid = hfile_gid(k);
	*size = fsize;
	*fsz = fsize;
	return 0;
}

/* ro: fd が O_RDWR でも読むだけのハンドルを渡す (LK_SHM_FILE_RO。MAP_PRIVATE の写像を共有の区画で写すので、
 * プロセスの書き込みが区画やファイルに届いてはいけない)。direct: LK_SHM_DIRECT (hfile_section) */
static long long file_section(long long fd, u64 need, int w, int ro, int direct, HANDLE *out, u64 *gid, u64 *size,
			      u64 *fsz)
{
	/* fd の開き方で、渡す区画の権限を決める (Linux の mmap と同じく、O_PATH と書くだけの fd は写せず、MAP_SHARED で
	 * 書くには O_RDWR が要る)。読むだけの fd には読むだけのハンドルを渡す。前は誰にでも書ける区画を渡していて、
	 * 読むだけで開いたファイル (/etc/passwd など) の区画を書き換えると、ほかのタスク (root) が読むときにその
	 * タスクの権限でファイルに書き戻された */
	long long fl = S6(__lkl__NR_fcntl, fd, 3 /* F_GETFL */, 0, 0, 0, 0);
	if (fl < 0)
		return fl;
	if (fl & 010000000 /* O_PATH */)
		return -LX_EBADF;
	int acc = (int)(fl & 3), rw = acc == 2 /* O_RDWR */;
	if (acc == 1 /* O_WRONLY */ || (w && !rw))
		return -LX_EACCES;
	if (ro)
		rw = 0;
	struct fkey k;
	u64 fsize;
	long long r = file_key(fd, NULL, &k, &fsize);
	if (r < 0)
		return r;
	long long mt_s = last_mt_s;
	u32 mt_ns = last_mt_ns;
	/* ファイルシステムの種類 (hostfs、file-cache に置けるか、参照を持つか)。FUSE なら STATFS を頼むので、ロックの前に
	 * 1 度だけ聞く */
	u32 fstype = 0;
	{
		u64 st[16]; /* struct statfs。f_type が先頭 */
		if (S6(__lkl__NR_fstatfs, fd, (long long)st, 0, 0, 0, 0) == 0)
			fstype = (u32)st[0];
	}
	int hostfs = fstype == HOSTFS_MAGIC;
	if (hostfs && fsize >= HFILE_MIN) {
		int fit = need <= ((fsize + 4095) & ~4095ull);
		int can = direct && !w && (ro || acc == 0 /* O_RDONLY */) && fit;
		if (can && hfile_section(fd, &k, fsize, out, gid, size, fsz) == 0)
			return 0;
		/* 使う側の PC で、大きなファイルが全体を読み込む道に回ったことを後から見分けられるように (理由も。
		 * hfile_section で断られたときは、そちらが出す) */
		static volatile LONG logged;
		if (!can && InterlockedIncrement(&logged) <= 5)
			lkr_log("hostfs のファイル (%llu バイト) を Windows のファイルのまま写しません (%s%s%s%s)。%s",
				(unsigned long long)fsize, w ? "書く写像 " : "", !direct ? "書くか実行するか MAP_FIXED の写像 " : "",
				!ro && acc != 0 ? "書ける fd の MAP_SHARED " : "", !fit ? "ファイルより大きい " : "",
				ro ? "私有のコピーにします" : "全体を読み込みます");
	}
	if (ro && hostfs) {
		/* hostfs の MAP_PRIVATE はコピーの区画にしない (Windows の側で書き換えても見えず、区画が残っている間に写すと
		 * 古い中身になる。ydkproc は私有のコピーにする)。全体を読む前に断る */
		return -LX_ENOSYS;
	}
	AcquireSRWLockExclusive(&fsec_lock);
	struct fsec *last;
	for (;;) {
		fsec_gc();
		last = NULL;
		for (struct fsec *f = fsecs; f; f = f->next)
			if (same_key(&f->k, &k) && (!last || f->gen > last->gen))
				last = f;
		/* 読んでいる途中の世代 (いつも一番新しい) があれば、読み終わるのを待って探し直す */
		if (!last || !last->loading)
			break;
		SleepConditionVariableSRW(&fsec_cv, &fsec_lock, INFINITE, 0);
	}
	/* MAP_SHARED に使われていない区画は write をコピーしていないので、ファイルが変わっていたら使わない (作り直す。
	 * 前の世代の中身は引き継がない)。file-cache に置いた写しも、書き換えを知ったら (dstale) 使わない */
	int stale = last && !last->shared &&
		    (last->racy || last->mt_s != mt_s || last->mt_ns != mt_ns || last->fsz != fsize ||
		     __atomic_load_n(&last->dstale, __ATOMIC_RELAXED));
	/* file-cache に置いた写しは読むだけの MAP_PRIVATE にだけ使う (MAP_SHARED には次の世代をページファイルに作る) */
	if (!last || last->size < need || stale || (!ro && last->disk)) {
		u64 want = round_gran(fsize > need ? fsize : need);
		/* 中身: 前の世代 (写像への書き込みを含む) を引き継ぎ、その先をファイルから読む (古くなった読むだけの区画と、
		 * 書き込みを受けない file-cache の写しは引き継がない) */
		int inherit = last && !stale && !last->disk;
		/* 少しずつ大きくなるもの (bbolt) のために倍にする。古くなった区画の作り直しは倍にしない: 書き換えたばかり
		 * (racy) のファイルは写すたびに作り直すので、倍にすると写すたびに大きさが倍になり、写している間は前の世代も
		 * 残る (Android の linker のようにセグメントを 1 つずつ写すと 2MB のファイルの 12 回目で 8GB になり、システムの
		 * コミットを使い切りかけた) */
		if (inherit && want < last->size * 2)
			want = round_gran(last->size * 2);
		if (!want)
			want = GRAN;
		struct fsec *f = calloc(1, sizeof *f);
		if (!f) {
			ReleaseSRWLockExclusive(&fsec_lock);
			return -LX_ENOMEM;
		}
		char name[160];
		f->k = k;
		f->gen = last ? last->gen + 1 : 0;
		snprintf(name, sizeof name, "Local\\ydkd-%lu-f-%llx-%llx-%llx-%x-%d", GetCurrentProcessId(),
			 (unsigned long long)k.dev, (unsigned long long)k.ino, (unsigned long long)k.bt, k.btn, f->gen);
		f->mt_s = mt_s;
		f->mt_ns = mt_ns;
		f->fsz = fsize;
		{
			FILETIME ft;
			GetSystemTimeAsFileTime(&ft);
			long long now = (long long)(((unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000000ull) -
					11644473600ll;
			f->racy = mt_s + 2 > now;
		}
		/* ファイル全体を初めから読むときだけ、中身のハッシュを取る (時刻の新しすぎるものは使い回さないので取らない)。
		 * 使うのは走査の結果をディスクに残すときだけなので、それが開いていて ELF のときだけ (ELF かはロックの外で見る) */
		struct chash ch;
		int hash = ro && !inherit && !f->racy && fsize && fsize <= want && scan_disk_on();
		int usefc = ro && !inherit && fc_usable(f, fstype, fsize);
		u64 from = 0;
		if (!usefc) {
			/* 名前は調べるとき用 (名前で開くところは無い)。分けたときのカーネル側は閉じ込められていて名前付きのものを
			 * 作れないので付けない (docs/ydkd-split.md の「確かめが要ること」の 2) */
			f->h = new_section(want, split_is_kernel() ? NULL : name);
			f->view = f->h ? MapViewOfFile(f->h, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
			if (!f->view) {
				if (f->h)
					CloseHandle(f->h);
				free(f);
				ReleaseSRWLockExclusive(&fsec_lock);
				return -LX_ENOMEM;
			}
			if (inherit) {
				from = last->size < want ? last->size : want;
				memcpy(f->view, last->view, from);
			}
		} else {
			f->disk = 1; /* 読む間に write が来たら dstale にする (shm_file_written) */
		}
		f->size = want;
		/*
		 * 先にリストに入れてからロックの外で読む (上の fsec_lock の注釈)。読む間のファイルへの write は、shm_file_written が
		 * このビューにもコピーする (ページキャッシュからのコピーは LKL の中で 1 ページずつ書き込みと前後するので、
		 * 古い中身が後から上書きすることはない)。MAP_SHARED に使うものは今から shared にして、write をコピーさせる
		 */
		f->loading = 1;
		if (!ro) {
			f->shared = 1;
			InterlockedIncrement(&nsfsec);
		}
		f->next = fsecs;
		fsecs = f;
		InterlockedIncrement(&nfsec);
		ReleaseSRWLockExclusive(&fsec_lock);

		if (hash) {
			u8 magic[4] = {0};
			hash = S6(__lkl__NR_pread64, fd, (long long)magic, 4, 0, 0, 0) == 4 && !memcmp(magic, "\177ELF", 4);
		}
		if (hash)
			ch_init(&ch);
		int got = -1;
		HANDLE fch = NULL, fcfile = NULL;
		if (usefc) {
			int full = 0;
			fch = fc_create(f, fd, want, fsize, hash ? &ch : NULL, &fcfile, &full);
			if (fch)
				got = full;
		}
		if (got < 0 && usefc) {
			/* file-cache に置けない: ページファイルの区画にする。ビューを付けて disk を外すのはロックの下で (その後の
			 * write は shm_file_written がビューにコピーし、その前の write は下で読む中身に入っている) */
			if (hash)
				ch_init(&ch); /* fc_create が途中まで足したかもしれない */
			HANDLE h = new_section(want, split_is_kernel() ? NULL : name);
			u8 *view = h ? MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
			AcquireSRWLockExclusive(&fsec_lock);
			if (!view) {
				if (h)
					CloseHandle(h);
				for (struct fsec **p = &fsecs; *p; p = &(*p)->next)
					if (*p == f) {
						f->loading = 0;
						fsec_free(p);
						break;
					}
				WakeAllConditionVariable(&fsec_cv);
				ReleaseSRWLockExclusive(&fsec_lock);
				return -LX_ENOMEM;
			}
			f->h = h;
			f->view = view;
			f->disk = 0;
			ReleaseSRWLockExclusive(&fsec_lock);
		}
		/* 読む間に同じ組の write が走ったら読み直す (wseq_of の注釈。2 度まで) */
		if (got < 0)
			for (int t = 0; t < 3; t++) {
				LONG64 seq = __atomic_load_n(wseq_of(&k), __ATOMIC_SEQ_CST);
				if (t && hash)
					ch_init(&ch);
				got = fsize > from ? read_file(fd, f->view + from, from, fsize - from, hash ? &ch : NULL) : 1;
				if (__atomic_load_n(wseq_of(&k), __ATOMIC_SEQ_CST) == seq)
					break;
			}
		/* 書き戻すときに開き直すパス (呼んだタスクから見たもの) */
		char *fpath = NULL;
		{
			char lpath[FD_PATH_LEN], target[LKP_PATH_MAX];
			snprintf(lpath, sizeof lpath, "/proc/self/fd/%lld", fd);
			long long tl = S6(__lkl__NR_readlinkat, LKL_AT_FDCWD, (long long)lpath, (long long)target,
					  sizeof target - 1, 0, 0);
			if (tl > 0 && target[0] == '/') {
				target[tl] = 0;
				if (!strstr(target, " (deleted)"))
					fpath = _strdup(target);
			}
		}
		/* memory-return: 読んだ分は区画にあるので、LKL のページキャッシュから落とす (二重に持たない。空いたページは
		 * Windows に返る。boot.c の mem_discard)。汚れたページと ramfs (memfd) のページは落ちない */
		if (boot_memory_return() && fsize > from)
			S6(__lkl__NR_fadvise64, fd, (long long)from, (long long)(fsize - from), 4 /* POSIX_FADV_DONTNEED */, 0, 0);
		/* 区画の参照 (下の注釈)。新しい区画はまだ持っていない */
		long long nref = fsec_take_ref(fd, hostfs);

		AcquireSRWLockExclusive(&fsec_lock);
		if (fch) {
			f->h = fch;
			f->file = fcfile;
		}
		f->path = fpath;
		if (!got) {
			/* 途中までしか読めなかった (縮んだ、SIGKILL で止められた): 残りは 0 なので、この写像の後は使い回さない */
			hash = 0;
			f->racy = 1;
		}
		if (hash) {
			ch_final(&ch, f->ch);
			f->ch_ok = 1;
		}
		if (lkr_verbose)
			lkr_log("ファイルの共有の区画 %s (%llu バイト、ファイル %llu バイト%s)", name, (unsigned long long)want,
				(unsigned long long)fsize, f->disk ? "、file-cache" : "");
		f->loading = 0;
		WakeAllConditionVariable(&fsec_cv);
		fsec_set_ref(f, nref, rw);
		last = f;
	}
	fsec_unkeep(last);
	fsec_uncache(last);
	/*
	 * 区画がある間は、ファイルを LKL に開いたまま持たせる (書けない写像の区画も)。持たないと、写したまま消したファイルの
	 * i ノードが使い回され、同じ時刻の刻みに作られた同じ大きさと更新時刻のファイルが、鍵の同じ古い区画 (消したファイルの
	 * 中身) を受け取った (ext4 の / で 50 回中 43 回。build\ffbench\sec-ino.c)。ほかのユーザーや root のプロセスに偽の中身を
	 * 読ませられる。Linux の写像もファイルを開いたまま持つ。読むだけの区画で持てなければ (hostfs は ydkproc が頼まない)
	 * 渡さず、ydkproc は私有のコピーにする。参照を取るのはロックの外で (fsec_need_ref の注釈)、その間は pin を付けておく
	 */
	if (!hostfs && fsec_need_ref(last, rw)) {
		last->pin++;
		ReleaseSRWLockExclusive(&fsec_lock);
		long long nref = fsec_take_ref(fd, hostfs);
		AcquireSRWLockExclusive(&fsec_lock);
		fsec_unpin(last);
		fsec_set_ref(last, nref, rw);
	}
	if (ro && !last->ref) {
		ReleaseSRWLockExclusive(&fsec_lock);
		return -LX_ENOSYS;
	}
	if (!ro && !last->shared) {
		/* MAP_SHARED に使う: これからはファイルへの write などをコピーする (shm_file_written) */
		last->shared = 1;
		last->ch_ok = 0;
		InterlockedIncrement(&nsfsec);
	}
	if (w)
		fsec_set_writable(last);
	if (rw)
		last->maywrite = 1; /* MAP_SHARED (ro なら rw は 0) に書けるハンドルを渡す */
	HANDLE cur = GetCurrentProcess();
	BOOL ok = DuplicateHandle(cur, last->h, cur, out, rw ? 0 : SECTION_RO, FALSE, rw ? DUPLICATE_SAME_ACCESS : 0);
	last->wbdone = 0;
	*gid = fsec_gid(last);
	*size = last->size;
	*fsz = last->fsz;
	ReleaseSRWLockExclusive(&fsec_lock);
	return ok ? 0 : -LX_ENOMEM;
}

/*
 * 走査の結果をディスクに残すときの鍵 (scancache.c): fd (id が NULL のとき) か、同一性 id (newfstatat の st_dev、st_ino、
 * 大きさ、更新時刻の秒とナノ秒) のファイルの、読むだけの区画の中身のハッシュ。区画を作ったときにファイル全体を読んで
 * 取ったもの (file_section)。区画が無い、書き込める写像か MAP_SHARED に使われた、作ったときの時刻が新しすぎた (racy)、
 * 区画を作った後にファイルの大きさか更新時刻が変わった、同じファイルに中身の違う区画がある、のどれかなら 0 (使わない)
 */
int shm_file_hash(long long fd, const u64 *id, u64 out[2])
{
	struct fkey k = {0};
	u64 fsize;
	long long mt_s;
	u32 mt_ns;
	if (!id) {
		if (file_key(fd, NULL, &k, &fsize) < 0)
			return 0;
		mt_s = last_mt_s;
		mt_ns = last_mt_ns;
	} else {
		/* new_encode_dev の形を、statx の major と minor から作る区画の鍵の形 (major << 20 | minor) に直す */
		u64 d = id[0];
		k.dev = (((d >> 8) & 0xfff) << 20) | (d & 0xff) | ((d >> 12) & 0xfff00);
		k.ino = id[1];
		fsize = id[2];
		mt_s = (long long)id[3];
		mt_ns = (u32)id[4];
	}
	int n = 0;
	AcquireSRWLockShared(&fsec_lock);
	for (struct fsec *f = fsecs; f && n >= 0; f = f->next) {
		if (f->k.dev != k.dev || f->k.ino != k.ino || (!id && (f->k.bt != k.bt || f->k.btn != k.btn)))
			continue;
		if (!__atomic_load_n(&f->ch_ok, __ATOMIC_RELAXED) || f->shared || f->writable || f->racy ||
		    __atomic_load_n(&f->dstale, __ATOMIC_RELAXED) || f->mt_s != mt_s || f->mt_ns != mt_ns || f->fsz != fsize)
			continue;
		if (n && (out[0] != f->ch[0] || out[1] != f->ch[1])) {
			n = -1; /* 見分けられない */
			break;
		}
		out[0] = f->ch[0];
		out[1] = f->ch[1];
		n = 1;
	}
	ReleaseSRWLockShared(&fsec_lock);
	return n > 0;
}

/* MAP_SHARED に使われた区画があるか (ファイルへの write などを区画にコピーする)。読むだけの MAP_PRIVATE にしか使われて
 * いない区画にはコピーしない (fsec の shared の注釈) */
int shm_file_active(void)
{
	return nsfsec != 0;
}

/*
 * 書き込める写像があるファイルに F_SEAL_WRITE を足すのを EBUSY にするか (Linux の memfd_add_seals の
 * mapping_deny_writable)。Linux は書ける fd (O_RDWR) の MAP_SHARED の写像 (VM_MAYWRITE。PROT_READ でも) を数える。
 * 写像は ydkproc にあり LKL は知らないので、ydkd が区画のハンドルで見る: 書けるハンドルを MAP_SHARED に渡した
 * (maywrite) 同じファイルの区画を、まだ ydkproc が持っている (munmap と終わる前の shm_exit で閉じる)。
 * Linux が先に返す誤りはそのまま LKL に返させる: 知らない封印 (EINVAL)、書けない fd (EPERM)、封印できないファイル
 * (EINVAL)、F_SEAL_SEAL の後 (EPERM)。F_SEAL_WRITE がもうあれば何もしない。
 * 違い: ハンドルの持ち主は分からないので、書けるハンドルの写像を外した後に、同じ区画の読むだけの写像 (読むだけの fd の
 * MAP_SHARED や MAP_PRIVATE) が残っていても EBUSY にする
 */
static int seal_write_busy(long long fd, long long seals)
{
	if (seals & ~0x1fll /* F_ALL_SEALS */)
		return 0;
	struct fkey k;
	u64 fsize;
	if (file_key(fd, NULL, &k, &fsize) < 0)
		return 0;
	int mapped = 0;
	AcquireSRWLockShared(&fsec_lock);
	for (struct fsec *f = fsecs; f && !mapped; f = f->next)
		mapped = (f->maywrite || f->writable) && same_key(&f->k, &k) && handle_count(f->h) > 1;
	ReleaseSRWLockShared(&fsec_lock);
	if (!mapped)
		return 0;
	long long fl = S6(__lkl__NR_fcntl, fd, 3 /* F_GETFL */, 0, 0, 0, 0);
	if (fl < 0 || (fl & 3) == 0 /* O_RDONLY */)
		return 0;
	long long cur = S6(__lkl__NR_fcntl, fd, 1034 /* F_GET_SEALS */, 0, 0, 0, 0);
	if (cur < 0 || (cur & (0x1 /* F_SEAL_SEAL */ | 0x8 /* F_SEAL_WRITE */)))
		return 0;
	return 1;
}

/*
 * syscall nr (引数 a) がファイルを読むなら、その前に、そのファイルの書き込める区画 (写像に書いた内容) の読む範囲を
 * ファイルに書き戻す。Linux では MAP_SHARED の写像に書いた内容はすぐ read から見える (memfd に写像で書いて read で
 * 読むもの。gVisor の memfd_test の Mmap)。書き戻すのは違うページだけ。
 * 負の値を返したら、syscall を LKL に渡さずにその値を返す (F_SEAL_WRITE の EBUSY)
 */
long long shm_file_reading(long long nr, const long long *a)
{
	if (nr == __lkl__NR_fcntl && a[1] == 1033 /* F_ADD_SEALS */ && (a[2] & 0x8 /* F_SEAL_WRITE */) &&
	    seal_write_busy(a[0], a[2]))
		return -LX_EBUSY;
	if (!nwfsec)
		return 0;
	long long fd;
	u64 off = 0, len = ~0ull;
	int cur = 0; /* 位置はファイルの今の位置 (区画に当たったときだけ lseek で聞く) */
	switch (nr) {
	case __lkl__NR_read:
	case __lkl__NR_readv:
		fd = a[0], cur = 1;
		if (nr == __lkl__NR_read)
			len = (u64)a[2];
		break;
	case __lkl__NR_pread64:
		fd = a[0], off = (u64)a[3], len = (u64)a[2];
		break;
	case __lkl__NR_preadv:
	case __lkl__NR_preadv2:
		fd = a[0], cur = a[3] == -1, off = (u64)a[3];
		break;
	case __lkl__NR_sendfile: /* (out_fd, in_fd, offset, count) */
		fd = a[1];
		break;
	case __lkl__NR_splice: /* (fd_in, off_in, fd_out, off_out, len, flags) */
	case __lkl__NR_copy_file_range:
		fd = a[0];
		break;
	case __lkl__NR_fcntl:
		/* memfd の書き込みを封印する前に、写像に書いた内容をファイルへ書き戻す (Firefox は書ける写像に書いてから
		 * 封印して渡す)。F_SEAL_WRITE の後は書き戻せない。F_SEAL_FUTURE_WRITE の後に前からある書ける写像に
		 * 書いた分は、ファイルの参照を通して書き戻す (host_file は F_SEAL_FUTURE_WRITE を通す) */
		if (a[1] != 1033 /* F_ADD_SEALS */ || !(a[2] & (0x8 /* F_SEAL_WRITE */ | 0x10 /* F_SEAL_FUTURE_WRITE */)))
			return 0;
		fd = a[0];
		break;
	default:
		return 0;
	}
	struct fkey k;
	u64 fsize;
	if (file_key(fd, NULL, &k, &fsize) < 0)
		return 0; /* 通常のファイルでない (パイプ、ソケットなど) */
	int hit = 0;
	AcquireSRWLockShared(&fsec_lock);
	for (struct fsec *f = fsecs; f && !hit; f = f->next)
		hit = f->writable && same_key(&f->k, &k);
	ReleaseSRWLockShared(&fsec_lock);
	if (!hit)
		return 0;
	if (cur)
		off = (u64)S6(__lkl__NR_lseek, fd, 0, 1 /* SEEK_CUR */, 0, 0, 0);
	if ((long long)off < 0)
		return 0;
	AcquireSRWLockExclusive(&fsec_lock);
	for (struct fsec *f = fsecs; f; f = f->next)
		/* どの ydkproc も写していない区画は除く (munmap で書き戻し済み。消したファイルの i ノード番号と作成時刻を
		 * 新しいファイルが引き継ぐと、鍵が同じになる) */
		if (f->writable && same_key(&f->k, &k) && !fsec_newer(f) && handle_count(f->h) > 1) {
			if (off < f->size)
				fsec_writeback(f, off, len < f->size - off ? len : f->size - off);
			break;
		}
	ReleaseSRWLockExclusive(&fsec_lock);
	return 0;
}

/*
 * syscall nr (引数 a、結果 r) がファイルの中身を変えたなら、そのファイルの区画にもコピーする。a の中のポインタは
 * スロットの受け渡し領域を指したまま (書いたデータが残っている)。ydkproc はその中身をいつでも書き換えられるので、
 * ポインタ (iovec の base も) は読む前にスロットの中かを確かめる
 */
void shm_file_written(struct server *s, long long nr, const long long *a, long long r)
{
	long long fd = -1;
	u64 off = 0, len = 0, cut = ~0ull;
	const char *path = NULL;
	enum { NONE, DATA, IOV, REREAD, ZERO } how = NONE;
	switch (nr) {
	case __lkl__NR_pwrite64:
		fd = a[0], off = (u64)a[3], len = (u64)r, how = DATA;
		break;
	case __lkl__NR_write:
	case __lkl__NR_writev:
	case __lkl__NR_pwritev:
	case __lkl__NR_pwritev2: {
		fd = a[0];
		how = nr == __lkl__NR_write ? DATA : IOV;
		len = (u64)r;
		if ((nr == __lkl__NR_pwritev || nr == __lkl__NR_pwritev2) && a[3] != -1) {
			off = (u64)a[3];
		} else {
			long long pos = S6(__lkl__NR_lseek, fd, 0, 1 /* SEEK_CUR */, 0, 0, 0);
			if (pos < r)
				return;
			off = (u64)(pos - r);
		}
		break;
	}
	case __lkl__NR_copy_file_range: /* (fd_in, off_in, fd_out, off_out, len, flags) */
	case __lkl__NR_splice:          /* (fd_in, off_in, fd_out, off_out, len, flags) */
	case __lkl__NR_sendfile: {    /* (out_fd, in_fd, offset, count) */
		fd = nr == __lkl__NR_sendfile ? a[0] : a[2];
		long long *po = nr == __lkl__NR_sendfile ? NULL : (long long *)a[3];
		if (po && !slot_has(s, (u64)a[3], sizeof *po))
			return;
		long long pos = po ? *po : S6(__lkl__NR_lseek, fd, 0, 1, 0, 0, 0);
		if (pos < r)
			return;
		off = (u64)(pos - r), len = (u64)r, how = REREAD;
		break;
	}
	case __lkl__NR_ftruncate:
		fd = a[0], cut = (u64)a[1], how = ZERO;
		break;
	case __lkl__NR_truncate:
		path = (const char *)a[0], cut = (u64)a[1], how = ZERO;
		break;
	case __lkl__NR_fallocate: /* (fd, mode, off, len): 穴あけ (2) と 0 にする (0x10) だけ中身が変わる */
		if (!(a[1] & (2 | 0x10)))
			return;
		fd = a[0], off = (u64)a[2], len = (u64)a[3], how = REREAD;
		break;
	case __lkl__NR_openat: /* O_TRUNC で開いた */
		if (!(a[2] & 01000) || !(a[2] & 3))
			return;
		fd = r, cut = 0, how = ZERO;
		break;
	default:
		return;
	}
	if (r < 0 || (how != ZERO && len == 0))
		return;
	if ((how == DATA && !slot_has(s, (u64)a[1], len)) ||
	    (how == IOV && ((u64)a[2] > 1024 || !slot_has(s, (u64)a[1], (u64)a[2] * 16))))
		return;
	struct fkey k;
	u64 fsize;
	if (file_key(fd, path, &k, &fsize) < 0)
		return;
	volatile LONG64 *ws = wseq_of(&k);
	__atomic_add_fetch(ws, 1, __ATOMIC_SEQ_CST);
	u64 rend = 0; /* REREAD: 読み直す範囲の終わり (区画のどれかに入る所まで) */
	AcquireSRWLockShared(&fsec_lock);
	for (struct fsec *f = fsecs; f; f = f->next) {
		if (!same_key(&f->k, &k))
			continue;
		__atomic_store_n(&f->ch_ok, 0, __ATOMIC_RELAXED); /* 中身が変わる */
		if (f->disk) {
			/* file-cache の写しには書かない: これから写すものには使わない (fsec の disk の注釈) */
			__atomic_store_n(&f->dstale, 1, __ATOMIC_RELAXED);
			continue;
		}
		if (how == ZERO) {
			if (cut < f->size)
				memset(f->view + cut, 0, f->size - cut);
			continue;
		}
		if (off >= f->size)
			continue;
		u64 n = len < f->size - off ? len : f->size - off;
		if (how == REREAD) {
			/* ファイルを読むのはロックの外で (上の fsec_lock の注釈) */
			if (off + n > rend)
				rend = off + n;
			continue;
		}
		if (how == DATA) {
			memcpy(f->view + off, (const void *)a[1], n);
		} else if (how == IOV) {
			const struct { u64 base, len; } *iov = (const void *)a[1];
			u64 done = 0;
			for (long long i = 0; i < a[2] && done < n; i++) {
				/* 1 度だけ読む (確かめた後で読み直さない) */
				u64 base = __atomic_load_n(&iov[i].base, __ATOMIC_RELAXED);
				u64 l = __atomic_load_n(&iov[i].len, __ATOMIC_RELAXED);
				u64 c = l < n - done ? l : n - done;
				if (!slot_has(s, base, c))
					break;
				memcpy(f->view + off + done, (const void *)base, c);
				done += c;
			}
		}
	}
	ReleaseSRWLockShared(&fsec_lock);
	if (how != REREAD || rend <= off)
		return;
	/* 読み直す: 1MB ずつ読んで、その範囲を持つ区画にコピーする (読む間に区画が増えたり消えたりしてもよい。その間の
	 * write は、それぞれの shm_file_written が後でコピーする) */
	u8 *buf = malloc(1 << 20);
	if (!buf)
		return;
	for (u64 pos = off; pos < rend;) {
		u64 c = rend - pos < (1 << 20) ? rend - pos : (1 << 20);
		/* 読んだ後にほかの write のコピーが先に入ると、古い中身で上書きしてしまう。その間に shm_file_written が
		 * 走り始めていたら読み直す (何度も重なるなら、そのままコピーする)。コピーは排他で: 確かめた後に走り始めた
		 * shm_file_written は、ロックを待ってからコピーするので、新しい中身が後に入る */
		for (int t = 0;; t++) {
			LONG64 seq = __atomic_load_n(ws, __ATOMIC_SEQ_CST);
			read_file(fd, buf, pos, c, NULL);
			AcquireSRWLockExclusive(&fsec_lock);
			if (t >= 3 || __atomic_load_n(ws, __ATOMIC_SEQ_CST) == seq)
				break;
			ReleaseSRWLockExclusive(&fsec_lock);
		}
		for (struct fsec *f = fsecs; f; f = f->next)
			if (!f->disk && same_key(&f->k, &k) && pos < f->size)
				memcpy(f->view + pos, buf, c < f->size - pos ? c : f->size - pos);
		ReleaseSRWLockExclusive(&fsec_lock);
		pos += c;
	}
	free(buf);
}

/* --- SysV ------------------------------------------------------------------------
 * LKL は ydkproc の shmat を知らないので、区画を写している ydkproc がある間は、host_shm (patches/lkl/0016) で
 * attach を 1 つ数えさせる (ref)。IPC_RMID の後も最後の ydkproc が外すまで区画が残り、id で shmat できる
 * (Linux と同じ。GTK は MIT-SHM の区画を X のサーバーが shmat する前に IPC_RMID する)。写しているかどうかは
 * 区画のハンドルの数で見る (ydkproc は写している間ハンドルを持ち、fork した子も受け継ぎ、終われば Windows が
 * 閉じる)。数え直す (sysv_gc) のは、shmat、ydkproc の shmdt / munmap の知らせ (LK_SHM_DETACH)、それと
 * プロセスが終わった後に専用のスレッドで (終わったプロセスのハンドルが閉じるのを待つため、ref がある間は 1 秒ごとにも)
 */
#define HOST_SHM_NS 0
#define HOST_SHM_HOLD 1
#define HOST_SHM_RELEASE 2

struct sysv {
	struct sysv *next;
	u64 serial; /* LKL が区画に振る通し番号 (使い回されない)。区画を見分ける */
	u32 ns;     /* IPC の名前空間 (i ノード) と id。名前空間と一緒に区画が消えると、どちらも使い回される */
	long id;
	HANDLE h;
	u64 size;
	u32 ref; /* host_shm の参照。0 は数えさせていない */
};

static void sysv_free(struct sysv **p)
{
	struct sysv *v = *p;
	*p = v->next;
	CloseHandle(v->h);
	free(v);
}
static struct sysv *sysvs;
static SRWLOCK sysv_lock = SRWLOCK_INIT;
static HANDLE sysv_evt;      /* shm_gc_thread を起こす */
static volatile LONG sysv_held; /* ref のある区画の数 (sysv_lock の下で変える) */

/* 写している ydkproc が無くなった区画の ref を手放す。最後の attach で LKL が区画を消したら (IPC_RMID の後)、
 * 区画も捨てる。sysv_lock (排他) の下で */
static void sysv_gc(void)
{
	for (struct sysv **p = &sysvs; *p;) {
		struct sysv *v = *p;
		if (v->ref && handle_count(v->h) <= 1) {
			long long r = S6(__lkl__NR_host_shm, HOST_SHM_RELEASE, v->ref, 0, 0, 0, 0);
			if (r < 0)
				lkr_log("SysV の共有メモリ %ld の参照を手放せません (%lld)", v->id, r);
			v->ref = 0;
			InterlockedDecrement(&sysv_held);
			if (r == 1) {
				sysv_free(p);
				continue;
			}
		}
		p = &v->next;
	}
}

/*
 * 終わったプロセスの分を数え直す (SysV の区画の ref と、ファイルの区画の参照。終わったプロセスのハンドルは
 * Windows が少し後で閉じる。MAP_FIXED で上書きされた写像は munmap の知らせが無い)。LKL を呼ぶのは終わらない
 * スレッドだけ (kill_thread の説明)
 */
static DWORD WINAPI shm_gc_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(sysv_evt, sysv_held || nfref ? 1000 : INFINITE);
		AcquireSRWLockExclusive(&sysv_lock);
		sysv_gc();
		ReleaseSRWLockExclusive(&sysv_lock);
		if (nfref) {
			AcquireSRWLockExclusive(&fsec_lock);
			fsec_gc();
			ReleaseSRWLockExclusive(&fsec_lock);
		}
	}
	return 0;
}

static BOOL CALLBACK shm_gc_init(INIT_ONCE *once, void *param, void **ctx)
{
	(void)once, (void)param, (void)ctx;
	sysv_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
	HANDLE t = sysv_evt ? CreateThread(NULL, 0, shm_gc_thread, NULL, 0, NULL) : NULL;
	if (!t) {
		lkr_log("共有メモリを数え直すスレッドを作れません (err %lu)", GetLastError());
		return TRUE;
	}
	CloseHandle(t);
	return TRUE;
}

/* shm_gc_thread を作り (まだなら)、起こす (待ち方を変える) */
static void shm_gc_start(void)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	InitOnceExecuteOnce(&once, shm_gc_init, NULL, NULL);
	if (sysv_evt)
		SetEvent(sysv_evt);
}

void shm_proc_exited(void)
{
	if (sysv_evt && (sysv_held || nfref))
		SetEvent(sysv_evt);
}

/* 呼んだタスクが gid のグループにいるか (実効の gid か、補助のグループ) */
static int in_group(u32 gid)
{
	if ((u32)S6(__lkl__NR_getegid, 0, 0, 0, 0, 0, 0) == gid)
		return 1;
	static __thread u32 groups[256];
	long long n = S6(__lkl__NR_getgroups, 256, (long long)groups, 0, 0, 0, 0);
	for (long long i = 0; i < n; i++)
		if (groups[i] == gid)
			return 1;
	return 0;
}

/* 呼んだタスクが SysV の共有メモリ (ds は IPC_STAT の結果。asm-generic の ipc64_perm) に書けるか。Linux の ipcperms と
 * 同じ見方で、CAP_IPC_OWNER は実効の uid 0 で代える */
static int sysv_writable(const u8 *ds)
{
	u32 uid = *(const u32 *)(ds + 4), gid = *(const u32 *)(ds + 8), cuid = *(const u32 *)(ds + 12),
	    cgid = *(const u32 *)(ds + 16), mode = *(const u32 *)(ds + 20);
	u32 eu = (u32)S6(__lkl__NR_geteuid, 0, 0, 0, 0, 0, 0);
	if (eu == 0)
		return 1;
	u32 bits = eu == uid || eu == cuid ? mode >> 6 : in_group(gid) || in_group(cgid) ? mode >> 3 : mode;
	return (bits & 2) != 0;
}

static long long sysv_section(long id, HANDLE *out, u64 *gid, u64 *size)
{
	u8 ds[112];
	long long r = S6(__lkl__NR_shmctl, id, 2 /* IPC_STAT */, (long long)ds, 0, 0, 0);
	if (r < 0)
		return r;
	/* IPC_STAT は読む権限だけで通る。書けないタスクには読むだけのハンドルを渡す */
	int w = sysv_writable(ds);
	u64 segsz = *(u64 *)(ds + 48);
	shm_gc_start();
	/* 呼んだタスクの名前空間で区画を確かめて数えさせる (IPC_STAT の後に消されていれば、ここで失敗する)。
	 * hold[0] は参照、hold[1] は区画の通し番号 */
	u64 hold[2] = {0, 0};
	r = S6(__lkl__NR_host_shm, HOST_SHM_HOLD, id, (long long)hold, 0, 0, 0);
	if (r < 0)
		return r;
	u32 ns = (u32)r, ref = (u32)hold[0];
	AcquireSRWLockExclusive(&sysv_lock);
	sysv_gc();
	struct sysv *v = NULL;
	for (struct sysv **p = &sysvs; *p;) {
		if ((*p)->serial == hold[1]) {
			v = *p;
		} else if ((*p)->ns == ns && (*p)->id == id && !(*p)->ref) {
			/* 同じ名前空間と id で別の区画: 前の区画は名前空間と一緒に消えていた */
			sysv_free(p);
			continue;
		}
		p = &(*p)->next;
	}
	if (!v) {
		HANDLE h = new_section(round_gran(segsz ? segsz : 1), NULL);
		v = h ? calloc(1, sizeof *v) : NULL;
		if (!v) {
			if (h)
				CloseHandle(h);
			S6(__lkl__NR_host_shm, HOST_SHM_RELEASE, ref, 0, 0, 0, 0);
			ReleaseSRWLockExclusive(&sysv_lock);
			return -LX_ENOMEM;
		}
		v->serial = hold[1];
		v->ns = ns;
		v->id = id;
		v->h = h;
		v->size = segsz;
		v->next = sysvs;
		sysvs = v;
	}
	if (v->ref) {
		/* 数えさせているのは 1 つで足りる (v->ref があるので、これを手放しても区画は消えない) */
		S6(__lkl__NR_host_shm, HOST_SHM_RELEASE, ref, 0, 0, 0, 0);
	} else {
		v->ref = ref;
		InterlockedIncrement(&sysv_held);
	}
	HANDLE cur = GetCurrentProcess();
	DuplicateHandle(cur, v->h, cur, out, w ? 0 : SECTION_RO, FALSE, w ? DUPLICATE_SAME_ACCESS : 0);
	*size = round_gran(v->size ? v->size : 1);
	ReleaseSRWLockExclusive(&sysv_lock);
	*gid = GID_SYSV | (u64)(u32)id;
	return 0;
}

void shm_sysv_removed(long id)
{
	u32 ns = (u32)S6(__lkl__NR_host_shm, HOST_SHM_NS, 0, 0, 0, 0, 0);
	AcquireSRWLockExclusive(&sysv_lock);
	for (struct sysv **p = &sysvs; *p;) {
		/* 数えさせている間は LKL が残している (最後の ydkproc が外したら sysv_gc が捨てる)。数えさせて
		 * いなくても、ほかのスレッドが数えさせる直前かもしれないので、消えたことを確かめてから捨てる */
		if ((*p)->ns == ns && (*p)->id == id && !(*p)->ref) {
			u8 ds[112];
			long long r = S6(__lkl__NR_shmctl, id, 2 /* IPC_STAT */, (long long)ds, 0, 0, 0);
			if (r == -LX_EINVAL || r == -LX_EIDRM) {
				sysv_free(p);
				continue;
			}
		}
		p = &(*p)->next;
	}
	ReleaseSRWLockExclusive(&sysv_lock);
}

/* --- 要求 ------------------------------------------------------------------------ */
long long shm_request(struct server *s, const long long *a)
{
	static volatile LONG64 counter;
	HANDLE h = NULL;
	u64 gid = 0, size = 0, fsz = 0;
	long long r = 0;
	long long kind = a[0] & ~(long long)LK_SHM_DIRECT;
	int direct = (a[0] & LK_SHM_DIRECT) != 0;
	switch (kind) {
	case LK_SHM_ANON:
		size = round_gran((u64)a[1]);
		if (!size || !(h = new_section(size, NULL)))
			return -LX_ENOMEM;
		gid = GID_ANON | (u64)InterlockedIncrement64(&counter);
		break;
	case LK_SHM_FILE:
	case LK_SHM_FILE_W:
	case LK_SHM_FILE_RO:
		r = file_section(a[1], (u64)a[2], kind == LK_SHM_FILE_W, kind == LK_SHM_FILE_RO, direct, &h, &gid, &size,
				 &fsz);
		break;
	case LK_SHM_SYNC:
		return file_sync((u64)a[1], (u64)a[2], (u64)a[3]);
	case LK_SHM_REMAP:
		r = file_remap(s, (u64)a[1], (u64)a[2], (u64)a[3], &h, &gid, &size);
		break;
	case LK_SHM_SYSV:
		r = sysv_section((long)a[1], &h, &gid, &size);
		break;
	case LK_SHM_DETACH:
		AcquireSRWLockExclusive(&sysv_lock);
		sysv_gc();
		ReleaseSRWLockExclusive(&sysv_lock);
		return 0;
	default:
		return -LX_EINVAL;
	}
	if (r < 0)
		return r;
	HANDLE d = NULL;
	/* ファイルの区画は ydkproc が写している間ハンドルを持ち続ける。fork した子にも渡るように継承可能にする */
	BOOL ok = DuplicateHandle(GetCurrentProcess(), h, s->proc, &d, 0, kind != LK_SHM_ANON, DUPLICATE_SAME_ACCESS);
	CloseHandle(h);
	if (!ok) {
		lkr_log("区画のハンドルを ydkproc に渡せません (err %lu)", GetLastError());
		return -LX_ENOMEM;
	}
	struct lkp_shm *q = lkp_data(s->sh);
	q->section = (uint64_t)(uintptr_t)d;
	q->gid = gid;
	q->size = size;
	q->fsize = fsz;
	return 0;
}

/* --- futex ----------------------------------------------------------------------- */
struct fxw {
	struct fxw *next;
	u64 gid, off;
	u32 bitset;
	volatile LONG woken;
	struct server *s;
};

#define FX_BUCKETS 256
static struct fxw *fxb[FX_BUCKETS];
static SRWLOCK fx_lock = SRWLOCK_INIT;

static unsigned fx_hash(u64 gid, u64 off)
{
	u64 h = (gid ^ (off >> 2)) * 0x9e3779b97f4a7c15ull;
	return (unsigned)(h >> 56) % FX_BUCKETS;
}

/* 一覧から外す (起こされていなければ)。lock の下で */
static void fx_unlink(struct fxw *w)
{
	if (w->woken)
		return;
	for (struct fxw **p = &fxb[fx_hash(w->gid, w->off)]; *p; p = &(*p)->next)
		if (*p == w) {
			*p = w->next;
			return;
		}
}

void futex_cleanup(struct server *s)
{
	struct fxw *w = s->fxw;
	if (!w)
		return;
	AcquireSRWLockExclusive(&fx_lock);
	fx_unlink(w);
	ReleaseSRWLockExclusive(&fx_lock);
	free(w);
	s->fxw = NULL;
}

static u64 now_100ns(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER c;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (u64)(c.QuadPart / f.QuadPart) * 10000000ull + (u64)(c.QuadPart % f.QuadPart) * 10000000ull / f.QuadPart;
}

static long long fx_wait(struct server *s, long long timeout)
{
	struct fxw *w = s->fxw;
	if (!w)
		return -LX_EINVAL;
	u64 deadline = timeout >= 0 ? now_100ns() + (u64)timeout : ~0ull;
	long long r;
	for (;;) {
		if (w->woken) {
			r = 0;
			break;
		}
		/* シグナルは LKL が知らせ (patches/lkl/0018)、server.c の signal_wake_up が s->req を鳴らす。時間切れは漏れへの
		 * 備え (前は 10ms ごとに見に行っていた) */
		DWORD ms = 1000;
		if (deadline != ~0ull) {
			u64 t = now_100ns();
			if (t >= deadline) {
				r = -LX_ETIMEDOUT;
				break;
			}
			u64 rem = (deadline - t + 9999) / 10000;
			if (rem < ms)
				ms = (DWORD)rem;
		}
		HANDLE hs[3] = {s->fx_evt, s->req, s->proc};
		s->host_wait = 1;
		DWORD wr = WaitForMultipleObjects(3, hs, FALSE, ms);
		s->host_wait = 0;
		if (w->woken) {
			r = 0;
			break;
		}
		if (wr == WAIT_OBJECT_0 + 2) {
			r = -LX_EINTR; /* ydkproc が終わった (次の要求待ちで気づく) */
			break;
		}
		if (s->die) {
			r = -LX_ERESTARTSYS;
			break;
		}
		if (wr != WAIT_OBJECT_0) {
			/* ほかのタスクから知らされたか 1 秒経った: 保留中のシグナルを見る */
			s->sigcheck = 0;
			if (sig_pending_now()) {
				if (wr == WAIT_TIMEOUT) {
					/* LKL の知らせが漏れた (server.c の srv_wait と同じく、起きないはずなので出す) */
					static volatile LONG missed;
					if (InterlockedIncrement(&missed) <= 20 || lkr_verbose)
						lkr_log("tid %ld: futex の待ちで、知らせの無かったシグナルを時間切れで見つけました", s->tid);
				}
				r = -LX_ERESTARTSYS;
				break;
			}
		}
	}
	AcquireSRWLockExclusive(&fx_lock);
	if (w->woken)
		r = 0;
	else
		fx_unlink(w);
	ReleaseSRWLockExclusive(&fx_lock);
	free(w);
	s->fxw = NULL;
	return r;
}

long long futex_request(struct server *s, const long long *a)
{
	u64 gid = (u64)a[1], off = (u64)a[2];
	u32 bitset = (u32)a[3];
	switch (a[0]) {
	case LK_FX_QUEUE: {
		futex_cleanup(s);
		struct fxw *w = calloc(1, sizeof *w);
		w->gid = gid;
		w->off = off;
		w->bitset = bitset;
		w->s = s;
		WaitForSingleObject(s->fx_evt, 0); /* 前の分を捨てる */
		AcquireSRWLockExclusive(&fx_lock);
		unsigned b = fx_hash(gid, off);
		w->next = fxb[b];
		fxb[b] = w;
		ReleaseSRWLockExclusive(&fx_lock);
		s->fxw = w;
		return 0;
	}
	case LK_FX_UNQUEUE:
		futex_cleanup(s);
		return 0;
	case LK_FX_WAIT:
		return fx_wait(s, a[4]);
	case LK_FX_WAKE: {
		long long n = a[4], got = 0;
		AcquireSRWLockExclusive(&fx_lock);
		for (struct fxw **p = &fxb[fx_hash(gid, off)]; *p && got < n;) {
			struct fxw *w = *p;
			if (w->gid == gid && w->off == off && (w->bitset & bitset)) {
				*p = w->next;
				w->woken = 1;
				SetEvent(w->s->fx_evt);
				got++;
			} else {
				p = &w->next;
			}
		}
		ReleaseSRWLockExclusive(&fx_lock);
		return got;
	}
	}
	return -LX_EINVAL;
}
