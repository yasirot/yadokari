/*
 * hostfs のホスト側 (patches/lkl/0007): Windows のドライブを /mnt/c などに見せる。
 *
 * カーネル側は UML の hostfs (fs/hostfs) をそのまま使い、ホストの操作 (struct lkl_hostfs_ops) をここで
 * Win32 API で実装する。操作は LKL の CPU を持ったまま呼ばれる (LKL の CPU が複数なら同時にも呼ばれる)。
 *
 * - パス: hostfs は「マウント時のホストのディレクトリ + マウントの中のパス」を '/' でつないで渡す
 *   (先頭に '/' が付き、つなぎ目は '//' になる。例 "/C://Users/x")。"\\?\C:\Users\x" に直す
 * - 名前: Linux の名前のうち Windows で使えない文字 (\ : * ? " < > | と 1〜31) は U+F000 + 文字に置き換え、
 *   ディレクトリを読むときに戻す (WSL と同じ)。大文字と小文字は区別しない (Windows のまま)
 * - 属性: 持ち主は root、モードは 0777 (WSL の既定と同じ。読み取り専用の属性のファイルは書き込みの
 *   許可を外す)。inode 番号は NTFS の FileId、デバイスはボリュームのシリアル番号
 * - シンボリックリンク: 作るときは WSL / Cygwin と同じ LX_SYMLINK の再解析ポイント (Linux のパスを
 *   そのまま持つ。特権が要らない)。Windows のシンボリックリンクとジャンクションも読める
 *   ("C:\x" は /mnt/c/x に直す)
 * - 削除と名前の変更は POSIX の意味 (開いているファイルも消せる、置き換えられる) で行う
 */
#include <windows.h>
#include <winioctl.h>
#include <stddef.h>
#include <stdio.h>
#include <wchar.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include <lkl/asm/host_hostfs.h> /* struct lkl_hostfs_ops (パッチ 0007 が asm/host_ops.h から分けたもの) */
#include "boot.h"
#include "../runtime/runtime.h"
#include "../lkp.h"

/* --- Linux の値 ------------------------------------------------------------- */
#define LX_EPERM 1
#define LX_ENOENT 2
#define LX_EIO 5
#define LX_EBADF 9
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EBUSY 16
#define LX_EEXIST 17
#define LX_EXDEV 18
#define LX_ENOTDIR 20
#define LX_EISDIR 21
#define LX_EINVAL 22
#define LX_EMFILE 24
#define LX_ENOSPC 28
#define LX_EROFS 30
#define LX_ENAMETOOLONG 36
#define LX_ENOTEMPTY 39
#define LX_ELOOP 40
#define LX_EOPNOTSUPP 95

#define LX_S_IFLNK 0120000
#define LX_S_IFREG 0100000
#define LX_S_IFDIR 0040000
#define LX_DT_DIR 4
#define LX_DT_REG 8
#define LX_DT_LNK 10
#define LX_RENAME_NOREPLACE 1
#define LX_RENAME_EXCHANGE 2

/* --- Windows の定義 (mingw のヘッダは版によって無いので自前で) -------------------------- */
#define TAG_LX_SYMLINK 0xA000001Du
#define TAG_SYMLINK 0xA000000Cu
#define TAG_MOUNT_POINT 0xA0000003u
#define SYMLINK_FLAG_RELATIVE 1

struct reparse_buf {
	ULONG tag;
	USHORT len;
	USHORT reserved;
	union {
		struct {
			USHORT subst_off, subst_len, print_off, print_len;
			ULONG flags;
			WCHAR path[1];
		} symlink;
		struct {
			USHORT subst_off, subst_len, print_off, print_len;
			WCHAR path[1];
		} mount;
		struct {
			ULONG version; /* 2 */
			char target[1];
		} lx;
	};
};
#define REPARSE_MAX (16 * 1024)

struct disposition_ex {
	DWORD flags;
};
#define DISP_DELETE 0x1
#define DISP_POSIX 0x2
#define DISP_IGNORE_READONLY 0x10
#define CLASS_DISPOSITION_EX ((FILE_INFO_BY_HANDLE_CLASS)21) /* FileDispositionInfoEx */
#define CLASS_RENAME_EX ((FILE_INFO_BY_HANDLE_CLASS)22)      /* FileRenameInfoEx */
#define RENAME_REPLACE 0x1
#define RENAME_POSIX 0x2
#define RENAME_IGNORE_READONLY 0x40

/* FileIdBothDirectoryInfo の1件 */
struct dir_info {
	DWORD next;
	DWORD index;
	LARGE_INTEGER ctime, atime, wtime, chtime, eof, alloc;
	DWORD attrs;
	DWORD name_len;
	DWORD ea_size; /* 再解析ポイントなら、そのタグ */
	CCHAR short_len;
	WCHAR short_name[12];
	LARGE_INTEGER file_id;
	WCHAR name[1];
};
#define CLASS_ID_BOTH_DIR ((FILE_INFO_BY_HANDLE_CLASS)10)         /* FileIdBothDirectoryInfo */
#define CLASS_ID_BOTH_DIR_RESTART ((FILE_INFO_BY_HANDLE_CLASS)11) /* FileIdBothDirectoryRestartInfo */

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
/* ドライブのマウント先 (boot.c と同じ)。Windows の絶対パスのリンク先をこの下に直す */
#define MNT_BASE "/mnt/"

/* --- エラー ------------------------------------------------------------------- */
static int lx_err(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
	case ERROR_INVALID_NAME:
	case ERROR_BAD_NETPATH:
	case ERROR_BAD_PATHNAME:
	case ERROR_INVALID_DRIVE:
		return -LX_ENOENT;
	case ERROR_ACCESS_DENIED:
	case ERROR_CANT_ACCESS_FILE:
	case ERROR_SHARING_VIOLATION:
	case ERROR_LOCK_VIOLATION:
	case ERROR_DELETE_PENDING:
		return -LX_EACCES;
	case ERROR_USER_MAPPED_FILE: /* 写している (h_map の区画) ファイルを小さく切り詰める */
		return -LX_EBUSY;
	case ERROR_PRIVILEGE_NOT_HELD:
		return -LX_EPERM;
	case ERROR_FILE_EXISTS:
	case ERROR_ALREADY_EXISTS:
		return -LX_EEXIST;
	case ERROR_DIR_NOT_EMPTY:
		return -LX_ENOTEMPTY;
	case ERROR_DIRECTORY:
		return -LX_ENOTDIR;
	case ERROR_NOT_SAME_DEVICE:
		return -LX_EXDEV;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
		return -LX_ENOSPC;
	case ERROR_WRITE_PROTECT:
		return -LX_EROFS;
	case ERROR_FILENAME_EXCED_RANGE:
		return -LX_ENAMETOOLONG;
	case ERROR_NOT_SUPPORTED:
	case ERROR_INVALID_FUNCTION:
		return -LX_EOPNOTSUPP;
	case ERROR_NOT_ENOUGH_MEMORY:
	case ERROR_OUTOFMEMORY:
		return -LX_ENOMEM;
	case ERROR_TOO_MANY_OPEN_FILES:
		return -LX_EMFILE;
	case ERROR_CANT_RESOLVE_FILENAME:
		return -LX_ELOOP;
	case ERROR_BUSY:
		return -LX_EBUSY;
	}
	return -LX_EIO;
}
#define LASTERR() lx_err(GetLastError())

/* --- パスと名前の変換 ----------------------------------------------------------- */
#define WPATH_MAX (4096 + 16)

static int escaped(unsigned c)
{
	return (c >= 1 && c < 32) || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
	       c == '<' || c == '>' || c == '|';
}

/* UTF-8 の1文字を読む。不正なら -1 */
static int utf8_next(const unsigned char **ps, unsigned *cp)
{
	const unsigned char *s = *ps;
	unsigned c = s[0], n, v;
	if (c < 0x80) {
		*cp = c;
		*ps = s + 1;
		return 0;
	}
	if ((c & 0xe0) == 0xc0)
		n = 1, v = c & 0x1f;
	else if ((c & 0xf0) == 0xe0)
		n = 2, v = c & 0x0f;
	else if ((c & 0xf8) == 0xf0)
		n = 3, v = c & 0x07;
	else
		return -1;
	for (unsigned i = 1; i <= n; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return -1;
		v = (v << 6) | (s[i] & 0x3f);
	}
	if (v > 0x10ffff || (v >= 0xd800 && v < 0xe000))
		return -1;
	*cp = v;
	*ps = s + n + 1;
	return 0;
}

/*
 * hostfs のパス ("/C://Users/x"、"/C:/"、"/C:") を "\\?\C:\Users\x" にする。成功なら 0。
 * 連続した '/' は1つにする。ドライブより後の名前は escaped() の文字を置き換える
 */
static int wpath(const char *p, WCHAR *out)
{
	while (*p == '/')
		p++;
	if (!((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z' && p[1] == ':'))
		return -LX_ENOENT;
	int n = 0;
	out[n++] = L'\\', out[n++] = L'\\', out[n++] = L'?', out[n++] = L'\\';
	out[n++] = (WCHAR)(p[0] & ~0x20);
	out[n++] = L':';
	out[n++] = L'\\';
	const unsigned char *s = (const unsigned char *)p + 2;
	while (*s) {
		if (*s == '/') {
			while (*s == '/')
				s++;
			if (*s && out[n - 1] != L'\\')
				out[n++] = L'\\';
			continue;
		}
		unsigned c;
		if (utf8_next(&s, &c) < 0)
			return -LX_EINVAL;
		if (n >= WPATH_MAX - 3)
			return -LX_ENAMETOOLONG;
		if (escaped(c))
			c += 0xf000;
		if (c >= 0x10000) {
			c -= 0x10000;
			out[n++] = (WCHAR)(0xd800 + (c >> 10));
			out[n++] = (WCHAR)(0xdc00 + (c & 0x3ff));
		} else {
			out[n++] = (WCHAR)c;
		}
	}
	out[n] = 0;
	/* "." と ".." の部分は断る (マウントの data は Linux の root が好きに書ける。hostfs は普通は解決済みの名前を渡す) */
	for (const WCHAR *c = out + 7; *c; c++)
		if (c[-1] == L'\\' && c[0] == L'.' && (c[1] == 0 || c[1] == L'\\' || (c[1] == L'.' && (c[2] == 0 || c[2] == L'\\'))))
			return -LX_ENOENT;
	return 0;
}

/* UTF-16 (len 文字) を UTF-8 にする。unesc なら U+F000 + 文字を戻す。書いたバイト数 (NUL を除く) */
static int to_utf8(const WCHAR *w, int len, char *out, int size, int unesc)
{
	int n = 0;
	for (int i = 0; i < len; i++) {
		unsigned c = w[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < len && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (w[i + 1] - 0xdc00);
			i++;
		} else if (c >= 0xd800 && c < 0xe000) {
			c = 0xfffd;
		}
		if (unesc && c >= 0xf000 && c < 0xf080 && escaped(c - 0xf000))
			c -= 0xf000;
		char b[4];
		int k;
		if (c < 0x80)
			b[0] = (char)c, k = 1;
		else if (c < 0x800)
			b[0] = (char)(0xc0 | (c >> 6)), b[1] = (char)(0x80 | (c & 0x3f)), k = 2;
		else if (c < 0x10000)
			b[0] = (char)(0xe0 | (c >> 12)), b[1] = (char)(0x80 | ((c >> 6) & 0x3f)),
			b[2] = (char)(0x80 | (c & 0x3f)), k = 3;
		else
			b[0] = (char)(0xf0 | (c >> 18)), b[1] = (char)(0x80 | ((c >> 12) & 0x3f)),
			b[2] = (char)(0x80 | ((c >> 6) & 0x3f)), b[3] = (char)(0x80 | (c & 0x3f)), k = 4;
		if (n + k >= size)
			break;
		memcpy(out + n, b, k);
		n += k;
	}
	if (size > 0)
		out[n] = 0;
	return n;
}

/* --- 開いているファイル (fd → HANDLE) ------------------------------------------- */
static HANDLE *fds;
static unsigned char *fdmeta; /* 1: そのファイルがメタデータを使う。上のビットは持ち主の区分 + 1 (守りの apply_owner) */
static unsigned long long *fdend; /* この fd で知っているファイルの大きさ (h_write が末尾より先に書くかを見る) */
static WCHAR **fdpath;            /* 読むだけの再利用候補のパス (NULL ならキャッシュしない) */
static struct lkl_hostfs_stat *fdst;
static unsigned char *fdhas_st;
static unsigned long *fdgen; /* fdpath を決めたときの cache_gen (h_close でキャッシュに戻せるか) */
static int nfds;
static SRWLOCK fd_lock = SRWLOCK_INIT;

/*
 * h_replace で置き換えた古いハンドル。LKL の CPU が複数だと、ほかの CPU がまだ fd_get で写したそのハンドルで読み書きして
 * いるかもしれない (カーネルの hostfs は読み書きで i ノードのロックを取らない)。すぐ閉じると、使い回されたハンドルの値で
 * 別のファイルを読み書きしうるので、その fd を閉じるとき (h_close。もう誰も使わない) まで残す。fd_lock で守る
 */
struct fd_retired {
	int fd;
	HANDLE h;
	struct fd_retired *next;
};
static struct fd_retired *fd_retired;

/*
 * 読むだけのハンドルの短いキャッシュ (最大 32 個・TTL 250ms)。同じファイルを短時間に何度も
 * open/stat/close する作業 (辞書やヘッダの繰り返し読み込み) で、CreateFileW / GetFinalPathNameByHandleW /
 * CloseHandle を省く。check_handle を通った正規パス (非シンボリックリンク・非メタデータ) だけを入れ、
 * 書き込み・削除・名前変更・属性変更・規則追加の前にはすべて閉じて空にする。
 */
#define RO_CACHE_MAX 64
#define RO_CACHE_PATH_MAX 1024
#define RO_CACHE_TTL_MS 250

struct ro_ent {
	HANDLE h;
	WCHAR path[RO_CACHE_PATH_MAX];
	size_t plen;
	int owner;
	int has_st;
	struct lkl_hostfs_stat st;
	ULONGLONG tick;
	unsigned long long seq;
};
static struct ro_ent ro_cache[RO_CACHE_MAX];
static unsigned long long ro_seq;
static int ro_count;
static volatile int ro_cached;
static SRWLOCK ro_lock = SRWLOCK_INIT;

static int stat_handle(HANDLE h, struct lkl_hostfs_stat *st, int meta);
static void apply_owner(struct lkl_hostfs_stat *st, int owner);

/*
 * 2 つのキャッシュ (上の読むだけのハンドルと、下のディレクトリ一覧) の世代。書き換える操作は、始める前 (cache_change_begin)
 * と終えた後 (cache_change_end) に進め、その間は cache_busy を立てる。キャッシュに入れる側は、元の情報を読む前に世代を
 * 覚え (cache_gen_now)、入れるときにキャッシュのロックの下で変わっていないかを見る (cache_still)。LKL の CPU が複数だと、
 * ほかの CPU が書き換える前に読んだ古い情報を、書き換えの後にキャッシュに入れ直しうる。読むだけの fd を閉じるときに戻す stat
 * も、開いた後に別の fd で書いていれば古いので入れない
 */
static unsigned long cache_gen;
static long cache_busy;

static unsigned long cache_gen_now(void)
{
	return __atomic_load_n(&cache_gen, __ATOMIC_SEQ_CST);
}

static int cache_still(unsigned long g)
{
	return !__atomic_load_n(&cache_busy, __ATOMIC_SEQ_CST) && __atomic_load_n(&cache_gen, __ATOMIC_SEQ_CST) == g;
}

/*
 * ディレクトリ一覧の短い負キャッシュ (最大 32 ディレクトリ・各最大 128 項目・TTL 250ms)。
 * 同じディレクトリ内の存在しないファイルへの繰り返し open/stat (ENOENT 探索) で
 * GetFileInformationByName を毎回呼ばずに済ませる。存在しない名前だけ -ENOENT を返し、
 * 存在する名前や 8.3 短縮名・メタデータ下は従来どおり h_stat_win を通す。名前空間を変更する
 * 操作と規則変更の前には空にする。
 */
#define DIR_CACHE_MAX 32
#define DIR_CACHE_MAX_ENTS 128
#define DIR_CACHE_PATH_MAX 1024
#define DIR_CACHE_TTL_MS 250

struct dir_name {
	unsigned hash;
	WCHAR *s;
	int len;
};

struct dir_ent {
	WCHAR dir[DIR_CACHE_PATH_MAX];
	size_t dlen;
	struct dir_name *names;
	int n;
	ULONGLONG tick;
	unsigned long long seq;
};
static struct dir_ent dir_cache[DIR_CACHE_MAX];
static unsigned long long dir_seq;
static int dir_count;
static volatile int dir_cached;
static SRWLOCK dir_lock = SRWLOCK_INIT;

static unsigned wname_hash(const WCHAR *s, int len)
{
	unsigned h = 2166136261u;
	for (int i = 0; i < len; i++) {
		WCHAR c = s[i];
		if (c >= L'A' && c <= L'Z')
			c += 32;
		h = (h ^ (unsigned)c) * 16777619u;
	}
	return h;
}

static void dir_ent_clear(struct dir_ent *e)
{
	if (e->names) {
		for (int i = 0; i < e->n; i++)
			free(e->names[i].s);
		free(e->names);
		e->names = NULL;
	}
	e->n = 0;
	e->dlen = 0;
}

/*
 * 入っていなければロックを取らない。入れる側は、先に数 (dir_cached / ro_cached) を立ててから cache_still を見るので、
 * cache_change_begin が世代を進めた後にここで 0 を読めば、入れる側は必ず世代の変化を見て入れるのをやめる
 */
static void dir_cache_flush(void)
{
	if (!__atomic_load_n(&dir_cached, __ATOMIC_SEQ_CST))
		return;
	AcquireSRWLockExclusive(&dir_lock);
	for (int i = 0; i < DIR_CACHE_MAX; i++)
		dir_ent_clear(&dir_cache[i]);
	dir_count = 0;
	__atomic_store_n(&dir_cached, 0, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&dir_lock);
}

static int split_parent_name(const WCHAR *w, size_t wlen, size_t *dlen_out, const WCHAR **name_out, int *nlen_out)
{
	if (wlen <= 7)
		return 0;
	const WCHAR *sl = wcsrchr(w, L'\\');
	if (!sl || sl <= w + 6)
		return 0;
	size_t dlen = (size_t)(sl - w);
	const WCHAR *name = sl + 1;
	size_t nlen = wlen - dlen - 1;
	if (dlen >= DIR_CACHE_PATH_MAX || nlen == 0 || nlen > 260)
		return 0;
	if ((name[0] == L'.' && (nlen == 1 || (nlen == 2 && name[1] == L'.'))) || wcschr(name, L'~'))
		return 0;
	*dlen_out = dlen;
	*name_out = name;
	*nlen_out = (int)nlen;
	return 1;
}

static int dir_cache_is_absent(const WCHAR *w, size_t wlen)
{
	if (!__atomic_load_n(&dir_cached, __ATOMIC_ACQUIRE))
		return 0;
	size_t dlen;
	const WCHAR *name;
	int nlen;
	if (!split_parent_name(w, wlen, &dlen, &name, &nlen))
		return 0;
	unsigned nh = wname_hash(name, nlen);
	int absent = 0;
	AcquireSRWLockExclusive(&dir_lock);
	ULONGLONG now = GetTickCount64();
	for (int i = 0; i < DIR_CACHE_MAX; i++) {
		struct dir_ent *e = &dir_cache[i];
		if (!e->dlen)
			continue;
		if (now - e->tick > DIR_CACHE_TTL_MS) {
			dir_ent_clear(e);
			dir_count--;
			continue;
		}
		if (e->dlen == dlen && CompareStringOrdinal(e->dir, (int)dlen, w, (int)dlen, TRUE) == CSTR_EQUAL) {
			int found = 0;
			for (int j = 0; j < e->n; j++) {
				if (e->names[j].hash == nh && e->names[j].len == nlen &&
				    CompareStringOrdinal(e->names[j].s, nlen, name, nlen, TRUE) == CSTR_EQUAL) {
					found = 1;
					break;
				}
			}
			e->seq = ++dir_seq;
			absent = !found;
			break;
		}
	}
	__atomic_store_n(&dir_cached, dir_count, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&dir_lock);
	return absent;
}

static void dir_cache_populate(const WCHAR *w, size_t wlen)
{
	size_t dlen;
	const WCHAR *name;
	int nlen;
	if (!split_parent_name(w, wlen, &dlen, &name, &nlen) || dlen + 3 >= DIR_CACHE_PATH_MAX)
		return;
	unsigned long gen = cache_gen_now();
	WCHAR pat[DIR_CACHE_PATH_MAX];
	memcpy(pat, w, dlen * sizeof(WCHAR));
	pat[dlen] = L'\\';
	pat[dlen + 1] = L'*';
	pat[dlen + 2] = 0;
	WIN32_FIND_DATAW fd_;
	HANDLE fh = FindFirstFileExW(pat, FindExInfoBasic, &fd_, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
	if (fh == INVALID_HANDLE_VALUE)
		return;
	struct dir_name *names = malloc(DIR_CACHE_MAX_ENTS * sizeof *names);
	if (!names) {
		FindClose(fh);
		return;
	}
	int n = 0, ok = 1;
	do {
		const WCHAR *fn = fd_.cFileName;
		if (fn[0] == L'.' && (fn[1] == 0 || (fn[1] == L'.' && fn[2] == 0)))
			continue;
		if (n == DIR_CACHE_MAX_ENTS) {
			ok = 0;
			break;
		}
		int fl = (int)wcslen(fn);
		WCHAR *cp = malloc((fl + 1) * sizeof(WCHAR));
		if (!cp) {
			ok = 0;
			break;
		}
		memcpy(cp, fn, (fl + 1) * sizeof(WCHAR));
		names[n].hash = wname_hash(cp, fl);
		names[n].s = cp;
		names[n].len = fl;
		n++;
	} while (FindNextFileW(fh, &fd_));
	DWORD le = GetLastError();
	FindClose(fh);
	if (!ok || le != ERROR_NO_MORE_FILES) {
		for (int i = 0; i < n; i++)
			free(names[i].s);
		free(names);
		return;
	}
	AcquireSRWLockExclusive(&dir_lock);
	__atomic_store_n(&dir_cached, dir_count + 1, __ATOMIC_SEQ_CST); /* 上の dir_cache_flush */
	if (!cache_still(gen)) {
		__atomic_store_n(&dir_cached, dir_count, __ATOMIC_RELEASE);
		ReleaseSRWLockExclusive(&dir_lock);
		for (int i = 0; i < n; i++)
			free(names[i].s);
		free(names);
		return;
	}
	ULONGLONG now = GetTickCount64();
	int slot = -1, oldest = 0;
	for (int i = 0; i < DIR_CACHE_MAX; i++) {
		struct dir_ent *e = &dir_cache[i];
		if (e->dlen && now - e->tick > DIR_CACHE_TTL_MS) {
			dir_ent_clear(e);
			dir_count--;
		}
		if (e->dlen == dlen && CompareStringOrdinal(e->dir, (int)dlen, w, (int)dlen, TRUE) == CSTR_EQUAL) {
			slot = i;
			break;
		}
		if (!e->dlen && slot < 0)
			slot = i;
		if (e->dlen && (!dir_cache[oldest].dlen || e->seq < dir_cache[oldest].seq))
			oldest = i;
	}
	if (slot < 0)
		slot = oldest;
	struct dir_ent *dst = &dir_cache[slot];
	if (dst->dlen) {
		dir_ent_clear(dst);
		dir_count--;
	}
	memcpy(dst->dir, w, dlen * sizeof(WCHAR));
	dst->dir[dlen] = 0;
	dst->dlen = dlen;
	dst->names = names;
	dst->n = n;
	dst->tick = now;
	dst->seq = ++dir_seq;
	dir_count++;
	__atomic_store_n(&dir_cached, dir_count, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&dir_lock);
}

static void ro_cache_flush(void)
{
	if (!__atomic_load_n(&ro_cached, __ATOMIC_SEQ_CST))
		return;
	AcquireSRWLockExclusive(&ro_lock);
	for (int i = 0; i < RO_CACHE_MAX; i++) {
		if (ro_cache[i].h) {
			CloseHandle(ro_cache[i].h);
			ro_cache[i].h = NULL;
			ro_cache[i].plen = 0;
			ro_cache[i].has_st = 0;
		}
	}
	ro_count = 0;
	__atomic_store_n(&ro_cached, 0, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&ro_lock);
}

/* 書き換える操作の前後 (上の cache_gen)。dir: ディレクトリ一覧も (名前を増やしたり減らしたりする操作) */
static void cache_change_begin(int dir)
{
	__atomic_add_fetch(&cache_busy, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&cache_gen, 1, __ATOMIC_SEQ_CST);
	ro_cache_flush();
	if (dir)
		dir_cache_flush();
}

static void cache_change_end(void)
{
	__atomic_add_fetch(&cache_gen, 1, __ATOMIC_SEQ_CST);
	__atomic_sub_fetch(&cache_busy, 1, __ATOMIC_SEQ_CST);
}

static HANDLE ro_cache_take(const WCHAR *wp, size_t plen, int *owner, struct lkl_hostfs_stat *st_out, int *has_st_out)
{
	if (plen == 0 || plen >= RO_CACHE_PATH_MAX || !__atomic_load_n(&ro_cached, __ATOMIC_ACQUIRE))
		return NULL;
	HANDLE hit = NULL;
	AcquireSRWLockExclusive(&ro_lock);
	ULONGLONG now = GetTickCount64();
	for (int i = 0; i < RO_CACHE_MAX; i++) {
		struct ro_ent *e = &ro_cache[i];
		if (!e->h)
			continue;
		if (now - e->tick > RO_CACHE_TTL_MS) {
			CloseHandle(e->h);
			e->h = NULL;
			e->plen = 0;
			e->has_st = 0;
			ro_count--;
			continue;
		}
		if (!hit && e->plen == plen && CompareStringOrdinal(e->path, (int)plen, wp, (int)plen, TRUE) == CSTR_EQUAL) {
			hit = e->h;
			*owner = e->owner;
			if (st_out && has_st_out) {
				*has_st_out = e->has_st;
				if (e->has_st)
					*st_out = e->st;
			}
			e->h = NULL;
			e->plen = 0;
			e->has_st = 0;
			ro_count--;
		}
	}
	__atomic_store_n(&ro_cached, ro_count, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&ro_lock);
	return hit;
}

static void ro_cache_put(const WCHAR *wp, size_t plen, HANDLE h, int owner, const struct lkl_hostfs_stat *st, int has_st,
			 unsigned long gen)
{
	if (plen == 0 || plen >= RO_CACHE_PATH_MAX) {
		CloseHandle(h);
		return;
	}
	AcquireSRWLockExclusive(&ro_lock);
	__atomic_store_n(&ro_cached, ro_count + 1, __ATOMIC_SEQ_CST); /* dir_cache_flush の上 */
	if (!cache_still(gen)) {
		__atomic_store_n(&ro_cached, ro_count, __ATOMIC_RELEASE);
		ReleaseSRWLockExclusive(&ro_lock);
		CloseHandle(h);
		return;
	}
	ULONGLONG now = GetTickCount64();
	int slot = -1;
	int oldest = 0;
	for (int i = 0; i < RO_CACHE_MAX; i++) {
		struct ro_ent *e = &ro_cache[i];
		if (e->h && now - e->tick > RO_CACHE_TTL_MS) {
			CloseHandle(e->h);
			e->h = NULL;
			e->plen = 0;
			e->has_st = 0;
			ro_count--;
		}
		if (e->h && e->plen == plen && CompareStringOrdinal(e->path, (int)plen, wp, (int)plen, TRUE) == CSTR_EQUAL) {
			slot = i;
			break;
		}
		if (!e->h && slot < 0)
			slot = i;
		if (e->h && (!ro_cache[oldest].h || e->seq < ro_cache[oldest].seq))
			oldest = i;
	}
	if (slot < 0)
		slot = oldest;
	struct ro_ent *dst = &ro_cache[slot];
	if (dst->h) {
		CloseHandle(dst->h);
		ro_count--;
	}
	dst->h = h;
	memcpy(dst->path, wp, (plen + 1) * sizeof(WCHAR));
	dst->plen = plen;
	dst->owner = owner;
	dst->has_st = has_st;
	if (has_st && st)
		dst->st = *st;
	dst->tick = now;
	dst->seq = ++ro_seq;
	ro_count++;
	__atomic_store_n(&ro_cached, ro_count, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&ro_lock);
}

static int ro_cache_stat(const WCHAR *wp, size_t plen, struct lkl_hostfs_stat *st)
{
	if (plen == 0 || plen >= RO_CACHE_PATH_MAX || !__atomic_load_n(&ro_cached, __ATOMIC_ACQUIRE))
		return 0;
	int ok = 0;
	AcquireSRWLockExclusive(&ro_lock);
	ULONGLONG now = GetTickCount64();
	for (int i = 0; i < RO_CACHE_MAX; i++) {
		struct ro_ent *e = &ro_cache[i];
		if (!e->h)
			continue;
		if (now - e->tick > RO_CACHE_TTL_MS) {
			CloseHandle(e->h);
			e->h = NULL;
			e->plen = 0;
			e->has_st = 0;
			ro_count--;
			continue;
		}
		if (e->plen == plen && CompareStringOrdinal(e->path, (int)plen, wp, (int)plen, TRUE) == CSTR_EQUAL) {
			if (!e->has_st) {
				if (stat_handle(e->h, &e->st, 0) == 0) {
					apply_owner(&e->st, e->owner);
					e->has_st = 1;
				}
			}
			if (e->has_st) {
				*st = e->st;
				e->seq = ++ro_seq;
				ok = 1;
			}
			break;
		}
	}
	__atomic_store_n(&ro_cached, ro_count, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&ro_lock);
	return ok;
}

static int fd_new(HANDLE h, int meta)
{
	AcquireSRWLockExclusive(&fd_lock);
	int i;
	for (i = 0; i < nfds; i++)
		if (!fds[i])
			break;
	if (i == nfds) {
		int n = nfds ? nfds * 2 : 64;
		HANDLE *a = realloc(fds, n * sizeof *a);
		if (a)
			fds = a;
		unsigned char *b = a ? realloc(fdmeta, n) : NULL;
		if (b)
			fdmeta = b;
		unsigned long long *c = b ? realloc(fdend, n * sizeof *c) : NULL;
		if (c)
			fdend = c;
		WCHAR **d = c ? realloc(fdpath, n * sizeof *d) : NULL;
		if (d)
			fdpath = d;
		struct lkl_hostfs_stat *e = d ? realloc(fdst, n * sizeof *e) : NULL;
		if (e)
			fdst = e;
		unsigned char *f = e ? realloc(fdhas_st, n) : NULL;
		if (f)
			fdhas_st = f;
		unsigned long *g = f ? realloc(fdgen, n * sizeof *g) : NULL;
		if (g)
			fdgen = g;
		if (!g) {
			ReleaseSRWLockExclusive(&fd_lock);
			CloseHandle(h);
			return -LX_ENOMEM;
		}
		memset(a + nfds, 0, (n - nfds) * sizeof *a);
		memset(b + nfds, 0, n - nfds);
		memset(d + nfds, 0, (n - nfds) * sizeof *d);
		memset(f + nfds, 0, n - nfds);
		nfds = n;
	}
	fds[i] = h;
	fdmeta[i] = (unsigned char)meta;
	fdend[i] = 0;
	fdpath[i] = NULL;
	fdhas_st[i] = 0;
	ReleaseSRWLockExclusive(&fd_lock);
	return i;
}

static void fd_set_ro(int fd, const WCHAR *wp, size_t plen, const struct lkl_hostfs_stat *st, int has_st,
		      unsigned long gen)
{
	if (plen == 0 || plen >= RO_CACHE_PATH_MAX)
		return;
	WCHAR *cp = malloc((plen + 1) * sizeof(WCHAR));
	if (!cp)
		return;
	memcpy(cp, wp, (plen + 1) * sizeof(WCHAR));
	AcquireSRWLockExclusive(&fd_lock);
	if (fd >= 0 && fd < nfds && fds[fd]) {
		free(fdpath[fd]);
		fdpath[fd] = cp;
		fdgen[fd] = gen;
		fdhas_st[fd] = (unsigned char)(has_st != 0);
		if (has_st && st)
			fdst[fd] = *st;
		cp = NULL;
	}
	ReleaseSRWLockExclusive(&fd_lock);
	free(cp);
}

static unsigned long long fd_end(int fd)
{
	AcquireSRWLockShared(&fd_lock);
	unsigned long long e = fd >= 0 && fd < nfds ? fdend[fd] : 0;
	ReleaseSRWLockShared(&fd_lock);
	return e;
}

static void fd_set_end(int fd, unsigned long long e)
{
	AcquireSRWLockShared(&fd_lock);
	if (fd >= 0 && fd < nfds)
		fdend[fd] = e;
	ReleaseSRWLockShared(&fd_lock);
}

/*
 * NTFS は、スパースでないファイルの末尾より先に書くと、間を 0 で埋めてから書く。truncate -s 256G したファイルに
 * mkfs.ext4 すると、末尾近くへの 1 回の WriteFile が 256GB を埋め終わるまで返らず、その間 LKL 全体が止まって
 * 終了も受け付けなかった。Linux の穴と同じにするため、間ができるときは先にスパースにする (FAT などでできなければ
 * そのまま)。今の大きさを返す
 */
static unsigned long long sparse_before_gap(HANDLE h, unsigned long long start)
{
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz))
		return start;
	if (start > (unsigned long long)sz.QuadPart) {
		DWORD n;
		DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &n, NULL);
	}
	return (unsigned long long)sz.QuadPart;
}

static int fd_flags(int fd)
{
	AcquireSRWLockShared(&fd_lock);
	int m = fd >= 0 && fd < nfds && fds[fd] ? fdmeta[fd] : 0;
	ReleaseSRWLockShared(&fd_lock);
	return m;
}

static int fd_meta(int fd)
{
	return fd_flags(fd) & 1;
}

static HANDLE fd_get(int fd)
{
	AcquireSRWLockShared(&fd_lock);
	HANDLE h = fd >= 0 && fd < nfds ? fds[fd] : NULL;
	ReleaseSRWLockShared(&fd_lock);
	return h;
}

/* 分けたときのカーネル側 (下の「分けたとき」) */
static long long hf_call(int op, const long long *a, int na, const char *p1, const char *p2, const void *x, unsigned xl,
			 void *out, unsigned outcap, unsigned *outlen, long long *h);
static int r_stat_path(const char *path, struct lkl_hostfs_stat *st);
static int r_open(int op, const char *path, const long long *a, int na);
static void *r_opendir(const char *path, int *err);
static int r_setattr(const char *path, struct lkl_hostfs_iattr *a, int fd);
static int r_readlink(const char *path, char *buf, int size);
static int r_statfs(const char *path, struct lkl_hostfs_statfs *st);
enum { HF_STAT = 1, HF_OPEN, HF_CREATE, HF_OPENDIR, HF_SETATTR, HF_SYMLINK, HF_READLINK, HF_UNLINK, HF_RMDIR,
       HF_MKDIR, HF_MKNOD, HF_LINK, HF_RENAME, HF_STATFS };
#define HF_OP 0x100 /* BK_HOSTFS (src/split.h) */

/* --- メタデータ (持ち主、モード、デバイスファイル) ---------------------------------------- */
/*
 * hostfs を / にするとき (ydkd のイメージにディレクトリを渡す) と、環境変数 YDK_HOSTFS_META に書いたディレクトリ
 * の下では、Linux の持ち主・モード・デバイスファイルを NTFS の拡張属性に持つ。名前と形は WSL の DrvFs の
 * metadata と同じ: $LXUID / $LXGID / $LXMOD (u32。種類のビットも) / $LXDEV (u32 の major、minor)。FIFO、
 * ソケット、デバイスファイルは中身の無い普通のファイルで、種類は $LXMOD が持つ。新しいディレクトリは大文字と
 * 小文字を区別する (できれば)
 */
#define LX_S_IFMT 0170000
#define LX_S_IFCHR 0020000
#define LX_S_IFBLK 0060000
#define LX_S_IFIFO 0010000
#define LX_S_IFSOCK 0140000
#define META_DIRS 8
static WCHAR *meta_dirs[META_DIRS];
static int nmeta;

struct meta {
	int has_uid, has_gid, has_mode, has_dev;
	unsigned uid, gid, mode, major, minor;
};

struct iosb {
	union {
		LONG status;
		void *p;
	};
	ULONG_PTR info;
};
typedef LONG(NTAPI *ea_query_fn)(HANDLE, struct iosb *, void *, ULONG, BOOLEAN, void *, ULONG, ULONG *, BOOLEAN);
typedef LONG(NTAPI *ea_set_fn)(HANDLE, struct iosb *, void *, ULONG);
static ea_query_fn ea_query;
static ea_set_fn ea_set;

static int wpath(const char *p, WCHAR *out);

/* Windows のパス ("D:\x\y") のディレクトリの下でメタデータを使う */
void hostfs_add_meta_dir(const char *dir)
{
	if (nmeta == META_DIRS)
		return;
	if (!ea_query) {
		HMODULE nt = GetModuleHandleW(L"ntdll.dll");
		ea_query = (ea_query_fn)(void *)GetProcAddress(nt, "NtQueryEaFile");
		ea_set = (ea_set_fn)(void *)GetProcAddress(nt, "NtSetEaFile");
	}
	char p[WPATH_MAX];
	snprintf(p, sizeof p, "/%s", dir);
	for (char *c = p; *c; c++)
		if (*c == '\\')
			*c = '/';
	WCHAR *w = malloc(WPATH_MAX * sizeof(WCHAR));
	if (!w || wpath(p, w) < 0) {
		free(w);
		return;
	}
	size_t n = wcslen(w);
	while (n > 7 && w[n - 1] == L'\\')
		w[--n] = 0;
	meta_dirs[nmeta++] = w;
}

static int is_meta(const WCHAR *w)
{
	for (int i = 0; i < nmeta; i++) {
		size_t n = wcslen(meta_dirs[i]);
		if (!_wcsnicmp(w, meta_dirs[i], n) && (w[n] == 0 || w[n] == L'\\'))
			return 1;
	}
	return 0;
}

static void meta_read(HANDLE h, struct meta *m)
{
	memset(m, 0, sizeof *m);
	if (!ea_query)
		return;
	unsigned char buf[1024];
	struct iosb io;
	if (ea_query(h, &io, buf, sizeof buf, FALSE, NULL, 0, NULL, TRUE) < 0)
		return;
	for (unsigned off = 0;;) {
		const unsigned char *e = buf + off;
		ULONG next = *(const ULONG *)e;
		UCHAR nl = e[5];
		USHORT vl = *(const USHORT *)(e + 6);
		const char *name = (const char *)e + 8;
		const unsigned char *v = e + 8 + nl + 1;
		if (vl >= 4) {
			unsigned x = *(const unsigned *)v;
			if (nl == 6 && !_strnicmp(name, "$LXUID", 6))
				m->has_uid = 1, m->uid = x;
			else if (nl == 6 && !_strnicmp(name, "$LXGID", 6))
				m->has_gid = 1, m->gid = x;
			else if (nl == 6 && !_strnicmp(name, "$LXMOD", 6))
				m->has_mode = 1, m->mode = x;
			else if (nl == 6 && !_strnicmp(name, "$LXDEV", 6) && vl >= 8)
				m->has_dev = 1, m->major = x, m->minor = *(const unsigned *)(v + 4);
		}
		if (!next || off + next >= sizeof buf)
			break;
		off += next;
	}
}

/* m のうち has_* の立っているものを書く */
static int meta_write(HANDLE h, const struct meta *m)
{
	if (!ea_set)
		return -LX_EOPNOTSUPP;
	unsigned char buf[256];
	unsigned off = 0, last = 0;
	struct {
		int on;
		const char *name;
		unsigned v[2];
		int n;
	} f[4] = {{m->has_uid, "$LXUID", {m->uid}, 4},
		  {m->has_gid, "$LXGID", {m->gid}, 4},
		  {m->has_mode, "$LXMOD", {m->mode}, 4},
		  {m->has_dev, "$LXDEV", {m->major, m->minor}, 8}};
	for (int i = 0; i < 4; i++) {
		if (!f[i].on)
			continue;
		unsigned char *e = buf + off;
		memset(e, 0, 8);
		e[5] = 6;
		*(USHORT *)(e + 6) = (USHORT)f[i].n;
		memcpy(e + 8, f[i].name, 7);
		memcpy(e + 15, f[i].v, f[i].n);
		unsigned size = (8 + 7 + f[i].n + 3) & ~3u;
		last = off;
		*(ULONG *)e = size;
		off += size;
	}
	if (!off)
		return 0;
	*(ULONG *)(buf + last) = 0;
	struct iosb io;
	LONG st = ea_set(h, &io, buf, off);
	return st == (LONG)0xC0000022 /* STATUS_ACCESS_DENIED */ ? -LX_EACCES : st < 0 ? -LX_EIO : 0;
}

static void meta_apply(struct lkl_hostfs_stat *st, const struct meta *m)
{
	if (m->has_uid)
		st->uid = m->uid;
	if (m->has_gid)
		st->gid = m->gid;
	if (m->has_mode && (st->mode & LX_S_IFMT) != LX_S_IFLNK) {
		unsigned t = m->mode & LX_S_IFMT;
		if ((st->mode & LX_S_IFMT) == LX_S_IFREG &&
		    (t == LX_S_IFCHR || t == LX_S_IFBLK || t == LX_S_IFIFO || t == LX_S_IFSOCK))
			st->mode = m->mode;
		else
			st->mode = (st->mode & LX_S_IFMT) | (m->mode & 07777);
	}
	if (m->has_dev)
		st->rdev_major = m->major, st->rdev_minor = m->minor;
}

/* 新しく作ったファイルやディレクトリに、モード (種類のビットも) とデバイス番号を書く */
static void meta_init(const WCHAR *w, unsigned mode, unsigned major, unsigned minor)
{
	HANDLE h = CreateFileW(w, FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING,
			       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	struct meta m = {0};
	m.has_mode = 1, m.mode = mode;
	if ((mode & LX_S_IFMT) == LX_S_IFCHR || (mode & LX_S_IFMT) == LX_S_IFBLK)
		m.has_dev = 1, m.major = major, m.minor = minor;
	meta_write(h, &m);
	if ((mode & LX_S_IFMT) == LX_S_IFDIR) {
		/* FileCaseSensitiveInfo (71)。空のディレクトリにだけ付けられる。できなければ区別しないまま */
		ULONG cs = 1;
		SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)71, &cs, sizeof cs);
	}
	CloseHandle(h);
}

/* --- セキュリティ (docs/security.md の hostfs)------------------------------------------------
 * Linux の root もマウントをし直せるので、規則はマウントのオプションではなく、ここ (ホスト側の各操作) で守らせる。
 * - 規則は Windows のパスの前方一致 (区切りの境目で。大文字と小文字は区別しない)。いちばん長く一致したものを使う。
 *   規則のパスは起動のときに GetFinalPathNameByHandleW で正規化しておく (8.3 の名前、ジャンクション、subst)
 * - 既にあるものを開く操作は、開いたハンドルの本当のパスで照らす。作る操作 (create、mkdir、mknod、symlink、link と
 *   rename の行き先) は、親ディレクトリのハンドルの本当のパスに名前を足して照らす。Linux の symlink は LX_SYMLINK
 *   (Windows はたどらない) で、使えない文字は U+F000 に逃がす (代替データストリームにならない) ので、Linux の側から
 *   Windows にたどらせる口は無い
 * - 持ち主とモードもパスで決める: ふつうは既定のユーザー (uid / gid) で umask を当てる (既定 077。乗っ取られた www-data
 *   からユーザーのファイルを読めないように)。GPU の部品は root の 0555、状態のフォルダは ydkg (1000) の 0700
 * - 許可の一覧 (ydk.conf の share。hostfs_share): あれば、規則の当たらない場所は共有したものの中だけを見せ、ほかは断る。
 *   規則 (断る場所とその例外、GPU の部品) は共有より強い (共有で断る場所を開けられない)。共有の祖先とドライブの
 *   ルートは、たどる (stat) ことだけ許す
 */
static struct hrule {
	WCHAR *path;
	size_t len;
	int pol, owner, partial; /* partial: 区切りの境目でなくても一致 (Xauthority- で始まる名前) */
} hrules[128];
static int nhrules, hrule_lost;
static struct share {
	WCHAR *path;
	size_t len;
	int ro;
} shares[32];
static int nshares, share_mode;
static unsigned def_uid = 1000, def_gid = 1000, def_umask = 077;
static SRWLOCK hrule_lock = SRWLOCK_INIT;

/* 照らした結果: pol は HOSTFS_RW / RO / DENY、owner は HOSTFS_OWNER_* */
struct hdec {
	int pol, owner;
};

void hostfs_set_owner(unsigned uid, unsigned gid, unsigned umask)
{
	def_uid = uid, def_gid = gid, def_umask = umask & 0777;
}

/* 本当のパス ("\\?\C:\...")。ディレクトリでもよい。たどる (リンクの先のパス) */
static int final_of(HANDLE h, WCHAR *out, DWORD n)
{
	DWORD k = GetFinalPathNameByHandleW(h, out, n, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	return k && k < n ? (int)k : -1;
}

/*
 * 規則のパスを本当のパスの形 ("\\?\C:\...") にする (malloc)。exists が非 NULL なら、そのものがあるかを返す
 */
static WCHAR *norm_path(const WCHAR *win, int *exists)
{
	WCHAR full[WPATH_MAX], fin[WPATH_MAX];
	if (exists)
		*exists = 0;
	if (!GetFullPathNameW(win, WPATH_MAX, full, NULL))
		return NULL;
	WCHAR *src = full;
	/* あれば開いて正規化する。無ければ親を正規化して名前を足す (まだ作られていないファイル、名前の前方一致) */
	HANDLE h = CreateFileW(full, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h != INVALID_HANDLE_VALUE) {
		if (final_of(h, fin, WPATH_MAX) > 0)
			src = fin;
		CloseHandle(h);
		if (exists)
			*exists = 1;
	} else {
		WCHAR *sl = wcsrchr(full, L'\\');
		if (sl && sl > full) {
			*sl = 0;
			h = CreateFileW(full, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
			*sl = L'\\';
			if (h != INVALID_HANDLE_VALUE) {
				int k = final_of(h, fin, WPATH_MAX);
				CloseHandle(h);
				if (k > 0 && k + wcslen(sl) + 1 < WPATH_MAX) {
					wcscat(fin, sl);
					src = fin;
				}
			}
		}
	}
	size_t n = wcslen(src);
	while (n > 7 && src[n - 1] == L'\\')
		n--;
	WCHAR *p = malloc((n + 5) * sizeof(WCHAR));
	if (!p)
		return NULL;
	/* GetFullPathNameW は "C:\..." を返すので、本当のパスと同じ "\\?\" の形にそろえる */
	if (wcsncmp(src, L"\\\\?\\", 4))
		wcscpy(p, L"\\\\?\\"), wcsncat(p, src, n);
	else
		wcsncpy(p, src, n), p[n] = 0;
	return p;
}

/* win が NULL なら、規則を作れなかったことだけを記録する (呼ぶ側がパスを得られなかったとき) */
void hostfs_rule_w(const WCHAR *win, int pol, int owner, int partial)
{
	WCHAR *p = win ? norm_path(win, NULL) : NULL;
	AcquireSRWLockExclusive(&hrule_lock);
	if (!p || nhrules == (int)(sizeof hrules / sizeof hrules[0])) {
		/* 落とした規則が断るものなら、断らずに見せてしまう。起動を止める (hostfs_rules_lost) */
		hrule_lost = 1;
		free(p);
	} else {
		hrules[nhrules].path = p;
		hrules[nhrules].len = wcslen(p);
		hrules[nhrules].pol = pol;
		hrules[nhrules].owner = owner;
		hrules[nhrules].partial = partial;
		nhrules++;
	}
	ReleaseSRWLockExclusive(&hrule_lock);
	cache_change_begin(1);
	cache_change_end();
}

void hostfs_rule(const char *win, int pol, int owner, int partial)
{
	WCHAR w[WPATH_MAX];
	if (!win || !*win)
		return;
	hostfs_rule_w(MultiByteToWideChar(CP_ACP, 0, win, -1, w, WPATH_MAX) ? w : NULL, pol, owner, partial);
}

int hostfs_rules_lost(void)
{
	return hrule_lost;
}

int hostfs_share(const char *win, int ro)
{
	share_mode = 1;
	if (!win)
		return 0; /* share = none: どれも見せない */
	WCHAR w[WPATH_MAX];
	int exists;
	if (!MultiByteToWideChar(CP_UTF8, 0, win, -1, w, WPATH_MAX))
		return -1;
	WCHAR *p = norm_path(w, &exists);
	if (!p || !exists || nshares == (int)(sizeof shares / sizeof shares[0])) {
		/* 無い場所は共有しない (後から作られた別のものを見せない) */
		free(p);
		return -1;
	}
	AcquireSRWLockExclusive(&hrule_lock);
	shares[nshares].path = p;
	shares[nshares].len = wcslen(p);
	shares[nshares].ro = ro;
	nshares++;
	ReleaseSRWLockExclusive(&hrule_lock);
	cache_change_begin(1);
	cache_change_end();
	return 0;
}

/* path (長さ len) が s と同じか、s の祖先か。ドライブのルート ("\\?\D:\") は末尾が区切り */
static int prefix_of(const WCHAR *path, size_t len, const WCHAR *s, int partial)
{
	if (CompareStringOrdinal(path, (int)len, s, (int)len, TRUE) != CSTR_EQUAL)
		return 0;
	return partial || s[len] == 0 || s[len] == L'\\' || (len && path[len - 1] == L'\\');
}

static const struct hrule *rule_for(const WCHAR *final)
{
	const struct hrule *best = NULL;
	size_t fl = wcslen(final);
	for (int i = 0; i < nhrules; i++) {
		const struct hrule *r = &hrules[i];
		if (r->len <= fl && (!best || r->len > best->len) && prefix_of(r->path, r->len, final, r->partial))
			best = r;
	}
	return best;
}

static const struct share *share_for(const WCHAR *final)
{
	const struct share *best = NULL;
	size_t fl = wcslen(final);
	for (int i = 0; i < nshares; i++) {
		const struct share *s = &shares[i];
		if (s->len <= fl && (!best || s->len > best->len) && prefix_of(s->path, s->len, final, 0))
			best = s;
	}
	return best;
}

/* 規則が当たればそれ (共有より強い)。当たらなければ、許可の一覧があれば共有の中だけを見せ、無ければ見せる */
static struct hdec decide(const WCHAR *final)
{
	struct hdec d = {HOSTFS_RW, HOSTFS_OWNER_USER};
	AcquireSRWLockShared(&hrule_lock);
	const struct hrule *r = rule_for(final);
	if (r) {
		d.pol = r->pol, d.owner = r->owner;
	} else if (share_mode) {
		const struct share *s = share_for(final);
		d.pol = !s ? HOSTFS_DENY : s->ro ? HOSTFS_RO : HOSTFS_RW;
	}
	ReleaseSRWLockShared(&hrule_lock);
	return d;
}

static int pol_err(int pol, int write)
{
	if (pol == HOSTFS_DENY)
		return -LX_EACCES;
	if (write && pol == HOSTFS_RO)
		return -LX_EROFS;
	return 0;
}

/* 開いたハンドルを照らす。owner が非 NULL なら持ち主の区分を返す。exact が非 NULL なら wp と一致したかを返す */
static int check_handle_ex(HANDLE h, int write, int *owner, const WCHAR *wp, int *exact)
{
	WCHAR f[WPATH_MAX];
	if (final_of(h, f, WPATH_MAX) < 0)
		return -LX_EACCES; /* 本当のパスが取れないもの (ネットワークの切れたドライブなど) は断る */
	struct hdec d = decide(f);
	if (owner)
		*owner = d.owner;
	if (exact)
		*exact = wp && CompareStringOrdinal(f, -1, wp, -1, TRUE) == CSTR_EQUAL;
	return pol_err(d.pol, write);
}

static int check_handle(HANDLE h, int write, int *owner)
{
	return check_handle_ex(h, write, owner, NULL, NULL);
}

/* 既にあるもの (リンクはたどらない) を照らす。開けなければ、操作そのものが失敗するので通す (許可の一覧があるときは
 * 確かめられないものは断る) */
static int check_existing(const WCHAR *wp, int write)
{
	HANDLE h = CreateFileW(wp, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING,
			       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return share_mode ? -LX_EACCES : 0;
	int e = check_handle(h, write, NULL);
	CloseHandle(h);
	return e;
}

/* wp の親ディレクトリの本当のパスに、wp の最後の名前を足して f に入れる。親を開けなければ -1、開けたのに本当のパスを
 * 得られない (長すぎるなど) なら -2 */
static int parent_final(const WCHAR *wp, WCHAR *f)
{
	WCHAR parent[WPATH_MAX];
	wcscpy(parent, wp);
	WCHAR *sl = wcsrchr(parent, L'\\');
	if (!sl || sl - parent < 6 || !sl[1])
		return -1;
	const WCHAR *name = wp + (sl - parent); /* "\名前" */
	if (sl - parent == 6)
		parent[7] = 0; /* ドライブの直下: 親は "\\?\D:\" */
	else
		*sl = 0;
	HANDLE h = CreateFileW(parent, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	int k = final_of(h, f, WPATH_MAX);
	CloseHandle(h);
	if (k <= 0)
		return -2;
	if (f[k - 1] == L'\\')
		name++; /* ドライブのルートの本当のパスは区切りで終わる */
	if (k + wcslen(name) + 1 >= WPATH_MAX)
		return -2;
	wcscat(f, name);
	return 0;
}

/* wp の本当のパス (最後の名前のリンクはたどらない。途中のジャンクションはたどる)。無ければ親の本当のパス + 名前 */
static int target_final(const WCHAR *wp, WCHAR *f)
{
	HANDLE h = CreateFileW(wp, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING,
			       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h != INVALID_HANDLE_VALUE) {
		int k = final_of(h, f, WPATH_MAX);
		CloseHandle(h);
		return k < 0 ? -1 : 0;
	}
	return parent_final(wp, f);
}

/* これから作るもの: 親ディレクトリの本当のパスに名前を足して照らす (書き込みとして)。既にあるもの (置き換える
 * 行き先、8.3 の名前で書いたもの) は、そのものの本当のパスでも照らす */
static int check_new(const WCHAR *wp)
{
	HANDLE h = CreateFileW(wp, FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING,
			       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h != INVALID_HANDLE_VALUE) {
		int e = check_handle(h, 1, NULL);
		CloseHandle(h);
		if (e)
			return e;
	}
	WCHAR f[WPATH_MAX];
	int k = parent_final(wp, f);
	if (k == -2)
		return -LX_EACCES; /* 親はあるのに照らせない */
	if (k < 0)
		return share_mode ? -LX_EACCES : 0; /* 親が無ければ作る操作そのものが失敗する */
	return pol_err(decide(f).pol, 1);
}

/* 許可の一覧があるとき、開く前に本当のパスで照らす (共有の外のものを開かない。あるかどうかも見せない) */
static int share_denied(const WCHAR *wp)
{
	if (!share_mode)
		return 0;
	WCHAR f[WPATH_MAX];
	return target_final(wp, f) < 0 || decide(f).pol == HOSTFS_DENY;
}

/* 名前の変更の元が、規則か共有のどれかの祖先 (か同じ) なら断る。断る場所や例外の場所、共有の中の読むだけの場所を
 * 丸ごと外へ運び出せないように */
static int check_ancestor(HANDLE h)
{
	WCHAR f[WPATH_MAX];
	int k = final_of(h, f, WPATH_MAX);
	if (k < 0)
		return -LX_EACCES;
	int e = 0;
	AcquireSRWLockShared(&hrule_lock);
	for (int i = 0; i < nhrules && !e; i++)
		if (hrules[i].len >= (size_t)k && prefix_of(f, (size_t)k, hrules[i].path, 0))
			e = -LX_EACCES;
	for (int i = 0; i < nshares && !e; i++)
		if (shares[i].len >= (size_t)k && prefix_of(f, (size_t)k, shares[i].path, 0))
			e = -LX_EACCES;
	ReleaseSRWLockShared(&hrule_lock);
	return e;
}

/* 持ち主の区分 (HOSTFS_OWNER_*) の持ち主とモードを当てる (メタデータの下は拡張属性のまま) */
static void apply_owner(struct lkl_hostfs_stat *st, int owner)
{
	if ((st->mode & LX_S_IFMT) == LX_S_IFLNK)
		return;
	if (owner == HOSTFS_OWNER_ROOT) {
		st->uid = st->gid = 0;
		st->mode = (st->mode & LX_S_IFMT) | 0555;
	} else if (owner == HOSTFS_OWNER_YDKG) {
		st->uid = st->gid = 1000;
		st->mode = (st->mode & LX_S_IFMT) | (st->mode & 0700);
	} else {
		st->uid = def_uid, st->gid = def_gid;
		st->mode &= ~def_umask;
	}
}

/* --- 属性 ------------------------------------------------------------------- */
static void ts(struct lkl_hostfs_timespec *t, const FILETIME *ft)
{
	/* 1601-01-01 からの 100ns 単位 → 1970-01-01 からの秒とナノ秒 */
	long long v = ((long long)ft->dwHighDateTime << 32 | ft->dwLowDateTime) - 116444736000000000LL;
	long long s = v / 10000000, r = v % 10000000;
	if (r < 0)
		r += 10000000, s--;
	t->tv_sec = s;
	t->tv_nsec = r * 100;
}

static FILETIME to_ft(const struct lkl_hostfs_timespec *t)
{
	long long v = t->tv_sec * 10000000LL + t->tv_nsec / 100 + 116444736000000000LL;
	FILETIME ft = {(DWORD)v, (DWORD)(v >> 32)};
	return ft;
}

static int read_reparse(HANDLE h, struct reparse_buf *rb)
{
	DWORD n;
	if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, rb, REPARSE_MAX, &n, NULL))
		return LASTERR();
	return 0;
}

/* 再解析ポイントのリンク先を Linux のパスにする。長さか負のエラー。リンクでない (ボリュームの
 * マウントポイントなど、ディレクトリとして扱うもの) なら -LX_EINVAL */
static int link_target(const struct reparse_buf *rb, char *out, int size)
{
	if (rb->tag == TAG_LX_SYMLINK) {
		int n = rb->len >= 4 ? rb->len - 4 : 0;
		if (n > size)
			n = size;
		memcpy(out, rb->lx.target, n);
		if (n < size)
			out[n] = 0;
		return n;
	}
	const WCHAR *w;
	int len, relative = 0;
	if (rb->tag == TAG_SYMLINK) {
		relative = rb->symlink.flags & SYMLINK_FLAG_RELATIVE;
		/* 相対なら表示名、絶対なら置換名 ("\??\C:\x") */
		if (relative) {
			w = rb->symlink.path + rb->symlink.print_off / 2;
			len = rb->symlink.print_len / 2;
		} else {
			w = rb->symlink.path + rb->symlink.subst_off / 2;
			len = rb->symlink.subst_len / 2;
		}
	} else if (rb->tag == TAG_MOUNT_POINT) {
		w = rb->mount.path + rb->mount.subst_off / 2;
		len = rb->mount.subst_len / 2;
	} else {
		return -LX_EINVAL;
	}
	char tmp[4096 * 3];
	int n = to_utf8(w, len, tmp, sizeof tmp, 1);
	char *t = tmp;
	char res[4096 * 3 + 16];
	int m = 0;
	if (!relative) {
		if (!strncmp(t, "\\??\\", 4) || !strncmp(t, "\\\\?\\", 4))
			t += 4, n -= 4;
		if (n >= 2 && t[1] == ':' && ((t[0] | 0x20) >= 'a' && (t[0] | 0x20) <= 'z')) {
			m = snprintf(res, sizeof res, MNT_BASE "%c", t[0] | 0x20);
			t += 2, n -= 2;
		} else {
			/* \??\Volume{...}\ (マウントポイント) や UNC は Linux のパスにできない */
			if (rb->tag == TAG_MOUNT_POINT)
				return -LX_EINVAL;
			res[m++] = '/';
		}
	}
	for (int i = 0; i < n && m < (int)sizeof res - 1; i++)
		res[m++] = t[i] == '\\' ? '/' : t[i];
	/* "C:\" のように末尾が区切りなら除く (ルートは残す) */
	while (m > 1 && res[m - 1] == '/')
		m--;
	if (m > size)
		m = size;
	memcpy(out, res, m);
	if (m < size)
		out[m] = 0;
	return m;
}

static void fill_stat(struct lkl_hostfs_stat *st, unsigned long long ino, DWORD serial, DWORD nlink,
		      unsigned long long size, DWORD attrs, const FILETIME *at, const FILETIME *mt,
		      const FILETIME *ct);
static int is_link_tag(DWORD tag);

static int stat_handle(HANDLE h, struct lkl_hostfs_stat *st, int meta)
{
	BY_HANDLE_FILE_INFORMATION bi;
	if (!GetFileInformationByHandle(h, &bi))
		return LASTERR();
	/* ctime は変更時刻 (ChangeTime)。取れなければ書き込み時刻 */
	FILE_BASIC_INFO basic;
	FILETIME ct = bi.ftLastWriteTime;
	if (GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic))
		ct.dwLowDateTime = basic.ChangeTime.LowPart, ct.dwHighDateTime = (DWORD)basic.ChangeTime.HighPart;
	fill_stat(st, (unsigned long long)bi.nFileIndexHigh << 32 | bi.nFileIndexLow, bi.dwVolumeSerialNumber,
		  bi.nNumberOfLinks, (unsigned long long)bi.nFileSizeHigh << 32 | bi.nFileSizeLow,
		  bi.dwFileAttributes, &bi.ftLastAccessTime, &bi.ftLastWriteTime, &ct);
	if (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
		FILE_ATTRIBUTE_TAG_INFO ti;
		if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti) &&
		    is_link_tag(ti.ReparseTag)) {
			struct reparse_buf *rb = malloc(REPARSE_MAX);
			char *t = malloc(4096);
			int n = rb && t && read_reparse(h, rb) == 0 ? link_target(rb, t, 4096) : -LX_EINVAL;
			if (n >= 0) {
				st->mode = LX_S_IFLNK | 0777;
				st->size = n;
				st->nlink = 1;
				st->blocks = 0;
			}
			free(rb);
			free(t);
		}
	}
	if (meta) {
		struct meta m;
		meta_read(h, &m);
		meta_apply(st, &m);
	}
	return 0;
}

/* lstat のために開く (リンクをたどらない) */
static HANDLE open_meta(const WCHAR *w, DWORD access)
{
	return CreateFileW(w, access, SHARE_ALL, NULL, OPEN_EXISTING,
			   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

static int is_link_tag(DWORD tag)
{
	return tag == TAG_LX_SYMLINK || tag == TAG_SYMLINK || tag == TAG_MOUNT_POINT;
}

/* 開かずに属性を取る GetFileInformationByName (Windows 11 24H2 から)。再解析ポイントはたどらない */
struct stat_basic {
	LARGE_INTEGER file_id, ctime, atime, wtime, chtime, alloc, eof;
	ULONG attrs, reparse_tag, nlink, dev_type, dev_chars, reserved;
	LARGE_INTEGER volume_serial;
	BYTE file_id128[16];
};
#define CLASS_STAT_BASIC_BY_NAME 3 /* FileStatBasicByNameInfo */
typedef BOOL(WINAPI *by_name_fn)(PCWSTR, int, PVOID, ULONG);

static by_name_fn by_name(void)
{
	static by_name_fn fn;
	static int done;
	if (!done) {
		HMODULE m = GetModuleHandleW(L"kernelbase.dll");
		fn = m ? (by_name_fn)(void *)GetProcAddress(m, "GetFileInformationByName") : NULL;
		done = 1;
	}
	return fn;
}

static void fill_stat(struct lkl_hostfs_stat *st, unsigned long long ino, DWORD serial, DWORD nlink,
		      unsigned long long size, DWORD attrs, const FILETIME *at, const FILETIME *mt,
		      const FILETIME *ct)
{
	memset(st, 0, sizeof *st);
	st->ino = ino;
	st->dev_major = (serial >> 20) & 0xfff;
	st->dev_minor = serial & 0xfffff;
	st->nlink = nlink;
	st->size = size;
	ts(&st->atime, at);
	ts(&st->mtime, mt);
	ts(&st->ctime, ct);
	st->blksize = 4096;
	st->blocks = (size + 511) / 512;
	if (attrs & FILE_ATTRIBUTE_DIRECTORY)
		st->mode = LX_S_IFDIR | 0777;
	else
		st->mode = LX_S_IFREG | ((attrs & FILE_ATTRIBUTE_READONLY) ? 0555 : 0777);
}

/* リンクなら、リンク先の長さを大きさにして S_IFLNK にする (開ければ) */
static void stat_link(const WCHAR *w, struct lkl_hostfs_stat *st)
{
	HANDLE h = open_meta(w, FILE_READ_ATTRIBUTES);
	if (h == INVALID_HANDLE_VALUE)
		return;
	stat_handle(h, st, 0);
	CloseHandle(h);
}

static int h_stat_path(const char *path, struct lkl_hostfs_stat *st);
static int h_stat_win(const WCHAR *w, struct lkl_hostfs_stat *st, int meta);

static int h_stat(const char *path, struct lkl_hostfs_stat *st, int fd)
{
	if (fd >= 0) {
		HANDLE h = fd_get(fd);
		if (!h)
			return -LX_EBADF;
		/* fd の上のビットは開いたときの持ち主の区分 (h_open、h_create) */
		int fl = fd_flags(fd), r = stat_handle(h, st, fl & 1);
		if (!r && !(fl & 1))
			apply_owner(st, (fl >> 1) & 3);
		return r;
	}
	if (hostfs_broker)
		return r_stat_path(path, st);
	return h_stat_path(path, st);
}

/* 断る場所の中に、許す例外 (Xauthority-、ydkg、GPU の部品、共有) があるか。あれば、その断る場所はたどる (stat) ことだけ
 * 許す */
static int allowed_below(const WCHAR *path)
{
	size_t n = wcslen(path);
	int found = 0;
	AcquireSRWLockShared(&hrule_lock);
	for (int i = 0; i < nhrules && !found; i++)
		if (hrules[i].pol != HOSTFS_DENY && hrules[i].len > n && prefix_of(path, n, hrules[i].path, 0))
			found = 1;
	for (int i = 0; i < nshares && !found; i++)
		if (shares[i].len > n && prefix_of(path, n, shares[i].path, 0))
			found = 1;
	ReleaseSRWLockShared(&hrule_lock);
	return found;
}

/* stat だけ許す (たどれる) 場所か。許可の一覧があるときは、ドライブのルートもたどれる (共有の無いドライブもマウント
 * でき、GPU の部品を bind できる) */
static int traversable(const WCHAR *path)
{
	return (share_mode && wcslen(path) == 7) || allowed_below(path);
}

/* stat の守り: 名前で照らす (速い経路のため開かない)。8.3 の名前 ('~' を含む) は開いて本当のパスで照らす。
 * 中に例外のある断る場所は、たどれるように stat だけ通す (opendir と open は断るので、中の一覧と中身は見えない)。
 * 許可の一覧があるときは、いつも本当のパスで照らす (共有の中のジャンクションを hostfs のマウントの data にして、
 * 共有の外のものの有無や大きさを調べられないように) */
static int stat_rule(const WCHAR *w, int *owner)
{
	*owner = HOSTFS_OWNER_USER;
	WCHAR f[WPATH_MAX];
	if (share_mode) {
		if (target_final(w, f) < 0)
			return -LX_EACCES;
		struct hdec d = decide(f);
		*owner = d.owner;
		int e = pol_err(d.pol, 0);
		if (e && traversable(f)) {
			*owner = HOSTFS_OWNER_USER;
			return 0;
		}
		return e;
	}
	const WCHAR *p = w;
	if (wcschr(w, L'~')) {
		HANDLE h = open_meta(w, FILE_READ_ATTRIBUTES);
		if (h != INVALID_HANDLE_VALUE) {
			if (final_of(h, f, WPATH_MAX) > 0)
				p = f;
			CloseHandle(h);
		}
	}
	struct hdec d = decide(p);
	*owner = d.owner;
	int e = pol_err(d.pol, 0);
	if (e && traversable(p)) {
		*owner = HOSTFS_OWNER_USER;
		return 0;
	}
	return e;
}

static int h_stat_path(const char *path, struct lkl_hostfs_stat *st)
{
	WCHAR w[WPATH_MAX];
	int r = wpath(path, w);
	if (r < 0)
		return r;
	/* メタデータは拡張属性なので開いて読む (名前からの速い経路は使わない) */
	int meta = is_meta(w), owner = HOSTFS_OWNER_USER;
	if (!meta && (r = stat_rule(w, &owner)) < 0)
		return r;
	size_t wlen = wcslen(w);
	if (!meta && ro_cache_stat(w, wlen, st))
		return 0;
	if (!meta && dir_cache_is_absent(w, wlen))
		return -LX_ENOENT;
	r = h_stat_win(w, st, meta);
	if (r == -LX_ENOENT && !meta)
		dir_cache_populate(w, wlen);
	if (!r && !meta)
		apply_owner(st, owner);
	return r;
}

static int h_stat_win(const WCHAR *w, struct lkl_hostfs_stat *st, int meta)
{
	int r;
	by_name_fn fn = meta ? NULL : by_name();
	if (fn) {
		struct stat_basic b;
		if (fn(w, CLASS_STAT_BASIC_BY_NAME, &b, sizeof b)) {
			FILETIME at = {b.atime.LowPart, (DWORD)b.atime.HighPart};
			FILETIME mt = {b.wtime.LowPart, (DWORD)b.wtime.HighPart};
			FILETIME ct = {b.chtime.LowPart, (DWORD)b.chtime.HighPart};
			fill_stat(st, (unsigned long long)b.file_id.QuadPart, b.volume_serial.LowPart, b.nlink,
				  (unsigned long long)b.eof.QuadPart, b.attrs, &at, &mt, &ct);
			if ((b.attrs & FILE_ATTRIBUTE_REPARSE_POINT) && is_link_tag(b.reparse_tag))
				stat_link(w, st);
			return 0;
		}
		DWORD e = GetLastError();
		if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
			return lx_err(e);
	}
	HANDLE h = open_meta(w, FILE_READ_ATTRIBUTES | (meta ? FILE_READ_EA : 0));
	if (h != INVALID_HANDLE_VALUE) {
		r = stat_handle(h, st, meta);
		CloseHandle(h);
		return r;
	}
	DWORD e = GetLastError();
	if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED)
		return lx_err(e);
	/* 共有なしで開かれているもの (DumpStack.log.tmp など): ディレクトリの情報から。inode 番号は
	 * パスから作る */
	WIN32_FIND_DATAW fd_;
	HANDLE fh = FindFirstFileExW(w, FindExInfoBasic, &fd_, FindExSearchNameMatch, NULL, 0);
	if (fh == INVALID_HANDLE_VALUE)
		return lx_err(e);
	FindClose(fh);
	unsigned long long ino = 1469598103934665603ULL;
	for (const WCHAR *p = w; *p; p++)
		ino = (ino ^ (*p | 0x20)) * 1099511628211ULL;
	fill_stat(st, ino, 0, 1, (unsigned long long)fd_.nFileSizeHigh << 32 | fd_.nFileSizeLow,
		  fd_.dwFileAttributes, &fd_.ftLastAccessTime, &fd_.ftLastWriteTime, &fd_.ftLastWriteTime);
	return 0;
}

static int h_access(const char *path, int r, int w, int x)
{
	/* 判定はカーネルがモード (stat_handle が作ったもの) で行う */
	return 0;
}

/* --- ファイル ----------------------------------------------------------------- */
static int h_open(const char *path, int r, int w, int append)
{
	if (hostfs_broker) {
		long long a[3] = {r, w, append};
		return r_open(HF_OPEN, path, a, 3);
	}
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	int meta = is_meta(wp);
	if (!meta && share_denied(wp))
		return -LX_EACCES;
	if (w) {
		/* 書くために開くのは書き換えの始まり (書くのは h_write)。ここで消すのは、写したハンドルを使い回させないため */
		cache_change_begin(0);
		cache_change_end();
	}
	size_t plen = wcslen(wp);
	unsigned long gen = cache_gen_now();
	if (r && !w && !append && !meta) {
		int owner = HOSTFS_OWNER_USER, hst = 0;
		struct lkl_hostfs_stat st;
		HANDLE ch = ro_cache_take(wp, plen, &owner, &st, &hst);
		if (ch) {
			int fd = fd_new(ch, meta | owner << 1);
			if (fd >= 0)
				fd_set_ro(fd, wp, plen, &st, hst, gen);
			return fd;
		}
	}
	DWORD acc = (r ? GENERIC_READ : 0) | (w ? GENERIC_WRITE : 0) | (meta ? FILE_READ_EA : 0);
	/* ディレクトリも開く (hostfs はディレクトリにも open を呼ぶ)。リンク以外の再解析ポイント
	 * (OneDrive などのクラウドのファイル) はたどって中身を読む */
	HANDLE h = CreateFileW(wp, acc, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	int owner = HOSTFS_OWNER_USER, exact = 0;
	if (!meta && (e = check_handle_ex(h, w, &owner, (r && !w && !append) ? wp : NULL, &exact)) < 0) {
		CloseHandle(h);
		return e;
	}
	int fd = fd_new(h, meta | owner << 1);
	if (fd >= 0 && r && !w && !append && !meta && exact)
		fd_set_ro(fd, wp, plen, NULL, 0, gen);
	return fd;
}

static int h_create_1(const char *path, int mode)
{
	if (hostfs_broker) {
		long long a[1] = {mode};
		return r_open(HF_CREATE, path, a, 1);
	}
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	int meta = is_meta(wp);
	if (!meta && (e = check_new(wp)) < 0)
		return e;
	HANDLE h = CreateFileW(wp, GENERIC_READ | GENERIC_WRITE, SHARE_ALL, NULL, OPEN_ALWAYS,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	int created = GetLastError() != ERROR_ALREADY_EXISTS;
	int owner = HOSTFS_OWNER_USER;
	if (!meta && (e = check_handle(h, 1, &owner)) < 0) {
		if (created) {
			FILE_DISPOSITION_INFO di = {TRUE};
			SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof di);
		}
		CloseHandle(h);
		return e;
	}
	if (meta && created) {
		struct meta m = {0};
		m.has_mode = 1, m.mode = LX_S_IFREG | (mode & 07777);
		meta_write(h, &m);
	}
	return fd_new(h, meta | owner << 1);
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_create(const char *path, int mode)
{
	cache_change_begin(1);
	int r = h_create_1(path, mode);
	cache_change_end();
	return r;
}

static void h_close(int fd)
{
	HANDLE h = NULL;
	WCHAR *p = NULL;
	int fl = 0, hst = 0;
	unsigned long gen = 0;
	struct lkl_hostfs_stat st;
	struct fd_retired *old = NULL;
	AcquireSRWLockExclusive(&fd_lock);
	for (struct fd_retired **pp = &fd_retired; *pp;) {
		struct fd_retired *r = *pp;
		if (r->fd == fd) {
			*pp = r->next;
			r->next = old;
			old = r;
		} else {
			pp = &r->next;
		}
	}
	if (fd >= 0 && fd < nfds && fds[fd]) {
		h = fds[fd];
		fl = fdmeta[fd];
		p = fdpath[fd];
		hst = fdhas_st[fd];
		gen = fdgen[fd];
		if (hst)
			st = fdst[fd];
		fds[fd] = NULL;
		fdpath[fd] = NULL;
		fdhas_st[fd] = 0;
	}
	ReleaseSRWLockExclusive(&fd_lock);
	while (old) {
		struct fd_retired *n = old->next;
		CloseHandle(old->h);
		free(old);
		old = n;
	}
	if (h) {
		if (p)
			ro_cache_put(p, wcslen(p), h, (fl >> 1) & 3, &st, hst, gen);
		else
			CloseHandle(h);
	}
	free(p);
}

/*
 * fd のファイルを写す区画 (パッチ 0024 の host_file の HOST_FILE_MAP。ydkd の shm.c が mmap に使う)。読むだけで、
 * 書き込み時コピーと実行はできる (PAGE_EXECUTE_WRITECOPY。実行には FILE_EXECUTE の付いたハンドルが要るので開き直す。
 * 開き直せなければ実行のできない PAGE_WRITECOPY)。区画はファイルを開いたまま持つが、POSIX の意味の削除と名前の変更は
 * 写している間もできる (小さく切り詰めるのは ERROR_USER_MAPPED_FILE になる)。ほかのハンドルからの書き込みは写像に
 * そのまま見える。分けたときのカーネル側でも、fd のハンドルは broker が渡したものなので同じ
 */
static int h_map(int fd, unsigned long long *section)
{
	HANDLE h = fd_get(fd);
	if (!h)
		return -LX_EBADF;
	/* LK_SHM_DIRECT は非実行のデータ専用。毎回 ReOpenFile(FILE_EXECUTE) すると大量のファイル (1 万個超) で
	 * NTFS / ウイルス対策の開き直しコストが支配的になるため、元のハンドルから直接 PAGE_WRITECOPY の区画を作る */
	HANDLE s = CreateFileMappingW(h, NULL, PAGE_WRITECOPY, 0, 0, NULL);
	if (!s)
		return LASTERR();
	*section = (unsigned long long)(uintptr_t)s;
	return 0;
}

static int h_replace(int newfd, int fd)
{
	HANDLE src = fd_get(newfd), dup;
	if (!src || !fd_get(fd))
		return -LX_EBADF;
	if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &dup, 0, FALSE,
			     DUPLICATE_SAME_ACCESS))
		return LASTERR();
	struct fd_retired *r = malloc(sizeof *r);
	AcquireSRWLockExclusive(&fd_lock);
	if (r) {
		r->fd = fd;
		r->h = fds[fd];
		r->next = fd_retired;
		fd_retired = r;
	} else {
		CloseHandle(fds[fd]);
	}
	free(fdpath[fd]);
	fds[fd] = dup;
	fdmeta[fd] = fdmeta[newfd];
	fdend[fd] = fdend[newfd];
	fdpath[fd] = NULL;
	fdhas_st[fd] = 0;
	ReleaseSRWLockExclusive(&fd_lock);
	return 0;
}

static int h_read(int fd, unsigned long long *off, char *buf, int len)
{
	HANDLE h = fd_get(fd);
	if (!h)
		return -LX_EBADF;
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)*off;
	ov.OffsetHigh = (DWORD)(*off >> 32);
	DWORD n;
	lkp_slot_commit(buf, (size_t)len); /* ReadFile は予約だけのスロットのページで失敗する (lkp.h) */
	if (!ReadFile(h, buf, len, &n, &ov)) {
		DWORD e = GetLastError();
		if (e == ERROR_NOACCESS)
			lkr_log("hostfs: 読み先 %p に書けません (ERROR_NOACCESS)", buf);
		if (e != ERROR_HANDLE_EOF)
			return lx_err(e);
		n = 0;
	}
	*off += n;
	return n;
}

static int h_write_1(int fd, unsigned long long *off, const char *buf, int len)
{
	HANDLE h = fd_get(fd);
	if (!h)
		return -LX_EBADF;
	/* 続けて書くあいだは大きさを問い合わせない (知っている大きさより先のときだけ) */
	unsigned long long end = fd_end(fd);
	if (*off > end)
		end = sparse_before_gap(h, *off);
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)*off;
	ov.OffsetHigh = (DWORD)(*off >> 32);
	DWORD n;
	lkp_slot_commit(buf, (size_t)len);
	if (!WriteFile(h, buf, len, &n, &ov))
		return LASTERR();
	*off += n;
	if (*off > end)
		fd_set_end(fd, *off);
	return n;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_write(int fd, unsigned long long *off, const char *buf, int len)
{
	cache_change_begin(0);
	int r = h_write_1(fd, off, buf, len);
	cache_change_end();
	return r;
}

static int h_fsync(int fd, int datasync)
{
	HANDLE h = fd_get(fd);
	if (!h)
		return -LX_EBADF;
	/* 読み込みだけで開いたもの (ディレクトリなど) は書き出すものが無い */
	if (!FlushFileBuffers(h) && GetLastError() != ERROR_ACCESS_DENIED)
		return LASTERR();
	return 0;
}

/* --- ディレクトリ ----------------------------------------------------------------
 * 位置 0 は "."、1 は ".."、2 からが Windows の項目 ("." と ".." は除く。ドライブのルートには無い)。
 * hostfs は getdents のたびに開き直して、前回の位置まで読み飛ばす */
struct hdir {
	HANDLE h;
	unsigned long long pos; /* 次に返す項目の位置 */
	unsigned long long self;
	unsigned long long winpos; /* Windows の項目をいくつ読んだか (位置 2 + winpos が次の項目) */
	struct dir_info *cur;      /* buf の中の次の項目。NULL なら読み込む */
	int restart, eof;
	char name[256 * 3 + 1];
	/* GetFileInformationByHandleEx は 8 バイト境界に揃ったバッファが要る */
	_Alignas(8) unsigned char buf[64 * 1024];
};

static void *h_opendir(const char *path, int *err)
{
	if (hostfs_broker)
		return r_opendir(path, err);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0) {
		*err = -e;
		return NULL;
	}
	if (!is_meta(wp) && share_denied(wp)) {
		*err = LX_EACCES;
		return NULL;
	}
	struct hdir *d = malloc(sizeof *d);
	if (!d) {
		*err = LX_ENOMEM;
		return NULL;
	}
	d->h = CreateFileW(wp, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, SHARE_ALL, NULL,
			   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (d->h == INVALID_HANDLE_VALUE) {
		*err = -LASTERR();
		free(d);
		return NULL;
	}
	if (!is_meta(wp) && (e = check_handle(d->h, 0, NULL)) < 0) {
		CloseHandle(d->h);
		free(d);
		*err = -e;
		return NULL;
	}
	BY_HANDLE_FILE_INFORMATION bi;
	d->self = GetFileInformationByHandle(d->h, &bi)
			  ? (unsigned long long)bi.nFileIndexHigh << 32 | bi.nFileIndexLow
			  : 1;
	d->pos = 0;
	d->winpos = 0;
	d->cur = NULL;
	d->restart = 1;
	d->eof = 0;
	return d;
}

static void h_seekdir(void *dir, unsigned long long pos)
{
	struct hdir *d = dir;
	if (pos < 2 + d->winpos) {
		/* 戻るときは最初から読み直す */
		d->winpos = 0;
		d->cur = NULL;
		d->restart = 1;
		d->eof = 0;
	}
	d->pos = pos;
}

/* Windows の次の項目 ("." と ".." を除く)。無ければ NULL */
static struct dir_info *next_win(struct hdir *d)
{
	for (;;) {
		if (!d->cur) {
			if (d->eof)
				return NULL;
			if (!GetFileInformationByHandleEx(
				    d->h, d->restart ? CLASS_ID_BOTH_DIR_RESTART : CLASS_ID_BOTH_DIR, d->buf,
				    sizeof d->buf)) {
				d->eof = 1;
				return NULL;
			}
			d->restart = 0;
			d->cur = (struct dir_info *)d->buf;
		}
		struct dir_info *e = d->cur;
		d->cur = e->next ? (struct dir_info *)((unsigned char *)e + e->next) : NULL;
		int n = e->name_len / 2;
		if ((n == 1 && e->name[0] == L'.') || (n == 2 && e->name[0] == L'.' && e->name[1] == L'.'))
			continue;
		return e;
	}
}

static const char *h_readdir(void *dir, unsigned long long *pos, unsigned long long *ino, int *len,
			     unsigned int *type)
{
	struct hdir *d = dir;
	if (d->pos < 2) {
		strcpy(d->name, d->pos == 0 ? "." : "..");
		*len = (int)d->pos + 1;
		*ino = d->pos == 0 ? d->self : 1;
		*type = LX_DT_DIR;
		*pos = ++d->pos;
		return d->name;
	}
	struct dir_info *e;
	/* 位置まで読み飛ばす */
	while ((e = next_win(d)) != NULL) {
		d->winpos++;
		if (2 + d->winpos > d->pos)
			break;
	}
	if (!e)
		return NULL;
	*len = to_utf8(e->name, e->name_len / 2, d->name, sizeof d->name, 1);
	*ino = (unsigned long long)e->file_id.QuadPart;
	if ((e->attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
	    (e->ea_size == TAG_LX_SYMLINK || e->ea_size == TAG_SYMLINK || e->ea_size == TAG_MOUNT_POINT))
		*type = LX_DT_LNK; /* ボリュームのマウントポイントも LNK になるが、stat は正しく DIR を返す */
	else if (e->attrs & FILE_ATTRIBUTE_DIRECTORY)
		*type = LX_DT_DIR;
	else
		*type = LX_DT_REG;
	d->pos = 2 + d->winpos;
	*pos = d->pos;
	return d->name;
}

static void h_closedir(void *dir)
{
	struct hdir *d = dir;
	CloseHandle(d->h);
	free(d);
}

/* --- 属性の変更 ------------------------------------------------------------------
 * 開いている fd (同じ inode) のハンドルがあれば、それで書き、tar の展開 (ファイルごとに utimens、chown、chmod) で
 * 開き直して閉じる回数を減らす。HDD ではその開き直しが重く、ほかの書き込みと取り合っているときほど効く (internal/perf.md の
 * 「hostfs のフォルダへの展開」)
 */
#define OWNER_MODE (LKL_HOSTFS_ATTR_MODE | LKL_HOSTFS_ATTR_UID | LKL_HOSTFS_ATTR_GID)

/* メタデータ: モードと持ち主を h の拡張属性に書く (読み取り専用の属性は使わない)。今と同じものは書かない (拡張属性が
 * 無ければ持ち主は 0 に見える) */
static int meta_setattr(HANDLE h, const struct lkl_hostfs_iattr *a)
{
	struct meta old, m = {0};
	meta_read(h, &old);
	if (a->valid & LKL_HOSTFS_ATTR_MODE) {
		unsigned t = old.has_mode ? old.mode & LX_S_IFMT : 0;
		if (!t) {
			BY_HANDLE_FILE_INFORMATION bi;
			t = GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				    ? LX_S_IFDIR : LX_S_IFREG;
		}
		unsigned v = t | (a->mode & 07777);
		if (!old.has_mode || old.mode != v)
			m.has_mode = 1, m.mode = v;
	}
	if ((a->valid & LKL_HOSTFS_ATTR_UID) && (old.has_uid ? old.uid : 0) != a->uid)
		m.has_uid = 1, m.uid = a->uid;
	if ((a->valid & LKL_HOSTFS_ATTR_GID) && (old.has_gid ? old.gid : 0) != a->gid)
		m.has_gid = 1, m.gid = a->gid;
	return meta_write(h, &m);
}

/* h で時刻を変える。変えたら 1、h で変えられない (読むだけのハンドルなど) なら 0。書き込みに使うハンドルで時刻を設定すると、
 * NTFS はそのハンドルでの後の書き込みで mtime を進めなくなるので、-2 で自動の更新に戻す (別のハンドルで設定したときと同じ
 * 振る舞いになる)。戻せないファイルシステムなら、これからはハンドルを使わない */
static int times_on_handle(HANDLE h, const struct lkl_hostfs_iattr *a)
{
	static volatile LONG no_resume;
	if (!h || no_resume)
		return 0;
	FILETIME at = to_ft(&a->atime), mt = to_ft(&a->mtime);
	if (!SetFileTime(h, NULL, (a->valid & LKL_HOSTFS_ATTR_ATIME) ? &at : NULL,
			 (a->valid & LKL_HOSTFS_ATTR_MTIME) ? &mt : NULL))
		return 0;
	FILE_BASIC_INFO b = {0};
	b.LastAccessTime.QuadPart = b.LastWriteTime.QuadPart = b.ChangeTime.QuadPart = -2;
	if (!SetFileInformationByHandle(h, FileBasicInfo, &b, sizeof b))
		InterlockedExchange(&no_resume, 1);
	return 1;
}

static int h_setattr_1(const char *path, struct lkl_hostfs_iattr *a, int fd)
{
	if (hostfs_broker)
		return r_setattr(path, a, fd);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	int meta = is_meta(wp);
	if (!meta && (e = check_existing(wp, 1)) < 0)
		return e;
	HANDLE fh = fd >= 0 ? fd_get(fd) : NULL;
	if (meta && (a->valid & OWNER_MODE)) {
		e = fh ? meta_setattr(fh, a) : -LX_EACCES;
		if (e == -LX_EACCES) {
			HANDLE h = CreateFileW(wp, FILE_READ_EA | FILE_WRITE_EA | FILE_READ_ATTRIBUTES, SHARE_ALL, NULL,
					       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
			if (h == INVALID_HANDLE_VALUE)
				return LASTERR();
			e = meta_setattr(h, a);
			CloseHandle(h);
		}
		if (e)
			return e;
		a->valid &= ~OWNER_MODE;
	}
	if (a->valid & LKL_HOSTFS_ATTR_MODE) {
		/* 書き込みの許可が無ければ読み取り専用の属性にする。ほかのビットは持てない (無視する) */
		DWORD at = GetFileAttributesW(wp);
		if (at == INVALID_FILE_ATTRIBUTES)
			return LASTERR();
		if (!(at & FILE_ATTRIBUTE_DIRECTORY)) {
			DWORD na = (a->mode & 0222) ? at & ~FILE_ATTRIBUTE_READONLY : at | FILE_ATTRIBUTE_READONLY;
			if (na != at && !SetFileAttributesW(wp, na ? na : FILE_ATTRIBUTE_NORMAL))
				return LASTERR();
		}
	}
	/* 持ち主 (UID / GID) は持てないので、変えたことにする (WSL のメタデータなしと同じ) */
	if (a->valid & LKL_HOSTFS_ATTR_SIZE) {
		FILE_END_OF_FILE_INFO eof;
		eof.EndOfFile.QuadPart = a->size;
		HANDLE h = fh;
		if (h)
			sparse_before_gap(h, a->size);
		if (!h || !SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
			h = CreateFileW(wp, GENERIC_WRITE, SHARE_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
					NULL);
			if (h == INVALID_HANDLE_VALUE)
				return LASTERR();
			sparse_before_gap(h, a->size);
			BOOL ok = SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof);
			e = ok ? 0 : LASTERR();
			CloseHandle(h);
			if (e)
				return e;
		}
		fd_set_end(fd, a->size);
	}
	/* *_SET が無いときもカーネルが現在時刻を入れてくる */
	if ((a->valid & (LKL_HOSTFS_ATTR_ATIME | LKL_HOSTFS_ATTR_MTIME)) && !times_on_handle(fh, a)) {
		HANDLE h = open_meta(wp, FILE_WRITE_ATTRIBUTES);
		if (h == INVALID_HANDLE_VALUE)
			return LASTERR();
		FILETIME at = to_ft(&a->atime), mt = to_ft(&a->mtime);
		BOOL ok = SetFileTime(h, NULL, (a->valid & LKL_HOSTFS_ATTR_ATIME) ? &at : NULL,
				      (a->valid & LKL_HOSTFS_ATTR_MTIME) ? &mt : NULL);
		e = ok ? 0 : LASTERR();
		CloseHandle(h);
		if (e)
			return e;
	}
	return 0;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_setattr(const char *path, struct lkl_hostfs_iattr *a, int fd)
{
	cache_change_begin(0);
	int r = h_setattr_1(path, a, fd);
	cache_change_end();
	return r;
}

/* --- シンボリックリンク ----------------------------------------------------------- */
static int h_symlink_1(const char *path, const char *target)
{
	if (hostfs_broker)
		return (int)hf_call(HF_SYMLINK, NULL, 0, path, target, NULL, 0, NULL, 0, NULL, NULL);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	size_t tl = strlen(target);
	if (tl > REPARSE_MAX - 16)
		return -LX_ENAMETOOLONG;
	if (!is_meta(wp) && (e = check_new(wp)) < 0)
		return e;
	HANDLE h = CreateFileW(wp, GENERIC_WRITE | DELETE, SHARE_ALL, NULL, CREATE_NEW,
			       FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	struct reparse_buf *rb = malloc(REPARSE_MAX);
	if (!rb) {
		e = -LX_ENOMEM;
	} else {
		rb->tag = TAG_LX_SYMLINK;
		rb->len = (USHORT)(4 + tl);
		rb->reserved = 0;
		rb->lx.version = 2;
		memcpy(rb->lx.target, target, tl);
		DWORD n;
		e = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, rb, 8 + 4 + (DWORD)tl, NULL, 0, &n, NULL)
			    ? 0
			    : LASTERR();
		free(rb);
	}
	if (e) {
		/* 作ったファイルを消す */
		FILE_DISPOSITION_INFO di = {TRUE};
		SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof di);
	}
	CloseHandle(h);
	return e;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_symlink(const char *path, const char *target)
{
	cache_change_begin(1);
	int r = h_symlink_1(path, target);
	cache_change_end();
	return r;
}

static int h_readlink(const char *path, char *buf, int size)
{
	if (hostfs_broker)
		return r_readlink(path, buf, size);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	if (!is_meta(wp) && share_denied(wp))
		return -LX_EACCES;
	HANDLE h = open_meta(wp, FILE_READ_ATTRIBUTES);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	if (!is_meta(wp) && (e = check_handle(h, 0, NULL)) < 0) {
		CloseHandle(h);
		return e;
	}
	struct reparse_buf *rb = malloc(REPARSE_MAX);
	e = !rb ? -LX_ENOMEM : read_reparse(h, rb);
	if (e == 0)
		e = link_target(rb, buf, size);
	else if (e == -LX_EIO || e == -LX_EOPNOTSUPP)
		e = -LX_EINVAL; /* 再解析ポイントでない */
	free(rb);
	CloseHandle(h);
	return e;
}

/* --- 作成と削除 ------------------------------------------------------------------- */
/* 開いて POSIX の意味で消す (開いている人がいても名前はすぐ消える) */
static int delete_path(const WCHAR *wp, int dir)
{
	if (!is_meta(wp) && share_denied(wp))
		return -LX_EACCES;
	HANDLE h = CreateFileW(wp, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, SHARE_ALL, NULL,
			       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	BY_HANDLE_FILE_INFORMATION bi;
	int e = is_meta(wp) ? 0 : check_handle(h, 1, NULL);
	if (e) {
		CloseHandle(h);
		return e;
	}
	if (GetFileInformationByHandle(h, &bi)) {
		int isdir = (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
			    !(bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
		if (dir && !isdir)
			e = -LX_ENOTDIR;
		else if (!dir && isdir)
			e = -LX_EISDIR;
	}
	if (!e) {
		struct disposition_ex dx = {DISP_DELETE | DISP_POSIX | DISP_IGNORE_READONLY};
		if (!SetFileInformationByHandle(h, CLASS_DISPOSITION_EX, &dx, sizeof dx)) {
			DWORD err = GetLastError();
			if (err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED ||
			    err == ERROR_INVALID_FUNCTION) {
				/* FAT など: POSIX の意味は使えない。読み取り専用なら外してから */
				if (bi.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
					FILE_BASIC_INFO b = {0};
					b.FileAttributes = (bi.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY)
								   ? (bi.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY)
								   : FILE_ATTRIBUTE_NORMAL;
					SetFileInformationByHandle(h, FileBasicInfo, &b, sizeof b);
				}
				FILE_DISPOSITION_INFO di = {TRUE};
				if (!SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof di))
					e = LASTERR();
			} else {
				e = lx_err(err);
			}
		}
	}
	CloseHandle(h);
	return e;
}

static int h_unlink_1(const char *path)
{
	if (hostfs_broker)
		return (int)hf_call(HF_UNLINK, NULL, 0, path, NULL, NULL, 0, NULL, 0, NULL, NULL);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	return e < 0 ? e : delete_path(wp, 0);
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_unlink(const char *path)
{
	cache_change_begin(1);
	int r = h_unlink_1(path);
	cache_change_end();
	return r;
}

static int h_rmdir_1(const char *path)
{
	if (hostfs_broker)
		return (int)hf_call(HF_RMDIR, NULL, 0, path, NULL, NULL, 0, NULL, 0, NULL, NULL);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	return e < 0 ? e : delete_path(wp, 1);
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_rmdir(const char *path)
{
	cache_change_begin(1);
	int r = h_rmdir_1(path);
	cache_change_end();
	return r;
}

static int h_mkdir_1(const char *path, int mode)
{
	if (hostfs_broker) {
		long long a[1] = {mode};
		return (int)hf_call(HF_MKDIR, a, 1, path, NULL, NULL, 0, NULL, 0, NULL, NULL);
	}
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	if (!is_meta(wp) && (e = check_new(wp)) < 0)
		return e;
	if (!CreateDirectoryW(wp, NULL))
		return LASTERR();
	if (is_meta(wp))
		meta_init(wp, LX_S_IFDIR | (mode & 07777), 0, 0);
	return 0;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_mkdir(const char *path, int mode)
{
	cache_change_begin(1);
	int r = h_mkdir_1(path, mode);
	cache_change_end();
	return r;
}

/* mknod: メタデータの下だけ。中身の無いファイルを作り、種類とデバイス番号を拡張属性に書く */
static int h_mknod_1(const char *path, int mode, unsigned int major, unsigned int minor)
{
	if (hostfs_broker) {
		long long a[3] = {mode, major, minor};
		return (int)hf_call(HF_MKNOD, a, 3, path, NULL, NULL, 0, NULL, 0, NULL, NULL);
	}
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	if (!is_meta(wp))
		return -LX_EPERM;
	HANDLE h = CreateFileW(wp, GENERIC_WRITE, SHARE_ALL, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	CloseHandle(h);
	meta_init(wp, (unsigned)mode, major, minor);
	return 0;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_mknod(const char *path, int mode, unsigned int major, unsigned int minor)
{
	cache_change_begin(1);
	int r = h_mknod_1(path, mode, major, minor);
	cache_change_end();
	return r;
}

static int h_link_1(const char *existing, const char *path)
{
	if (hostfs_broker)
		return (int)hf_call(HF_LINK, NULL, 0, existing, path, NULL, 0, NULL, 0, NULL, NULL);
	WCHAR wo[WPATH_MAX], wn[WPATH_MAX];
	int e = wpath(existing, wo);
	if (e == 0)
		e = wpath(path, wn);
	if (e < 0)
		return e;
	/* 元も書けるものでないと断る (読むだけや断る場所のファイルに、書ける場所から名前を付けられないように)。
	 * 両端をそれぞれ照らす (メタデータの下から、読むだけの共有や断る場所のファイルに名前を付けられないように) */
	if ((!is_meta(wo) && (e = check_existing(wo, 1)) < 0) || (!is_meta(wn) && (e = check_new(wn)) < 0))
		return e;
	return CreateHardLinkW(wn, wo, NULL) ? 0 : LASTERR();
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_link(const char *existing, const char *path)
{
	cache_change_begin(1);
	int r = h_link_1(existing, path);
	cache_change_end();
	return r;
}

static int h_rename_1(const char *from, const char *to, unsigned int flags)
{
	if (flags & LX_RENAME_EXCHANGE)
		return -LX_EINVAL;
	if (hostfs_broker) {
		long long a[1] = {flags};
		return (int)hf_call(HF_RENAME, a, 1, from, to, NULL, 0, NULL, 0, NULL, NULL);
	}
	WCHAR wf[WPATH_MAX], wt[WPATH_MAX];
	int e = wpath(from, wf);
	if (e == 0)
		e = wpath(to, wt);
	if (e < 0)
		return e;
	int replace = !(flags & LX_RENAME_NOREPLACE);
	if (!is_meta(wf) && share_denied(wf))
		return -LX_EACCES;
	HANDLE h = CreateFileW(wf, DELETE | SYNCHRONIZE, SHARE_ALL, NULL, OPEN_EXISTING,
			       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return LASTERR();
	/* 元と行き先をそれぞれ照らす (片方がメタデータの下でも、もう片方は照らす) */
	if ((!is_meta(wf) && ((e = check_handle(h, 1, NULL)) < 0 || (e = check_ancestor(h)) < 0)) ||
	    (!is_meta(wt) && (e = check_new(wt)) < 0)) {
		CloseHandle(h);
		return e;
	}
	size_t tl = wcslen(wt);
	size_t sz = offsetof(FILE_RENAME_INFO, FileName) + (tl + 1) * sizeof(WCHAR);
	FILE_RENAME_INFO *ri = calloc(1, sz);
	if (!ri) {
		CloseHandle(h);
		return -LX_ENOMEM;
	}
	/* FileRenameInfoEx: 先頭の4バイトがフラグ */
	*(DWORD *)ri = (replace ? RENAME_REPLACE : 0) | RENAME_POSIX | RENAME_IGNORE_READONLY;
	ri->FileNameLength = (DWORD)(tl * sizeof(WCHAR));
	memcpy(ri->FileName, wt, (tl + 1) * sizeof(WCHAR));
	e = 0;
	if (!SetFileInformationByHandle(h, CLASS_RENAME_EX, ri, (DWORD)sz)) {
		DWORD err = GetLastError();
		if (err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION) {
			CloseHandle(h);
			h = INVALID_HANDLE_VALUE;
			if (!MoveFileExW(wf, wt, replace ? MOVEFILE_REPLACE_EXISTING : 0))
				e = LASTERR();
		} else {
			e = lx_err(err);
		}
	}
	free(ri);
	if (h != INVALID_HANDLE_VALUE)
		CloseHandle(h);
	return e;
}

/* キャッシュの世代を前後で進める (cache_change_begin) */
static int h_rename(const char *from, const char *to, unsigned int flags)
{
	cache_change_begin(1);
	int r = h_rename_1(from, to, flags);
	cache_change_end();
	return r;
}

static int h_statfs(const char *path, struct lkl_hostfs_statfs *st)
{
	if (hostfs_broker)
		return r_statfs(path, st);
	WCHAR wp[WPATH_MAX];
	int e = wpath(path, wp);
	if (e < 0)
		return e;
	/* 許可の一覧があるときは、見せる場所 (共有か、許す規則) のあるドライブだけ答える */
	if (share_mode && !is_meta(wp)) {
		WCHAR f[WPATH_MAX];
		if (target_final(wp, f) < 0 || (decide(f).pol == HOSTFS_DENY && !allowed_below(f)))
			return -LX_EACCES;
	}
	/* ボリュームのルート ("\\?\C:\") で問い合わせる */
	wp[7] = 0;
	ULARGE_INTEGER avail, total, freeb;
	if (!GetDiskFreeSpaceExW(wp, &avail, &total, &freeb))
		return LASTERR();
	DWORD serial = 0, maxlen = 255;
	GetVolumeInformationW(wp, NULL, 0, &serial, &maxlen, NULL, NULL, 0);
	memset(st, 0, sizeof *st);
	st->bsize = 4096;
	st->blocks = total.QuadPart / 4096;
	st->bfree = freeb.QuadPart / 4096;
	st->bavail = avail.QuadPart / 4096;
	st->fsid[0] = (int)serial;
	st->namelen = maxlen;
	return 0;
}

/* --- 分けたとき (src/ydkd/split.c。docs/ydkd-split.md) ------------------------------------------
 * カーネル側はパスで行う操作 (守りの判定を含む) を broker に頼み、broker が開いたハンドルを受け取る。読み書き、
 * fsync、ディレクトリの続き、fd の stat はカーネル側がそのハンドルで行う。broker は下の hostfs_serve で、分けない
 * ときと同じ h_* を動かす (守りは broker の規則で判定する。カーネル側の規則は使わない)
 */
hostfs_broker_fn hostfs_broker;

/* 1 つか 2 つのパス (NUL で終わる) と、後ろに付けるもの。呼ぶたびに取る (LKL の CPU が複数だと同時に呼ばれる) */
#define HF_BUF_MAX (2 * WPATH_MAX + 256)

static long long hf_call(int op, const long long *a, int na, const char *p1, const char *p2, const void *x, unsigned xl,
			 void *out, unsigned outcap, unsigned *outlen, long long *h)
{
	size_t l1 = strlen(p1) + 1, l2 = p2 ? strlen(p2) + 1 : 0;
	if (l1 + l2 + xl > HF_BUF_MAX)
		return -LX_ENAMETOOLONG;
	unsigned char *buf = malloc(l1 + l2 + xl);
	if (!buf)
		return -LX_ENOMEM;
	memcpy(buf, p1, l1);
	if (p2)
		memcpy(buf + l1, p2, l2);
	if (xl)
		memcpy(buf + l1 + l2, x, xl);
	long long hh[4] = {0};
	long long r = hostfs_broker(HF_OP | op, a, na, buf, (unsigned)(l1 + l2 + xl), out, outcap, outlen, h ? h : hh);
	free(buf);
	return r;
}

static int r_stat_path(const char *path, struct lkl_hostfs_stat *st)
{
	unsigned n = 0;
	long long r = hf_call(HF_STAT, NULL, 0, path, NULL, NULL, 0, st, sizeof *st, &n, NULL);
	return r < 0 ? (int)r : n == sizeof *st ? 0 : -LX_EIO;
}

static int r_open(int op, const char *path, const long long *a, int na)
{
	long long h[4] = {0};
	long long r = hf_call(op, a, na, path, NULL, NULL, 0, NULL, 0, NULL, h);
	if (r < 0)
		return (int)r;
	if (!h[0])
		return -LX_EIO;
	return fd_new((HANDLE)(uintptr_t)h[0], (int)h[1]);
}

static void *r_opendir(const char *path, int *err)
{
	long long h[4] = {0};
	long long r = hf_call(HF_OPENDIR, NULL, 0, path, NULL, NULL, 0, NULL, 0, NULL, h);
	if (r < 0 || !h[0]) {
		*err = r < 0 ? (int)-r : LX_EIO;
		return NULL;
	}
	struct hdir *d = malloc(sizeof *d);
	if (!d) {
		CloseHandle((HANDLE)(uintptr_t)h[0]);
		*err = LX_ENOMEM;
		return NULL;
	}
	d->h = (HANDLE)(uintptr_t)h[0];
	d->self = (unsigned long long)h[1];
	d->pos = 0;
	d->winpos = 0;
	d->cur = NULL;
	d->restart = 1;
	d->eof = 0;
	return d;
}

static int r_setattr(const char *path, struct lkl_hostfs_iattr *a, int fd)
{
	/* 大きさは、書けるハンドルならそのまま変える (読むだけのハンドルなら broker がパスで開き直す) */
	struct lkl_hostfs_iattr c = *a;
	if ((c.valid & LKL_HOSTFS_ATTR_SIZE) && fd >= 0) {
		HANDLE h = fd_get(fd);
		FILE_END_OF_FILE_INFO eof;
		eof.EndOfFile.QuadPart = c.size;
		if (h)
			sparse_before_gap(h, c.size);
		if (h && SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
			c.valid &= ~LKL_HOSTFS_ATTR_SIZE;
			fd_set_end(fd, c.size);
		}
	}
	if (!c.valid)
		return 0;
	return (int)hf_call(HF_SETATTR, NULL, 0, path, NULL, &c, sizeof c, NULL, 0, NULL, NULL);
}

static int r_readlink(const char *path, char *buf, int size)
{
	long long a[1] = {size};
	unsigned n = 0;
	long long r = hf_call(HF_READLINK, a, 1, path, NULL, NULL, 0, buf, size > 0 ? (unsigned)size : 0, &n, NULL);
	return (int)r;
}

static int r_statfs(const char *path, struct lkl_hostfs_statfs *st)
{
	unsigned n = 0;
	long long r = hf_call(HF_STATFS, NULL, 0, path, NULL, NULL, 0, st, sizeof *st, &n, NULL);
	return r < 0 ? (int)r : n == sizeof *st ? 0 : -LX_EIO;
}

/* broker の fd の表からハンドルを抜き出す (閉じない) */
static HANDLE take_fd(int fd, int *flags)
{
	AcquireSRWLockExclusive(&fd_lock);
	HANDLE h = fd >= 0 && fd < nfds ? fds[fd] : NULL;
	if (h) {
		*flags = fdmeta[fd];
		fds[fd] = NULL;
	}
	ReleaseSRWLockExclusive(&fd_lock);
	return h;
}

/*
 * broker: カーネル側の要求を 1 つ処理する。data は入力 (パスなど) で、出力を書いて *len を出力の長さにする (大きさは
 * BK_DATA)。開いたハンドルは *oh に入れ (呼ぶ側がカーネル側に渡す)、値を ov[1] に入れる。戻り値は Linux の負の
 * エラーか 0 以上
 */
long long hostfs_serve(unsigned op, const long long *a, unsigned char *data, unsigned *len, void **oh, long long *ov)
{
	unsigned in = *len;
	*len = 0;
	*oh = NULL;
	/* パスは NUL で終わる。1 つ目と (要るなら) 2 つ目 */
	const char *p1 = (const char *)data, *p2 = NULL;
	size_t l1 = strnlen(p1, in);
	if (l1 == in)
		return -LX_EINVAL;
	size_t used = l1 + 1;
	if (op == HF_SYMLINK || op == HF_LINK || op == HF_RENAME) {
		p2 = (const char *)data + used;
		size_t l2 = strnlen(p2, in - used);
		if (l2 == in - used)
			return -LX_EINVAL;
		used += l2 + 1;
	}
	switch (op) {
	case HF_STAT: {
		struct lkl_hostfs_stat st;
		int r = h_stat_path(p1, &st);
		if (!r) {
			memcpy(data, &st, sizeof st);
			*len = sizeof st;
		}
		return r;
	}
	case HF_OPEN:
	case HF_CREATE: {
		int fd = op == HF_OPEN ? h_open(p1, a[0] != 0, a[1] != 0, a[2] != 0) : h_create(p1, (int)a[0]);
		if (fd < 0)
			return fd;
		int flags = 0;
		*oh = take_fd(fd, &flags);
		ov[1] = flags;
		return 0;
	}
	case HF_OPENDIR: {
		int err = 0;
		struct hdir *d = h_opendir(p1, &err);
		if (!d)
			return -err;
		*oh = d->h;
		ov[1] = (long long)d->self;
		free(d);
		return 0;
	}
	case HF_SETATTR: {
		struct lkl_hostfs_iattr ia;
		if (in - used != sizeof ia)
			return -LX_EINVAL;
		memcpy(&ia, data + used, sizeof ia);
		return h_setattr(p1, &ia, -1);
	}
	case HF_SYMLINK:
		return h_symlink(p1, p2);
	case HF_READLINK: {
		int size = (int)a[0];
		if (size < 0)
			return -LX_EINVAL;
		static char lbuf[REPARSE_MAX];
		if (size > (int)sizeof lbuf)
			size = (int)sizeof lbuf;
		int r = h_readlink(p1, lbuf, size);
		if (r > 0) {
			memcpy(data, lbuf, (size_t)r);
			*len = (unsigned)r;
		}
		return r;
	}
	case HF_UNLINK:
		return h_unlink(p1);
	case HF_RMDIR:
		return h_rmdir(p1);
	case HF_MKDIR:
		return h_mkdir(p1, (int)a[0]);
	case HF_MKNOD:
		return h_mknod(p1, (int)a[0], (unsigned)a[1], (unsigned)a[2]);
	case HF_LINK:
		return h_link(p1, p2);
	case HF_RENAME:
		return h_rename(p1, p2, (unsigned)a[0]);
	case HF_STATFS: {
		struct lkl_hostfs_statfs st;
		int r = h_statfs(p1, &st);
		if (!r) {
			memcpy(data, &st, sizeof st);
			*len = sizeof st;
		}
		return r;
	}
	}
	return -LX_EINVAL;
}

static struct lkl_hostfs_ops ops = {
	.stat = h_stat,
	.access = h_access,
	.open = h_open,
	.create = h_create,
	.close = h_close,
	.replace = h_replace,
	.read = h_read,
	.write = h_write,
	.fsync = h_fsync,
	.opendir = h_opendir,
	.seekdir = h_seekdir,
	.readdir = h_readdir,
	.closedir = h_closedir,
	.setattr = h_setattr,
	.symlink = h_symlink,
	.readlink = h_readlink,
	.unlink = h_unlink,
	.mkdir = h_mkdir,
	.rmdir = h_rmdir,
	.mknod = h_mknod,
	.link = h_link,
	.rename = h_rename,
	.statfs = h_statfs,
	.map = h_map,
};

struct lkl_hostfs_ops *hostfs_ops(void)
{
	/* メタデータの拡張属性を読み書きする関数 (分けたときのカーネル側は、メタデータの下のファイルを broker が開いた
	 * ハンドルで stat する。規則は持たないので hostfs_add_meta_dir を通らない) */
	if (!ea_query) {
		HMODULE nt = GetModuleHandleW(L"ntdll.dll");
		ea_query = (ea_query_fn)(void *)GetProcAddress(nt, "NtQueryEaFile");
		ea_set = (ea_set_fn)(void *)GetProcAddress(nt, "NtSetEaFile");
	}
	return &ops;
}
