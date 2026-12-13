/*
 * syscall 命令の走査の結果のキャッシュ (LKP_REQ_SCAN。ydkproc の elf.c と gs.c が使う)。
 *
 * ydkproc は実行ファイルと共有ライブラリを読み込むたびに、実行可能な部分を命令ごとにデコードして syscall 命令を
 * 探す (libc の 1.6MB で数 ms)。結果はファイルの中身だけで決まるので、ファイルの同一性 (デバイス、i ノード、
 * 大きさ、更新時刻) と走査した範囲の鍵ごとに覚えて、次からはデコードを省く。ydkproc は使う前に中身と
 * 突き合わせる (合わなければ走査し直す)。ydkd が動いている間だけ持つ (ディスクには書かない)
 *
 * 入れるのはどのプロセスでもできるので、入れたタスクの実効の uid とユーザー名前空間を覚え、同じものか、初めの
 * 名前空間の root が入れたものだけを使う。前は誰の項目でも使っていて、nobody が libc や sudo の項目を (位置を抜いて、
 * または命令の途中を足して) 入れると、後で読み込む root のプロセスの syscall の書き換えをずらせた。
 * 同じ uid と名前空間の同じファイル、同じ鍵には、最初に入れたものを使う (後から入れたものは捨てる)。正しい
 * 結果は中身だけで決まるので変わらない。同じ uid の乗っ取られたプロセス (Firefox のタブ) が、ほかのプロセスが
 * 入れた正しい項目を後から偽の位置で上書きすることはできない。ただし、まだ誰も入れていないファイル (後で読み込む
 * ライブラリ) の項目を先に入れることは防げない (3 と 4 は fd が要らない)。同じ uid のプロセスどうしは、もともと
 * ptrace などで互いに手を出せる範囲にある
 *
 * 1 (fd で取る) と 2 (fd で入れる) は、ydkd が fstat したファイルの同一性をデータ部の最後 (SCAN_ID_SLOT から
 * SCAN_ID_N 個) に書いて返す。%gs の命令の書き換えは、読み込んだ後 (最初の ARCH_SET_GS) で fd が無いので、
 * 3 (同一性で取る) と 4 (同一性で入れる) を使う (gs.c)
 *
 * ディスクに残す (serve のインスタンスだけ。%LOCALAPPDATA%\ydk\scan-<名前>.bin): ydkd を起動し直すと、大きな
 * ライブラリの最初の読み込みで走査をやり直していた (libLLVM で約 0.6 秒、Firefox の最初のプロセスで約 0.6 秒)。
 * 同一性はイメージを外で書き換えると同じまま中身が変わりうる (ydkproc の確かめは、書いてある場所が syscall 命令か
 * しか見ず、足りない場所には気づかない) ので、ディスクの鍵には ydkd が区画を作るときに取ったファイル全体の中身の
 * ハッシュを使う (shm_file_hash。区画で写すファイルだけ)。初めのユーザー名前空間のタスクが入れたものだけを残し
 * (ほかの名前空間の i ノード番号は起動ごとに変わる)、入れたタスクの uid も覚えて、メモリのものと同じ規則で使う。
 * ydkproc.exe の大きさと更新時刻が変われば (結果の形が変わりうる) 全部捨てる。置き場は hostfs から断っている
 * (boot.c)。YDK_NOSCANDISK=1 で使わない
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <lkl.h>
#include "ydkd.h"
#include "../split.h"
#include "../runtime/runtime.h"

#define LX_ENOENT 2
#define LX_EAGAIN 11
#define LX_ENOMEM 12
#define LX_EINVAL 22
#define MAX_TOTAL (8u << 20) /* 要素の合計 (64MB) を超えたら覚えない */

struct entry {
	struct entry *next;
	u64 dev, ino, size, mtime_s, mtime_ns, key;
	u64 uid, userns; /* 入れたタスク */
	u64 n;
	u64 ents[];
};

#define USERNS_INIT 0xeffffffdull /* 初めのユーザー名前空間の i ノード番号 (PROC_USER_INIT_INO) */

#define NBUCKET 1024
static struct entry *table[NBUCKET];
static u64 total;
static SRWLOCK lock = SRWLOCK_INIT;

static long long S(long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return lkl_syscall(nr, p);
}

/* 呼んだタスクの実効の uid とユーザー名前空間。/proc が無いなどで分からなければ負 (キャッシュを使わない) */
static int caller(u64 *uid, u64 *userns)
{
	struct lkl_stat st;
	if (S(__lkl__NR_newfstatat, LKL_AT_FDCWD, (long long)"/proc/self/ns/user", (long long)&st, 0) < 0)
		return -1;
	*userns = st.st_ino;
	*uid = (u64)S(__lkl__NR_geteuid, 0, 0, 0, 0);
	return 0;
}

static unsigned bucket(const u64 *id, u64 key)
{
	return (unsigned)((id[1] ^ key ^ (id[1] >> 32)) % NBUCKET);
}

/* 使える項目 (lock を持って)。own なら入れたタスクが同じものだけ */
static struct entry *find(const u64 *id, u64 key, u64 uid, u64 userns, int own)
{
	for (struct entry *e = table[bucket(id, key)]; e; e = e->next)
		if (e->dev == id[0] && e->ino == id[1] && e->size == id[2] && e->mtime_s == id[3] && e->mtime_ns == id[4] &&
		    e->key == key &&
		    ((e->uid == uid && e->userns == userns) || (!own && e->uid == 0 && e->userns == USERNS_INIT)))
			return e;
	return NULL;
}

static long long get(struct lkp_slot *sh, const u64 *id, u64 key, u64 uid, u64 userns)
{
	long long r = -LX_ENOENT;
	AcquireSRWLockShared(&lock);
	/* 自分の (同じ uid と名前空間の) 最初の項目を先に、無ければ初めの名前空間の root のもの */
	struct entry *e = find(id, key, uid, userns, 1);
	if (!e)
		e = find(id, key, uid, userns, 0);
	if (e) {
		memcpy(lkp_data(sh), e->ents, e->n * sizeof(u64));
		r = (long long)e->n;
	}
	ReleaseSRWLockShared(&lock);
	return r;
}

static long long put(const u64 *id, u64 key, u64 uid, u64 userns, const u64 *ents, u64 n)
{
	if (n > SCAN_MAX_ENTS)
		return -LX_EINVAL;
	struct entry *e = malloc(sizeof *e + n * sizeof(u64));
	if (!e)
		return 0;
	e->dev = id[0];
	e->ino = id[1];
	e->size = id[2];
	e->mtime_s = id[3];
	e->mtime_ns = id[4];
	e->key = key;
	e->uid = uid;
	e->userns = userns;
	e->n = n;
	memcpy(e->ents, ents, n * sizeof(u64));
	AcquireSRWLockExclusive(&lock);
	if (total + n > MAX_TOTAL || find(id, key, uid, userns, 1)) {
		/* いっぱいか、同じタスクの側がもう入れた (最初のものを使う) */
		ReleaseSRWLockExclusive(&lock);
		free(e);
		return 0;
	}
	/* 古い順に並べる (find は最初のものを返す)。同じファイルの古いもの (更新された) は残る。数は少ないので消さない */
	struct entry **pp = &table[bucket(id, key)];
	while (*pp)
		pp = &(*pp)->next;
	e->next = NULL;
	*pp = e;
	total += n;
	ReleaseSRWLockExclusive(&lock);
	return 0;
}

/* --- ディスクに残す ------------------------------------------------------------- */
struct dentry {
	struct dentry *next;
	u64 h[2], size, key, uid, n;
	u64 ents[];
};

#define DISK_MAGIC 0x31304e43534b4459ull /* "YDKSCN01" */
#define DISK_MAX_FILE (64ull << 20)
#define DISK_HDR 4 /* 魔法の数、ydkproc.exe の大きさと更新時刻、予備 (u64) */
#define DISK_REC 6 /* 記録の頭: ハッシュ 2 個、大きさ、鍵、uid、要素の数。続けて要素、最後に記録の FNV */

static struct dentry *dtable[NBUCKET];
static u64 dcount, dbytes;
static HANDLE dfile = INVALID_HANDLE_VALUE;
static SRWLOCK dlock = SRWLOCK_INIT;

static unsigned dbucket(const u64 *h, u64 key)
{
	return (unsigned)((h[0] ^ key) % NBUCKET);
}

static u64 rec_sum(const u64 *w, u64 n)
{
	u64 x = 1469598103934665603ull;
	for (u64 i = 0; i < n; i++)
		x = (x ^ w[i]) * 1099511628211ull;
	return x;
}

/* dlock を持って */
static struct dentry *dfind(const u64 *h, u64 size, u64 key, u64 uid)
{
	for (struct dentry *d = dtable[dbucket(h, key)]; d; d = d->next)
		if (d->h[0] == h[0] && d->h[1] == h[1] && d->size == size && d->key == key && d->uid == uid)
			return d;
	return NULL;
}

/* dlock (排他) を持って。同じものがあれば足さない (最初のものを使う) */
static struct dentry *dadd(const u64 *h, u64 size, u64 key, u64 uid, const u64 *ents, u64 n)
{
	if (dfind(h, size, key, uid))
		return NULL;
	struct dentry *d = malloc(sizeof *d + n * sizeof(u64));
	if (!d)
		return NULL;
	d->h[0] = h[0];
	d->h[1] = h[1];
	d->size = size;
	d->key = key;
	d->uid = uid;
	d->n = n;
	memcpy(d->ents, ents, n * sizeof(u64));
	unsigned b = dbucket(h, key);
	d->next = dtable[b];
	dtable[b] = d;
	dcount++;
	return d;
}

static void ydkproc_version(u64 v[2])
{
	wchar_t p[MAX_PATH + 16];
	DWORD n = GetModuleFileNameW(NULL, p, MAX_PATH);
	wchar_t *sl = n && n < MAX_PATH ? wcsrchr(p, L'\\') : NULL;
	WIN32_FILE_ATTRIBUTE_DATA fa;
	v[0] = v[1] = 0;
	if (!sl)
		return;
	wcscpy(sl + 1, L"ydkproc.exe");
	if (GetFileAttributesExW(p, GetFileExInfoStandard, &fa)) {
		v[0] = (u64)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
		v[1] = (u64)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime;
	}
}

static int write_all(HANDLE h, const void *p, DWORD n)
{
	DWORD k;
	return WriteFile(h, p, n, &k, NULL) && k == n;
}

static void disk_reset(HANDLE h, const u64 *ver)
{
	LARGE_INTEGER z = {0};
	u64 hdr[DISK_HDR] = {DISK_MAGIC, ver[0], ver[1], 0};
	SetFilePointerEx(h, z, NULL, FILE_BEGIN);
	SetEndOfFile(h);
	write_all(h, hdr, sizeof hdr);
}

int scan_disk_on(void)
{
	return dfile != INVALID_HANDLE_VALUE;
}

/* %LOCALAPPDATA%\ydk\scan-<名前>.bin を開く。開けなければ INVALID_HANDLE_VALUE */
static HANDLE open_disk_file(const char *name)
{
	wchar_t path[MAX_PATH + 64], wname[64];
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
	if (!n || n >= MAX_PATH || !MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 64))
		return INVALID_HANDLE_VALUE;
	wcscat(path, L"\\ydk");
	CreateDirectoryW(path, NULL);
	wcscat(path, L"\\scan-");
	wcscat(path, wname);
	wcscat(path, L".bin");
	HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL,
			       NULL);
	if (h == INVALID_HANDLE_VALUE)
		lkr_log("スキャンのキャッシュ: scan-%s.bin を開けません (%lu)。ディスクに残しません", name, GetLastError());
	return h;
}

/* 分けたとき (split.c) の broker: ディストリの名前 (カーネル側の言う名前は使わない) */
static char broker_name[64];

void scan_broker_name(const char *name)
{
	snprintf(broker_name, sizeof broker_name, "%s", name ? name : "");
}

/* broker: ファイルを開いて渡す。h[1]、h[2] は ydkproc.exe の版 (カーネル側は閉じ込められていて調べられない) */
void scan_on_broker(struct bk_slot *c)
{
	c->len = 0;
	c->r = -2;
	if (!broker_name[0])
		return;
	HANDLE h = open_disk_file(broker_name);
	if (h == INVALID_HANDLE_VALUE)
		return;
	u64 ver[2];
	ydkproc_version(ver);
	c->h[0] = bk_give(h, 0);
	c->h[1] = (long long)ver[0];
	c->h[2] = (long long)ver[1];
	c->r = c->h[0] ? 0 : -12;
}

void scan_disk_open(const char *name)
{
	const char *no = getenv("YDK_NOSCANDISK");
	if ((no && *no && strcmp(no, "0")) || !name || !*name)
		return;
	HANDLE h;
	u64 ver[2];
	if (split_is_kernel()) {
		long long r[4] = {0};
		if (bk_call(BK_SCANFILE, NULL, 0, NULL, 0, NULL, 0, NULL, r) < 0 || !r[0])
			return;
		h = (HANDLE)(uintptr_t)r[0];
		ver[0] = (u64)r[1], ver[1] = (u64)r[2];
	} else {
		if ((h = open_disk_file(name)) == INVALID_HANDLE_VALUE)
			return;
		ydkproc_version(ver);
	}
	LARGE_INTEGER sz;
	u64 *buf = NULL;
	if (!GetFileSizeEx(h, &sz) || (u64)sz.QuadPart > DISK_MAX_FILE || (u64)sz.QuadPart < DISK_HDR * 8 ||
	    !(buf = malloc((size_t)sz.QuadPart + 8))) {
		disk_reset(h, ver);
		dfile = h;
		return;
	}
	DWORD got = 0;
	u64 words = (u64)sz.QuadPart / 8;
	if (!ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart || buf[0] != DISK_MAGIC ||
	    buf[1] != ver[0] || buf[2] != ver[1]) {
		free(buf);
		disk_reset(h, ver);
		dfile = h;
		return;
	}
	/* 記録を読む。壊れた記録 (書く途中で止まった) からは捨てる */
	u64 pos = DISK_HDR;
	AcquireSRWLockExclusive(&dlock);
	while (pos + DISK_REC + 1 <= words) {
		const u64 *r = buf + pos;
		u64 cnt = r[5];
		if (cnt > SCAN_MAX_ENTS || pos + DISK_REC + cnt + 1 > words || rec_sum(r, DISK_REC + cnt) != r[DISK_REC + cnt])
			break;
		dadd(r, r[2], r[3], r[4], r + DISK_REC, cnt);
		pos += DISK_REC + cnt + 1;
	}
	ReleaseSRWLockExclusive(&dlock);
	free(buf);
	LARGE_INTEGER end;
	end.QuadPart = (long long)(pos * 8);
	SetFilePointerEx(h, end, NULL, FILE_BEGIN);
	SetEndOfFile(h);
	dbytes = pos * 8;
	dfile = h;
	lkr_log("スキャンのキャッシュ: scan-%s.bin から %llu 項目を読みました", name, (unsigned long long)dcount);
}

/* 入れた結果をディスクにも残す (初めの名前空間のタスクが入れたもので、区画の中身のハッシュが分かるものだけ) */
static void disk_put(long long fd, const u64 *id, u64 key, u64 uid, u64 userns, const u64 *ents, u64 n)
{
	u64 h[2];
	if (dfile == INVALID_HANDLE_VALUE || userns != USERNS_INIT || !shm_file_hash(fd, fd >= 0 ? NULL : id, h))
		return;
	u64 len = (DISK_REC + n + 1) * 8;
	AcquireSRWLockExclusive(&dlock);
	if (dbytes + len > DISK_MAX_FILE || dfind(h, id[2], key, uid)) {
		ReleaseSRWLockExclusive(&dlock);
		return;
	}
	u64 *rec = malloc(len);
	if (rec) {
		u64 head[DISK_REC] = {h[0], h[1], id[2], key, uid, n};
		memcpy(rec, head, sizeof head);
		memcpy(rec + DISK_REC, ents, n * 8);
		rec[DISK_REC + n] = rec_sum(rec, DISK_REC + n);
		if (write_all(dfile, rec, (DWORD)len)) {
			dbytes += len;
			dadd(h, id[2], key, uid, ents, n);
		}
		free(rec);
	}
	ReleaseSRWLockExclusive(&dlock);
}

/*
 * メモリに無いとき、ディスクに残したものをメモリに入れる。呼んだタスクが使える規則はメモリのものと同じ (同じ uid で
 * 初めの名前空間か、初めの名前空間の root が入れたもの)。入れたら 1
 */
static int disk_fill(long long fd, const u64 *id, u64 key, u64 uid, u64 userns)
{
	u64 h[2];
	if (!dcount || !shm_file_hash(fd, fd >= 0 ? NULL : id, h))
		return 0;
	AcquireSRWLockShared(&dlock);
	struct dentry *d = userns == USERNS_INIT ? dfind(h, id[2], key, uid) : NULL;
	if (!d)
		d = dfind(h, id[2], key, 0);
	ReleaseSRWLockShared(&dlock); /* 項目は消さないので、ロックを外しても読める */
	if (!d)
		return 0;
	put(id, key, d->uid, USERNS_INIT, d->ents, d->n);
	if (lkr_verbose)
		lkr_log("スキャンのキャッシュ: ディスクの項目を使います (i ノード %llu、鍵 %llx、%llu 個)", (unsigned long long)id[1],
			(unsigned long long)key, (unsigned long long)d->n);
	return 1;
}

/* 呼んだタスクが使えるメモリの項目があるか */
static int have(const u64 *id, u64 key, u64 uid, u64 userns)
{
	AcquireSRWLockShared(&lock);
	int r = find(id, key, uid, userns, 1) || find(id, key, uid, userns, 0);
	ReleaseSRWLockShared(&lock);
	return r;
}

/* 入れる: ydkproc はデータ部をいつでも書き換えられるので、コピーしてからメモリとディスクに入れる */
static long long put_both(struct lkp_slot *sh, long long fd, const u64 *id, u64 key, u64 uid, u64 userns, u64 n)
{
	if (n > SCAN_MAX_ENTS)
		return -LX_EINVAL;
	u64 *ents = malloc((n ? n : 1) * sizeof(u64));
	if (!ents)
		return 0;
	memcpy(ents, lkp_data(sh), n * sizeof(u64));
	long long r = put(id, key, uid, userns, ents, n);
	disk_put(fd, id, key, uid, userns, ents, n);
	free(ents);
	return r;
}

long long scan_request(struct server *s, const long long *a)
{
	struct lkp_slot *sh = s->sh;
	int op = (int)a[0];
	u64 uid, userns, id[SCAN_ID_N];
	u64 *tail = (u64 *)lkp_data(sh) + SCAN_ID_SLOT;
	if (caller(&uid, &userns) < 0)
		return -LX_EINVAL;
	if (op == 1 || op == 2) {
		struct lkl_stat st;
		if (S(__lkl__NR_newfstatat, a[1], (long long)"", (long long)&st, LKL_AT_EMPTY_PATH) < 0)
			return -LX_EINVAL;
		id[0] = st.st_dev;
		id[1] = st.st_ino;
		id[2] = st.st_size;
		id[3] = st.lkl_st_mtime;
		id[4] = st.st_mtime_nsec;
		long long r;
		if (op == 1) {
			r = get(sh, id, (u64)a[2], uid, userns);
			if (r == -LX_ENOENT && disk_fill(a[1], id, (u64)a[2], uid, userns))
				r = get(sh, id, (u64)a[2], uid, userns);
		} else {
			r = put_both(sh, a[1], id, (u64)a[2], uid, userns, (u64)a[3]);
		}
		memcpy(tail, id, sizeof id);
		return r;
	}
	if (op == 3 || op == 4) {
		/* データ部の最後に同一性、3 は取った要素を、4 は入れる要素をデータ部の先頭に */
		memcpy(id, tail, sizeof id);
		if (op == 3) {
			long long r = get(sh, id, (u64)a[2], uid, userns);
			if (r == -LX_ENOENT && disk_fill(-1, id, (u64)a[2], uid, userns))
				r = get(sh, id, (u64)a[2], uid, userns);
			return r;
		}
		return put_both(sh, -1, id, (u64)a[2], uid, userns, (u64)a[3]);
	}
	if (op == 5) {
		/*
		 * 同一性でまとめて取る (gs.c が、最初の ARCH_SET_GS で読み込み済みの範囲の %gs の項目を 1 回で引く。範囲ごとに
		 * 3 で取ると Firefox で 500〜650 回の往復になり、10〜60ms、混んでいると数百 ms かかっていた)。使う項目の
		 * 選び方は 3 と同じ (get と同じ順に find)
		 */
		u64 k = (u64)a[1], cap = SCAN_ID_SLOT;
		if (!k || k > cap / 6)
			return -LX_EINVAL;
		u64 *q = malloc(k * 6 * sizeof(u64));
		if (!q)
			return -LX_ENOMEM;
		memcpy(q, lkp_data(sh), k * 6 * sizeof(u64));
		/* メモリに無いものは、ディスクに残したものを先に入れる */
		if (dcount)
			for (u64 i = 0; i < k; i++)
				if (!have(q + i * 6, q[i * 6 + 5], uid, userns))
					disk_fill(-1, q + i * 6, q[i * 6 + 5], uid, userns);
		u64 *out = lkp_data(sh), pos = k;
		AcquireSRWLockShared(&lock);
		for (u64 i = 0; i < k; i++) {
			const u64 *qi = q + i * 6;
			struct entry *e = find(qi, qi[5], uid, userns, 1);
			if (!e)
				e = find(qi, qi[5], uid, userns, 0);
			if (!e) {
				out[i] = (u64)-LX_ENOENT;
			} else if (pos + e->n > cap) {
				out[i] = (u64)-LX_EAGAIN;
			} else {
				memcpy(out + pos, e->ents, e->n * sizeof(u64));
				out[i] = e->n;
				pos += e->n;
			}
		}
		ReleaseSRWLockShared(&lock);
		free(q);
		return 0;
	}
	return -LX_EINVAL;
}
