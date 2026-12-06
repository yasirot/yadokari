/*
 * binder (patches/lkl/0037、src/runtime/binder.c、internal/android.md): binderfs をマウントしてデバイスを作り、子 (context manager)
 * と親 (使う側) でやり取りする。データの往復、fd (BINDER_TYPE_FD)、scatter-gather と fd の配列 (BINDER_TYPE_PTR と FDA)、
 * oneway、大きなトランザクション、写像に書けないこと、fork の子に写像が残らないこと (VM_DONTCOPY)、死の知らせ、
 * munmap と写し直し (EBUSY) を確かめる。往復の速さも出す。root でないか binderfs が無ければ SKIP。
 *   gcc -O2 -o bindertest tests/linux/bindertest.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/android/binderfs.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAPSZ (1024 * 1024 - 2 * 4096) /* libbinder の ProcessState と同じ */
#define BIG (500 * 1024)
#define SG_A 3000
#define PINGS 2000

enum { C_ECHO = 1, C_FD, C_SG, C_ONEWAY, C_AFTER_ONEWAY, C_BIG, C_PING, C_QUIT = 99 };

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fflush(stdout);
	if (!ok)
		fails++;
}

static char dev[128];

static void on_alarm(int s)
{
	(void)s;
	static const char m[] = "FAIL 時間切れ (返事か知らせが来ない)\n";
	if (write(1, m, sizeof m - 1) < 0)
		_exit(2);
	_exit(1);
}

static uint8_t pat(size_t i, int salt)
{
	return (uint8_t)(i * 13 + (i >> 9) + salt);
}

static int bopen(void **map, int prot)
{
	int fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;
	struct binder_version v = {0};
	if (ioctl(fd, BINDER_VERSION, &v) < 0 || v.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION) {
		close(fd);
		return -1;
	}
	*map = mmap(NULL, MAPSZ, prot, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
	if (*map == MAP_FAILED) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static int bwr(int fd, const void *w, size_t wn, void *r, size_t rn, size_t *got)
{
	struct binder_write_read b = {.write_size = wn, .write_buffer = (uintptr_t)w,
				      .read_size = rn, .read_buffer = (uintptr_t)r};
	int ret;
	do
		ret = ioctl(fd, BINDER_WRITE_READ, &b);
	while (ret < 0 && errno == EINTR);
	if (got)
		*got = b.read_consumed;
	return ret;
}

static int bcmd(int fd, uint32_t cmd, const void *arg, size_t n)
{
	uint8_t w[64];
	memcpy(w, &cmd, 4);
	memcpy(w + 4, arg, n);
	return bwr(fd, w, 4 + n, NULL, 0, NULL);
}

/* --- 子: context manager ------------------------------------------------------- */
static int oneway_seen, oneway_ok;

static void reply(int fd, binder_uintptr_t freeme, const void *data, size_t n)
{
	struct {
		uint32_t c1;
		binder_uintptr_t ptr;
		uint32_t c2;
		struct binder_transaction_data tr;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.c1 = BC_FREE_BUFFER;
	w.ptr = freeme;
	w.c2 = BC_REPLY;
	w.tr.data_size = n;
	w.tr.data.ptr.buffer = (uintptr_t)data;
	bwr(fd, &w, sizeof w, NULL, 0, NULL);
}

static void free_buffer(int fd, binder_uintptr_t p)
{
	bcmd(fd, BC_FREE_BUFFER, &p, sizeof p);
}

static int read_fd(int f, const char *want)
{
	char b[64] = {0};
	int ok = pread(f, b, sizeof b - 1, 0) == (ssize_t)strlen(want) && !strcmp(b, want);
	close(f);
	return ok;
}

/* 1 つのトランザクションを処理する。C_QUIT なら 1 */
static int handle(int fd, const struct binder_transaction_data *tr, const uint8_t *map)
{
	const uint8_t *d = (const uint8_t *)(uintptr_t)tr->data.ptr.buffer;
	const binder_size_t *offs = (const binder_size_t *)(uintptr_t)tr->data.ptr.offsets;
	uint32_t err = 0;
	static uint8_t out[BIG + 4];
	size_t on = 4;
	/* 受け取ったバッファは自分の写像の中 */
	if (d < map || d + tr->data_size > map + MAPSZ)
		err |= 0x100;
	switch (tr->code) {
	case C_ECHO:
		for (size_t i = 0; i < tr->data_size; i++)
			out[4 + i] = d[i] ^ 0x5a;
		on += tr->data_size;
		break;
	case C_FD: {
		struct binder_fd_object fo;
		if (tr->offsets_size != sizeof(binder_size_t) || tr->data_size < sizeof fo) {
			err |= 1;
			break;
		}
		memcpy(&fo, d + offs[0], sizeof fo);
		if (fo.hdr.type != BINDER_TYPE_FD || !read_fd((int)fo.fd, "fd-ok"))
			err |= 2;
		break;
	}
	case C_SG: {
		struct binder_buffer_object a, b;
		struct binder_fd_array_object fa;
		if (tr->offsets_size != 3 * sizeof(binder_size_t)) {
			err |= 1;
			break;
		}
		memcpy(&a, d + offs[0], sizeof a);
		memcpy(&b, d + offs[1], sizeof b);
		memcpy(&fa, d + offs[2], sizeof fa);
		const uint8_t *pa = (const uint8_t *)(uintptr_t)a.buffer;
		if (a.hdr.type != BINDER_TYPE_PTR || a.length != SG_A || pa < map || pa + SG_A > map + MAPSZ) {
			err |= 2;
			break;
		}
		for (size_t i = 0; i < SG_A; i++)
			if (pa[i] != pat(i, 7))
				err |= 4;
		const int *fds = (const int *)(uintptr_t)b.buffer;
		if (b.hdr.type != BINDER_TYPE_PTR || fa.hdr.type != BINDER_TYPE_FDA || fa.num_fds != 2 ||
		    !read_fd(fds[0], "fda-0") || !read_fd(fds[1], "fda-1"))
			err |= 8;
		break;
	}
	case C_ONEWAY:
		oneway_seen++;
		oneway_ok = tr->data_size == 5 && !memcmp(d, "async", 5) && (tr->flags & TF_ONE_WAY);
		free_buffer(fd, tr->data.ptr.buffer);
		return 0; /* 返事は無い */
	case C_AFTER_ONEWAY:
		err = oneway_seen == 1 && oneway_ok ? 0 : 1;
		break;
	case C_BIG: {
		uint32_t sum = 0;
		for (size_t i = 0; i < tr->data_size; i++)
			sum = sum * 31 + d[i];
		memcpy(out + 4, &sum, 4);
		on += 4;
		break;
	}
	case C_PING:
	case C_QUIT:
		break;
	default:
		err = 0x200;
	}
	memcpy(out, &err, 4);
	reply(fd, tr->data.ptr.buffer, out, on);
	return tr->code == C_QUIT;
}

static int server(int ready)
{
	void *map;
	int fd = bopen(&map, PROT_READ);
	struct flat_binder_object mgr = {.flags = FLAT_BINDER_FLAG_ACCEPTS_FDS};
	if (fd < 0 || ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &mgr) < 0) {
		if (write(ready, "E", 1) < 0)
			return 3;
		return 1;
	}
	uint32_t enter = BC_ENTER_LOOPER;
	bwr(fd, &enter, 4, NULL, 0, NULL);
	if (write(ready, "R", 1) < 0)
		return 3;
	for (;;) {
		uint8_t rb[512];
		size_t got;
		if (bwr(fd, NULL, 0, rb, sizeof rb, &got) < 0)
			return 2;
		for (size_t p = 0; p + 4 <= got;) {
			uint32_t cmd;
			memcpy(&cmd, rb + p, 4);
			p += 4;
			if (cmd == BR_TRANSACTION) {
				struct binder_transaction_data tr;
				memcpy(&tr, rb + p, sizeof tr);
				if (handle(fd, &tr, map))
					return 0; /* 終わる: 親に死の知らせが届く */
			} else if (cmd == BR_INCREFS || cmd == BR_ACQUIRE) {
				struct binder_ptr_cookie pc;
				memcpy(&pc, rb + p, sizeof pc);
				bcmd(fd, cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, &pc, sizeof pc);
			}
			p += _IOC_SIZE(cmd);
		}
	}
}

/* --- 親: 使う側 ---------------------------------------------------------------- */
static uint8_t *cmap;
static binder_uintptr_t dead_cookie;
static uint8_t *last_reply; /* 最後に受け取った返事 (写像の中) */

/* handle 0 に送って返事を待つ。返事のデータを rep (n バイトまで) に写し、長さを返す。死んでいれば -2、失敗は -3 */
static long call(int fd, uint32_t code, uint32_t flags, const void *data, size_t dn, const binder_size_t *offs,
		 size_t on, size_t sgsize, void *rep, size_t rn)
{
	struct {
		uint32_t cmd;
		struct binder_transaction_data_sg sg;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.cmd = sgsize ? BC_TRANSACTION_SG : BC_TRANSACTION;
	w.sg.transaction_data.code = code;
	w.sg.transaction_data.flags = flags | TF_ACCEPT_FDS;
	w.sg.transaction_data.data_size = dn;
	w.sg.transaction_data.offsets_size = on * sizeof(binder_size_t);
	w.sg.transaction_data.data.ptr.buffer = (uintptr_t)data;
	w.sg.transaction_data.data.ptr.offsets = (uintptr_t)offs;
	w.sg.buffers_size = sgsize;
	size_t wn = 4 + (sgsize ? sizeof w.sg : sizeof w.sg.transaction_data);
	const void *wp = &w;
	for (;;) {
		uint8_t rb[256];
		size_t got;
		if (bwr(fd, wp, wn, rb, sizeof rb, &got) < 0)
			return -1;
		wp = NULL, wn = 0;
		for (size_t p = 0; p + 4 <= got;) {
			uint32_t cmd;
			memcpy(&cmd, rb + p, 4);
			p += 4;
			if (cmd == BR_REPLY) {
				struct binder_transaction_data tr;
				memcpy(&tr, rb + p, sizeof tr);
				const uint8_t *d = (const uint8_t *)(uintptr_t)tr.data.ptr.buffer;
				size_t n = tr.data_size < rn ? tr.data_size : rn;
				memcpy(rep, d, n);
				last_reply = (uint8_t *)d;
				free_buffer(fd, tr.data.ptr.buffer);
				return (long)tr.data_size;
			}
			if (cmd == BR_TRANSACTION_COMPLETE && (flags & TF_ONE_WAY))
				return 0;
			if (cmd == BR_DEAD_REPLY)
				return -2;
			if (cmd == BR_FAILED_REPLY)
				return -3;
			if (cmd == BR_DEAD_BINDER)
				memcpy(&dead_cookie, rb + p, sizeof dead_cookie);
			p += _IOC_SIZE(cmd);
		}
	}
}

static sigjmp_buf jb;
static void on_segv(int s)
{
	(void)s;
	siglongjmp(jb, 1);
}

/* p を読めるか (書くなら w) */
static int touch(volatile uint8_t *p, int w)
{
	struct sigaction sa = {.sa_handler = on_segv}, old;
	sigaction(SIGSEGV, &sa, &old);
	int ok = 0;
	if (!sigsetjmp(jb, 1)) {
		if (w)
			*p = 1;
		else
			(void)*p;
		ok = 1;
	}
	sigaction(SIGSEGV, &old, NULL);
	return ok;
}

static int memfd_with(const char *s)
{
	int f = memfd_create("bindertest", MFD_CLOEXEC);
	if (write(f, s, strlen(s)) < 0) {
		close(f);
		return -1;
	}
	return f;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void)
{
	/* binderfs のデバイスを作る */
	char dir[] = "/tmp/bindertest-XXXXXX";
	if (!mkdtemp(dir) || mount("binder", dir, "binder", 0, NULL) < 0) {
		printf("SKIP binderfs をマウントできない (%s。root と CONFIG_ANDROID_BINDERFS が要る)\n", strerror(errno));
		rmdir(dir);
		return 0;
	}
	char ctlpath[160];
	snprintf(ctlpath, sizeof ctlpath, "%s/binder-control", dir);
	int ctl = open(ctlpath, O_RDWR | O_CLOEXEC);
	struct binderfs_device bd = {0};
	strcpy(bd.name, "ydktest");
	check(ctl >= 0 && ioctl(ctl, BINDER_CTL_ADD, &bd) == 0, "binderfs をマウントして BINDER_CTL_ADD でデバイスを作る");
	snprintf(dev, sizeof dev, "%s/ydktest", dir);
	signal(SIGALRM, on_alarm);
	alarm(30);

	int pfd[2];
	if (pipe(pfd) < 0)
		return 1;
	pid_t srv = fork();
	if (srv == 0) {
		close(pfd[0]);
		_exit(server(pfd[1]));
	}
	close(pfd[1]);
	char st = 0;
	if (read(pfd[0], &st, 1) != 1)
		st = 0;
	check(st == 'R', "子が open、mmap、BINDER_SET_CONTEXT_MGR_EXT、BC_ENTER_LOOPER");
	if (st != 'R') {
		kill(srv, SIGKILL);
		return 1;
	}

	void *mp;
	int fd = bopen(&mp, PROT_READ);
	cmap = mp;
	check(fd >= 0, "親が open と mmap (PROT_READ)");
	if (fd < 0)
		return 1;
	{
		/* /proc/self/maps に、写像の番地でデバイスの名前が載る */
		char line[512], want[32];
		snprintf(want, sizeof want, "%lx-", (unsigned long)cmap);
		FILE *f = fopen("/proc/self/maps", "r");
		int seen = 0;
		while (f && fgets(line, sizeof line, f))
			seen |= !strncmp(line, want, strlen(want)) && strstr(line, "ydktest") != NULL;
		if (f)
			fclose(f);
		check(seen, "/proc/self/maps に写像がデバイスの名前で載る");
	}
	/* handle 0 の参照を取り、死の知らせを頼む (libbinder の getStrongProxyForHandle と linkToDeath) */
	uint32_t h0 = 0;
	bcmd(fd, BC_INCREFS, &h0, 4);
	bcmd(fd, BC_ACQUIRE, &h0, 4);
	struct binder_handle_cookie hc = {.handle = 0, .cookie = 0x1234};
	check(bcmd(fd, BC_REQUEST_DEATH_NOTIFICATION, &hc, sizeof hc) == 0, "BC_REQUEST_DEATH_NOTIFICATION (handle 0)");

	/* データの往復 (2 ページにまたがる) */
	static uint8_t data[BIG], rep[BIG + 8];
	for (size_t i = 0; i < 6000; i++)
		data[i] = pat(i, 1);
	long n = call(fd, C_ECHO, 0, data, 6000, NULL, 0, 0, rep, sizeof rep);
	uint32_t err;
	memcpy(&err, rep, 4);
	int ok = n == 6004 && err == 0;
	for (size_t i = 0; ok && i < 6000; i++)
		ok = rep[4 + i] == (data[i] ^ 0x5a);
	check(ok, "6000 バイトを送り、変えたものが返る (両方の写像に写る)");
	if (ok) {
		check(last_reply >= cmap && last_reply < cmap + MAPSZ, "返事のバッファは自分の写像の中");
		check(!touch(last_reply, 1), "写像に書くと SIGSEGV (読むだけ)");
		errno = 0;
		check(mprotect(cmap, 4096, PROT_READ | PROT_WRITE) < 0 && errno == EACCES,
		      "mprotect(PROT_WRITE) は EACCES");
	}

	/* fd */
	{
		int f = memfd_with("fd-ok");
		struct binder_fd_object fo = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)f};
		binder_size_t off = 0;
		n = call(fd, C_FD, 0, &fo, sizeof fo, &off, 1, 0, rep, sizeof rep);
		memcpy(&err, rep, 4);
		check(n == 4 && err == 0, "BINDER_TYPE_FD で memfd を渡し、相手が読める");
		close(f);
	}

	/* scatter-gather: PTR のバッファ 2 つ (2 つ目は fd の配列) と、FDA */
	{
		static uint8_t bufa[SG_A];
		for (size_t i = 0; i < SG_A; i++)
			bufa[i] = pat(i, 7);
		int fds[2] = {memfd_with("fda-0"), memfd_with("fda-1")};
		struct {
			struct binder_buffer_object a, b;
			struct binder_fd_array_object fa;
		} obj;
		memset(&obj, 0, sizeof obj);
		obj.a.hdr.type = BINDER_TYPE_PTR;
		obj.a.buffer = (uintptr_t)bufa;
		obj.a.length = SG_A;
		obj.b.hdr.type = BINDER_TYPE_PTR;
		obj.b.buffer = (uintptr_t)fds;
		obj.b.length = sizeof fds;
		obj.fa.hdr.type = BINDER_TYPE_FDA;
		obj.fa.num_fds = 2;
		obj.fa.parent = 1;
		obj.fa.parent_offset = 0;
		binder_size_t offs[3] = {0, sizeof obj.a, 2 * sizeof obj.a};
		size_t sg = ((SG_A + 7) & ~7) + ((sizeof fds + 7) & ~7);
		n = call(fd, C_SG, 0, &obj, sizeof obj, offs, 3, sg, rep, sizeof rep);
		memcpy(&err, rep, 4);
		if (n != 4 || err)
			printf("     (n %ld、err 0x%x)\n", n, err);
		check(n == 4 && err == 0, "BC_TRANSACTION_SG: PTR のバッファ (3000 バイト) と FDA の fd 2 つが相手に届く");
		close(fds[0]);
		close(fds[1]);
	}

	/* oneway の後に同期の呼び出し */
	n = call(fd, C_ONEWAY, TF_ONE_WAY, "async", 5, NULL, 0, 0, rep, sizeof rep);
	check(n == 0, "oneway (TF_ONE_WAY) は BR_TRANSACTION_COMPLETE で終わる");
	n = call(fd, C_AFTER_ONEWAY, 0, NULL, 0, NULL, 0, 0, rep, sizeof rep);
	memcpy(&err, rep, 4);
	check(n == 4 && err == 0, "oneway の中身が同期の呼び出しより先に届いている");

	/* 大きなトランザクション */
	{
		for (size_t i = 0; i < BIG; i++)
			data[i] = pat(i, 3);
		uint32_t sum = 0, got;
		for (size_t i = 0; i < BIG; i++)
			sum = sum * 31 + data[i];
		n = call(fd, C_BIG, 0, data, BIG, NULL, 0, 0, rep, sizeof rep);
		memcpy(&err, rep, 4);
		memcpy(&got, rep + 4, 4);
		check(n == 8 && err == 0 && got == sum, "500KB を送り、相手の合計が合う");
	}

	/* fork の子には写像が残らない (VM_DONTCOPY) */
	if (last_reply) {
		pid_t c = fork();
		if (c == 0)
			_exit(touch(last_reply, 0) ? 1 : 0);
		int ws = 0;
		waitpid(c, &ws, 0);
		check(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "fork の子は親の binder の写像を読めない");
		check(touch(last_reply, 0), "親はそのまま読める");
	}

	/* 書ける写像は断る */
	{
		void *m2;
		errno = 0;
		int f2 = bopen(&m2, PROT_READ | PROT_WRITE);
		check(f2 < 0 && errno == EPERM, "PROT_WRITE の mmap は EPERM");
		if (f2 >= 0)
			close(f2);
	}

	/* 往復の速さ */
	{
		double t0 = now();
		int okp = 1;
		for (int i = 0; i < PINGS && okp; i++)
			okp = call(fd, C_PING, 0, &i, 4, NULL, 0, 0, rep, sizeof rep) == 4;
		double us = (now() - t0) / PINGS * 1e6;
		char what[96];
		snprintf(what, sizeof what, "空に近いトランザクションの往復 x%d: %.1f µs/往復", PINGS, us);
		check(okp, what);
	}

	/* 子を終わらせると、死の知らせが届き、その後の呼び出しは BR_DEAD_REPLY */
	n = call(fd, C_QUIT, 0, NULL, 0, NULL, 0, 0, rep, sizeof rep);
	check(n == 4, "C_QUIT の返事");
	int ws = 0;
	waitpid(srv, &ws, 0);
	check(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "子が 0 で終わる");
	for (int i = 0; i < 50 && dead_cookie != 0x1234; i++) {
		uint8_t rb[256];
		size_t got;
		if (bwr(fd, NULL, 0, rb, sizeof rb, &got) < 0)
			break;
		for (size_t p = 0; p + 4 <= got;) {
			uint32_t cmd;
			memcpy(&cmd, rb + p, 4);
			p += 4;
			if (cmd == BR_DEAD_BINDER)
				memcpy(&dead_cookie, rb + p, sizeof dead_cookie);
			p += _IOC_SIZE(cmd);
		}
	}
	check(dead_cookie == 0x1234, "BR_DEAD_BINDER (cookie 0x1234)");
	bcmd(fd, BC_DEAD_BINDER_DONE, &dead_cookie, sizeof dead_cookie);
	n = call(fd, C_PING, 0, NULL, 0, NULL, 0, 0, rep, sizeof rep);
	check(n == -2, "死んだ相手への呼び出しは BR_DEAD_REPLY");

	/* munmap して写し直すと EBUSY (Linux と同じく 1 つの fd で 1 回だけ) */
	check(munmap(cmap, MAPSZ) == 0, "munmap");
	errno = 0;
	void *again = mmap(NULL, MAPSZ, PROT_READ, MAP_PRIVATE, fd, 0);
	check(again == MAP_FAILED && errno == EBUSY, "同じ fd で写し直すと EBUSY");

	close(fd);
	close(ctl);
	umount2(dir, MNT_DETACH);
	rmdir(dir);
	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
