/*
 * / に重ねる上の層 (ydk.conf の upper。boot.c の boot_set_upper) の片付け。ydkd が止まっているときに ydk.exe が
 * 動かす単発の ydkd (rootfs のイメージを使わず、カーネルの初期の ramfs を / にする)。
 *
 *   ydkd upper reset 上の層のディスク
 *     上の層を空にする (ディスクの中の upper/、work/、direct/ の中身を消す)。discard でマウントするので、消した分は
 *     イメージの穴になり、VHDX なら使った分が減る。ydk --reset-upper
 *   ydkd upper commit [--skip パス]... rootfs のイメージ 上の層のディスク
 *     上の層の中身を下の層 (元の root) に書き込み、上の層を空にする。ydk --commit-upper
 *
 * commit は、重ねて見えていたもの (OverlayFS の merged) を下の層に作る:
 * - 白抜き (0/0 の文字デバイス) は、下の層の同じ名前を消す
 * - opaque のディレクトリ (trusted.overlay.opaque が "y") は、下の層の同じディレクトリの中身を消してから写す
 * - ディレクトリは中を写し (無ければ作る。別の種類なら消して作る)、それ以外 (ファイル、シンボリックリンク、デバイス、
 *   FIFO、ソケット) は下の層のものを消してから作り直す (上書きしない。下の層のハードリンクの相手を変えないため)。
 *   上の層の中のハードリンクはハードリンクのまま
 * - 持ち主、モード、拡張属性 (trusted.overlay.* は除く)、更新時刻を写す。下の層に残ったディレクトリの拡張属性で、
 *   上の層に無いものは消す
 * 重ねるときに redirect_dir、metacopy、index を切っている (boot.c) ので、上の層はこの形だけになる。ほかの印
 * (trusted.overlay.redirect、metacopy。前に別の形で重ねた上の層) があれば、何も書かずに断る。
 * --skip のパス (ydk.conf の upper-direct。重ねを通さず、上の層の direct/ に入るもの) は書き込まない。
 * 全部写して sync できてから上の層を空にする (途中で失敗しても、上の層は残っているのでやり直せる)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define LOWER "/lower"
#define UPPER "/upperdisk"
#define PATHMAX 4096

static long long S(long nr, long long a, long long b, long long c, long long d, long long e, long long f)
{
	long long p[6] = {a, b, c, d, e, f};
	return lkl_syscall(nr, p);
}
#define S2(nr, a, b) S(nr, (long long)(a), (long long)(b), 0, 0, 0, 0)
#define S3(nr, a, b, c) S(nr, (long long)(a), (long long)(b), (long long)(c), 0, 0, 0)
#define S4(nr, a, b, c, d) S(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d), 0, 0)
#define S5(nr, a, b, c, d, e) S(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d), (long long)(e), 0)

#define AT LKL_AT_FDCWD
#define NOFOLLOW LKL_AT_SYMLINK_NOFOLLOW
#define O_DIR (LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_NOFOLLOW | LKL_O_CLOEXEC)

struct dent64 {
	uint64_t ino;
	int64_t off;
	unsigned short reclen;
	unsigned char type;
	char name[];
};

static int errors; /* 写せなかったもの (1 つでもあれば上の層を空にしない) */

/* 書き込まないパス (upper-direct。そこへの書き込みは上の層の direct/ に入り、upper/ の同じパスには bind の下に隠れた
 * ものしか無い) */
static char skip[8][256];
static int nskip;

static void fail(const char *what, const char *path, long long r)
{
	if (errors++ < 20)
		lkr_log("%s: %s (%lld)", what, path, r);
}

static int lstat_(const char *path, struct lkl_stat *st)
{
	return S4(__lkl__NR_newfstatat, AT, path, st, NOFOLLOW) < 0 ? -1 : 0;
}

/* path に name を足す (len は今の長さ)。長すぎれば -1 */
static int push(char *path, size_t len, const char *name)
{
	size_t n = strlen(name);
	if (len + 1 + n >= PATHMAX)
		return -1;
	path[len] = '/';
	memcpy(path + len + 1, name, n + 1);
	return 0;
}

/* ディレクトリの名前を順に cb に渡す (. と .. は除く)。cb の中で消してもよいよう、読んだ塊ごとに渡す */
static int each_entry(const char *dir, int (*cb)(void *ctx, const char *name, unsigned char type), void *ctx)
{
	long long fd = S3(__lkl__NR_openat, AT, dir, O_DIR);
	if (fd < 0) {
		fail("ディレクトリを開けません", dir, fd);
		return -1;
	}
	static char buf[32768];
	int r = 0;
	for (;;) {
		long long n = S3(__lkl__NR_getdents64, fd, buf, sizeof buf);
		if (n < 0) {
			fail("ディレクトリを読めません", dir, n);
			r = -1;
			break;
		}
		if (n == 0)
			break;
		/* 塊を写してから渡す (cb が再帰して buf を使うので) */
		char *copy = malloc((size_t)n);
		memcpy(copy, buf, (size_t)n);
		for (long long off = 0; off < n;) {
			struct dent64 *d = (struct dent64 *)(copy + off);
			off += d->reclen;
			if (!strcmp(d->name, ".") || !strcmp(d->name, ".."))
				continue;
			if (cb(ctx, d->name, d->type) < 0)
				r = -1;
		}
		free(copy);
	}
	S2(__lkl__NR_close, fd, 0);
	return r;
}

/* --- 消す ------------------------------------------------------------------------------------- */
static int rm_tree(char *path, size_t len);

struct rm_ctx {
	char *path;
	size_t len;
};

static int rm_child(void *ctx, const char *name, unsigned char type)
{
	(void)type;
	struct rm_ctx *c = ctx;
	if (push(c->path, c->len, name) < 0) {
		fail("パスが長すぎます", c->path, -36);
		return -1;
	}
	int r = rm_tree(c->path, c->len + 1 + strlen(name));
	c->path[c->len] = 0;
	return r;
}

/* ディレクトリの中身を消す (ディレクトリは残す)。消している間に読み飛ばしがあっても、空になるまで繰り返す */
static int clear_dir(char *path, size_t len)
{
	struct rm_ctx c = {path, len};
	for (int pass = 0; pass < 8; pass++) {
		if (each_entry(path, rm_child, &c) < 0)
			return -1;
		long long fd = S3(__lkl__NR_openat, AT, path, O_DIR);
		if (fd < 0)
			return -1;
		static char buf[1024];
		long long n = S3(__lkl__NR_getdents64, fd, buf, sizeof buf);
		S2(__lkl__NR_close, fd, 0);
		/* "." と ".." だけなら空 */
		int left = 0;
		for (long long off = 0; off < n;) {
			struct dent64 *d = (struct dent64 *)(buf + off);
			off += d->reclen;
			left |= strcmp(d->name, ".") && strcmp(d->name, "..");
		}
		if (!left)
			return 0;
	}
	fail("ディレクトリを空にできません", path, -39);
	return -1;
}

/* path を消す (ディレクトリなら中も)。無ければ何もしない */
static int rm_tree(char *path, size_t len)
{
	struct lkl_stat st;
	if (lstat_(path, &st) < 0)
		return 0;
	long long r;
	if (LKL_S_ISDIR(st.st_mode)) {
		if (clear_dir(path, len) < 0)
			return -1;
		r = S3(__lkl__NR_unlinkat, AT, path, LKL_AT_REMOVEDIR);
	} else {
		r = S3(__lkl__NR_unlinkat, AT, path, 0);
	}
	if (r < 0) {
		fail("消せません", path, r);
		return -1;
	}
	return 0;
}

/* --- 調べる (commit の前に、写せない印が無いか) ---------------------------------------------------- */
static int is_whiteout(const struct lkl_stat *st)
{
	return (st->st_mode & LKL_S_IFMT) == LKL_S_IFCHR && st->st_rdev == 0;
}

/* trusted.overlay.<name> があるか (値を val に。無ければ -1) */
static long long ovl_xattr(const char *path, const char *name, char *val, size_t n)
{
	char key[64];
	snprintf(key, sizeof key, "trusted.overlay.%s", name);
	return S4(__lkl__NR_lgetxattr, path, key, val, n);
}

static unsigned long long nfiles;

struct walk_ctx {
	char *path;
	size_t len;
};

static int check_tree(char *path, size_t len);

static int check_child(void *ctx, const char *name, unsigned char type)
{
	struct walk_ctx *c = ctx;
	if (push(c->path, c->len, name) < 0) {
		fail("パスが長すぎます", c->path, -36);
		return -1;
	}
	size_t l = c->len + 1 + strlen(name);
	int r = 0;
	char v[8];
	nfiles++;
	if (ovl_xattr(c->path, "redirect", v, sizeof v) >= 0 || ovl_xattr(c->path, "metacopy", v, sizeof v) >= 0) {
		lkr_log("上の層に redirect か metacopy の印があります (別の形で重ねた上の層です。書き込めません): %s",
			c->path + strlen(UPPER "/upper"));
		errors++;
		r = -1;
	} else if (type == 4 /* DT_DIR */) {
		r = check_tree(c->path, l);
	}
	c->path[c->len] = 0;
	return r;
}

static int check_tree(char *path, size_t len)
{
	struct walk_ctx c = {path, len};
	return each_entry(path, check_child, &c);
}

/* --- 写す ------------------------------------------------------------------------------------- */
/* 上の層の中のハードリンク (i ノード番号 → 下の層に作ったパス) */
struct link {
	uint64_t ino;
	char *path;
	struct link *next;
};
static struct link *links[1024];

static const char *link_find(uint64_t ino)
{
	for (struct link *l = links[ino % 1024]; l; l = l->next)
		if (l->ino == ino)
			return l->path;
	return NULL;
}

static void link_add(uint64_t ino, const char *path)
{
	struct link *l = malloc(sizeof *l);
	l->ino = ino;
	l->path = _strdup(path);
	l->next = links[ino % 1024];
	links[ino % 1024] = l;
}

static int skip_xattr(const char *name)
{
	return !strncmp(name, "trusted.overlay.", 16);
}

/* 拡張属性を写す。下の層にあって上の層に無いものは消す (残ったディレクトリ) */
static void copy_xattrs(const char *up, const char *lp)
{
	static char ulist[65536], llist[65536], val[65536];
	long long un = S3(__lkl__NR_llistxattr, up, ulist, sizeof ulist);
	long long ln = S3(__lkl__NR_llistxattr, lp, llist, sizeof llist);
	if (un < 0) {
		if (un != -95 /* EOPNOTSUPP */)
			fail("拡張属性を読めません", up, un);
		un = 0;
	}
	for (long long off = 0; ln > 0 && off < ln; off += strlen(llist + off) + 1) {
		const char *name = llist + off;
		int found = 0;
		for (long long o2 = 0; o2 < un && !found; o2 += strlen(ulist + o2) + 1)
			found = !strcmp(ulist + o2, name);
		if (!found && !skip_xattr(name))
			S2(__lkl__NR_lremovexattr, lp, name);
	}
	for (long long off = 0; off < un; off += strlen(ulist + off) + 1) {
		const char *name = ulist + off;
		if (skip_xattr(name))
			continue;
		long long n = S4(__lkl__NR_lgetxattr, up, name, val, sizeof val);
		long long r = n < 0 ? n : S5(__lkl__NR_lsetxattr, lp, name, val, n, 0);
		if (r < 0)
			fail("拡張属性をコピーできません", lp, r);
	}
}

/* 持ち主、モード、拡張属性、時刻 (この順。chown は setuid と file capability を消す) */
static void copy_meta(const char *up, const char *lp, const struct lkl_stat *st)
{
	long long r = S5(__lkl__NR_fchownat, AT, lp, st->st_uid, st->st_gid, NOFOLLOW);
	if (r < 0)
		fail("持ち主を変えられません", lp, r);
	if (!LKL_S_ISLNK(st->st_mode) && (r = S3(__lkl__NR_fchmodat, AT, lp, st->st_mode & 07777)) < 0)
		fail("モードを変えられません", lp, r);
	copy_xattrs(up, lp);
	long long ts[4] = {st->lkl_st_atime, (long long)st->st_atime_nsec, st->lkl_st_mtime, (long long)st->st_mtime_nsec};
	if ((r = S4(__lkl__NR_utimensat, AT, lp, ts, NOFOLLOW)) < 0)
		fail("時刻を変えられません", lp, r);
}

static int copy_file(const char *up, const char *lp)
{
	long long in = S3(__lkl__NR_openat, AT, up, LKL_O_RDONLY | LKL_O_NOFOLLOW | LKL_O_CLOEXEC);
	if (in < 0) {
		fail("開けません", up, in);
		return -1;
	}
	long long out = S4(__lkl__NR_openat, AT, lp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_EXCL | LKL_O_NOFOLLOW | LKL_O_CLOEXEC,
			   0600);
	if (out < 0) {
		S2(__lkl__NR_close, in, 0);
		fail("作れません", lp, out);
		return -1;
	}
	long long n;
	while ((n = S4(__lkl__NR_sendfile, out, in, 0, 1 << 20)) > 0)
		;
	S2(__lkl__NR_close, in, 0);
	long long c = S2(__lkl__NR_close, out, 0);
	if (n < 0 || c < 0) {
		fail("コピーできません", lp, n < 0 ? n : c);
		return -1;
	}
	return 0;
}

/* 上の層のディレクトリでないもの (up) を下の層 (lp。消してある) に作る */
static int make_node(const char *up, const char *lp, const struct lkl_stat *st)
{
	long long r;
	if (st->st_nlink > 1) {
		const char *first = link_find(st->st_ino);
		if (first) {
			if ((r = S5(__lkl__NR_linkat, AT, first, AT, lp, 0)) < 0) {
				fail("ハードリンクを作れません", lp, r);
				return -1;
			}
			return 0;
		}
	}
	switch (st->st_mode & LKL_S_IFMT) {
	case LKL_S_IFREG:
		if (copy_file(up, lp) < 0)
			return -1;
		break;
	case LKL_S_IFLNK: {
		static char target[PATHMAX];
		long long n = S4(__lkl__NR_readlinkat, AT, up, target, sizeof target - 1);
		if (n < 0) {
			fail("シンボリックリンクを読めません", up, n);
			return -1;
		}
		target[n] = 0;
		if ((r = S3(__lkl__NR_symlinkat, target, AT, lp)) < 0) {
			fail("シンボリックリンクを作れません", lp, r);
			return -1;
		}
		break;
	}
	default: /* デバイス、FIFO、ソケット */
		if ((r = S4(__lkl__NR_mknodat, AT, lp, st->st_mode & (LKL_S_IFMT | 07777), st->st_rdev)) < 0) {
			fail("作れません", lp, r);
			return -1;
		}
	}
	copy_meta(up, lp, st);
	if (st->st_nlink > 1)
		link_add(st->st_ino, lp);
	return 0;
}

struct merge_ctx {
	char *up, *lp;
	size_t ul, ll;
};

static int merge_dir(char *up, size_t ul, char *lp, size_t ll);

static int merge_child(void *ctx, const char *name, unsigned char type)
{
	(void)type;
	struct merge_ctx *c = ctx;
	if (push(c->up, c->ul, name) < 0 || push(c->lp, c->ll, name) < 0) {
		fail("パスが長すぎます", c->up, -36);
		c->up[c->ul] = c->lp[c->ll] = 0;
		return -1;
	}
	size_t ul = c->ul + 1 + strlen(name), ll = c->ll + 1 + strlen(name);
	struct lkl_stat st, lst;
	int r = 0;
	const char *rel = c->lp + strlen(LOWER);
	int skipped = 0;
	for (int i = 0; i < nskip; i++)
		skipped |= !strcmp(rel, skip[i]);
	if (skipped) {
		/* 何もしない */
	} else if (lstat_(c->up, &st) < 0) {
		fail("調べられません", c->up, -2);
		r = -1;
	} else if (is_whiteout(&st)) {
		r = rm_tree(c->lp, ll);
	} else if (LKL_S_ISDIR(st.st_mode)) {
		int have = lstat_(c->lp, &lst) == 0;
		if (have && !LKL_S_ISDIR(lst.st_mode)) {
			r = rm_tree(c->lp, ll);
			have = 0;
		}
		if (!r && !have) {
			long long m = S3(__lkl__NR_mkdirat, AT, c->lp, 0700);
			if (m < 0) {
				fail("ディレクトリを作れません", c->lp, m);
				r = -1;
			}
		}
		if (!r && (r = merge_dir(c->up, ul, c->lp, ll)) == 0)
			copy_meta(c->up, c->lp, &st);
	} else {
		r = rm_tree(c->lp, ll);
		if (!r)
			r = make_node(c->up, c->lp, &st);
	}
	c->up[c->ul] = c->lp[c->ll] = 0;
	return r;
}

/* 上の層のディレクトリ up の中身を下の層の lp (ディレクトリ) に写す */
static int merge_dir(char *up, size_t ul, char *lp, size_t ll)
{
	char v[8];
	long long n = ovl_xattr(up, "opaque", v, sizeof v);
	if (n == 1 && v[0] == 'y' && clear_dir(lp, ll) < 0)
		return -1;
	struct merge_ctx c = {up, lp, ul, ll};
	return each_entry(up, merge_child, &c);
}

/* --- 入口 ------------------------------------------------------------------------------------- */
/* 上の層のディスクの upper/ と work/ の中を消す */
static int clear_upper(void)
{
	static char p[PATHMAX];
	int r = 0;
	static const char *const dirs[] = {UPPER "/upper", UPPER "/work", UPPER "/direct"};
	for (int i = 0; i < 3; i++) {
		struct lkl_stat st;
		snprintf(p, sizeof p, "%s", dirs[i]);
		if (lstat_(p, &st) == 0 && clear_dir(p, strlen(p)) < 0)
			r = -1;
	}
	/* 空いた場所をまとめてイメージに返す (fstrim。discard のマウントでも、消した直後の分はまだ返っていない) */
	S(__lkl__NR_sync, 0, 0, 0, 0, 0, 0);
	long long fd = S3(__lkl__NR_openat, AT, UPPER, O_DIR);
	if (fd >= 0) {
		uint64_t range[3] = {0, ~0ull, 0}; /* struct fstrim_range */
		long long t = S3(__lkl__NR_ioctl, fd, 0xC0185879 /* FITRIM */, range);
		if (t < 0 && lkr_verbose)
			lkr_log("FITRIM: %lld", t);
		S2(__lkl__NR_close, fd, 0);
	}
	return r;
}

static int usage(void)
{
	fprintf(stderr, "使い方: ydkd upper reset 上の層のディスク\n"
			"        ydkd upper commit [--skip パス]... rootfs.img 上の層のディスク\n"
			"  (ydkd が止まっているときに。ふつうは ydk --reset-upper、ydk --commit-upper)\n");
	return 2;
}

int upper_command(int argc, char **argv)
{
	int ai = 2;
	if (ai < argc && !strcmp(argv[ai], "-v"))
		lkr_verbose = 1, ai++;
	if (ai >= argc)
		return usage();
	int commit = !strcmp(argv[ai], "commit");
	if (!commit && strcmp(argv[ai], "reset"))
		return usage();
	ai++;
	/* --skip: 書き込まないパス (ydk.conf の upper-direct) */
	while (commit && ai + 1 < argc && !strcmp(argv[ai], "--skip")) {
		if (nskip == 8 || snprintf(skip[nskip], sizeof skip[0], "%s", argv[ai + 1]) >= (int)sizeof skip[0])
			return usage();
		for (size_t n = strlen(skip[nskip]); n > 1 && skip[nskip][n - 1] == '/';)
			skip[nskip][--n] = 0;
		nskip++;
		ai += 2;
	}
	if (argc - ai != (commit ? 2 : 1))
		return usage();
	const char *img = commit ? argv[ai] : NULL, *upper = argv[argc - 1];
	char spec[MAX_PATH + 32];
	DWORD at = img ? GetFileAttributesA(img) : 0;
	if (img && (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY))) {
		fprintf(stderr, "ydkd: %s は ext4 のイメージではありません\n", img);
		return 2;
	}
	snprintf(spec, sizeof spec, "%s:" UPPER, upper);
	if (boot_add_disk(spec) < 0)
		return usage();
	if (img) {
		snprintf(spec, sizeof spec, "%s:" LOWER, img);
		if (boot_add_disk(spec) < 0)
			return usage();
	}
	boot_set_gpu(0);
	int code = 0;
	if (boot_kernel(NULL, lkr_verbose) < 0) {
		code = 1;
		goto out;
	}
	struct lkl_stat st, root, ust, lst;
	static char up[PATHMAX], lp[PATHMAX];
	snprintf(up, sizeof up, UPPER "/upper");
	/* マウントできなければ、マウント先は初めの ramfs の空のディレクトリのまま (mount_extra_disks は知らせるだけ) */
	if (lstat_("/", &root) < 0 || lstat_(UPPER, &ust) < 0 || ust.st_dev == root.st_dev ||
	    (img && (lstat_(LOWER, &lst) < 0 || lst.st_dev == root.st_dev))) {
		lkr_log("ディスクをマウントできませんでした (ext4 でないか、壊れています)");
		code = 1;
		goto unmount; /* マウントできたほうは外す (ジャーナルを残さない) */
	}
	if (lstat_(up, &st) < 0) {
		lkr_log("上の層は空です (%s に upper/ がありません)", upper);
	} else if (commit) {
		snprintf(lp, sizeof lp, LOWER);
		if (check_tree(up, strlen(up)) < 0 || errors) {
			lkr_log("何も書かずにやめました");
			code = 1;
		} else {
			lkr_log("上の層の %llu 項目を %s に書き込みます", nfiles, img);
			/* / そのものの持ち主やモードは写さない (上の層の upper/ は ydkd が作ったもので、元の / の写しではない) */
			merge_dir(up, strlen(up), lp, strlen(lp));
			S(__lkl__NR_sync, 0, 0, 0, 0, 0, 0);
			if (errors) {
				lkr_log("書き込めなかったものが %d 個あります。上の層はそのまま残します (下の層は途中まで書き換わっています)",
					errors);
				code = 1;
			} else if (clear_upper() < 0) {
				lkr_log("書き込みました。上の層を空にできませんでした (同じものをもう一度書き込んでも結果は同じです)");
				code = 1;
			} else {
				lkr_log("書き込んで、上の層を空にしました");
			}
		}
	} else {
		if (clear_upper() < 0) {
			lkr_log("上の層を空にできませんでした");
			code = 1;
		} else {
			lkr_log("上の層を空にしました");
		}
	}
unmount:
	boot_unmount_disks();
out:
	vhdx_flush_all();
	/* LKL のスレッドがロックを持ったまま止まると DLL の後始末が待ち続けるので、後始末なしで終わる (main.c と同じ) */
	TerminateProcess(GetCurrentProcess(), code);
	return code;
}
