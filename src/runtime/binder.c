/*
 * binder の写像 (internal/android.md)。
 *
 * MMU の無い LKL の binder は、受け手の写像にページを差し込めない (patches/lkl/0037)。そこで写像はこのプロセスが
 * 自分のメモリとして持つ: mmap では予約だけの匿名の写像を作って BINDER_HOST_MAP でカーネルに知らせ、
 * BINDER_WRITE_READ で受け取ったバッファ (BR_TRANSACTION、BR_TRANSACTION_SEC_CTX、BR_REPLY の data.ptr.buffer) を、
 * アプリに戻る前に BINDER_HOST_READ_BUFFER で写像に写す。写したページは読むだけにする (Linux の binder の写像には
 * 書けない)。送る側の入れ子のポインタは、ydkproc では marshal.c がスロットに写す。ydkrun ではカーネルが直接読む。
 */
#include <string.h>
#include <lkl.h>
#include "runtime.h"

#define EPERM 1
#define EFAULT 14
#define EACCES 13
#define EINVAL 22
#define ENOMEM 12

#define BINDER_HOST_MAP 0x401062f0u
#define BINDER_HOST_UNMAP 0x000062f1u
#define BINDER_HOST_READ_BUFFER 0xc02862f2u
#define BR_TRANSACTION 0x80407202u
#define BR_TRANSACTION_SEC_CTX 0x80487202u
#define BR_REPLY 0x80407203u

struct bwr {
	u64 write_size, write_consumed, write_buffer;
	u64 read_size, read_consumed, read_buffer;
};

struct host_read {
	u64 buffer, offset, dst, len, size;
};

/* 写像 (プロセスに 3 つまで: binder、hwbinder、vndbinder。余裕を持たせる) */
#define BMAP_MAX 16
static struct bmap {
	u64 addr, len;
	u64 rdev, ino; /* fd が同じファイルを指しているかの確かめ (fd の番号は使い回される) */
	i64 fd;
} bmap[BMAP_MAX];
static int nbmap;
/* 表と、写像のページの保護の切り替え (読むだけ ⇔ 書ける) を守る。隣り合うバッファは同じページを使うので、
 * 別のスレッドが書いている途中で読むだけに戻さないよう、写す間は持ったままにする */
static SRWLOCK block = SRWLOCK_INIT;

static int dev_major(u64 rdev)
{
	return (int)(((rdev >> 8) & 0xfff) | ((rdev >> 32) & ~0xfffull));
}

/* binderfs のデバイスの major (/proc/devices の "binder")。無ければ 0。/proc を読めなければ覚えない (マウント前など) */
static int binder_major(void)
{
	static int major = -1;
	if (major >= 0)
		return major;
	int found = 0;
	i64 fd = LK4(__lkl__NR_openat, LKL_AT_FDCWD, "/proc/devices", 0 /* O_RDONLY */ | 02000000 /* O_CLOEXEC */, 0);
	if (fd < 0)
		return 0;
	{
		char buf[4096];
		i64 n = 0, r;
		while (n < (i64)sizeof buf - 1 && (r = LK3(__lkl__NR_read, fd, buf + n, sizeof buf - 1 - n)) > 0)
			n += r;
		LK1(__lkl__NR_close, fd);
		buf[n > 0 ? n : 0] = 0;
		/* "Character devices:" の節の "NNN binder" */
		char *p = strstr(buf, "Character devices:"), *end = strstr(buf, "Block devices:");
		for (; p && (!end || p < end); p = strchr(p, '\n')) {
			if (*p == '\n')
				p++;
			int m = 0;
			char *q = p;
			while (*q == ' ')
				q++;
			while (*q >= '0' && *q <= '9')
				m = m * 10 + (*q++ - '0');
			if (m && !strncmp(q, " binder\n", 8)) {
				found = m;
				break;
			}
		}
	}
	major = found;
	return major;
}

int binder_is_dev(u64 rdev)
{
	int m = binder_major();
	return m && dev_major(rdev) == m;
}

static int same_file(i64 fd, u64 rdev, u64 ino)
{
	struct lkl_stat st;
	return LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH) == 0 && st.st_rdev == rdev && st.st_ino == ino;
}

/*
 * mmap の続き: sys.c が [addr, addr + len) に予約だけの匿名の写像を作った後で呼ぶ。カーネルに知らせて表に載せる。
 * 失敗なら負のエラー (sys.c が写像を外す)
 */
i64 binder_map(u64 addr, u64 len, i64 fd)
{
	struct lkl_stat st;
	if (LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH) < 0)
		return -EINVAL;
	AcquireSRWLockExclusive(&block);
	i64 r = nbmap < BMAP_MAX ? 0 : -ENOMEM;
	if (r == 0) {
		u64 m[2] = {addr, len};
		r = LK3(__lkl__NR_ioctl, fd, BINDER_HOST_MAP, m);
	}
	if (r == 0)
		bmap[nbmap++] = (struct bmap){addr, len, st.st_rdev, st.st_ino, fd};
	ReleaseSRWLockExclusive(&block);
	return r;
}

/* munmap と MAP_FIXED の上書き: 範囲にかかる写像をカーネルの側でも外す (Linux の binder_vma_close) */
void binder_unmap(u64 addr, u64 len)
{
	if (!__atomic_load_n(&nbmap, __ATOMIC_RELAXED))
		return;
	AcquireSRWLockExclusive(&block);
	for (int i = 0; i < nbmap; i++) {
		struct bmap *b = &bmap[i];
		if (b->addr >= addr + len || addr >= b->addr + b->len)
			continue;
		/* fd を閉じた後ならカーネルはもう外している (patches/lkl/0037 の binder_release) */
		if (same_file(b->fd, b->rdev, b->ino))
			LK3(__lkl__NR_ioctl, b->fd, BINDER_HOST_UNMAP, 0);
		bmap[i--] = bmap[--nbmap];
	}
	ReleaseSRWLockExclusive(&block);
}

int binder_overlaps(u64 addr, u64 len)
{
	if (!__atomic_load_n(&nbmap, __ATOMIC_RELAXED))
		return 0;
	int hit = 0;
	AcquireSRWLockShared(&block);
	for (int i = 0; i < nbmap; i++)
		if (bmap[i].addr < addr + len && addr < bmap[i].addr + bmap[i].len)
			hit = 1;
	ReleaseSRWLockShared(&block);
	return hit;
}

/* a を含む写像の範囲 ([*lo, *hi))。/proc/self/maps が、予約だけのページも r--p で載せる (procmaps.c) */
int binder_span(u64 a, u64 *lo, u64 *hi)
{
	if (!__atomic_load_n(&nbmap, __ATOMIC_RELAXED))
		return 0;
	int hit = 0;
	AcquireSRWLockShared(&block);
	for (int i = 0; i < nbmap && !hit; i++)
		if (a >= bmap[i].addr && a < bmap[i].addr + bmap[i].len) {
			*lo = bmap[i].addr;
			*hi = bmap[i].addr + bmap[i].len;
			hit = 1;
		}
	ReleaseSRWLockShared(&block);
	return hit;
}

/* fork の子: 写像は引き継がない (Linux の VM_DONTCOPY)。親が受け取ったデータを子に残さない */
void binder_after_fork(void)
{
	InitializeSRWLock(&block);
	for (int i = 0; i < nbmap; i++)
		VirtualFree((void *)bmap[i].addr, bmap[i].len, MEM_DECOMMIT);
	nbmap = 0;
}

/* [a, a + n) を含むページを、書ける (rw) / 読むだけにする。予約だけのページはコミットする */
static int set_pages(u64 a, u64 n, int rw)
{
	u64 s = a & ~(u64)(PAGE_SZ - 1), e = (a + n + PAGE_SZ - 1) & ~(u64)(PAGE_SZ - 1);
	DWORD old;
	if (rw && !VirtualAlloc((void *)s, e - s, MEM_COMMIT, PAGE_READWRITE))
		return -1;
	return VirtualProtect((void *)s, e - s, rw ? PAGE_READWRITE : PAGE_READONLY, &old) ? 0 : -1;
}

/* 受け取ったバッファ (カーネルの中) を、写像のその番地に写す。block を持って呼ぶ */
static void fill_buffer(i64 fd, u64 buf, u64 guess)
{
	struct bmap *b = NULL;
	for (int i = 0; i < nbmap; i++)
		if (buf >= bmap[i].addr && buf < bmap[i].addr + bmap[i].len)
			b = &bmap[i];
	if (!b)
		return;
	u64 room = b->addr + b->len - buf, off = 0, want = guess < room ? guess : room;
	if (!want)
		want = room < PAGE_SZ ? room : PAGE_SZ;
	for (int tries = 0; tries < 2; tries++) {
		if (set_pages(buf + off, want, 1) < 0)
			break;
		struct host_read rd = {buf, off, buf + off, want, 0};
		i64 r = LK3(__lkl__NR_ioctl, fd, BINDER_HOST_READ_BUFFER, &rd);
		set_pages(buf + off, want, 0);
		if (r < 0) {
			lkr_log("binder: バッファ 0x%llx をコピーできません (%lld)", (unsigned long long)buf, (long long)r);
			return;
		}
		off += rd.len;
		/* 推し量った大きさ (データとオフセットの表) より大きい (scatter-gather のバッファ、セキュリティの文脈) */
		if (off >= rd.size || rd.len < want)
			return;
		want = rd.size - off;
		if (want > room - off)
			want = room - off;
		if (!want)
			return;
	}
}

/* 読んだ BR_* の列をたどって、受け取ったバッファを写す */
static void fill_read(i64 fd, u64 ubuf, u64 n)
{
	u64 pos = 0;
	AcquireSRWLockExclusive(&block);
	while (pos + 4 <= n) {
		u32 cmd;
		if (uc_copy(&cmd, (void *)(ubuf + pos), 4) < 0)
			break;
		u64 size = (cmd >> 16) & 0x3fff;
		if (pos + 4 + size > n)
			break;
		if (cmd == BR_TRANSACTION || cmd == BR_TRANSACTION_SEC_CTX || cmd == BR_REPLY) {
			/* struct binder_transaction_data: data_size (32)、offsets_size (40)、data.ptr.buffer (48) */
			u64 tr[8];
			if (uc_copy(tr, (void *)(ubuf + pos + 4), sizeof tr) == 0 && tr[6])
				fill_buffer(fd, tr[6], ((tr[4] + 7) & ~7ull) + ((tr[5] + 7) & ~7ull));
		}
		pos += 4 + size;
	}
	ReleaseSRWLockExclusive(&block);
}

/*
 * BINDER_WRITE_READ (ioctl の番号は sys.c が見る)。カーネルに渡し (ydkproc では marshal.c が入れ子を写す)、読めた
 * 分の BR_* が指すバッファを写像に写してからアプリに戻る
 */
i64 binder_write_read(i64 fd, i64 uarg)
{
	struct bwr b0, b1;
	int have = uarg && uc_copy(&b0, (void *)uarg, sizeof b0) == 0;
	i64 r = LK3(__lkl__NR_ioctl, fd, BINDER_WRITE_READ_IOC, uarg);
	if (have && __atomic_load_n(&nbmap, __ATOMIC_RELAXED) && uc_copy(&b1, (void *)uarg, sizeof b1) == 0 &&
	    b1.read_consumed > b0.read_consumed && b1.read_consumed <= b0.read_size)
		fill_read(fd, b0.read_buffer + b0.read_consumed, b1.read_consumed - b0.read_consumed);
	return r;
}
