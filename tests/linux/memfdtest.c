/*
 * memfd に書ける共有の写像で書いてから封印し、読むだけで写し直したときに中身が見えるか (Firefox の共有メモリの
 * 作り方。yadokari は写像を Windows の区画で表し、誰も写さなくなった区画を捨てるときにファイルへ書き戻す)。
 * 写し直す前に、別のファイルの MAP_SHARED を挟んで、捨てる処理 (ydkd の fsec_gc) を走らせる。本物の Linux でも
 * 同じ結果になる。
 *   gcc -O2 -o memfdtest tests/linux/memfdtest.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

#define SZ (64 << 10)

/* 別の通常ファイルを MAP_SHARED で写して外す (yadokari の ydkd が誰も写さない区画を捨てる) */
static void other_mapping(void)
{
	char path[] = "/tmp/memfdtest-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0 || ftruncate(fd, 4096) < 0)
		return;
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p != MAP_FAILED)
		munmap(p, 4096);
	close(fd);
	unlink(path);
}

static int new_memfd(void)
{
	int fd = memfd_create("memfdtest", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0 || ftruncate(fd, SZ) < 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) < 0)
		return -1;
	return fd;
}

static void fill(unsigned char *p, int seed)
{
	for (int i = 0; i < SZ; i++)
		p[i] = (unsigned char)(i * 7 + seed);
}

static int same(const unsigned char *p, int seed)
{
	for (int i = 0; i < SZ; i++)
		if (p[i] != (unsigned char)(i * 7 + seed))
			return 0;
	return 1;
}

/* 読むだけで写し直して確かめる */
static int reread(int fd, int seed)
{
	unsigned char *r = mmap(NULL, SZ, PROT_READ, MAP_SHARED, fd, 0);
	if (r == MAP_FAILED)
		return 0;
	int ok = same(r, seed);
	munmap(r, SZ);
	return ok;
}

static const int seals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_FUTURE_WRITE;

int main(void)
{
	/* 書く → munmap → 封印 → 写し直す */
	int fd = new_memfd();
	unsigned char *w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	fill(w, 1);
	munmap(w, SZ);
	fcntl(fd, F_ADD_SEALS, seals);
	other_mapping();
	check(reread(fd, 1), "書く、munmap、封印、写し直す");
	close(fd);

	/* 書く → 封印 → dup を残して fd を閉じる → munmap → 写し直す */
	fd = new_memfd();
	w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	fill(w, 2);
	fcntl(fd, F_ADD_SEALS, seals);
	int fd2 = dup(fd);
	close(fd);
	munmap(w, SZ);
	other_mapping();
	check(reread(fd2, 2), "書く、封印、fd を閉じる (dup は残す)、munmap、写し直す");
	close(fd2);

	/* 封印 (FUTURE_WRITE) → 前からある写像に書く → munmap → 写し直す */
	fd = new_memfd();
	w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	fcntl(fd, F_ADD_SEALS, seals);
	fill(w, 3);
	munmap(w, SZ);
	other_mapping();
	check(reread(fd, 3), "封印、前からある写像に書く、munmap、写し直す");
	close(fd);

	/* fork した子が fd を持ち、親は書いて封印し、fd を閉じて munmap する → 子が写す */
	fd = new_memfd();
	int go[2];
	if (pipe(go) < 0)
		return 1;
	pid_t pid = fork();
	if (pid == 0) {
		char c;
		if (read(go[0], &c, 1) != 1)
			_exit(2);
		other_mapping();
		_exit(reread(fd, 4) ? 0 : 1);
	}
	w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	fill(w, 4);
	fcntl(fd, F_ADD_SEALS, seals);
	close(fd);
	munmap(w, SZ);
	other_mapping();
	if (write(go[1], "x", 1) != 1)
		return 1;
	int st = -1;
	waitpid(pid, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "親が書いて fd を閉じ munmap、fork した子が写す");

	/*
	 * fork した子だけが fd を持つ (親は封印せずに書き、fd を閉じて munmap)。親が別のファイルを写してから、子が写す。
	 * 2 回目は子が 3 秒待つ (yadokari は、ほかのタスクの fd でファイルへ書き戻してから区画を捨てるので、ファイルから
	 * 読み直したものが見える)
	 */
	for (int late = 0; late < 2; late++) {
		fd = new_memfd();
		if (pipe(go) < 0)
			return 1;
		pid = fork();
		if (pid == 0) {
			char c;
			if (read(go[0], &c, 1) != 1)
				_exit(2);
			if (late)
				sleep(3);
			_exit(reread(fd, 5 + late) ? 0 : 1);
		}
		w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		fill(w, 5 + late);
		close(fd);
		munmap(w, SZ);
		other_mapping();
		if (write(go[1], "x", 1) != 1)
			return 1;
		waitpid(pid, &st, 0);
		check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
		      late ? "ほかのプロセスだけが fd を持ち、3 秒後に写す" : "ほかのプロセスだけが fd を持つ (親は書いて閉じ munmap)");
	}

	/*
	 * fd を SCM_RIGHTS で送っている途中 (どのプロセスの fd 表にも無い) に、別のファイルを写す。2 回目は子が 4 秒
	 * 待ってから受け取る (yadokari が fd を持つタスクが無いと見てすぐ区画を捨てると、内容が消える)。3 回目は親が
	 * 6 秒後にもう一度別のファイルを写してから子が受け取る (間を空けて 2 回、fd を持つタスクが無いと見ても捨てない)
	 */
	for (int late = 0; late < 3; late++) {
		int sv[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 || pipe(go) < 0)
			return 1;
		pid = fork();
		if (pid == 0) {
			char c;
			if (read(go[0], &c, 1) != 1)
				_exit(2);
			if (late == 1)
				sleep(4);
			char data;
			char cbuf[CMSG_SPACE(sizeof(int))];
			struct iovec iov = {&data, 1};
			struct msghdr mh = {0};
			mh.msg_iov = &iov;
			mh.msg_iovlen = 1;
			mh.msg_control = cbuf;
			mh.msg_controllen = sizeof cbuf;
			if (recvmsg(sv[1], &mh, 0) != 1 || !CMSG_FIRSTHDR(&mh))
				_exit(3);
			int rfd;
			memcpy(&rfd, CMSG_DATA(CMSG_FIRSTHDR(&mh)), sizeof rfd);
			_exit(reread(rfd, 7 + late) ? 0 : 1);
		}
		fd = new_memfd();
		w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		fcntl(fd, F_ADD_SEALS, seals);
		fill(w, 7 + late);
		{
			char data = 'f';
			char cbuf[CMSG_SPACE(sizeof(int))];
			struct iovec iov = {&data, 1};
			struct msghdr mh = {0};
			mh.msg_iov = &iov;
			mh.msg_iovlen = 1;
			mh.msg_control = cbuf;
			mh.msg_controllen = sizeof cbuf;
			struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
			cm->cmsg_level = SOL_SOCKET;
			cm->cmsg_type = SCM_RIGHTS;
			cm->cmsg_len = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(cm), &fd, sizeof fd);
			if (sendmsg(sv[0], &mh, 0) != 1)
				return 1;
		}
		close(fd);
		munmap(w, SZ);
		other_mapping();
		if (late == 2) {
			sleep(6);
			other_mapping();
		}
		if (write(go[1], "x", 1) != 1)
			return 1;
		waitpid(pid, &st, 0);
		static const char *const what[] = {
			"封印、書く、fd を送っている途中に munmap、受け取った子が写す",
			"封印、書く、fd を送っている途中に munmap、4 秒後に受け取った子が写す",
			"封印、書く、fd を送っている途中に munmap、6 秒後に別のファイルを写してから子が受け取る",
		};
		check(WIFEXITED(st) && WEXITSTATUS(st) == 0, what[late]);
		close(sv[0]);
		close(sv[1]);
	}

	/* O_APPEND で開いたファイルの写像の書き込みは、写した位置に書き戻る (末尾に足されない) */
	{
		char path[] = "/tmp/memfdtest-XXXXXX";
		int t = mkstemp(path);
		close(t);
		fd = open(path, O_RDWR | O_APPEND);
		unsigned char page[4096];
		memset(page, 'a', sizeof page);
		int ok = fd >= 0 && write(fd, page, sizeof page) == sizeof page;
		w = ok ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
		ok = w != MAP_FAILED;
		if (ok) {
			w[0] = 'Z';
			munmap(w, 4096);
		}
		close(fd);
		other_mapping();
		struct stat sb;
		fd = open(path, O_RDONLY);
		char c = 0;
		ok = ok && fd >= 0 && fstat(fd, &sb) == 0 && sb.st_size == 4096 && pread(fd, &c, 1, 0) == 1 && c == 'Z';
		close(fd);
		unlink(path);
		check(ok, "O_APPEND のファイルの写像に書く、munmap、写した位置に書き戻る");
	}

	/* 書ける写像を外して閉じたら、すぐ umount できる (ファイルの参照が残らない)。root だけ */
	if (geteuid() == 0) {
		char dir[] = "/tmp/memfdtest-mnt-XXXXXX";
		int ok = mkdtemp(dir) && mount("tmpfs", dir, "tmpfs", 0, NULL) == 0;
		if (ok) {
			char path[64];
			snprintf(path, sizeof path, "%s/f", dir);
			fd = open(path, O_RDWR | O_CREAT, 0600);
			ok = fd >= 0 && ftruncate(fd, 4096) == 0;
			w = ok ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
			if (w != MAP_FAILED) {
				w[0] = 'x';
				munmap(w, 4096);
			}
			close(fd);
			ok = ok && w != MAP_FAILED && umount(dir) == 0;
			if (!ok)
				umount2(dir, MNT_DETACH);
		}
		rmdir(dir);
		check(ok, "tmpfs のファイルの書ける写像を外して閉じ、すぐ umount");
	}

	/* 大きさがページ境界でない memfd を F_SEAL_GROW と F_SEAL_SHRINK で封印し、最後の半端なページに写像で書いて
	 * munmap すると、read でも写し直しても見え、大きさは変わらない (書き戻しは末尾をまたがない)。F_SEAL_GROW の後の
	 * write は、末尾を含むページから始まれば EPERM */
	{
		const int odd = SZ + 1000;
		int f = memfd_create("memfdtest-odd", MFD_CLOEXEC | MFD_ALLOW_SEALING);
		int ok = f >= 0 && ftruncate(f, odd) == 0 && fcntl(f, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0;
		unsigned char *m = ok ? mmap(NULL, odd, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0) : MAP_FAILED;
		ok = m != MAP_FAILED;
		if (ok) {
			memset(m + SZ, 0x5a, 1000);
			munmap(m, odd);
		}
		other_mapping();
		unsigned char b[1000];
		ok = ok && pread(f, b, sizeof b, SZ) == (ssize_t)sizeof b;
		for (int i = 0; ok && i < (int)sizeof b; i++)
			ok = b[i] == 0x5a;
		m = ok ? mmap(NULL, odd, PROT_READ, MAP_SHARED, f, 0) : MAP_FAILED;
		ok = m != MAP_FAILED && m[SZ] == 0x5a && m[odd - 1] == 0x5a;
		if (m != MAP_FAILED)
			munmap(m, odd);
		struct stat st;
		ok = ok && fstat(f, &st) == 0 && st.st_size == odd;
		ok = ok && pwrite(f, "yy", 2, odd - 1) < 0 && errno == EPERM;
		check(ok, "半端な大きさの memfd を封印し、最後のページに写像で書く、munmap、read と写し直しで見える");
		if (f >= 0)
			close(f);
	}

	/* 書ける共有の写像があるうちの F_SEAL_WRITE は EBUSY、外せば通り、その後の write は EPERM (stress-ng の seal、
	 * gVisor の memfd_test の SealWriteWithOutstandingWritbleMapping) */
	{
		fd = new_memfd();
		w = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		int busy = w != MAP_FAILED && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) < 0 && errno == EBUSY;
		int kept = (fcntl(fd, F_GET_SEALS) & F_SEAL_WRITE) == 0;
		if (w != MAP_FAILED)
			munmap(w, SZ);
		int sealed = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == 0;
		int denied = write(fd, "x", 1) < 0 && errno == EPERM;
		check(busy && kept && sealed && denied, "書ける写像があるうちの F_SEAL_WRITE は EBUSY、外せば通る");
		close(fd);

		/* 書ける fd の MAP_SHARED は PROT_READ でも数える (VM_MAYWRITE)。読むだけの fd の写像は数えない (yadokari は
		 * 書ける fd で写したことのある memfd だと数えるので、別の memfd で確かめる) */
		fd = new_memfd();
		unsigned char *r = mmap(NULL, SZ, PROT_READ, MAP_SHARED, fd, 0);
		busy = r != MAP_FAILED && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) < 0 && errno == EBUSY;
		if (r != MAP_FAILED)
			munmap(r, SZ);
		close(fd);
		fd = new_memfd();
		char rpath[64];
		snprintf(rpath, sizeof rpath, "/proc/self/fd/%d", fd);
		int rfd = open(rpath, O_RDONLY);
		r = rfd >= 0 ? mmap(NULL, SZ, PROT_READ, MAP_SHARED, rfd, 0) : MAP_FAILED;
		sealed = r != MAP_FAILED && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == 0;
		if (r != MAP_FAILED)
			munmap(r, SZ);
		if (rfd >= 0)
			close(rfd);
		check(busy && sealed, "書ける fd の PROT_READ の MAP_SHARED でも EBUSY、読むだけの fd の写像なら通る");
		close(fd);

		/* 書ける写像を持つのが fork した子のとき (ほかのプロセスの写像) も EBUSY */
		fd = new_memfd();
		int ready[2], done[2];
		int ok = pipe(ready) == 0 && pipe(done) == 0;
		pid_t pid = ok ? fork() : -1;
		if (pid == 0) {
			unsigned char *c = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			char b = c != MAP_FAILED ? 'm' : 'f';
			if (write(ready[1], &b, 1) != 1 || read(done[0], &b, 1) != 1)
				_exit(1);
			_exit(0);
		}
		char b = 0;
		ok = pid > 0 && read(ready[0], &b, 1) == 1 && b == 'm';
		busy = ok && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) < 0 && errno == EBUSY;
		if (pid > 0) {
			if (write(done[1], "x", 1) != 1)
				kill(pid, SIGKILL);
			waitpid(pid, NULL, 0);
		}
		sealed = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == 0;
		check(busy && sealed, "fork した子が書ける写像を持つうちの F_SEAL_WRITE は EBUSY、子が終われば通る");
		close(fd);
	}

	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
