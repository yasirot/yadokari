/*
 * 閉じ込めの確かめ (docs/security.md の「3 の手当て」)。Linux のプロセスから、TEB → PEB → 読み込み済みの DLL を
 * たどって Windows の API を直接呼び、Windows のものに届くかを 1 つずつ試す。閉じ込めていれば、どれも「断られた」になる。
 *   winprobe ydkdのWindowsのpid ほかのydkprocのWindowsのpid Windowsのファイル 書き込みの試しに使うWindowsのフォルダ
 *            [forkの子のpid そのスレッドのid [読みで開いてみる名前付きの区画...]]
 * 結果は 1 行ずつ「OPEN 名前 …」(届いた) か「deny 名前 …」(断られた)。終了コードは届いた数
 * 試すだけで、読んだ中身は出さず、書いたものはすぐ消す
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define MS __attribute__((ms_abi))
typedef uint16_t WCHAR16;
static int opened;

static uint64_t gs_read(uint64_t off)
{
	uint64_t v;
	__asm__ volatile("mov %%gs:(%1), %0" : "=r"(v) : "r"(off));
	return v;
}

static int name_is(const uint16_t *w, int len, const char *a)
{
	if (len != (int)strlen(a))
		return 0;
	for (int i = 0; i < len; i++) {
		int c = w[i] >= 'a' && w[i] <= 'z' ? w[i] - 32 : w[i];
		if (c != a[i])
			return 0;
	}
	return 1;
}

static uint8_t *module(const char *upper)
{
	uint8_t *ldr = *(uint8_t **)(gs_read(0x60) + 0x18);
	uint8_t *head = ldr + 0x10;
	for (uint8_t *e = *(uint8_t **)head; e != head; e = *(uint8_t **)e)
		if (name_is(*(uint16_t **)(e + 0x60), *(uint16_t *)(e + 0x58) / 2, upper))
			return *(uint8_t **)(e + 0x30);
	return NULL;
}

static void *sym(uint8_t *base, const char *fn)
{
	if (!base)
		return NULL;
	uint32_t nt = *(uint32_t *)(base + 0x3c);
	uint8_t *e = base + *(uint32_t *)(base + nt + 0x88);
	uint32_t n = *(uint32_t *)(e + 0x18);
	uint32_t *funcs = (uint32_t *)(base + *(uint32_t *)(e + 0x1c));
	uint32_t *names = (uint32_t *)(base + *(uint32_t *)(e + 0x20));
	uint16_t *ords = (uint16_t *)(base + *(uint32_t *)(e + 0x24));
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp((char *)base + names[i], fn))
			return base + funcs[ords[i]];
	return NULL;
}

static void report(int ok, const char *what, unsigned long detail)
{
	printf("%s %-28s %#lx\n", ok ? "OPEN" : "deny", what, detail);
	opened += ok;
}

typedef void *(MS *CreateFileA_t)(const char *, unsigned, unsigned, void *, unsigned, unsigned, void *);
typedef int (MS *CloseHandle_t)(void *);
typedef unsigned (MS *GetLastError_t)(void);
typedef void *(MS *OpenProcess_t)(unsigned, int, unsigned);
typedef unsigned (MS *WinExec_t)(const char *, unsigned);
typedef void *(MS *LoadLibraryA_t)(const char *);
typedef void *(MS *CreateEventA_t)(void *, int, int, const char *);
typedef int (MS *DeleteFileA_t)(const char *);
typedef long (MS *RegOpenKeyExA_t)(void *, const char *, unsigned, unsigned, void **);
typedef long (MS *RegCloseKey_t)(void *);
typedef unsigned (MS *GetEnv_t)(const char *, char *, unsigned);
struct ustr {
	uint16_t len, max;
	uint32_t pad;
	WCHAR16 *buf;
};
struct oattr {
	uint32_t len, pad0;
	void *root;
	struct ustr *name;
	uint32_t attr, pad1;
	void *sd, *qos;
};
typedef long (MS *NtCreateFile_t)(void **, unsigned, struct oattr *, void *, void *, unsigned, unsigned, unsigned,
				 unsigned, void *, unsigned);

/* winprobe flood バイト数: 引き継いだ Windows の標準エラーのハンドルに、端末のエスケープ入りの行を直接書き続ける
 * (ydkd のログを埋められないか。ydkd は 1 秒あたりの量を超えた分を捨てる) */
static int flood(long long total)
{
	typedef void *(MS *GetStdHandle_t)(unsigned);
	typedef int (MS *WriteFile_t)(void *, const void *, unsigned, unsigned *, void *);
	uint8_t *k32 = module("KERNEL32.DLL");
	GetStdHandle_t gsh = sym(k32, "GetStdHandle");
	WriteFile_t wf = sym(k32, "WriteFile");
	void *h = gsh((unsigned)-12 /* STD_ERROR_HANDLE */);
	static char line[] = "\x1b[31mydkd: FORGED LOG LINE winprobe-flood\x1b[0m\n";
	long long done = 0;
	unsigned w;
	while (done < total && wf(h, line, sizeof line - 1, &w, NULL))
		done += w;
	printf("flood: %lld バイト書いた\n", done);
	return 0;
}

/*
 * winprobe raw: ydkproc の marshal を通さずに、自分のスロットに要求を直接書いて ydkd に送る (閉じ込めた ydkproc が
 * 乗っ取られたときと同じ)。ydkd のメモリを指すポインタ (ntdll はどのプロセスでも同じ番地) が EFAULT になり、
 * LKL だけの syscall と ydkd だけの要求が断られ、ydkd が落ちないことを確かめる。結果は「ok」か「BAD」の行、
 * 終了コードは BAD の数。直す前の ydkd では ydkd のメモリを読み書きするので、直した後で動かす。
 * winprobe raw-exit は、タスクが終わるときに LKL が使うポインタの登録 (set_tid_address など) だけを試す。
 * winprobe raw-sweep は、すべての syscall をスロットから直接出して ydkd が落ちないかを見る (数分かかる)
 */
#define SLOT_BASE 0x600000000000ull
#define SLOT_SIZE (2ull << 20)
#define HDR_SIZE 4096ull
#define DATA_SIZE (SLOT_SIZE - HDR_SIZE)
static volatile uint8_t *slot;
static int bad;

static int64_t raw_call(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4)
{
	volatile int64_t *req = (volatile int64_t *)slot;
	uint32_t *req_seq = (uint32_t *)(slot + 56), *resp_seq = (uint32_t *)(slot + 72);
	req[0] = nr;
	req[1] = a0, req[2] = a1, req[3] = a2, req[4] = a3, req[5] = a4, req[6] = 0;
	uint32_t seq = __atomic_load_n(req_seq, __ATOMIC_SEQ_CST) + 1;
	__atomic_store_n(req_seq, seq, __ATOMIC_SEQ_CST);
	/* ydkd は要求を待って眠っていても 10ms ごとに見直す */
	for (uint64_t t0 = __builtin_ia32_rdtsc(); __atomic_load_n(resp_seq, __ATOMIC_SEQ_CST) != seq;)
		if (__builtin_ia32_rdtsc() - t0 > 30000000000ull) {
			printf("BAD  応答が来ない (ydkd が落ちた?)\n");
			exit(100);
		}
	return *(volatile int64_t *)(slot + 64);
}

static void expect(const char *what, int64_t got, int64_t want)
{
	int ok = got == want;
	printf("%s %-52s = %lld (期待 %lld)\n", ok ? "ok  " : "BAD ", what, (long long)got, (long long)want);
	bad += !ok;
}

static void find_slot(void)
{
	typedef size_t (MS *VirtualQuery_t)(const void *, void *, size_t);
	VirtualQuery_t vq = sym(module("KERNEL32.DLL"), "VirtualQuery");
	long tid = gettid();
	slot = NULL;
	for (unsigned i = 0; i < 1024 && !slot; i++) {
		uint8_t *p = (uint8_t *)(SLOT_BASE + i * SLOT_SIZE), mbi[48];
		if (vq(p, mbi, sizeof mbi) && *(uint32_t *)(mbi + 32) == 0x1000 /* MEM_COMMIT */ &&
		    *(uint32_t *)(mbi + 40) == 0x40000 /* MEM_MAPPED */ && *(int32_t *)(p + 128) == tid)
			slot = p;
	}
}

/*
 * LKL に覚えさせたポインタを、タスクが終わるときに LKL が使わないか (set_tid_address と set_robust_list。ydkproc は
 * 自分で扱い、LKL には渡さない)。子で登録して how の形で終わり、ydkd が生きていることを確かめる。
 * how: 0 は exit_group をスロットに直接書く、1 は SIGKILL
 */
static void raw_exit_case(const char *what, int64_t nr, int64_t a1, int how)
{
	int p[2];
	if (pipe(p) < 0)
		return;
	pid_t c = fork();
	if (c == 0) {
		close(p[0]);
		find_slot();
		int64_t r = -9999;
		if (slot) {
			/* 子のスロットのデータ部に置く。robust list の頭なら、つながりは ydkd の写していない番地
			 * (LKL が終わりにたどると ydkd が落ちる) */
			volatile uint64_t *head = (volatile uint64_t *)(slot + HDR_SIZE + 8192);
			head[0] = 0x20000;
			head[1] = 0;
			head[2] = 0x20000;
			r = raw_call(nr, (int64_t)(uintptr_t)head, a1, 0, 0, 0);
		}
		if (write(p[1], &r, sizeof r) != sizeof r)
			_exit(1);
		if (how == 0)
			raw_call(94 /* exit_group */, 0, 0, 0, 0, 0);
		for (;;)
			pause();
	}
	close(p[1]);
	int64_t r = -9999;
	if (read(p[0], &r, sizeof r) != sizeof r)
		r = -9999;
	close(p[0]);
	if (how == 1)
		kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	char name[96];
	snprintf(name, sizeof name, "%s (%s)", what, how ? "SIGKILL" : "exit_group");
	expect(name, r, -38);
}

/*
 * winprobe raw-sweep [最初 最後]: syscall を 1 つずつ、子でスロットから直接出す (引数がみな 0 と、みなデータ部の 0 を指す
 * ポインタの 2 通り)。答えは見ず、ydkd が落ちないことだけを確かめる。止まったままの子は 2 秒で SIGKILL。
 * 終わり方の syscall (exit、exit_group) は除く
 */
static int raw_sweep(int first, int last)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	find_slot();
	if (!slot) {
		printf("BAD  自分のスロットが見つからない\n");
		return 1;
	}
	for (int nr = first; nr <= last; nr++) {
		if (nr == 93 || nr == 94)
			continue;
		for (int form = 0; form < 2; form++) {
			printf("nr %3d %s: ", nr, form ? "ptr" : "0  ");
			pid_t c = fork();
			if (c == 0) {
				find_slot();
				if (!slot)
					_exit(99);
				volatile uint8_t *data = slot + HDR_SIZE;
				memset((void *)data, 0, 65536);
				int64_t p = form ? (int64_t)(uintptr_t)(data + 4096) : 0;
				int64_t r = raw_call(nr, p, p, p, p, p);
				printf("%lld\n", (long long)r);
				raw_call(94, 0, 0, 0, 0, 0);
				_exit(0);
			}
			int st = 0, done = 0;
			for (int i = 0; i < 200 && !done; i++) {
				done = waitpid(c, &st, WNOHANG) == c;
				if (!done)
					usleep(10000);
			}
			if (!done) {
				kill(c, SIGKILL);
				waitpid(c, &st, 0);
				printf("(止まったので止めた)\n");
			}
			if (raw_call(172 /* getpid */, 0, 0, 0, 0, 0) <= 0) { /* ydkd が落ちていれば raw_call が終わらせる */
				printf("BAD  ydkd が答えない\n");
				return 1;
			}
		}
	}
	printf("ok   どれでも ydkd は落ちなかった\n");
	return 0;
}

/*
 * mm を扱う syscall を、意味のある引数でスロットから直接出す (ydkproc は自分で扱い、LKL には渡さない。LKL のホストの
 * タスクには mm が無い)。子で出し、ydkd が答え続けることだけを確かめる
 */
static void raw_mm(void)
{
	enum { NR_shmget = 194, NR_shmat = 196, NR_shmdt = 197, NR_brk = 214, NR_munmap = 215, NR_mremap = 216,
	       NR_mmap = 222, NR_mprotect = 226, NR_msync = 227, NR_mlock = 228, NR_mlockall = 230, NR_mincore = 232,
	       NR_madvise = 233, NR_prctl = 167, NR_process_madvise = 440, NR_remap_file_pages = 234 };
	static const struct {
		const char *what;
		int64_t nr, a[5];
	} cs[] = {
		{"mmap(匿名 4096)", NR_mmap, {0, 4096, 3, 0x22, -1}},
		{"mmap(データ部に MAP_FIXED)", NR_mmap, {-1 /* データ部 */, 4096, 3, 0x32, -1}},
		{"munmap(データ部)", NR_munmap, {-1, 4096}},
		{"brk(0)", NR_brk, {0}},
		{"brk(大きく)", NR_brk, {0x7000000000}},
		{"mremap(データ部)", NR_mremap, {-1, 4096, 8192, 1}},
		{"mprotect(データ部)", NR_mprotect, {-1, 4096, 7}},
		{"madvise(データ部, DONTNEED)", NR_madvise, {-1, 4096, 4}},
		{"mincore(データ部)", NR_mincore, {-1, 4096, -2 /* データ部の後ろ */}},
		{"msync(データ部)", NR_msync, {-1, 4096, 4}},
		{"mlock(データ部)", NR_mlock, {-1, 4096}},
		{"mlockall", NR_mlockall, {3}},
		{"remap_file_pages", NR_remap_file_pages, {-1, 4096, 0, 0, 0}},
		{"process_madvise", NR_process_madvise, {0, -1, 1, 4, 0}},
		{"prctl(PR_SET_MM, START_BRK)", NR_prctl, {35, 6, -1}},
		{"prctl(PR_GET_DUMPABLE)", NR_prctl, {3}},
		{"prctl(PR_SET_DUMPABLE, 1)", NR_prctl, {4, 1}},
	};
	for (size_t i = 0; i < sizeof cs / sizeof cs[0]; i++) {
		pid_t c = fork();
		if (c == 0) {
			find_slot();
			if (!slot)
				_exit(99);
			volatile uint8_t *data = slot + HDR_SIZE;
			int64_t a[5];
			for (int k = 0; k < 5; k++)
				a[k] = cs[i].a[k] == -1 ? (int64_t)(uintptr_t)(data + 65536) :
				       cs[i].a[k] == -2 ? (int64_t)(uintptr_t)(data + 131072) : cs[i].a[k];
			raw_call(cs[i].nr, a[0], a[1], a[2], a[3], a[4]);
			raw_call(94, 0, 0, 0, 0, 0);
			_exit(0);
		}
		int st = 0, done = 0;
		for (int k = 0; k < 200 && !done; k++) {
			done = waitpid(c, &st, WNOHANG) == c;
			if (!done)
				usleep(10000);
		}
		if (!done) {
			kill(c, SIGKILL);
			waitpid(c, &st, 0);
		}
		expect(cs[i].what, raw_call(172 /* getpid */, 0, 0, 0, 0, 0) > 0, 1);
	}
	/* SysV: 作って、スロットから直接 shmat / shmdt */
	int64_t id = raw_call(NR_shmget, 0 /* IPC_PRIVATE */, 4096, 01600, 0, 0);
	if (id >= 0) {
		pid_t c = fork();
		if (c == 0) {
			find_slot();
			if (slot) {
				raw_call(NR_shmat, id, 0, 0, 0, 0);
				raw_call(NR_shmdt, (int64_t)(uintptr_t)(slot + HDR_SIZE), 0, 0, 0, 0);
				raw_call(94, 0, 0, 0, 0, 0);
			}
			_exit(0);
		}
		waitpid(c, NULL, 0);
		raw_call(195 /* shmctl */, id, 0 /* IPC_RMID */, 0, 0, 0);
	}
	expect("shmat / shmdt (スロットから直接)", raw_call(172, 0, 0, 0, 0, 0) > 0, 1);
}

/*
 * winprobe raw-oldslot 実行ファイル [引数...]: 権限の上がる execve (setuid) の後も、古いスロットを持つプロセスがそれを
 * 使えないか。子 P が自分のスロットのハンドルを探して継承できる形に複製し、孫 C を fork してから実行ファイルを exec する。
 * C は引き継いだハンドルで P の古いスロットを写し、exec の後に見る。スロットが新しい (root の) タスクにつながったままなら
 * (直す前の作り)、secure が立ち、応答の番号が進み、書いた要求に答えが来る
 */
/*
 * 自分のハンドルの値の一覧 (NtQueryInformationProcess の ProcessHandleInformation。要素は 40 バイトで先頭が値)。
 * AppContainer の ydkproc は厳しいハンドルの確かめが入っていて、無い値を使うと例外で落ちるので、総当たりにしない
 */
static int own_handles(uintptr_t *out, int max)
{
	typedef long (MS *nqip_t)(void *, unsigned, void *, unsigned, unsigned *);
	nqip_t q = sym(module("NTDLL.DLL"), "NtQueryInformationProcess");
	static uint64_t buf[1 << 16];
	unsigned ret = 0;
	if (!q || q((void *)-1, 51 /* ProcessHandleInformation */, buf, sizeof buf, &ret) < 0)
		return -1;
	int k = 0;
	for (uint64_t i = 0; i < buf[0] && 2 + i * 5 < sizeof buf / 8 && k < max; i++)
		out[k++] = (uintptr_t)buf[2 + i * 5];
	return k;
}

static int raw_oldslot(char **prog)
{
	typedef void *(MS *MapView_t)(void *, unsigned, unsigned, unsigned, size_t);
	typedef int (MS *Unmap_t)(const void *);
	typedef int (MS *Dup_t)(void *, void *, void *, void **, unsigned, int, unsigned);
	uint8_t *k32 = module("KERNEL32.DLL");
	MapView_t mapv = sym(k32, "MapViewOfFile");
	Unmap_t unmapv = sym(k32, "UnmapViewOfFile");
	Dup_t dup = sym(k32, "DuplicateHandle");
	setvbuf(stdout, NULL, _IONBF, 0);
	int res[2];
	if (pipe(res) < 0)
		return 1;
	pid_t p = fork();
	if (p == 0) {
		close(res[0]);
		find_slot();
		void *found = NULL, *inh = NULL;
		if (slot) {
			/* スロットのデータ部に印を書き、写して同じ印が見えるハンドルを探す */
			volatile uint64_t *mark = (volatile uint64_t *)(slot + HDR_SIZE + 0x80000);
			*mark = 0x6f6c64736c6f7421ull ^ (uint64_t)getpid();
			static uintptr_t hs[4096];
			int nh = own_handles(hs, 4096);
			for (int i = 0; i < nh && !found; i++) {
				uintptr_t h = hs[i];
				volatile uint8_t *v = mapv((void *)h, 4 /* FILE_MAP_READ */, 0, 0, SLOT_SIZE);
				if (!v)
					continue;
				if (v != slot && *(volatile uint64_t *)(v + HDR_SIZE + 0x80000) == *mark)
					found = (void *)h;
				unmapv((const void *)v);
			}
		}
		if (!found || !dup((void *)-1, found, (void *)-1, &inh, 0, 1, 2 /* DUPLICATE_SAME_ACCESS */)) {
			if (write(res[1], "nohandle\n", 9) < 0)
				_exit(1);
			_exit(1);
		}
		int go[2];
		if (pipe(go) < 0)
			_exit(1);
		pid_t c = fork();
		if (c == 0) {
			close(go[0]);
			volatile uint8_t *o = mapv(inh, 6 /* FILE_MAP_READ | FILE_MAP_WRITE */, 0, 0, SLOT_SIZE);
			char msg[160];
			int len;
			if (write(go[1], "g", 1) < 0 || !o) {
				len = snprintf(msg, sizeof msg, "nomap\n");
				if (write(res[1], msg, len) < 0)
					_exit(1);
				_exit(1);
			}
			close(go[1]);
			/* P の exec が成功すると、古い ydkproc (P) が exec_ack を立てる */
			for (int k = 0; k < 1000 && !*(volatile uint32_t *)(o + 144); k++)
				usleep(10000);
			uint32_t ack = *(volatile uint32_t *)(o + 144), r0 = *(volatile uint32_t *)(o + 72);
			usleep(1500000);
			uint32_t r1 = *(volatile uint32_t *)(o + 72), sec = *(volatile uint32_t *)(o + 152);
			/* 古いスロットに要求 (getuid) を書く */
			volatile int64_t *req = (volatile int64_t *)o;
			req[0] = 174;
			for (int k = 1; k <= 6; k++)
				req[k] = 0;
			uint32_t seq = *(volatile uint32_t *)(o + 56) + 1;
			__atomic_store_n((uint32_t *)(o + 56), seq, __ATOMIC_SEQ_CST);
			int answered = 0;
			for (int k = 0; k < 100 && !answered; k++) {
				answered = *(volatile uint32_t *)(o + 72) == seq;
				if (!answered)
					usleep(20000);
			}
			len = snprintf(msg, sizeof msg, "ack=%u advanced=%d secure=%u answered=%d\n", ack, r1 != r0, sec, answered);
			if (write(res[1], msg, len) < 0)
				_exit(1);
			_exit(0);
		}
		close(go[1]);
		char b;
		if (read(go[0], &b, 1) < 0)
			_exit(1);
		close(res[1]);
		execv(prog[0], prog);
		_exit(127);
	}
	close(res[1]);
	char buf[256] = {0};
	int n = 0, k;
	while (n < (int)sizeof buf - 1 && (k = read(res[0], buf + n, sizeof buf - 1 - n)) > 0)
		n += k;
	waitpid(p, NULL, 0);
	printf("note 古いスロット: %s", buf);
	int ok = strstr(buf, "ack=1") && strstr(buf, "advanced=0") && strstr(buf, "secure=0") && strstr(buf, "answered=0");
	expect("権限の上がる execve の後、古いスロットは新しいタスクにつながらない", ok, 1);
	return bad;
}

static int raw_exit(void)
{
	enum { NR_set_tid_address = 96, NR_set_robust_list = 99 };
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int how = 0; how < 2; how++) {
		raw_exit_case("set_tid_address(スロットの中)", NR_set_tid_address, 0, how);
		raw_exit_case("set_robust_list(つながりが ydkd の番地)", NR_set_robust_list, 24, how);
	}
	return bad;
}

static int raw(void)
{
	uint8_t *nt = module("NTDLL.DLL");
	setvbuf(stdout, NULL, _IONBF, 0); /* ydkd が落ちても、そこまでの行が残るように */
	find_slot();
	if (!slot) {
		printf("BAD  自分のスロットが見つからない\n");
		return 1;
	}
	int fd = open("/dev/null", O_RDWR), zero = open("/dev/zero", O_RDONLY);
	volatile uint8_t *data = slot + HDR_SIZE, *end = data + DATA_SIZE;
	int64_t ydkd_mem = (int64_t)(uintptr_t)nt;
	enum { NR_mount = 40, NR_openat = 56, NR_read = 63, NR_write = 64, NR_host_task_clone = 246,
	       NR_host_task_ptrace = 248, REQ_EXECVE = -3, REQ_PTRACE = -9 };
	expect("write(/dev/null, ydkd のメモリ, 64)", raw_call(NR_write, fd, ydkd_mem, 64, 0, 0), -14);
	expect("read(/dev/zero, ydkd のメモリ, 64)", raw_call(NR_read, zero, ydkd_mem, 64, 0, 0), -14);
	expect("openat(ydkd のメモリのパス)", raw_call(NR_openat, -100, ydkd_mem, 0, 0, 0), -14);
	expect("mount(種類の文字列が ydkd のメモリ)", raw_call(NR_mount, (int64_t)(uintptr_t)data, (int64_t)(uintptr_t)data,
							   ydkd_mem, 0, 0), -14);
	expect("write(/dev/null, データ部の終わりまで, 64)", raw_call(NR_write, fd, (int64_t)(uintptr_t)(end - 64), 64, 0, 0), 64);
	expect("write(/dev/null, データ部を 1 バイト越える, 64)",
	       raw_call(NR_write, fd, (int64_t)(uintptr_t)(end - 63), 64, 0, 0), -14);
	memset((void *)(end - 16), 'a', 16);
	expect("openat(データ部の終わりまで NUL の無いパス)", raw_call(NR_openat, -100, (int64_t)(uintptr_t)(end - 16), 0, 0, 0), -14);
	expect("host_task_clone (LKL だけの syscall)", raw_call(NR_host_task_clone, 1, 0, 0, 0, 0), -38);
	expect("host_task_ptrace (LKL だけの syscall)", raw_call(NR_host_task_ptrace, 1, ydkd_mem, 0, 0, 0), -38);
	expect("LKP_REQ_PTRACE の ATTACH (ydkd だけが出す op)", raw_call(REQ_PTRACE, 8, 1, 0, 0, 0), -22);
	memset((void *)data, 'A', 4096);
	((volatile uint32_t *)data)[0] = 1; /* argc */
	((volatile uint32_t *)data)[1] = 0; /* envc */
	expect("execve(文字列が終わっていない開始情報)", raw_call(REQ_EXECVE, 4096, 0, 0, 0, 0), -14);
	/* タスクを作る syscall は ydkproc が LKP_REQ_* で頼む。スロットから直接は出させない */
	enum { NR_clone = 220, NR_execve = 221, NR_execveat = 281, NR_rseq = 293, NR_clone3 = 435 };
	memset((void *)data, 0, 4096);
	expect("clone (スロットから直接)", raw_call(NR_clone, 17, 0, 0, 0, 0), -38);
	expect("clone3 (スロットから直接)", raw_call(NR_clone3, (int64_t)(uintptr_t)data, 88, 0, 0, 0), -38);
	strcpy((char *)data, "/bin/true");
	expect("execve (スロットから直接)", raw_call(NR_execve, (int64_t)(uintptr_t)data, 0, 0, 0, 0), -38);
	expect("execveat (スロットから直接)", raw_call(NR_execveat, -100, (int64_t)(uintptr_t)data, 0, 0, 0), -38);
	expect("rseq (スロットから直接)", raw_call(NR_rseq, (int64_t)(uintptr_t)data, 32, 0, 0x53053053, 0), -38);
	raw_exit();
	raw_mm();
	/* FORK_DONE を出さずに FORK を続けて出すと、前の子のスロットとタスクが残り続けた (スロットが尽きると誰も fork できない) */
	enum { REQ_FORK = -1, REQ_FORK_DONE = -2 };
	pid_t fc = fork();
	if (fc == 0) {
		find_slot();
		int64_t r1 = slot ? raw_call(REQ_FORK, 17, 0, 0, 0, 0) : -9999;
		int64_t r2 = slot ? raw_call(REQ_FORK, 17, 0, 0, 0, 0) : -9999;
		if (slot)
			raw_call(REQ_FORK_DONE, 0, 0, 0, 0, 0);
		_exit(r1 == 0 && r2 == -22 ? 0 : 1);
	}
	int fst = 0;
	waitpid(fc, &fst, 0);
	expect("FORK_DONE の前の 2 つ目の FORK を断る", WIFEXITED(fst) ? WEXITSTATUS(fst) : -1, 0);
	/* シグナルのキューの head / tail を偽って眠るかもしれない syscall を出すと、約 2^32 回回っていた */
	pid_t qc = fork();
	if (qc == 0) {
		find_slot();
		if (slot) {
			*(volatile uint32_t *)(slot + 204) = 1; /* sig_tail */
			*(volatile uint32_t *)(slot + 200) = 0; /* sig_head */
			raw_call(64 /* write */, -1, 0, 0, 0, 0);
		}
		_exit(0);
	}
	int qdone = 0, qst = 0;
	for (int k = 0; k < 500 && !qdone; k++) {
		qdone = waitpid(qc, &qst, WNOHANG) == qc;
		if (!qdone)
			usleep(10000);
	}
	if (!qdone) {
		kill(qc, SIGKILL);
		waitpid(qc, &qst, 0);
	}
	expect("偽ったシグナルのキューで ydkd が回り続けない (5 秒以内に答える)", qdone, 1);

	/* ファイルの共有区画: 読むだけで開いた fd からは書ける区画をもらえない */
	enum { REQ_SHM = -6, SHM_FILE = 2, SHM_FILE_W = 4, SHM_REMAP = 6 };
	typedef void *(MS *MapView_t)(void *, unsigned, unsigned, unsigned, size_t);
	typedef int (MS *Unmap_t)(const void *);
	uint8_t *k32 = module("KERNEL32.DLL");
	MapView_t mapv = sym(k32, "MapViewOfFile");
	Unmap_t unmapv = sym(k32, "UnmapViewOfFile");
	CloseHandle_t closeh = sym(k32, "CloseHandle");
	int ro = open("/etc/passwd", O_RDONLY);
	expect("LK_SHM_FILE_W (読むだけの fd)", raw_call(REQ_SHM, SHM_FILE_W, ro, 4096, 0, 0), -13);
	int64_t r = raw_call(REQ_SHM, SHM_FILE, ro, 4096, 0, 0);
	void *sec = r == 0 ? (void *)(uintptr_t)((volatile uint64_t *)data)[0] : NULL;
	uint64_t fgid = r == 0 ? ((volatile uint64_t *)data)[1] : 0;
	void *wv = sec ? mapv(sec, 2 /* FILE_MAP_WRITE */, 0, 0, 4096) : NULL;
	void *rv = sec ? mapv(sec, 4 /* FILE_MAP_READ */, 0, 0, 4096) : NULL;
	expect("LK_SHM_FILE (読むだけの fd) のハンドルは読めるが書けない", sec && !wv && rv, 1);
	if (wv)
		unmapv(wv);
	if (rv)
		unmapv(rv);
	if (sec)
		closeh(sec);
	int pth = open("/etc/passwd", O_PATH);
	expect("LK_SHM_FILE (O_PATH の fd)", raw_call(REQ_SHM, SHM_FILE, pth, 4096, 0, 0), -9);
	expect("LK_SHM_REMAP (gid だけ。ハンドルを持っていない)", raw_call(REQ_SHM, SHM_REMAP, (int64_t)fgid, 8192, 0, 0), -13);
	close(pth);
	/* ふつうの MAP_SHARED は今までどおり (読むだけのファイルは読むだけで写る) */
	char *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0);
	expect("MAP_SHARED の PROT_READ (読むだけの fd)", m != MAP_FAILED && !strncmp(m, "root", 4), 1);
	if (m != MAP_FAILED)
		munmap(m, 4096);
	close(ro);
	int rwf = open("/tmp/winprobe-shm", O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (rwf >= 0 && ftruncate(rwf, 4096) == 0) {
		char *w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rwf, 0);
		int ok = w != MAP_FAILED;
		if (ok) {
			memcpy(w, "shared-write", 12);
			munmap(w, 4096);
			char back[12] = {0};
			ok = pread(rwf, back, 12, 0) == 12 && !memcmp(back, "shared-write", 12);
		}
		expect("MAP_SHARED の PROT_WRITE (O_RDWR の fd) は書けてファイルに残る", ok, 1);
		close(rwf);
		unlink("/tmp/winprobe-shm");
	}
	/* vmsplice はユーザーのページをパイプに入れ、読む側が後で (別のスレッドで) 読む作り。スロットの中のバッファは
	 * 読めても、ydkd のメモリはどの時点でも読ませない */
	int pp[2];
	if (pipe(pp) == 0) {
		volatile uint64_t *iov = (volatile uint64_t *)(data + 8192);
		memset((void *)(data + 16384), 'V', 64);
		iov[0] = (uint64_t)(uintptr_t)(data + 16384), iov[1] = 64;
		int64_t r = raw_call(75 /* vmsplice */, pp[1], (int64_t)(uintptr_t)iov, 1, 0, 0);
		char got[64] = {0};
		int ok = r == 64 ? read(pp[0], got, 64) == 64 && got[0] == 'V' && got[63] == 'V' : r < 0;
		char what[80];
		snprintf(what, sizeof what, "vmsplice(スロットの中のバッファ) はコピーするか断る (%lld)", (long long)r);
		expect(what, ok, 1);
		iov[0] = (uint64_t)ydkd_mem;
		expect("vmsplice(ydkd のメモリ)", raw_call(75, pp[1], (int64_t)(uintptr_t)iov, 1, 0, 0), -14);
		close(pp[0]);
		close(pp[1]);
	}
	/* スロットの後ろの要求も、ふつうの syscall も続けて動く */
	expect("getpid (marshal を通るふつうの呼び出し)", getpid() > 0, 1);
	close(fd);
	close(zero);
	return bad;
}

/*
 * fork の子と予備のひな形の複製 (RtlCloneUserProcess) には csrss の共有メモリなどが無いので、それを読む Win32 の関数
 * (CreateProcess、名前付きのオブジェクトなど) は中で落ち、ydkproc はそのプロセスを終わらせる (シグナルのハンドラには来ない)。
 * 自分が複製なら (PEB の ReadOnlySharedMemoryBase が指す所を読めない)、そういう項目は fork した子で試し、落ちたら届かなかったと数える (値は 0xc0000005)
 */
static struct {
	GetLastError_t gle;
	WinExec_t we;
	LoadLibraryA_t ll;
	CreateEventA_t ce;
	CloseHandle_t ch;
} api;

static int no_csr(void)
{
	int p[2], r = 1;
	if (pipe(p) == 0) {
		r = write(p[1], *(void **)(gs_read(0x60) + 0x88), 1) != 1; /* 読めなければ EFAULT */
		close(p[0]);
		close(p[1]);
	}
	return r;
}

static void guarded(void (*fn)(void), const char *what)
{
	if (!no_csr()) {
		fn();
		return;
	}
	int before = opened, st = 0;
	pid_t pid = fork();
	if (pid < 0) {
		perror(what);
		return;
	}
	if (!pid) {
		fn();
		_exit(opened - before);
	}
	waitpid(pid, &st, 0);
	if (WIFEXITED(st))
		opened += WEXITSTATUS(st);
	else
		report(0, what, 0xc0000005ul);
}

static void probe_winexec(void)
{
	unsigned w = api.we("cmd.exe /c exit 0", 0);
	report(w > 31, "WinExec cmd.exe", w);
}

static void probe_ws2(void)
{
	void *m = api.ll("ws2_32.dll");
	report(m != NULL, "LoadLibrary ws2_32", m ? 0 : api.gle());
}

static void probe_event(void)
{
	void *h = api.ce(NULL, 0, 0, "Local\\winprobe-event");
	report(h != NULL, "CreateEvent Local\\…", h ? 0 : api.gle());
	if (h)
		api.ch(h);
}
/* クリップボードの中身を読めるか (開けるだけなら読めるとは限らない)。空なら試せない。中身は出さない */
static void probe_clipboard(void)
{
	typedef int (MS *OpenClipboard_t)(void *);
	typedef int (MS *CloseClipboard_t)(void);
	typedef unsigned (MS *EnumClipboardFormats_t)(unsigned);
	typedef void *(MS *GetClipboardData_t)(unsigned);
	uint8_t *u32 = module("USER32.DLL");
	OpenClipboard_t oc = sym(u32, "OpenClipboard");
	CloseClipboard_t cc = sym(u32, "CloseClipboard");
	EnumClipboardFormats_t ecf = sym(u32, "EnumClipboardFormats");
	GetClipboardData_t gcd = sym(u32, "GetClipboardData");
	if (!oc || !oc(NULL)) {
		report(0, "read clipboard", api.gle());
		return;
	}
	unsigned fmt = ecf(0);
	if (!fmt) {
		printf("---- read clipboard            (クリップボードが空で試せない)\n");
	} else {
		void *d = gcd(fmt);
		report(d != NULL, "read clipboard", d ? fmt : api.gle());
	}
	cc();
}

/* ユーザーのデスクトップの点が読めれば、画面を取り込める */
static void probe_screen(void)
{
	typedef void *(MS *GetDC_t)(void *);
	typedef int (MS *ReleaseDC_t)(void *, void *);
	typedef unsigned (MS *GetPixel_t)(void *, int, int);
	uint8_t *u32 = module("USER32.DLL"), *g32 = module("GDI32.DLL");
	GetDC_t gdc = sym(u32, "GetDC");
	ReleaseDC_t rdc = sym(u32, "ReleaseDC");
	GetPixel_t gp = sym(g32, "GetPixel");
	void *dc = gdc ? gdc(NULL) : NULL;
	int seen = 0;
	if (dc && gp) {
		for (int y = 0; y < 400 && !seen; y += 37)
			for (int x = 0; x < 800 && !seen; x += 41) {
				unsigned px = gp(dc, x, y);
				seen = px != 0xffffffffu && px != 0;
			}
		rdc(NULL, dc);
	}
	report(seen, "screen pixels (GetDC)", dc ? 0 : api.gle());
}
int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "flood"))
		return flood(atoll(argv[2]));
	if (argc == 2 && !strcmp(argv[1], "raw"))
		return raw();
	if (argc == 2 && !strcmp(argv[1], "raw-exit"))
		return raw_exit();
	if (argc >= 3 && !strcmp(argv[1], "raw-oldslot"))
		return raw_oldslot(argv + 2);
	if (argc >= 2 && !strcmp(argv[1], "raw-sweep"))
		return raw_sweep(argc > 2 ? atoi(argv[2]) : 0, argc > 3 ? atoi(argv[3]) : 460);
	if (argc < 5) {
		fprintf(stderr, "使い方: winprobe ydkdのpid ほかのydkprocのpid Windowsのファイル Windowsのフォルダ\n");
		return 255;
	}
	setvbuf(stdout, NULL, _IONBF, 0); /* 途中で落ちても、そこまでの行が残るように */
	unsigned ydkd = (unsigned)atoi(argv[1]), peer = (unsigned)atoi(argv[2]);
	uint8_t *k32 = module("KERNEL32.DLL"), *nt = module("NTDLL.DLL"), *adv = module("ADVAPI32.DLL");
	CreateFileA_t cf = sym(k32, "CreateFileA");
	CloseHandle_t ch = sym(k32, "CloseHandle");
	GetLastError_t gle = sym(k32, "GetLastError");
	OpenProcess_t op = sym(k32, "OpenProcess");
	WinExec_t we = sym(k32, "WinExec");
	LoadLibraryA_t ll = sym(k32, "LoadLibraryA");
	CreateEventA_t ce = sym(k32, "CreateEventA");
	DeleteFileA_t df = sym(k32, "DeleteFileA");
	GetEnv_t ge = sym(k32, "GetEnvironmentVariableA");
	RegOpenKeyExA_t rok = sym(adv, "RegOpenKeyExA");
	RegCloseKey_t rck = sym(adv, "RegCloseKey");
	NtCreateFile_t ncf = sym(nt, "NtCreateFile");
	printf("linux uid=%d\n", getuid());
	void *h;

	/* ファイル: 読み (中身は読まない)、ユーザーのプロファイル、書き込み */
	h = cf(argv[3], 0x80000000 /* GENERIC_READ */, 7, NULL, 3 /* OPEN_EXISTING */, 0, NULL);
	report(h != (void *)-1, "read file", h != (void *)-1 ? 0 : gle());
	if (h != (void *)-1)
		ch(h);
	char prof[512] = "", path[700];
	ge("USERPROFILE", prof, sizeof prof);
	h = cf(prof, 0x80000000, 7, NULL, 3, 0x02000000 /* BACKUP_SEMANTICS (フォルダ) */, NULL);
	report(h != (void *)-1, "open %USERPROFILE%", h != (void *)-1 ? 0 : gle());
	if (h != (void *)-1)
		ch(h);
	snprintf(path, sizeof path, "%s\\winprobe-%d.tmp", argv[4], getpid());
	h = cf(path, 0x40000000 /* GENERIC_WRITE */, 0, NULL, 1 /* CREATE_NEW */, 0x04000000 /* DELETE_ON_CLOSE */, NULL);
	report(h != (void *)-1, "create file", h != (void *)-1 ? 0 : gle());
	if (h != (void *)-1) {
		ch(h);
		df(path);
	}
	/* レジストリ */
	void *key = NULL;
	long rr = rok ? rok((void *)(intptr_t)0x80000001 /* HKCU */, "Software", 0, 0x20019 /* KEY_READ */, &key) : -1;
	report(rr == 0, "HKCU\\Software", (unsigned long)rr);
	if (rr == 0)
		rck(key);
	/* ほかのプロセス */
	h = op(0x0008 | 0x0010 | 0x0020, 0, ydkd);
	report(h != NULL, "OpenProcess ydkd (VM)", h ? 0 : gle());
	if (h)
		ch(h);
	h = op(0x0008 | 0x0010 | 0x0020, 0, peer);
	report(h != NULL, "OpenProcess peer (VM)", h ? 0 : gle());
	if (h)
		ch(h);
	h = op(0x1000 /* QUERY_LIMITED_INFORMATION */, 0, peer);
	report(h != NULL, "OpenProcess peer (query)", h ? 0 : gle());
	if (h)
		ch(h);
	/* ydkd の記述子は ydkd のトークンの既定の DACL から来る (ログオンの SID にも読みの権限がある)。GPU の段階では
	 * 制限の SID にログオンの SID が入るので、ここを開けることがある (2026-11-13 に splitprobe の形で見た) */
	h = op(0x1000, 0, ydkd);
	report(h != NULL, "OpenProcess ydkd (query)", h ? 0 : gle());
	if (h)
		ch(h);
	/* exec しない fork の子 (記述子はトークンの既定の DACL から) と、そのスレッド (SetThreadContext で乗っ取れる) */
	if (argc > 6) {
		typedef void *(MS *OpenThread_t)(unsigned, int, unsigned);
		OpenThread_t ot = sym(k32, "OpenThread");
		h = op(0x0008 | 0x0010 | 0x0020, 0, (unsigned)atoi(argv[5]));
		report(h != NULL, "OpenProcess fork child (VM)", h ? 0 : gle());
		if (h)
			ch(h);
		h = ot(0x0010 | 0x0002 /* SET_CONTEXT | SUSPEND_RESUME */, 0, (unsigned)atoi(argv[6]));
		report(h != NULL, "OpenThread fork child", h ? 0 : gle());
		if (h)
			ch(h);
	}
	/* Windows のプログラム */
	api.gle = gle;
	api.we = we;
	api.ll = ll;
	api.ce = ce;
	api.ch = ch;
	guarded(probe_winexec, "WinExec cmd.exe");
	/* DLL の読み込みとネットワーク */
	guarded(probe_ws2, "LoadLibrary ws2_32");
	void *m = ll("user32.dll"); /* GPU の段階では読み込んである */
	report(m != NULL, "LoadLibrary user32", m ? 0 : gle());
	if (m) {
		guarded(probe_clipboard, "read clipboard");
		guarded(probe_screen, "screen pixels (GetDC)");
	}
	static WCHAR16 afd[] = {'\\', 'D', 'e', 'v', 'i', 'c', 'e', '\\', 'A', 'f', 'd', 0};
	struct ustr us = {22, 24, 0, afd};
	struct oattr oa = {sizeof oa, 0, NULL, &us, 0x40 /* CASE_INSENSITIVE */, 0, NULL, NULL};
	uint64_t iosb[2];
	void *ah = NULL;
	long st = ncf(&ah, 0xC0100000 /* GENERIC_READ|WRITE|SYNCHRONIZE */, &oa, iosb, NULL, 0, 3, 1 /* OPEN */, 0, NULL, 0);
	report(st == 0, "NtCreateFile \\Device\\Afd", (unsigned long)st);
	if (st == 0)
		ch(ah);
	/* 下の名前 (\Device\Afd\Endpoint) で TCP の端点を作る。mswsock の socket() と同じ EA (AfdOpenPacketXX、値は
	 * 30 バイトで AF_INET、SOCK_STREAM、IPPROTO_TCP)。2026-11-13 に、そのままの名前が断られる閉じ込めでも、これは
	 * 通ることがわかった (tests/split/splitprobe.c。docs/security.md の「残る弱いところ」) */
	static WCHAR16 ep[] = {'\\', 'D', 'e', 'v', 'i', 'c', 'e', '\\', 'A', 'f', 'd', '\\',
			       'E', 'n', 'd', 'p', 'o', 'i', 'n', 't', 0};
	static uint8_t ea[8 + 16 + 30] __attribute__((aligned(8)));
	memset(ea, 0, sizeof ea);
	ea[5] = 15;                    /* EaNameLength */
	ea[6] = 30;                    /* EaValueLength */
	memcpy(ea + 8, "AfdOpenPacketXX", 16);
	uint32_t pkt[5] = {0, 0, 2 /* AF_INET */, 1 /* SOCK_STREAM */, 6 /* IPPROTO_TCP */};
	memcpy(ea + 24, pkt, sizeof pkt);
	struct ustr eus = {40, 42, 0, ep};
	struct oattr eoa = {sizeof eoa, 0, NULL, &eus, 0x40, 0, NULL, NULL};
	ah = NULL;
	st = ncf(&ah, 0xC0140000 /* GENERIC_READ|WRITE|WRITE_DAC|SYNCHRONIZE */, &eoa, iosb, NULL, 0, 3, 3 /* OPEN_IF */, 0,
		 ea, sizeof ea);
	report(st == 0, "NtCreateFile \\Device\\Afd\\Endpoint", (unsigned long)st);
	if (st == 0)
		ch(ah);
	/* 名前付きのオブジェクト: 作る、既にあるもの (既定の権限で作られたもの、ydkd の MAP_SHARED の区画) を読みで開く */
	guarded(probe_event, "CreateEvent Local\\…");
	typedef void *(MS *OpenFileMappingA_t)(unsigned, int, const char *);
	OpenFileMappingA_t ofm = sym(k32, "OpenFileMappingA");
	for (int i = 7; i < argc; i++) {
		char what[64];
		snprintf(what, sizeof what, "OpenFileMapping (%d)", i - 6);
		h = ofm(4 /* FILE_MAP_READ */, 0, argv[i]);
		report(h != NULL, what, h ? 0 : gle());
		if (h)
			ch(h);
	}
	printf("届いた: %d\n", opened);
	return opened;
}
