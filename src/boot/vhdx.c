/*
 * VHDX ([MS-VHDX]) の可変長と固定長のディスクを、LKL のブロックデバイスとして読み書きする (lkl_dev_blk_ops)。
 * WSL2 のディストリの ext4.vhdx などを、管理者の権限も Windows の仮想ディスクの API も使わずに使うため。
 *
 * - ヘッダ (64KB と 128KB)、領域の表 (192KB)、メタデータ (ブロックの大きさ、仮想ディスクの大きさ、論理セクタの大きさ)、
 *   ブロックの表 (BAT) を読む。チェックサムは CRC-32C
 * - ログ: ヘッダの LogGuid が 0 でなければ、ログの中の「使っている並び」(tail から head までの、つながった有効な
 *   エントリ) を探して再生する。WSL2 と Hyper-V は、正しく閉じたあともログを使ったままにしている。書く形では
 *   ファイルに書き、ヘッダの LogGuid を 0 にする。読むだけの形ではファイルに書かず、メモリの上で当てる
 *   (ログにはメタデータ (BAT など) しか入らないので、ペイロードのブロックを指すものがあれば開かない)
 * - 読む: ブロックの状態が FULLY_PRESENT ならファイルの位置から、それ以外 (NOT_PRESENT、UNDEFINED、ZERO、UNMAPPED) は 0
 * - 書く: FULLY_PRESENT ならその場所に。無いブロックは、ファイルの末尾 (1MB にそろえる) に足してデータを書き、
 *   その書き込みを返す前に、変えた BAT の 4KB のセクタをログを通して書く (仕様は BAT の書き換えにログを使うことを
 *   求める。順序は commit_bat)。LKL のブロックデバイスは FLUSH を出さないので、FLUSH を待つと ydkd が強制終了した
 *   ときに足したブロックが消える。ここではフラッシュせず (Windows のキャッシュに入れば、ydkd が強制終了しても
 *   失われない)、ydkd が終わるとき (vhdx_flush_all) にフラッシュする。電源が落ちたときに守られないのは生のイメージと同じ
 * - ヘッダは、開いてから最初に書く前に FileWriteGuid と DataWriteGuid を新しくする。ヘッダを書くときは、順番の
 *   番号を上げて今でない方に書き、それを 2 度して両方を新しくする
 * - 差分ディスク (HasParent) は開かない
 * - 無いブロックへの 0 だけの書き込みは、ブロックを足さない (読めば 0。ext4 の inode の表の 0 埋めなど)
 * - 縮める (ydk が作った VHDX を書く形で開いたとき。ファイルはスパースにする。WSL や Hyper-V のものは前のまま):
 *   - DISCARD: ブロック全体なら、ファイルのその場所を穴にして BAT を ZERO にし、空いた場所に入れる。一部なら
 *     ファイルのその範囲だけを穴にする (NTFS は 64KB ごとに返す)
 *   - ブロックを足すときは、空いた場所の低い方から使い、無ければ末尾に足す
 *   - ydkd が終わるとき (vhdx_flush_all) に、後ろのブロックを前の空いた場所へ写してファイルを切り詰める
 *     (1 回に COMPACT_MAX まで)。写したデータをフラッシュしてから BAT をログを通して書くので、途中で止まっても
 *     前の場所の中身が残っている
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "boot.h"
#include "vhdx-format.h"
#include "../runtime/runtime.h"
#include "../lkp.h"

#define KB 1024ull
#define MB (1024ull * 1024)
#define SEC 4096u /* ログとメタデータの単位 */

enum {
	ST_ZERO = 2,
	ST_FULLY_PRESENT = 6,
	ST_PARTIALLY_PRESENT = 7,
};

/* 終わるときに 1 回で写す量の上限 (HDD でも数十秒で終わるように) と、写し始める空きの量 */
#define COMPACT_MAX (2048 * MB)
#define COMPACT_MIN (64 * MB)

/* ログから当てる 4KB のセクタ (読むだけの形で使う) */
struct overlay {
	uint64_t off;
	uint8_t data[SEC];
};

struct vhdx {
	HANDLE h;
	int ro;
	char path[MAX_PATH];
	uint64_t vsize, bat_off, file_end, file_size;
	uint32_t block, lsec, chunk, nbat, bat_bytes; /* bat_bytes: メモリに持つ BAT (4KB にそろえる) */
	uint64_t *bat;
	uint8_t *dirty; /* 変えた BAT のセクタ (1 セクタ 1 バイト) */
	int ndirty;
	struct header hdr; /* 今のヘッダ */
	int hdr_slot;      /* 今のヘッダの場所 (0: 64KB、1: 128KB) */
	int touched;       /* 開いてから書く前にヘッダを新しくした */
	struct overlay *ov;
	int nov;
	/* ブロックを置ける空いた場所 (ファイルの位置。小さい方が先に出る二分ヒープ)。書く形のときだけ */
	uint64_t *slots;
	uint32_t nslots, cap_slots;
	uint64_t meta_end; /* ヘッダ、ログ、領域、BAT、メタデータの終わり (ここより前には切り詰めない) */
	int sparse;        /* ファイルをスパースにできた (穴をあけると Windows に返る) */
	int no_reuse;      /* 知らない領域がある: 空いた場所を使い回さず、切り詰めない */
	int own;           /* ydk が作った VHDX (書く形のとき)。縮めるのはこれだけ */
	SRWLOCK lock;
};

/* 開いたもの (vhdx_flush_all。ydkd が終わる前に BAT を書き残す) */
#define MAX_OPEN 16
static struct vhdx *opened[MAX_OPEN];
static int nopen;

/* checksum の欄 (4 バイト) を 0 にして全体の CRC-32C を取る */
static int checksum_ok(void *buf, size_t n, uint32_t *field)
{
	uint32_t want = *field;
	*field = 0;
	uint32_t got = crc32c(buf, n);
	*field = want;
	return got == want;
}

/* --- ファイルの読み書き ----------------------------------------------------------------- */
static int pread_all(HANDLE h, void *buf, uint64_t len, uint64_t off)
{
	uint8_t *p = buf;
	lkp_slot_commit(buf, (size_t)len); /* O_DIRECT ではユーザーのバッファ (スロット) が来る。ReadFile は予約だけのページで失敗する */
	while (len) {
		DWORD chunk = len > (1u << 30) ? 1u << 30 : (DWORD)len, got = 0;
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		if (!ReadFile(h, p, chunk, &got, &ov) || got != chunk) {
			if (GetLastError() == ERROR_NOACCESS)
				lkr_log("vhdx: 読み先 %p に書けません (ERROR_NOACCESS)", p);
			return -1;
		}
		p += chunk;
		off += chunk;
		len -= chunk;
	}
	return 0;
}

static int pwrite_all(HANDLE h, const void *buf, uint64_t len, uint64_t off)
{
	const uint8_t *p = buf;
	lkp_slot_commit(buf, (size_t)len);
	while (len) {
		DWORD chunk = len > (1u << 30) ? 1u << 30 : (DWORD)len, put = 0;
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		if (!WriteFile(h, p, chunk, &put, &ov) || put != chunk) {
			if (GetLastError() == ERROR_NOACCESS)
				lkr_log("vhdx: 書く元 %p を読めません (ERROR_NOACCESS)", p);
			return -1;
		}
		p += chunk;
		off += chunk;
		len -= chunk;
	}
	return 0;
}

static int fail(struct vhdx *v, const char *why)
{
	lkr_log("%s: VHDX を使えません (%s)", v->path, why);
	return -1;
}

/* メタデータ (領域の表、メタデータ、BAT) を読み、読むだけの形ならログから当てるセクタを重ねる */
static int read_meta(struct vhdx *v, void *buf, uint64_t len, uint64_t off)
{
	if (pread_all(v->h, buf, len, off) < 0)
		return -1;
	for (int i = 0; i < v->nov; i++) {
		uint64_t a = v->ov[i].off, b = a + SEC;
		uint64_t lo = a > off ? a : off, hi = b < off + len ? b : off + len;
		if (lo < hi)
			memcpy((uint8_t *)buf + (lo - off), v->ov[i].data + (lo - a), hi - lo);
	}
	return 0;
}

/* --- ヘッダ ------------------------------------------------------------------------------- */
static int read_headers(struct vhdx *v)
{
	static struct header hs[2];
	int ok[2] = {0, 0};
	for (int i = 0; i < 2; i++)
		ok[i] = pread_all(v->h, &hs[i], sizeof hs[i], (i + 1) * 64 * KB) == 0 && hs[i].sig == 0x64616568 /* "head" */ &&
			hs[i].version == 1 && checksum_ok(&hs[i], sizeof hs[i], &hs[i].checksum);
	int best = ok[0] && (!ok[1] || hs[0].seq >= hs[1].seq) ? 0 : ok[1] ? 1 : -1;
	if (best < 0)
		return fail(v, "正しいヘッダがありません");
	if (ok[0] && ok[1] && hs[0].seq == hs[1].seq && memcmp(&hs[0], &hs[1], sizeof hs[0]))
		return fail(v, "2 つのヘッダの順番の番号が同じで、中身が違います");
	v->hdr = hs[best];
	v->hdr_slot = best;
	if (v->hdr.log_version != 0 && memcmp(&v->hdr.log, &ZERO_GUID, sizeof(GUID)))
		return fail(v, "知らない版のログ");
	return 0;
}

/* 今のヘッダ (v->hdr) を、順番の番号を上げて今でない方に書く。2 度呼んで両方を新しくする。flush ならディスクまで */
static int write_header(struct vhdx *v, int flush)
{
	struct header h = v->hdr;
	h.seq++;
	h.checksum = 0;
	h.checksum = crc32c(&h, sizeof h);
	int slot = !v->hdr_slot;
	if (pwrite_all(v->h, &h, sizeof h, (slot + 1) * 64 * KB) < 0 || (flush && !FlushFileBuffers(v->h))) {
		lkr_log("%s: VHDX のヘッダを書けません (err %lu)", v->path, GetLastError());
		return -1;
	}
	v->hdr = h;
	v->hdr_slot = slot;
	return 0;
}

static int write_header_twice_f(struct vhdx *v, int flush)
{
	return write_header(v, flush) < 0 || write_header(v, flush) < 0 ? -1 : 0;
}

static int write_header_twice(struct vhdx *v)
{
	return write_header_twice_f(v, 1);
}

static int new_guid(GUID *g)
{
	return BCryptGenRandom(NULL, (PUCHAR)g, sizeof *g, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

/* 開いてから最初に書く前: FileWriteGuid と DataWriteGuid を新しくする */
static int touch(struct vhdx *v)
{
	if (v->touched)
		return 0;
	if (new_guid(&v->hdr.file_write) < 0 || new_guid(&v->hdr.data_write) < 0 || write_header_twice(v) < 0)
		return -1;
	v->touched = 1;
	return 0;
}

/* --- ログ ---------------------------------------------------------------------------------- */
/* ログの中の off から n バイト (ログの終わりで先頭に折り返す) */
static void log_copy(const uint8_t *log, uint32_t loglen, uint32_t off, void *out, uint32_t n)
{
	uint32_t first = loglen - off < n ? loglen - off : n;
	memcpy(out, log + off, first);
	memcpy((uint8_t *)out + first, log, n - first);
}

static uint32_t desc_sectors(uint32_t ndesc)
{
	return ndesc <= 126 ? 1 : 1 + (ndesc - 126 + 127) / 128;
}

/* off のエントリが有効なら、エントリ (折り返しを解いたもの。free する) を返す */
static uint8_t *log_entry_at(struct vhdx *v, const uint8_t *log, uint32_t off)
{
	uint32_t loglen = v->hdr.log_length;
	struct log_entry e;
	log_copy(log, loglen, off, &e, sizeof e);
	if (e.sig != SIG_LOGE || !e.length || e.length % SEC || e.length > loglen || e.tail % SEC || e.tail >= loglen ||
	    !e.seq || e.ndesc > 0x100000 || memcmp(&e.log, &v->hdr.log, sizeof(GUID)))
		return NULL;
	uint8_t *buf = malloc(e.length);
	if (!buf)
		return NULL;
	log_copy(log, loglen, off, buf, e.length);
	struct log_entry *pe = (struct log_entry *)buf;
	uint32_t dsec = desc_sectors(e.ndesc), ndata = 0;
	if ((uint64_t)dsec * SEC > e.length || !checksum_ok(buf, e.length, &pe->checksum))
		goto bad;
	struct log_desc *d = (struct log_desc *)(buf + sizeof e);
	for (uint32_t i = 0; i < e.ndesc; i++) {
		if (d[i].seq != e.seq || d[i].offset % SEC)
			goto bad;
		if (d[i].sig == SIG_DESC) {
			if ((uint64_t)(dsec + ndata + 1) * SEC > e.length)
				goto bad;
			struct log_data *s = (struct log_data *)(buf + (uint64_t)(dsec + ndata) * SEC);
			if (s->sig != SIG_DATA || ((uint64_t)s->seq_high << 32 | s->seq_low) != e.seq)
				goto bad;
			ndata++;
		} else if (d[i].sig != SIG_ZERO || d[i].leading % SEC) {
			goto bad;
		}
	}
	return buf;
bad:
	free(buf);
	return NULL;
}

/*
 * 使っている並びを探す: 有効なエントリから始めて、次のエントリ (すぐ後ろ、順番の番号が 1 つ上) をたどる。並びの
 * 最後 (head) の tail が並びの中のエントリを指していれば有効。head の順番の番号がいちばん大きいものを選ぶ。
 * 見つかれば tail と head の場所を返す
 */
static int log_find(struct vhdx *v, const uint8_t *log, uint32_t *tail_off, uint32_t *head_off, uint64_t *head_seq)
{
	uint32_t loglen = v->hdr.log_length;
	int found = 0;
	for (uint32_t start = 0; start < loglen; start += SEC) {
		uint8_t *e = log_entry_at(v, log, start);
		if (!e)
			continue;
		/* 並びの中のエントリの場所 (多くても log の 4KB の数だけ。ログは 1 << 16 個の 4KB まで。log_replay が確かめる) */
		static uint32_t offs[1 << 16];
		uint32_t n = 0, off = start;
		uint64_t seq = ((struct log_entry *)e)->seq;
		uint32_t len = ((struct log_entry *)e)->length, tail = ((struct log_entry *)e)->tail;
		free(e);
		offs[n++] = off;
		for (;;) {
			uint32_t next = (off + len) % loglen;
			if (n >= loglen / SEC || next == start)
				break;
			uint8_t *ne = log_entry_at(v, log, next);
			if (!ne)
				break;
			struct log_entry *pe = (struct log_entry *)ne;
			if (pe->seq != seq + 1) {
				free(ne);
				break;
			}
			seq = pe->seq;
			len = pe->length;
			tail = pe->tail;
			free(ne);
			off = next;
			offs[n++] = off;
		}
		for (uint32_t i = 0; i < n; i++)
			if (offs[i] == tail && (!found || seq > *head_seq)) {
				found = 1;
				*tail_off = tail;
				*head_off = off;
				*head_seq = seq;
				break;
			}
	}
	return found;
}

/* ログの場所が正しいか (1MB にそろい、先頭の 1MB より後ろで、ファイルの中、大きさは 1MB から 256MB) */
static int log_place_ok(struct vhdx *v)
{
	uint64_t off = v->hdr.log_offset, len = v->hdr.log_length;
	return v->hdr.log_version == 0 && len >= MB && len <= 256 * MB && len % MB == 0 && off % MB == 0 && off >= MB &&
	       off + len <= v->file_size;
}

/* 1 つのセクタを当てる: 書く形ならファイルに、読むだけの形なら重ねるセクタに。先頭の 1MB の中のヘッダの場所と、
 * ログそのものには書かせない (メタデータはログを通して書くが、ヘッダとログは別の手順で書く) */
static int log_apply(struct vhdx *v, uint64_t off, const uint8_t *data)
{
	uint64_t lo = v->hdr.log_offset, hi = lo + v->hdr.log_length;
	if (off < 192 * KB || (off + SEC > lo && off < hi) || off + SEC > v->file_size + 64 * MB)
		return -1;
	if (!v->ro)
		return pwrite_all(v->h, data, SEC, off);
	for (int i = 0; i < v->nov; i++)
		if (v->ov[i].off == off) {
			memcpy(v->ov[i].data, data, SEC);
			return 0;
		}
	struct overlay *n = realloc(v->ov, (v->nov + 1) * sizeof *n);
	if (!n)
		return -1;
	v->ov = n;
	n[v->nov].off = off;
	memcpy(n[v->nov].data, data, SEC);
	v->nov++;
	return 0;
}

/* ログを再生する (LogGuid が 0 でないとき)。有効な並びが無ければ何もしない (QEMU と同じ) */
static int log_replay(struct vhdx *v)
{
	if (!memcmp(&v->hdr.log, &ZERO_GUID, sizeof(GUID)))
		return 0;
	uint32_t loglen = v->hdr.log_length;
	if (!log_place_ok(v))
		return fail(v, "ログの場所が正しくありません");
	uint8_t *log = malloc(loglen);
	if (!log || pread_all(v->h, log, loglen, v->hdr.log_offset) < 0) {
		free(log);
		return fail(v, "ログを読めません");
	}
	uint32_t tail, head;
	uint64_t head_seq;
	int r = 0;
	if (!log_find(v, log, &tail, &head, &head_seq)) {
		/* 仕様では壊れたファイルだが、QEMU と同じく開く。BAT は書きかけでない (ログに当てるものが無い)。書く形なら
		 * LogGuid を 0 にしておく */
		lkr_log("%s: VHDX のログに使っている並びがありません。そのまま使います", v->path);
		if (!v->ro) {
			v->hdr.log = ZERO_GUID;
			if (touch(v) < 0)
				r = -1;
		}
		goto done;
	}
	uint8_t *he = log_entry_at(v, log, head);
	if (!he) {
		r = fail(v, "ログを読めません");
		goto done;
	}
	uint64_t flushed = ((struct log_entry *)he)->flushed, last = ((struct log_entry *)he)->last;
	free(he);
	if (last > v->file_size + 64 * MB) {
		r = fail(v, "ログの記録のファイルの大きさが正しくありません");
		goto done;
	}
	if (v->file_size < flushed) {
		r = fail(v, "ファイルがログの記録より短くなっています (切り詰められています)");
		goto done;
	}
	if (!v->ro && touch(v) < 0) {
		r = -1;
		goto done;
	}
	int napplied = 0;
	for (uint32_t off = tail;;) {
		uint8_t *e = log_entry_at(v, log, off);
		if (!e) {
			r = fail(v, "ログの再生の途中でエントリを読めません");
			goto done;
		}
		struct log_entry *pe = (struct log_entry *)e;
		struct log_desc *d = (struct log_desc *)(e + sizeof *pe);
		uint32_t dsec = desc_sectors(pe->ndesc), ndata = 0;
		static uint8_t sec[SEC], zero[SEC];
		for (uint32_t i = 0; i < pe->ndesc && r == 0; i++) {
			if (d[i].sig == SIG_DESC) {
				struct log_data *s = (struct log_data *)(e + (uint64_t)(dsec + ndata++) * SEC);
				memcpy(sec, &d[i].leading, 8);
				memcpy(sec + 8, s->data, sizeof s->data);
				memcpy(sec + 4092, &d[i].trailing, 4);
				r = log_apply(v, d[i].offset, sec);
				napplied++;
			} else {
				/* 0 にする長さは、ファイルの大きさを超えられない (log_apply も範囲を確かめる) */
				if (d[i].leading > v->file_size + 64 * MB)
					r = -1;
				for (uint64_t z = 0; z < d[i].leading && r == 0; z += SEC)
					r = log_apply(v, d[i].offset + z, zero);
				napplied++;
			}
		}
		uint32_t len = pe->length;
		free(e);
		if (r < 0) {
			fail(v, "ログを当てられません");
			goto done;
		}
		if (off == head)
			break;
		off = (off + len) % loglen;
	}
	if (!v->ro) {
		if (v->file_size < last) {
			FILE_END_OF_FILE_INFO eof;
			eof.EndOfFile.QuadPart = (LONGLONG)last;
			if (!SetFileInformationByHandle(v->h, FileEndOfFileInfo, &eof, sizeof eof)) {
				r = fail(v, "ログの記録の大きさまでファイルを広げられません");
				goto done;
			}
		}
		/* 再生がファイルの後ろに書いて大きくなったこともあるので、測り直す */
		LARGE_INTEGER sz;
		if (!GetFileSizeEx(v->h, &sz)) {
			r = fail(v, "ファイルの大きさを得られません");
			goto done;
		}
		v->file_size = (uint64_t)sz.QuadPart;
		v->hdr.log = ZERO_GUID;
		if (!FlushFileBuffers(v->h) || write_header_twice(v) < 0) {
			r = -1;
			goto done;
		}
	}
	lkr_log("%s: VHDX のログを再生しました (%d 個%s)", v->path, napplied, v->ro ? "。読むだけなので、ファイルには書きません" : "");
done:
	free(log);
	return r;
}

int vhdx_is(HANDLE h)
{
	char sig[8];
	return pread_all(h, sig, 8, 0) == 0 && !memcmp(sig, "vhdxfile", 8);
}

/* --- 領域、メタデータ、BAT ------------------------------------------------------------- */
static int read_regions(struct vhdx *v, uint64_t *meta_off, uint32_t *meta_len, uint32_t *bat_len)
{
	/* 192KB のものを読み、壊れていれば 256KB のコピーを読む */
	static uint8_t buf[64 * KB];
	struct region_hdr *rh = (struct region_hdr *)buf;
	int ok = 0;
	for (int i = 0; i < 2 && !ok; i++)
		ok = read_meta(v, buf, sizeof buf, (192 + 64 * i) * KB) == 0 && rh->sig == 0x69676572 /* "regi" */ &&
		     rh->count <= 2047 && checksum_ok(buf, sizeof buf, &rh->checksum);
	if (!ok)
		return fail(v, "正しい領域の表がありません");
	struct region_entry *re = (struct region_entry *)(rh + 1);
	*meta_off = v->bat_off = 0;
	for (uint32_t k = 0; k < rh->count; k++) {
		if (!memcmp(&re[k].guid, &BAT_GUID, sizeof(GUID))) {
			v->bat_off = re[k].offset;
			*bat_len = re[k].length;
		} else if (!memcmp(&re[k].guid, &META_GUID, sizeof(GUID))) {
			*meta_off = re[k].offset;
			*meta_len = re[k].length;
		} else if (re[k].required & 1) {
			return fail(v, "知らない必須の領域があります");
		} else {
			v->no_reuse = 1; /* 知らない領域の場所をブロックに使わないよう、空いた場所を使い回さない */
		}
	}
	if (!v->bat_off || !*meta_off || v->bat_off % MB || *meta_off % MB)
		return fail(v, "BAT かメタデータの領域がありません");
	return 0;
}

static int read_metadata(struct vhdx *v, uint64_t off, uint32_t len)
{
	if (len < 64 * KB || len > 64 * MB)
		return fail(v, "メタデータの領域の大きさが正しくありません");
	uint8_t *buf = malloc(len);
	if (!buf || read_meta(v, buf, len, off) < 0) {
		free(buf);
		return fail(v, "メタデータを読めません");
	}
	struct meta_hdr *mh = (struct meta_hdr *)buf;
	int r = -1, have = 0;
	uint32_t flags = 0;
	if (memcmp(&mh->sig, "metadata", 8) || mh->count > 2047) {
		fail(v, "メタデータの表が正しくありません");
		goto out;
	}
	struct meta_entry *me = (struct meta_entry *)(mh + 1);
	for (uint32_t k = 0; k < mh->count; k++) {
		if ((uint64_t)me[k].offset + me[k].length > len) {
			fail(v, "メタデータの項目が領域の外にあります");
			goto out;
		}
		const uint8_t *val = buf + me[k].offset;
		int user = me[k].flags & 1;
		if (!user && !memcmp(&me[k].item, &FILE_PARAMS_GUID, sizeof(GUID)) && me[k].length >= 8) {
			memcpy(&v->block, val, 4);
			memcpy(&flags, val + 4, 4);
			have |= 1;
		} else if (!user && !memcmp(&me[k].item, &DISK_SIZE_GUID, sizeof(GUID)) && me[k].length >= 8) {
			memcpy(&v->vsize, val, 8);
			have |= 2;
		} else if (!user && !memcmp(&me[k].item, &LSEC_GUID, sizeof(GUID)) && me[k].length >= 4) {
			memcpy(&v->lsec, val, 4);
			have |= 4;
		} else if (!user && (!memcmp(&me[k].item, &PSEC_GUID, sizeof(GUID)) ||
				     !memcmp(&me[k].item, &DISK_ID_GUID, sizeof(GUID)) ||
				     !memcmp(&me[k].item, &PARENT_GUID, sizeof(GUID)))) {
			/* 使わないが知っているもの */
		} else if (me[k].flags & 4) {
			fail(v, "知らない必須のメタデータがあります");
			goto out;
		}
	}
	if (have != 7)
		fail(v, "メタデータにブロック、大きさ、セクタの項目がありません");
	else if (flags & 2)
		fail(v, "差分ディスク (親のあるもの) は使えません");
	else if (v->block < MB || v->block > 256 * MB || (v->block & (v->block - 1)))
		fail(v, "ブロックの大きさが正しくありません");
	else if (v->lsec != 512 && v->lsec != 4096)
		fail(v, "論理セクタの大きさが 512 でも 4096 でもありません");
	else if (!v->vsize || v->vsize % v->lsec || v->vsize > 64ull * 1024 * 1024 * MB)
		fail(v, "仮想ディスクの大きさが正しくありません");
	else
		r = 0;
out:
	free(buf);
	return r;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* [a, a + al) と [b, b + bl) が重なるか */
static int overlaps(uint64_t a, uint64_t al, uint64_t b, uint64_t bl)
{
	return a < b + bl && b < a + al;
}

/* --- 空いた場所 (ブロックを置ける、ファイルの中の 1MB にそろった場所。小さい方が先の二分ヒープ) ---------- */
static int slot_push(struct vhdx *v, uint64_t at)
{
	if (v->nslots == v->cap_slots) {
		uint32_t cap = v->cap_slots ? v->cap_slots * 2 : 256;
		uint64_t *p = realloc(v->slots, cap * sizeof *p);
		if (!p)
			return -1;
		v->slots = p;
		v->cap_slots = cap;
	}
	uint32_t i = v->nslots++;
	while (i && v->slots[(i - 1) / 2] > at) {
		v->slots[i] = v->slots[(i - 1) / 2];
		i = (i - 1) / 2;
	}
	v->slots[i] = at;
	return 0;
}

static uint64_t slot_pop(struct vhdx *v)
{
	uint64_t top = v->slots[0], last = v->slots[--v->nslots];
	uint32_t i = 0, n = v->nslots;
	for (;;) {
		uint32_t c = 2 * i + 1;
		if (c >= n)
			break;
		if (c + 1 < n && v->slots[c + 1] < v->slots[c])
			c++;
		if (v->slots[c] >= last)
			break;
		v->slots[i] = v->slots[c];
		i = c;
	}
	if (n)
		v->slots[i] = last;
	return top;
}

/* 使っている場所 (先頭の 1MB、BAT、メタデータ、ログ、ブロック) の間の、ブロックが入る隙間を空いた場所にする。
 * offs はブロックの位置 (昇順)。開くとき (書く形) に 1 回 */
static int find_slots(struct vhdx *v, const uint64_t *offs, uint64_t np, uint64_t areas[3][2])
{
	uint64_t (*u)[2] = malloc((np + 4) * sizeof *u), nu = 0;
	if (!u)
		return fail(v, "メモリが足りません");
	u[nu][0] = 0, u[nu++][1] = MB;
	for (int k = 0; k < 3; k++)
		if (areas[k][1])
			u[nu][0] = areas[k][0], u[nu++][1] = areas[k][0] + areas[k][1];
	for (uint64_t k = 0; k < np; k++)
		u[nu][0] = offs[k], u[nu++][1] = offs[k] + v->block;
	qsort(u, nu, sizeof *u, cmp_u64); /* 先頭の値 (始まり) で並ぶ */
	uint64_t at = 0;
	int r = 0;
	for (uint64_t k = 0; k <= nu && r == 0; k++) {
		uint64_t lim = k < nu ? u[k][0] : v->file_end;
		at = (at + MB - 1) & ~(MB - 1);
		for (; at + v->block <= lim && r == 0; at += v->block)
			r = slot_push(v, at);
		if (k < nu && u[k][1] > at)
			at = u[k][1];
	}
	free(u);
	return r ? fail(v, "メモリが足りません") : 0;
}

static int read_bat(struct vhdx *v, uint32_t bat_len, uint64_t meta_off, uint32_t meta_len)
{
	uint64_t blocks = (v->vsize + v->block - 1) / v->block;
	v->chunk = (uint32_t)(((1ull << 23) * v->lsec) / v->block);
	uint64_t n = blocks + (blocks - 1) / v->chunk;
	uint64_t bytes = (n * 8 + SEC - 1) / SEC * SEC;
	if (bytes > bat_len || bytes > 1024 * MB)
		return fail(v, "BAT の大きさが正しくありません");
	v->nbat = (uint32_t)n;
	v->bat_bytes = (uint32_t)bytes;
	v->bat = malloc(bytes);
	v->dirty = calloc(bytes / SEC, 1);
	if (!v->bat || !v->dirty || read_meta(v, v->bat, bytes, v->bat_off) < 0)
		return fail(v, "BAT を読めません");
	/*
	 * ペイロードのブロックの場所を確かめる (ydkd は閉じ込めていないので、ファイルの値を信じすぎない): 先頭の 1MB より
	 * 後ろ、ファイルの中 (最後のブロックは仮想ディスクの終わりまで)、ログ、BAT、メタデータの領域と重ならない、
	 * ブロックどうしも重ならない。あわせて、ブロックを足す場所 (file_end) を、ファイルの大きさとすべての構造の
	 * 終わりより後ろにする
	 */
	uint64_t *offs = malloc(blocks * sizeof *offs), np = 0;
	if (!offs)
		return fail(v, "メモリが足りません");
	uint64_t end = v->file_size;
	uint64_t areas[3][2] = {{v->bat_off, bat_len}, {meta_off, meta_len}, {v->hdr.log_offset, v->hdr.log_length}};
	for (int k = 0; k < 3; k++)
		if (areas[k][0] + areas[k][1] > end)
			end = areas[k][0] + areas[k][1];
	int r = 0;
	for (uint64_t b = 0; b < blocks && r == 0; b++) {
		uint64_t e = v->bat[b + b / v->chunk];
		unsigned st = e & 7;
		if (st == ST_PARTIALLY_PRESENT || st == 4) {
			r = fail(v, st == 4 ? "ブロックの状態が予約の値 (4) です" : "部分的なブロックがあります (差分ディスク)");
			break;
		}
		if (st != ST_FULLY_PRESENT)
			continue; /* 0、1、2、3 と 5 (QEMU が古い UNMAPPED として扱うもの) は 0 で読む */
		uint64_t mb = e >> 20;
		if (mb < 1 || mb > v->file_size / MB) {
			r = fail(v, "ブロックがファイルの外を指しています");
			break;
		}
		uint64_t at = mb * MB, need = b == blocks - 1 ? v->vsize - b * v->block : v->block;
		if (at + need > v->file_size) {
			r = fail(v, "ブロックがファイルの外を指しています");
			break;
		}
		for (int k = 0; k < 3 && r == 0; k++)
			if (areas[k][1] && overlaps(at, v->block, areas[k][0], areas[k][1]))
				r = fail(v, "ブロックがログか BAT かメタデータと重なっています");
		if (at + v->block > end)
			end = at + v->block;
		offs[np++] = at;
	}
	if (r == 0) {
		qsort(offs, np, sizeof *offs, cmp_u64);
		for (uint64_t k = 1; k < np && r == 0; k++)
			if (offs[k] - offs[k - 1] < v->block)
				r = fail(v, "2 つのブロックが重なっています");
	}
	v->file_end = (end + MB - 1) & ~(MB - 1);
	uint64_t me = MB;
	for (int k = 0; k < 3; k++)
		if (areas[k][0] + areas[k][1] > me)
			me = areas[k][0] + areas[k][1];
	v->meta_end = (me + MB - 1) & ~(MB - 1);
	if (r == 0 && v->own && !v->no_reuse)
		r = find_slots(v, offs, np, areas);
	free(offs);
	return r;
}

/* 読むだけで当てたログのセクタが、メタデータの場所 (先頭の 1MB、BAT、メタデータの領域) の中にあるか。ログはペイロードの
 * ブロックを書かない決まりなので、外にあれば読むだけでは正しく見せられない */
static int overlay_in_metadata(struct vhdx *v, uint64_t meta_off, uint32_t meta_len, uint32_t bat_len)
{
	for (int i = 0; i < v->nov; i++) {
		uint64_t o = v->ov[i].off;
		if (o + SEC <= MB || (o >= v->bat_off && o + SEC <= v->bat_off + bat_len) ||
		    (o >= meta_off && o + SEC <= meta_off + meta_len))
			continue;
		return fail(v, "ログがメタデータの外を書き換えています。読むだけでは使えません");
	}
	return 0;
}

/*
 * 開く。成功したら lkl_disk の handle に入れるもの (struct vhdx *) を返す。h は閉じずに持つ。ro なら書かない
 */
void *vhdx_open(HANDLE h, int ro, const char *path)
{
	struct vhdx *v = calloc(1, sizeof *v);
	if (!v)
		return NULL;
	v->h = h;
	v->ro = ro;
	snprintf(v->path, sizeof v->path, "%s", path);
	InitializeSRWLock(&v->lock);
	LARGE_INTEGER sz;
	uint64_t meta_off = 0;
	uint32_t meta_len = 0, bat_len = 0;
	if (!GetFileSizeEx(h, &sz)) {
		fail(v, "ファイルの大きさを得られません");
		goto bad;
	}
	v->file_size = (uint64_t)sz.QuadPart;
	wchar_t creator[9];
	v->own = !ro && pread_all(h, creator, sizeof creator, 8) == 0 && !memcmp(creator, L"yadokari", sizeof creator);
	if (read_headers(v) < 0 || log_replay(v) < 0 || read_regions(v, &meta_off, &meta_len, &bat_len) < 0 ||
	    overlay_in_metadata(v, meta_off, meta_len, bat_len) < 0 || read_metadata(v, meta_off, meta_len) < 0 ||
	    read_bat(v, bat_len, meta_off, meta_len) < 0)
		goto bad;
	if (!ro) {
		if (!log_place_ok(v)) {
			fail(v, "ログの場所が正しくありません (書けません)");
			goto bad;
		}
		/* 縮めるのは ydk が作った VHDX だけ (作り手の名前が yadokari。src/ydk/vhdxnew.c)。WSL や Hyper-V のものは、
		 * スパースの印を嫌う道具があり、詰めるとブロックの並びも変わるので、前のまま (0 だけの書き込みを足さないだけ) */
		if (v->own) {
			/* 穴をあけると Windows に返るように (DISCARD、空いた場所。印を付けるだけで中身は変わらない) */
			DWORD rr;
			FILE_SET_SPARSE_BUFFER sb = {TRUE};
			v->sparse = DeviceIoControl(h, FSCTL_SET_SPARSE, &sb, sizeof sb, NULL, 0, &rr, NULL) != 0;
			if (!v->sparse)
				lkr_log("%s: VHDX をスパースファイルにできません (err %lu)。消したブロックの分は Windows に返りません",
					path, GetLastError());
		}
		/* ファイルを file_end まで広げておく (ログに書くファイルの大きさが、本当の大きさを超えないように)。ファイルを
		 * 変える前に FileWriteGuid を新しくする */
		if (v->file_size < v->file_end) {
			if (touch(v) < 0)
				goto bad;
			FILE_END_OF_FILE_INFO eof;
			eof.EndOfFile.QuadPart = (LONGLONG)v->file_end;
			if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
				fail(v, "ファイルを広げられません");
				goto bad;
			}
			v->file_size = v->file_end;
		}
	}
	if (nopen < MAX_OPEN)
		opened[nopen++] = v;
	lkr_log("%s: VHDX (仮想ディスク %llu MB、ブロック %u MB、セクタ %u バイト、ファイル %llu MB、空き %llu MB%s)", path,
		(unsigned long long)(v->vsize / MB), v->block / (unsigned)MB, v->lsec, (unsigned long long)(v->file_size / MB),
		(unsigned long long)v->nslots * v->block / MB, ro ? "、読むだけ" : "");
	return v;
bad:
	free(v->bat);
	free(v->dirty);
	free(v->ov);
	free(v->slots);
	free(v);
	return NULL;
}

/* ファイルの [at, at + len) を 0 にする。スパースなら穴になって Windows に返る */
static int punch(struct vhdx *v, uint64_t at, uint64_t len)
{
	FILE_ZERO_DATA_INFORMATION zi;
	DWORD n;
	zi.FileOffset.QuadPart = (LONGLONG)at;
	zi.BeyondFinalZero.QuadPart = (LONGLONG)(at + len);
	if (!DeviceIoControl(v->h, FSCTL_SET_ZERO_DATA, &zi, sizeof zi, NULL, 0, &n, NULL)) {
		lkr_log("%s: VHDX の %llu MB から 0 にできません (err %lu)", v->path, (unsigned long long)(at / MB), GetLastError());
		return -1;
	}
	return 0;
}

static int all_zero(const uint8_t *p, uint64_t n)
{
	for (; n && ((uintptr_t)p & 7); n--, p++)
		if (*p)
			return 0;
	for (; n >= 8; n -= 8, p += 8)
		if (*(const uint64_t *)p)
			return 0;
	for (; n; n--, p++)
		if (*p)
			return 0;
	return 1;
}

static void mark_bat(struct vhdx *v, uint64_t i)
{
	uint32_t sec = (uint32_t)(i * 8 / SEC);
	if (!v->dirty[sec]) {
		v->dirty[sec] = 1;
		v->ndirty++;
	}
}

/* --- BAT の書き換え (ログを通す) --------------------------------------------------------- */
/*
 * 変えた BAT のセクタを、ログを通して書く。1 つのエントリに入るだけ (記述のセクタ 1 つと、126 個までのデータの
 * セクタ) ずつ、次の順で書く:
 *   1. (durable なら) データをフラッシュ
 *   2. 新しい LogGuid のエントリをログに書く。このときヘッダの LogGuid はまだ 0 なので、ログは無いものとして
 *      読まれる (止まっても BAT は前の形のまま。仕様 2.2.2 は先に LogGuid を変えるよう書くが、その順では、止まると
 *      「LogGuid があるのに有効なエントリが無い」形 (仕様 2.3.3 では壊れたファイル) が残る)
 *   3. (durable なら) フラッシュ。ヘッダに LogGuid を入れる (ここから後で止まると、ログの再生で BAT が直る)
 *   4. BAT に書き、(durable なら) フラッシュ。ヘッダの LogGuid を 0 に
 * durable でないとき (ブロックを足した書き込みのたび) はフラッシュしない。書いたものは Windows のキャッシュに入る
 * ので、ydkd が強制終了しても失われない。電源が落ちたときに順序が守られないのは、生のイメージと同じ (LKL の
 * ブロックデバイスは FLUSH を出さない。virtio の FLUSH の機能を持たせていない)。durable は ydkd が終わるときと FLUSH
 */
static int commit_bat(struct vhdx *v, int durable)
{
	if (!v->ndirty)
		return !durable || FlushFileBuffers(v->h) ? 0 : -1;
	uint32_t loglen = v->hdr.log_length, nsec = v->bat_bytes / SEC;
	if (!log_place_ok(v))
		return fail(v, "ログの場所が正しくありません");
	uint32_t max = loglen / SEC - 1; /* 記述のセクタ 1 つ (126 個まで) と、データのセクタ */
	if (max > 126)
		max = 126;
	uint8_t *e = malloc((uint64_t)(1 + max) * SEC);
	if (!e)
		return -1;
	uint32_t s = 0;
	int r = 0;
	while (r == 0 && v->ndirty) {
		uint32_t idx[126], n = 0;
		for (; s < nsec && n < max; s++)
			if (v->dirty[s])
				idx[n++] = s;
		GUID g;
		if ((durable && !FlushFileBuffers(v->h)) || new_guid(&g) < 0) {
			r = -1;
			break;
		}
		uint64_t seq = 1;
		memset(e, 0, (uint64_t)(1 + n) * SEC);
		struct log_entry *pe = (struct log_entry *)e;
		pe->sig = SIG_LOGE;
		pe->length = (1 + n) * SEC;
		pe->tail = 0;
		pe->seq = seq;
		pe->ndesc = n;
		pe->log = g;
		pe->flushed = pe->last = v->file_end; /* ファイルはいつも file_end まで広げてある */
		struct log_desc *d = (struct log_desc *)(e + sizeof *pe);
		for (uint32_t i = 0; i < n; i++) {
			const uint8_t *src = (const uint8_t *)v->bat + (uint64_t)idx[i] * SEC;
			struct log_data *ds = (struct log_data *)(e + (uint64_t)(1 + i) * SEC);
			d[i].sig = SIG_DESC;
			memcpy(&d[i].trailing, src + 4092, 4);
			memcpy(&d[i].leading, src, 8);
			d[i].offset = v->bat_off + (uint64_t)idx[i] * SEC;
			d[i].seq = seq;
			ds->sig = SIG_DATA;
			ds->seq_high = (uint32_t)(seq >> 32);
			memcpy(ds->data, src + 8, sizeof ds->data);
			ds->seq_low = (uint32_t)seq;
		}
		pe->checksum = crc32c(e, pe->length);
		if (pwrite_all(v->h, e, pe->length, v->hdr.log_offset) < 0 || (durable && !FlushFileBuffers(v->h))) {
			r = fail(v, "ログを書けません");
			break;
		}
		v->hdr.log = g;
		if (write_header_twice_f(v, durable) < 0) {
			r = -1;
			break;
		}
		for (uint32_t i = 0; i < n && r == 0; i++)
			if (pwrite_all(v->h, (const uint8_t *)v->bat + (uint64_t)idx[i] * SEC, SEC,
				       v->bat_off + (uint64_t)idx[i] * SEC) < 0)
				r = fail(v, "BAT を書けません");
		if (r == 0) {
			v->hdr.log = ZERO_GUID;
			if ((durable && !FlushFileBuffers(v->h)) || write_header_twice_f(v, durable) < 0)
				r = -1;
		}
		for (uint32_t i = 0; r == 0 && i < n; i++) {
			v->dirty[idx[i]] = 0;
			v->ndirty--;
		}
	}
	free(e);
	return r;
}

/* --- ブロックデバイスの操作 ------------------------------------------------------------- */
static int vhdx_capacity(struct lkl_disk disk, unsigned long long *res)
{
	*res = ((struct vhdx *)disk.handle)->vsize;
	return 0;
}

/* 仮想ディスクの off から len バイトを読む / 書く (ブロックをまたいでもよい) */
static int vhdx_io(struct vhdx *v, int write, uint8_t *buf, uint64_t off, uint64_t len)
{
	if (off + len > v->vsize || off + len < off)
		return -1;
	while (len) {
		uint64_t b = off / v->block, in = off % v->block, n = v->block - in;
		if (n > len)
			n = len;
		uint64_t i = b + b / v->chunk, e = v->bat[i];
		if ((e & 7) == ST_FULLY_PRESENT) {
			uint64_t at = (e >> 20) * MB + in;
			if ((write ? pwrite_all(v->h, buf, n, at) : pread_all(v->h, buf, n, at)) < 0) {
				lkr_log("%s: VHDX の%s失敗しました (err %lu)", v->path, write ? "書き込みに" : "読み込みに", GetLastError());
				return -1;
			}
		} else if (!write) {
			memset(buf, 0, n); /* 古い場所が残っていても読まない (仕様の脚注。漏れないように) */
		} else if (all_zero(buf, n)) {
			/* 無いブロックに 0 だけ: 読めば 0 なので足さない (ext4 の inode の表の 0 埋めなどでファイルが伸びない) */
		} else {
			/* 無いブロック: 空いた場所 (低い方から。前の中身が見えないよう 0 にする) か、ファイルの末尾 (NTFS は
			 * 広げた部分を 0 で読ませる) に置く。BAT はメモリの上で変え、この書き込みの終わりに vhdx_request が
			 * ログを通して書く */
			uint64_t at;
			if (v->nslots) {
				at = slot_pop(v);
				if (punch(v, at, v->block) < 0)
					return -1; /* この場所はもう使わない (途中の中身を見せない) */
			} else {
				at = v->file_end;
				FILE_END_OF_FILE_INFO eof;
				eof.EndOfFile.QuadPart = (LONGLONG)(at + v->block);
				if (!SetFileInformationByHandle(v->h, FileEndOfFileInfo, &eof, sizeof eof)) {
					lkr_log("%s: VHDX を広げられません (err %lu)", v->path, GetLastError());
					return -1;
				}
				/* 書き込みが途中で失敗しても、この場所はもう使わない (次のブロックに途中の中身を見せない) */
				v->file_end = v->file_size = at + v->block;
			}
			if (pwrite_all(v->h, buf, n, at + in) < 0) {
				lkr_log("%s: VHDX に書けません (err %lu)", v->path, GetLastError());
				return -1;
			}
			v->bat[i] = (at / MB) << 20 | ST_FULLY_PRESENT;
			mark_bat(v, i);
		}
		buf += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int vhdx_request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	struct vhdx *v = disk.handle;
	int r = 0;
	switch (req->type) {
	case LKL_DEV_BLK_TYPE_READ:
	case LKL_DEV_BLK_TYPE_WRITE: {
		int write = req->type == LKL_DEV_BLK_TYPE_WRITE;
		if (write && v->ro)
			return LKL_DEV_BLK_STATUS_IOERR;
		uint64_t off = req->sector * 512;
		if (write) {
			AcquireSRWLockExclusive(&v->lock);
			r = touch(v);
		} else {
			AcquireSRWLockShared(&v->lock);
		}
		if (req->count == 1) {
			r = vhdx_io(v, write, req->buf[0].iov_base, off, req->buf[0].iov_len);
		} else {
			/* scatter-gather (ext4 readahead 等の 4 KiB × N ページ) を最大 256 KiB ごとにまとめて ReadFile/WriteFile を減らす */
			static __thread uint8_t *sg_buf;
			if (!sg_buf)
				sg_buf = malloc(256u << 10);
			int i = 0;
			while (r == 0 && i < req->count) {
				/* メモリ上で連続していればコピーなしでそのまま 1 回にまとめる */
				uint8_t *base = req->buf[i].iov_base;
				uint64_t span = req->buf[i].iov_len;
				int j = i + 1;
				while (j < req->count && (uint8_t *)req->buf[j].iov_base == base + span) {
					span += req->buf[j].iov_len;
					j++;
				}
				if (j > i + 1 || !sg_buf || req->buf[i].iov_len >= (256u << 10)) {
					r = vhdx_io(v, write, base, off, span);
					off += span;
					i = j;
					continue;
				}
				/* 非連続の複数 iov を最大 256 KiB までまとめる */
				uint64_t batch = 0;
				int k = i;
				while (k < req->count && batch + req->buf[k].iov_len <= (256u << 10)) {
					batch += req->buf[k].iov_len;
					k++;
				}
				if (k <= i + 1) {
					r = vhdx_io(v, write, base, off, req->buf[i].iov_len);
					off += req->buf[i].iov_len;
					i++;
					continue;
				}
				if (write) {
					uint64_t pos = 0;
					for (int m = i; m < k; m++) {
						memcpy(sg_buf + pos, req->buf[m].iov_base, req->buf[m].iov_len);
						pos += req->buf[m].iov_len;
					}
					r = vhdx_io(v, 1, sg_buf, off, batch);
				} else {
					r = vhdx_io(v, 0, sg_buf, off, batch);
					if (r == 0) {
						uint64_t pos = 0;
						for (int m = i; m < k; m++) {
							memcpy(req->buf[m].iov_base, sg_buf + pos, req->buf[m].iov_len);
							pos += req->buf[m].iov_len;
						}
					}
				}
				off += batch;
				i = k;
			}
		}
		/* ブロックを足したら、返す前に BAT を書く (LKL は FLUSH を出さないので、ここで書かないと ydkd が強制終了した
		 * ときに足したブロックが消える。commit_bat) */
		if (write && v->ndirty) {
			int c = commit_bat(v, 0);
			if (r == 0)
				r = c;
		}
		if (write)
			ReleaseSRWLockExclusive(&v->lock);
		else
			ReleaseSRWLockShared(&v->lock);
		return r ? LKL_DEV_BLK_STATUS_IOERR : LKL_DEV_BLK_STATUS_OK;
	}
	case LKL_DEV_BLK_TYPE_FLUSH:
	case LKL_DEV_BLK_TYPE_FLUSH_OUT:
		if (v->ro)
			return LKL_DEV_BLK_STATUS_OK;
		AcquireSRWLockExclusive(&v->lock);
		r = commit_bat(v, 1);
		ReleaseSRWLockExclusive(&v->lock);
		return r ? LKL_DEV_BLK_STATUS_IOERR : LKL_DEV_BLK_STATUS_OK;
	default:
		return LKL_DEV_BLK_STATUS_UNSUP;
	}
}

/*
 * DISCARD (ext4 の discard と fstrim): ブロック全体ならファイルの場所を穴にして BAT を ZERO にし、空いた場所に入れる。
 * 一部ならファイルのその範囲だけを穴にする。中身は要らないと言われた所なので、BAT より先に穴をあけてよい
 */
static int vhdx_discard(struct lkl_disk disk, unsigned long long off, unsigned long long len)
{
	struct vhdx *v = disk.handle;
	if (v->ro)
		return -1;
	if (!v->own || off >= v->vsize)
		return 0; /* ほかの道具が作った VHDX は前のまま (中身は残しておけばよい) */
	if (len > v->vsize - off)
		len = v->vsize - off;
	uint64_t blocks = (v->vsize + v->block - 1) / v->block;
	AcquireSRWLockExclusive(&v->lock);
	int r = touch(v);
	while (r == 0 && len) {
		uint64_t b = off / v->block, in = off % v->block, n = v->block - in;
		if (n > len)
			n = len;
		uint64_t i = b + b / v->chunk, e = v->bat[i];
		if ((e & 7) == ST_FULLY_PRESENT) {
			uint64_t at = (e >> 20) * MB, whole = b == blocks - 1 ? v->vsize - b * v->block : v->block;
			if (in == 0 && n >= whole) {
				if (v->sparse)
					punch(v, at, v->block);
				v->bat[i] = ST_ZERO;
				mark_bat(v, i);
				if (!v->no_reuse && slot_push(v, at) < 0)
					lkr_log("%s: VHDX の空いた場所を覚えられません (メモリ)", v->path);
			} else if (v->sparse) {
				punch(v, at + in, n);
			}
		}
		off += n;
		len -= n;
	}
	if (r == 0 && v->ndirty)
		r = commit_bat(v, 0);
	ReleaseSRWLockExclusive(&v->lock);
	return r;
}

static int cmp_desc(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x > y ? -1 : x < y;
}

/* ブロックを from から to へ写す (to は先に 0 にし、0 だけの 1MB は書かない。スパースの穴を埋めない) */
static int copy_block(struct vhdx *v, uint8_t *buf, uint64_t from, uint64_t to)
{
	if (punch(v, to, v->block) < 0)
		return -1;
	for (uint64_t o = 0; o < v->block && from + o < v->file_size; o += MB) {
		uint64_t n = v->file_size - (from + o) < MB ? v->file_size - (from + o) : MB;
		if (pread_all(v->h, buf, n, from + o) < 0 || (!all_zero(buf, n) && pwrite_all(v->h, buf, n, to + o) < 0))
			return -1;
	}
	return 0;
}

/*
 * 後ろのブロックを前の空いた場所へ写し、ファイルを切り詰める (ydkd が終わるとき。1 回に COMPACT_MAX まで)。
 * 64 ブロックずつ、写したデータをフラッシュしてから BAT をログを通して書く (durable)。止まっても、BAT がどちらの
 * 形でも、指す場所に中身がある。BAT を書けなかったら切り詰めない (ファイルの BAT が前の場所を指しているかもしれない)
 */
static void compact(struct vhdx *v)
{
	if (!v->own || v->no_reuse || (uint64_t)v->nslots * v->block < COMPACT_MIN || touch(v) < 0)
		return;
	uint64_t blocks = (v->vsize + v->block - 1) / v->block, nu = 0, nf = v->nslots, fi = 0, ui = 0, nold = 0;
	uint64_t moved = 0, before = v->file_size;
	uint64_t(*u)[2] = malloc(blocks * sizeof *u), *f = malloc(nf * sizeof *f), *old = malloc(nf * sizeof *old);
	uint8_t *buf = malloc(MB);
	if (!u || !f || !old || !buf) {
		free(u), free(f), free(old), free(buf);
		return;
	}
	for (uint64_t b = 0; b < blocks; b++) {
		uint64_t i = b + b / v->chunk, e = v->bat[i];
		if ((e & 7) == ST_FULLY_PRESENT)
			u[nu][0] = (e >> 20) * MB, u[nu++][1] = i;
	}
	qsort(u, nu, sizeof *u, cmp_desc); /* 後ろのブロックから */
	for (uint64_t k = 0; k < nf; k++)
		f[k] = slot_pop(v); /* 前の空きから */
	int copy_ok = 1, bat_ok = 1;
	while (copy_ok && bat_ok && ui < nu && fi < nf && f[fi] < u[ui][0] && moved < COMPACT_MAX) {
		uint64_t first = ui;
		while (ui - first < 64 && ui < nu && fi < nf && f[fi] < u[ui][0] && moved < COMPACT_MAX) {
			if (copy_block(v, buf, u[ui][0], f[fi]) < 0) {
				copy_ok = 0;
				break;
			}
			u[ui][0] = f[fi]; /* 写した先 (前の場所は old に) */
			old[nold++] = (v->bat[u[ui][1]] >> 20) * MB;
			ui++, fi++, moved += v->block;
		}
		if (ui == first)
			break;
		if (!FlushFileBuffers(v->h)) {
			bat_ok = 0; /* BAT を変えない (写した先はもう使わない) */
			nold -= ui - first;
			break;
		}
		for (uint64_t k = first; k < ui; k++) {
			v->bat[u[k][1]] = (u[k][0] / MB) << 20 | ST_FULLY_PRESENT;
			mark_bat(v, u[k][1]);
		}
		if (commit_bat(v, 1) < 0)
			bat_ok = 0;
	}
	uint64_t end = v->meta_end;
	for (uint64_t b = 0; b < blocks; b++) {
		uint64_t e = v->bat[b + b / v->chunk];
		if ((e & 7) == ST_FULLY_PRESENT && (e >> 20) * MB + v->block > end)
			end = (e >> 20) * MB + v->block;
	}
	end = (end + MB - 1) & ~(MB - 1);
	if (bat_ok && end < v->file_size) {
		FILE_END_OF_FILE_INFO eof;
		eof.EndOfFile.QuadPart = (LONGLONG)end;
		if (SetFileInformationByHandle(v->h, FileEndOfFileInfo, &eof, sizeof eof))
			v->file_end = v->file_size = end;
	}
	/* 残った空きと、写す前の場所のうち、ファイルの中にあるものを空いた場所に戻す */
	for (uint64_t k = fi; k < nf; k++)
		if (f[k] + v->block <= v->file_end)
			slot_push(v, f[k]);
	for (uint64_t k = 0; bat_ok && k < nold; k++)
		if (old[k] + v->block <= v->file_end) {
			if (v->sparse)
				punch(v, old[k], v->block);
			slot_push(v, old[k]);
		}
	if (moved || v->file_size != before)
		lkr_log("%s: VHDX を詰めました (%llu MB コピーし、ファイル %llu MB → %llu MB%s)", v->path,
			(unsigned long long)(moved / MB), (unsigned long long)(before / MB), (unsigned long long)(v->file_size / MB),
			copy_ok && bat_ok ? "" : "。途中で失敗しました");
	free(u), free(f), free(old), free(buf);
}
/* 開いている VHDX をディスクまで書く (ydkd が終わる前。sync の後)。BAT は書き込みのたびに書いてあるので、まだの
 * ものがあれば書いてフラッシュする。空いた場所が多ければ詰めて切り詰める */
void vhdx_flush_all(void)
{
	for (int i = 0; i < nopen; i++) {
		struct vhdx *v = opened[i];
		if (v->ro)
			continue;
		AcquireSRWLockExclusive(&v->lock);
		compact(v);
		if (commit_bat(v, 1) < 0)
			lkr_log("%s: VHDX の BAT を書き残せません", v->path);
		ReleaseSRWLockExclusive(&v->lock);
	}
}

struct lkl_dev_blk_ops vhdx_blk_ops = {
	.get_capacity = vhdx_capacity,
	.request = vhdx_request,
	.discard = vhdx_discard,
};
