/*
 * スロット (受け渡し領域) とサーバースレッド。
 *
 * サーバースレッドは Linux のスレッド1つに対応する LKL のホストタスクを持ち、ydkproc から届いた
 * syscall をそのまま LKL に渡す (引数のポインタは ydkproc がスロットの中に詰め替えてある)。
 * ホストタスクは最初の syscall の host_task_clone (patches/lkl/0002) で、指定のタスクから複製する。
 *
 * LKL の syscall ではない要求 (fork、execve) もここで処理する (src/lkp.h)。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../split.h"
#include "../interop.h"
#include "../runtime/runtime.h"
#include "../tt.h"

int hostsync_thread_has_task(void); /* src/boot/hostsync.c */

#define LX_ENOENT 2
#define LX_EAGAIN 11
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EFAULT 14
#define LX_EBUSY 16
#define LX_ETXTBSY 26
#define LX_ENOSYS 38
#define LX_EINVAL 22
#define LX_E2BIG 7
#define LX_ENOEXEC 8
#define LX_ELOOP 40
#define LX_ENAMETOOLONG 36

static long long S(long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return lkl_syscall(nr, p);
}

/*
 * ユーザーのメモリの範囲 (lkl_host_ops.user_range。patches/lkl/0015)。MMU が無いので、ydkproc が渡すポインタは
 * そのまま ydkd の番地として LKL に読み書きされる。ydkproc の syscall を LKL に渡す間 (client_syscall) だけ、
 * そのスレッドのスロットの受け渡し領域に限る。ydkd 自身の呼び出し (S()) は ydkd のメモリを渡すので限らない
 */
static __thread int ur_on;
static __thread unsigned long long ur_lo, ur_hi;
/*
 * ydkproc の番地のまま渡した ioctl (LKP_REQ_IOCTL_DIRECT) の間の ydkproc のプロセス。カーネルのユーザーメモリの読み書きは
 * user_copy (lkl_host_ops.user_copy。patches/lkl/0050) がこのプロセスのメモリに対して行う
 */
static __thread HANDLE ur_proc;
static int user_copy(void *kaddr, unsigned long long uaddr, unsigned long long len, int write,
		     unsigned long long *left);

static int user_range(unsigned long long *start, unsigned long long *end)
{
	if (!ur_on)
		return 0;
	*start = ur_lo;
	*end = ur_hi;
	return 1;
}

/* direct: ポインタは ydkproc の番地のまま (LKP_REQ_IOCTL_DIRECT)。ユーザー空間の全体を許し、読み書きは user_copy が行う */
static long long client_syscall(struct server *s, long nr, long long *a, int direct)
{
	if (direct) {
		ur_lo = 0x1000;
		ur_hi = 0x800000000000ull;
		ur_proc = s->proc;
	} else {
		ur_lo = (unsigned long long)(uintptr_t)lkp_data(s->sh);
		ur_hi = ur_lo + LKP_DATA_SIZE;
	}
	ur_on = 1;
	long long r = lkl_syscall(nr, a);
	ur_on = 0;
	ur_proc = NULL;
	return r;
}

static long long SC(struct server *s, long nr, long long a, long long b, long long c, long long d)
{
	long long p[6] = {a, b, c, d, 0, 0};
	return client_syscall(s, nr, p, 0);
}

/*
 * ydkproc がスロットに置いた文字列を buf にコピーする。ydkd が後でもう一度読む文字列は、コピーを LKL に渡す (確かめた後で
 * ydkproc が書き換えても、LKL と ydkd が同じものを見る)
 */
static long long client_str(struct server *s, long long p, char *buf, size_t size)
{
	if (!slot_has(s, (u64)p, 1))
		return -LX_EFAULT;
	size_t room = (size_t)((u64)(uintptr_t)lkp_data(s->sh) + LKP_DATA_SIZE - (u64)p);
	size_t n = room < size ? room : size;
	memcpy(buf, (const void *)p, n);
	if (!memchr(buf, 0, n))
		return n == size ? -LX_ENAMETOOLONG : -LX_EFAULT;
	return 0;
}

/*
 * 絶対パス path のシンボリックリンクと . / .. をたどって、Linux の /proc/self/exe と同じ正規の形にする
 * (このタスクのルートから見たパス)。ld.so は /proc/self/exe から $ORIGIN を決めるので、/usr/bin/java →
 * /etc/alternatives/java → /usr/lib/jvm/.../bin/java のような実行ファイルが RUNPATH の $ORIGIN/../lib で
 * libjli.so を探せるようにする。たどれなければ path を変えずに -1 を返す (memfd を fd で exec したときの
 * /proc/self/fd/N は "/memfd:名前 (deleted)" を指し、たどれない)。直せたら 0
 */
int canon_path(char *path, size_t size)
{
	char out[LKP_PATH_MAX] = "", rest[LKP_PATH_MAX], link[LKP_PATH_MAX], cand[LKP_PATH_MAX];
	int links = 0;
	if (path[0] != '/' || snprintf(rest, sizeof rest, "%s", path) >= (int)sizeof rest)
		return -1;
	char *p = rest;
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		char *e = p + strcspn(p, "/");
		size_t n = (size_t)(e - p);
		if (n == 1 && p[0] == '.') {
			p = e;
			continue;
		}
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			char *s = strrchr(out, '/');
			if (s)
				*s = 0;
			p = e;
			continue;
		}
		if (snprintf(cand, sizeof cand, "%s/%.*s", out, (int)n, p) >= (int)sizeof cand)
			return -1;
		long long r = S(__lkl__NR_readlinkat, LKL_AT_FDCWD, (long long)cand, (long long)link, sizeof link - 1);
		if (r == -LX_EINVAL) { /* リンクでない */
			snprintf(out, sizeof out, "%s", cand);
			p = e;
			continue;
		}
		if (r <= 0 || ++links > 40)
			return -1;
		link[r] = 0;
		/* リンクの中身 + 残り を新しい残りにする。絶対パスなら最初から */
		char tmp[LKP_PATH_MAX];
		if (snprintf(tmp, sizeof tmp, "%s%s", link, e) >= (int)sizeof tmp)
			return -1;
		snprintf(rest, sizeof rest, "%s", tmp);
		p = rest;
		if (link[0] == '/')
			out[0] = 0;
	}
	snprintf(path, size, "%s", out[0] ? out : "/");
	return 0;
}

static HANDLE job;
static void reset_handlers(void);
static void kill_siblings(struct server *s);
static void take_leader(struct server *s);
static int ptrace_access(int pid, unsigned long long addr, void *buf, unsigned long long len, int write);
static int ptrace_state(int tid, struct lkl_ptrace_state *st, int write);
static int task_cmdline(int pid, char *buf, int size);
static void signal_wake_up(int pid);
static int task_state(int pid);
static int task_nr_running(void);
static int task_cputime(int pid, int group, unsigned long long *utime, unsigned long long *stime);
static int task_mem(int pid, struct lkl_task_mem *mem);
static int sig_fetch(struct server *s, int idle);
static void ptrace_refresh(struct server *s);
static uint32_t ptrace_report_child(struct server *s, int op, long tid);

static DWORD WINAPI kill_thread(void *arg);
static HANDLE kill_evt;

/*
 * ydkproc の標準出力と標準エラー (lkr_log、落ちたときの表示) を受けるパイプ。前は ydkd のログのファイルそのものを
 * 渡していて、Linux のコードがそのハンドルでログに好きなだけ、好きなことを書けた (偽の行、端末のエスケープ、ディスクを
 * 埋める)。ここで読み、制御文字を落として行ごとに ydkd の標準エラー (ログ) に書く。1 秒に LOG_CAP バイトを超えた分は
 * 捨てて数だけ書く。読むのを止めると ydkproc が lkr_log の中で (ロックを持ったまま) 止まるので、捨てるときも読み続ける
 */
#define LOG_CAP (256 << 10)
static HANDLE log_w;

static void log_emit(const char *s, size_t n)
{
	DWORD w;
	HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
	if (e && e != INVALID_HANDLE_VALUE)
		WriteFile(e, s, (DWORD)n, &w, NULL);
}

static DWORD WINAPI log_pipe_thread(void *arg)
{
	HANDLE r = arg;
	static char buf[4096], line[1024];
	size_t ll = 0, used = 0, dropped = 0;
	ULONGLONG win = GetTickCount64();
	for (;;) {
		DWORD n;
		if (!ReadFile(r, buf, sizeof buf, &n, NULL) || !n)
			break;
		ULONGLONG now = GetTickCount64();
		if (now - win >= 1000) {
			if (dropped) {
				char m[96];
				int k = snprintf(m, sizeof m, "ydkd: ydkproc の出力が多すぎるので %zu バイトを捨てました\n", dropped);
				log_emit(m, (size_t)k);
			}
			win = now, used = dropped = 0;
		}
		for (DWORD i = 0; i < n; i++) {
			unsigned char c = (unsigned char)buf[i];
			if (used >= LOG_CAP) {
				if (!dropped++) {
					static const char m[] = "ydkd: ydkproc の出力が多すぎるので、この 1 秒の残りは捨てます\n";
					log_emit(m, sizeof m - 1);
				}
				continue;
			}
			used++;
			if (c == '\n' || ll == sizeof line - 2) {
				line[ll++] = '\n';
				/* ydkd 自身の行に見せかけられないよう、"ydkd" で始まる行には印を付ける */
				if (!strncmp(line, "ydkd", 4))
					log_emit("[ydkproc] ", 10);
				log_emit(line, ll);
				ll = 0;
				if (c == '\n')
					continue;
			}
			if (c == '\r')
				continue;
			line[ll++] = (c < 0x20 && c != '\t') || c == 0x7f ? '?' : (char)c; /* 端末のエスケープなどは落とす */
		}
	}
	return 0;
}

HANDLE server_job(void)
{
	return job;
}

void server_init(HANDLE j)
{
	job = j;
	HANDLE lr;
	if (CreatePipe(&lr, &log_w, NULL, 64 << 10)) {
		HANDLE t = CreateThread(NULL, 0, log_pipe_thread, lr, 0, NULL);
		if (t)
			CloseHandle(t);
	} else {
		lkr_log("ydkproc の出力のパイプを作れません (err %lu)", GetLastError());
	}
	/* トークンとデスクトップは予備を作るスレッドより先に、1 度だけ作る。作れなければ ydkproc は起動しない。
	 * 分けたとき (split.c) は broker が作って ydkproc を起動する。カーネル側は fork の子を確かめるのに、broker の
	 * ジョブを問い合わせの権限で受け取る */
	if (split_is_kernel()) {
		long long h[4] = {0};
		if (bk_call(BK_JOB, NULL, 0, NULL, 0, NULL, 0, NULL, h) < 0 || !h[0])
			lkr_log("broker から ydkproc のジョブを受け取れません");
		else
			job = (HANDLE)(uintptr_t)h[0];
	} else if (sandbox_start(job) < 0) {
		lkr_log("サンドボックスを用意できません。Linux のプログラムは動かしません (サンドボックスに入れずに動かすなら ydk.conf に "
			"sandbox = false と書いてください。docs/security.md)");
	}
	lkl_host_ops.ptrace_access = ptrace_access;
	lkl_host_ops.ptrace_state = ptrace_state;
	lkl_host_ops.task_cmdline = task_cmdline;
	lkl_host_ops.user_range = user_range;
	lkl_host_ops.user_copy = user_copy;
	lkl_host_ops.signal_wake_up = signal_wake_up;
	lkl_host_ops.task_state = task_state;
	lkl_host_ops.task_nr_running = task_nr_running;
	lkl_host_ops.task_cputime = task_cputime;
	lkl_host_ops.task_mem = task_mem;
	kill_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
	HANDLE t = CreateThread(NULL, 0, kill_thread, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
}

/* --- スロットの割り当て ------------------------------------------------------- */
static SRWLOCK slot_lock = SRWLOCK_INIT;
static struct server *slots[LKP_MAX_SLOTS]; /* 使っているスロット (シグナルの見直しを知らせるのに使う) */
_Static_assert(LKP_SLOT_BASE_ == LKP_SLOT_BASE && LKP_SLOT_SPAN_ == LKP_MAX_SLOTS * LKP_SLOT_SIZE,
	       "src/runtime/runtime.h のスロットの範囲が src/lkp.h と違う");

static void server_free(struct server *s);

/*
 * 番号を順繰りに使う範囲 [0, slot_lim)。1024 から始め、空きが無いときだけ倍に広げる (LKP_MAX_SLOTS まで。縮めない)。
 * 初めから 8192 個を順繰りに使うと、スレッドを作るたびにまだ写したことのない番地 (16GB の範囲) を ydkd と ydkproc が
 * 写すことになり、pthread の create + join の中央値が 111→133µs と遅くなった。slots を走査するところもここまで見る。
 * slot_lock の下で変える (読むのも slot_lock の下)
 */
static unsigned slot_lim = 1024;

/* スロットの番号を取って s に結びつける。無ければ LKP_MAX_SLOTS */
static unsigned slot_reserve(struct server *s)
{
	static unsigned next; /* 番号は順繰りに使う: 終わったスレッドのスロットのビューを ydkproc が外す前に、同じ番地を使わないように */
	unsigned idx = LKP_MAX_SLOTS;
	AcquireSRWLockExclusive(&slot_lock);
	for (unsigned n = 0; n < slot_lim; n++) {
		unsigned i = (next + n) % slot_lim;
		if (!slots[i]) {
			idx = i;
			break;
		}
	}
	if (idx == LKP_MAX_SLOTS && slot_lim < LKP_MAX_SLOTS) {
		idx = slot_lim; /* 広げた範囲の最初 (まだ誰も使っていない) */
		slot_lim *= 2;
		lkr_log("Linux のスレッドが %u 本を超えたので、スロットの範囲を %u 個に広げました", idx, slot_lim);
	}
	if (idx != LKP_MAX_SLOTS) {
		slots[idx] = s;
		next = idx + 1;
	}
	ReleaseSRWLockExclusive(&slot_lock);
	return idx;
}

/* スロットとイベント (ydkproc に渡すもの) */
struct slot_set {
	unsigned idx;
	struct lkp_slot *sh;
	HANDLE section, req, resp, sig;
};

/* idx のスロットを作って写し、イベントを作る。失敗なら負 (作ったものは o に残るので slot_close で閉じる) */
static int slot_open(unsigned idx, struct slot_set *o)
{
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE}; /* ydkproc に引き継ぐ */
	o->idx = idx;
	/* 予約だけにして、頭を含む最初の区切りだけをコミットする (lkp.h の lkp_slot_commit) */
	o->section = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE | SEC_RESERVE, 0, (DWORD)LKP_SLOT_SIZE, NULL);
	if (o->section)
		o->sh = MapViewOfFileEx(o->section, FILE_MAP_ALL_ACCESS, 0, 0, 0, lkp_slot_addr(idx));
	if (o->sh && !VirtualAlloc(o->sh, LKP_COMMIT_CHUNK, MEM_COMMIT, PAGE_READWRITE)) {
		UnmapViewOfFile(o->sh);
		o->sh = NULL;
	}
	if (o->sh)
		o->sh->committed = 1;
	DWORD err = GetLastError();
	o->req = CreateEventA(&sa, FALSE, FALSE, NULL);
	o->resp = CreateEventA(&sa, FALSE, FALSE, NULL);
	o->sig = CreateEventA(&sa, FALSE, FALSE, NULL);
	if (!o->sh || !o->req || !o->resp || !o->sig) {
		lkr_log("スロット %u を %p に用意できません (err %lu)", idx, lkp_slot_addr(idx), err);
		return -1;
	}
	return 0;
}

/* スロットを外して番号を返し、イベントを閉じる */
static void slot_close(struct slot_set *o)
{
	if (o->sh)
		UnmapViewOfFile(o->sh);
	AcquireSRWLockExclusive(&slot_lock);
	slots[o->idx] = NULL;
	ReleaseSRWLockExclusive(&slot_lock);
	HANDLE hs[] = {o->section, o->req, o->resp, o->sig};
	for (size_t i = 0; i < sizeof hs / sizeof hs[0]; i++)
		if (hs[i])
			CloseHandle(hs[i]);
}

/* s のスロットとイベントを n に替え、前のものを old に返す。ほかのスレッド (server_broadcast) は slot_lock の下で
 * s->req を使うので、同じロックの下で替える */
static void slot_swap(struct server *s, const struct slot_set *n, struct slot_set *old)
{
	AcquireSRWLockExclusive(&slot_lock);
	*old = (struct slot_set){s->idx, s->sh, s->section, s->req, s->resp, s->sig};
	s->idx = n->idx, s->sh = n->sh, s->section = n->section, s->req = n->req, s->resp = n->resp, s->sig = n->sig;
	ReleaseSRWLockExclusive(&slot_lock);
}

/*
 * 使い回すスロット。ydkproc はスレッドが終わるときにスロットのビューとハンドルを取っておくと exit の要求で知らせ
 * (ydkproc/rpc.c の exit_call。1 プロセス KEEP_PER_PROC 個まで、データ部のコミットが 128KB までのもの)、ydkd は同じ
 * ydkproc の次のスレッドの作成でそれを渡す (do_clone_thread の kept_take)。スロットの作成と写像、ydkproc へのハンドルの複製 4 回、ydkproc の写像と
 * 最初に触るときのページフォールト、終わったときのビューの外しとハンドルを閉じる分 (pthread の create + join の 1 周で
 * 合わせて 20µs あまり) が無くなる。番号は、その ydkproc が終わるまで別のスロットに使わない (ydkproc はそこにビューを
 * 写したまま持つ)。終わったら片付け役が閉じる (kept_purge)。番号の slots[] は置き物 (slot_dummy) にする
 */
#define KEEP_PER_PROC 4
struct kept_slot {
	struct kept_slot *next;
	struct slot_set ss;
	DWORD pid;   /* ydkproc の Windows の pid */
	HANDLE proc; /* その ydkproc (終わったかを見る。持っている間は pid が使い回されない) */
};
static struct kept_slot *kept; /* slot_lock の下 */
static volatile int nkept;
/* slots[] の置き物。finished と dead が立っていて、slots を走査するところはどれも飛ばす */
static struct server slot_dummy = {.finished = 1, .dead = 1, .thread_exit = 1, .pid = -1, .tid = -1, .vtid = -1};
/* 予備のスロット: 作り置きの server から使い回しのスロットと入れ替えて外したもの。まだ誰にも渡していない (slot_lock の下) */
#define SPARE_SS 8
static struct slot_set spare_ss[SPARE_SS];
static int nspare_ss;

/* 終わったスレッドのサーバー s のスロットを、ydkproc の頼み (keep_req) どおり使い回しに取っておく。取っておいたら 1 */
static int kept_put(struct server *s)
{
	HANDLE cur = GetCurrentProcess(), h = NULL;
	DWORD pid = GetProcessId(s->proc);
	if (!pid || !DuplicateHandle(cur, s->proc, cur, &h, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0))
		return 0;
	struct kept_slot *k = malloc(sizeof *k);
	if (!k) {
		CloseHandle(h);
		return 0;
	}
	AcquireSRWLockExclusive(&slot_lock);
	int n = 0;
	for (struct kept_slot *e = kept; e; e = e->next)
		n += e->pid == pid;
	int ok = n < KEEP_PER_PROC && s->idx < LKP_MAX_SLOTS && slots[s->idx] == s && s->sh;
	if (ok) {
		k->ss = (struct slot_set){s->idx, s->sh, s->section, s->req, s->resp, s->sig};
		k->pid = pid;
		k->proc = h;
		k->next = kept;
		kept = k;
		nkept++;
		slots[s->idx] = &slot_dummy;
		s->idx = LKP_MAX_SLOTS;
		s->sh = NULL;
		s->section = s->req = s->resp = s->sig = NULL;
	}
	ReleaseSRWLockExclusive(&slot_lock);
	if (!ok) {
		CloseHandle(h);
		free(k);
	}
	return ok;
}

/* s の ydkproc に取っておいたスロットがあれば外して o に入れ、1 を返す (s->proc は動いているので、同じ pid なら同じプロセス) */
static int kept_take(struct server *s, struct slot_set *o)
{
	if (!__atomic_load_n(&nkept, __ATOMIC_RELAXED) || !s->proc)
		return 0;
	DWORD pid = GetProcessId(s->proc);
	struct kept_slot *k = NULL;
	AcquireSRWLockExclusive(&slot_lock);
	/* 前のスレッドが exit の応答を読んだもの (exit_ack) だけ。読む前に頭を 0 に戻すと、前のスレッドは応答を見失って止まる */
	for (struct kept_slot **p = &kept; *p; p = &(*p)->next)
		if ((*p)->pid == pid && __atomic_load_n(&(*p)->ss.sh->exit_ack, __ATOMIC_ACQUIRE)) {
			k = *p;
			*p = k->next;
			nkept--;
			break;
		}
	ReleaseSRWLockExclusive(&slot_lock);
	if (!k)
		return 0;
	*o = k->ss;
	CloseHandle(k->proc);
	free(k);
	return 1;
}

/* 終わった ydkproc のために取っておいたスロットを閉じる (片付け役が) */
static void kept_purge(void)
{
	struct kept_slot *gone = NULL;
	AcquireSRWLockExclusive(&slot_lock);
	for (struct kept_slot **p = &kept; *p;) {
		struct kept_slot *k = *p;
		if (WaitForSingleObject(k->proc, 0) == WAIT_OBJECT_0) {
			*p = k->next;
			nkept--;
			k->next = gone;
			gone = k;
		} else {
			p = &k->next;
		}
	}
	ReleaseSRWLockExclusive(&slot_lock);
	while (gone) {
		struct kept_slot *n = gone->next;
		slot_close(&gone->ss);
		CloseHandle(gone->proc);
		free(gone);
		gone = n;
	}
}

/* parked: 作り置きにする (finished と dead を立て、slots を走査するところから見えないようにする) */
static struct server *server_new_(int parked)
{
	struct server *s = calloc(1, sizeof *s);
	if (!s)
		return NULL;
	s->finished = s->dead = parked;
	struct slot_set o = {0};
	int ok;
	/* 使い回しで余った、まだ誰にも渡していないスロット (do_clone_thread が作り置きの server から入れ替えて外したもの) があれば使う */
	AcquireSRWLockExclusive(&slot_lock);
	int sp = nspare_ss > 0;
	if (sp) {
		o = spare_ss[--nspare_ss];
		slots[o.idx] = s;
	}
	ReleaseSRWLockExclusive(&slot_lock);
	if (sp) {
		ok = 1;
	} else {
		unsigned idx = slot_reserve(s);
		if (idx == LKP_MAX_SLOTS) {
			free(s);
			return NULL;
		}
		ok = slot_open(idx, &o) == 0;
	}
	unsigned idx = o.idx;
	s->idx = idx, s->sh = o.sh, s->section = o.section, s->req = o.req, s->resp = o.resp, s->sig = o.sig;
	if (!ok) {
		server_free(s);
		return NULL;
	}
	s->ready = CreateEventA(NULL, TRUE, FALSE, NULL);
	s->go = CreateEventA(NULL, TRUE, FALSE, NULL);
	s->fx_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
	s->prego = CreateEventA(NULL, FALSE, FALSE, NULL);
	s->done = CreateEventA(NULL, TRUE, FALSE, NULL);
	if (!s->ready || !s->go || !s->fx_evt || !s->prego || !s->done) {
		lkr_log("スロット %u のイベントを作れません (err %lu)", idx, GetLastError());
		server_free(s);
		return NULL;
	}
	return s;
}

struct server *server_new(void)
{
	return server_new_(0);
}

/*
 * 作り置きの server (スロットとイベントまで作ったもの)。server_new はスレッドの作成と fork のたびに 15µs ほどかかって
 * いたので、サーバースレッドが終わった後 (応答を返した後) に PREFAB_MAX 個まで作っておく。どれもまだ誰にも渡して
 * いない新しいもの (終わった server のスロットやイベントは使い回さない。ydkproc がビューや複製をまだ持っているかもしれない)。
 * 置いてある間は finished と dead が立っている
 */
#define PREFAB_MAX 4
static struct server *prefab[PREFAB_MAX];
static int prefab_n; /* slot_lock の下 */

static void prefab_fill(void)
{
	while (__atomic_load_n(&prefab_n, __ATOMIC_RELAXED) < PREFAB_MAX) {
		struct server *s = server_new_(1);
		if (!s)
			return;
		AcquireSRWLockExclusive(&slot_lock);
		int put = prefab_n < PREFAB_MAX;
		if (put)
			prefab[prefab_n++] = s;
		ReleaseSRWLockExclusive(&slot_lock);
		if (!put) {
			server_free(s);
			return;
		}
	}
}

/* fork とスレッドの子の server。作り置きがあればそれ (無ければ作る) */
static struct server *server_take(void)
{
	struct server *s = NULL;
	AcquireSRWLockExclusive(&slot_lock);
	if (prefab_n) {
		s = prefab[--prefab_n];
		s->finished = 0;
		__atomic_store_n(&s->dead, 0, __ATOMIC_SEQ_CST);
	}
	ReleaseSRWLockExclusive(&slot_lock);
	return s ? s : server_new();
}

static void server_free(struct server *s)
{
	if (s->wait)
		UnregisterWaitEx(s->wait, INVALID_HANDLE_VALUE);
	if (s->sh)
		UnmapViewOfFile(s->sh);
	futex_cleanup(s);
	shm_proc_exited();
	AcquireSRWLockExclusive(&slot_lock);
	/* 使い回しに取っておいたスロット (kept_put) は番号ごと手放していて、s->idx は LKP_MAX_SLOTS */
	if (s->idx < LKP_MAX_SLOTS && slots[s->idx] == s)
		slots[s->idx] = NULL;
	ReleaseSRWLockExclusive(&slot_lock);
	HANDLE hs[] = {s->section, s->req, s->resp, s->sig, s->ready, s->go, s->done, s->proc, s->fx_evt, s->prego, s->vthread};
	for (size_t i = 0; i < sizeof hs / sizeof hs[0]; i++)
		if (hs[i])
			CloseHandle(hs[i]);
	free(s->cred);
	free(s);
}

/*
 * ページごとに読み書きする。ydkproc の遅延コミット (runtime/sys.c) で予約だけのページは、読むときは 0 にし、
 * 書くときは触れないページとしてコミットしてから書く (ydkproc が次に触ったときに覚えた保護に直す)。Linux の
 * ptrace (FOLL_FORCE) は PROT_NONE の写像も読み書きできるので、予約だけの PROT_NONE の写像も同じに扱う
 */
/*
 * ptrace の書き込みでページの保護を変えて戻す間は 1 つずつ。LKL の CPU が複数だと、2 つのトレーサーが同じページに同時に
 * 書きうる。間に入ると、変えた後の保護を元の保護として戻してしまう
 */
static SRWLOCK protect_lock = SRWLOCK_INIT;

static SIZE_T access_pages(HANDLE h, unsigned long long addr, unsigned char *buf, unsigned long long len, int write)
{
	SIZE_T done = 0;
	while (done < len) {
		unsigned long long a = addr + done, pg = a & ~0xfffull, n = pg + 0x1000 - a;
		if (n > len - done)
			n = len - done;
		SIZE_T k = 0;
		BOOL ok = write ? WriteProcessMemory(h, (void *)a, buf + done, n, &k)
				: ReadProcessMemory(h, (void *)a, buf + done, n, &k);
		if (!ok) {
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQueryEx(h, (void *)a, &mi, sizeof mi) || mi.State != MEM_RESERVE || mi.Type != MEM_PRIVATE)
				break;
			if (write) {
				DWORD old;
				AcquireSRWLockExclusive(&protect_lock);
				if (!VirtualAllocEx(h, (void *)pg, 0x1000, MEM_COMMIT, PAGE_NOACCESS)) {
					ReleaseSRWLockExclusive(&protect_lock);
					break;
				}
				ok = VirtualProtectEx(h, (void *)pg, 0x1000, PAGE_READWRITE, &old) &&
				     WriteProcessMemory(h, (void *)a, buf + done, n, &k);
				VirtualProtectEx(h, (void *)pg, 0x1000, PAGE_NOACCESS, &old);
				ReleaseSRWLockExclusive(&protect_lock);
				if (!ok)
					break;
			} else {
				memset(buf + done, 0, n);
			}
		}
		done += n;
	}
	return done;
}

/*
 * カーネルのユーザーメモリの読み書き (lkl_host_ops.user_copy。patches/lkl/0050)。ydkproc の番地のまま渡した ioctl の
 * 間だけ、ydkproc のメモリを読み書きする。それ以外 (ydkproc が引数を受け渡し領域に写した syscall と、ydkd 自身の
 * 呼び出し) は -1 で、カーネルがその場で読み書きする。予約だけのページ (遅延コミット) は ptrace と同じく扱う
 */
static int user_copy(void *kaddr, unsigned long long uaddr, unsigned long long len, int write,
		     unsigned long long *left)
{
	HANDLE h = ur_proc;
	if (!h)
		return -1;
	SIZE_T n = 0;
	BOOL ok = !len || (write ? WriteProcessMemory(h, (void *)uaddr, kaddr, len, &n)
				 : ReadProcessMemory(h, (void *)uaddr, kaddr, len, &n));
	if (!len)
		n = 0;
	else if (!ok)
		n = access_pages(h, uaddr, kaddr, len, write);
	*left = len - n;
	return 0;
}

/*
 * ptrace のメモリの読み書き (lkl_host_ops.ptrace_access。patches/lkl/0008)。LKL のカーネルの中 (トレーサーの
 * サーバースレッド) から呼ばれるので、LKL は呼ばない。pid のプロセスの ydkproc のメモリを読み書きする
 */
static int ptrace_access(int pid, unsigned long long addr, void *buf, unsigned long long len, int write)
{
	HANDLE h = NULL;
	int gui = 0;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim && !h && !gui; i++) {
		struct server *t = slots[i];
		/* win32-rail の GUI の ydkproc (ユーザーのデスクトップに窓を出せる) は、root からも読み書きさせない */
		if (t && t->pid == pid && t->gui)
			gui = 1;
		else if (t && t->pid == pid && t->proc && !t->finished)
			DuplicateHandle(GetCurrentProcess(), t->proc, GetCurrentProcess(), &h, 0, FALSE,
					DUPLICATE_SAME_ACCESS);
	}
	ReleaseSRWLockShared(&slot_lock);
	if (gui) {
		if (h)
			CloseHandle(h);
		lkr_log("win32-rail: GUI の ydkproc (pid %d) のメモリの ptrace の読み書きを断りました", pid);
		return -1; /* EPERM */
	}
	if (!h)
		return -5; /* EIO */
	lkp_slot_commit(buf, len); /* Read/WriteProcessMemory は予約だけのスロットのページで失敗する (lkp.h) */
	SIZE_T n = 0;
	BOOL ok;
	if (write) {
		ok = WriteProcessMemory(h, (void *)addr, buf, len, &n);
		if (!ok) {
			/* 実行可能なページ (ブレークポイント) は書き込めるようにしてから。読むだけのファイルのビュー (ld.so が写した
			 * ライブラリ。runtime/shm.c の shm_mmap_private) は書けるようにできないので、書き込み時コピーにする (その
			 * ページだけがトレースされるプロセスの私有になる) */
			DWORD old;
			AcquireSRWLockExclusive(&protect_lock);
			if (VirtualProtectEx(h, (void *)addr, len, PAGE_EXECUTE_READWRITE, &old) ||
			    VirtualProtectEx(h, (void *)addr, len, PAGE_EXECUTE_WRITECOPY, &old)) {
				ok = WriteProcessMemory(h, (void *)addr, buf, len, &n);
				VirtualProtectEx(h, (void *)addr, len, old, &old);
				FlushInstructionCache(h, (void *)addr, len);
			}
			ReleaseSRWLockExclusive(&protect_lock);
		}
	} else {
		ok = ReadProcessMemory(h, (void *)addr, buf, len, &n);
	}
	if (!ok && (n = access_pages(h, addr, buf, len, write)) > 0)
		ok = TRUE; /* 予約だけのページを含んでいた (遅延コミット) */
	CloseHandle(h);
	return ok ? (int)n : -5;
}

/*
 * トレーサーに止まっているタスクのレジスタ (lkl_host_ops.ptrace_state。patches/lkl/0051)。LKL のカーネルの中 (トレーサーの
 * サーバースレッド) から呼ばれるので、LKL は呼ばない。止まっている間、レジスタは ydkproc が持っている:
 * - ydkproc のスレッドが要求の応答を待っている (syscall、例外、execve の報告): スロットの regs_at が指す CONTEXT か、
 *   速い経路の syscall が積んだレジスタ (読むだけ)
 * - syscall の外 (Linux のコードを実行中) のシグナルを取り出す間: ydkproc を止めてあり (sig_fetch の idle)、スレッドの CONTEXT
 * レジスタの並びは x86-64 の struct user_regs_struct (FP は FXSAVE の形で、CONTEXT の FltSave と同じ)
 */
enum { UR_R15, UR_R14, UR_R13, UR_R12, UR_RBP, UR_RBX, UR_R11, UR_R10, UR_R9, UR_R8, UR_RAX, UR_RCX, UR_RDX, UR_RSI,
       UR_RDI, UR_ORIG_RAX, UR_RIP, UR_CS, UR_EFLAGS, UR_RSP, UR_SS, UR_FS_BASE, UR_GS_BASE, UR_DS, UR_ES, UR_FS, UR_GS };
#define REGS_AT_FAST 1ull    /* regs_at の印: 速い経路のレジスタ */
#define REGS_AT_SYSCALL 2ull /* regs_at の印: syscall の中の CONTEXT (Rip は syscall 命令、Rax は番号) */

static void ctx_to_state(const CONTEXT *c, int in_sys, u64 fs, struct lkl_ptrace_state *st)
{
	u64 *r = st->regs;
	memset(st, 0, sizeof *st);
	r[UR_R15] = c->R15, r[UR_R14] = c->R14, r[UR_R13] = c->R13, r[UR_R12] = c->R12;
	r[UR_RBP] = c->Rbp, r[UR_RBX] = c->Rbx, r[UR_R11] = c->R11, r[UR_R10] = c->R10;
	r[UR_R9] = c->R9, r[UR_R8] = c->R8, r[UR_RAX] = c->Rax, r[UR_RCX] = c->Rcx;
	r[UR_RDX] = c->Rdx, r[UR_RSI] = c->Rsi, r[UR_RDI] = c->Rdi;
	r[UR_ORIG_RAX] = (u64)-1;
	r[UR_RIP] = c->Rip, r[UR_EFLAGS] = c->EFlags, r[UR_RSP] = c->Rsp;
	if (in_sys) {
		/* Linux で syscall の中で止まったタスクと同じ見え方 (rip は syscall 命令の次、orig_rax は番号) */
		r[UR_ORIG_RAX] = c->Rax;
		r[UR_RAX] = (u64)-LX_ENOSYS;
		r[UR_RIP] = c->Rip + 2;
	}
	r[UR_CS] = 0x33, r[UR_SS] = 0x2b, r[UR_FS_BASE] = fs;
	memcpy(st->fpregs, &c->FltSave, sizeof st->fpregs);
}

static void ctx_from_state(CONTEXT *c, int in_sys, const struct lkl_ptrace_state *st)
{
	const u64 *r = st->regs;
	c->R15 = r[UR_R15], c->R14 = r[UR_R14], c->R13 = r[UR_R13], c->R12 = r[UR_R12];
	c->Rbp = r[UR_RBP], c->Rbx = r[UR_RBX], c->R11 = r[UR_R11], c->R10 = r[UR_R10];
	c->R9 = r[UR_R9], c->R8 = r[UR_R8], c->Rcx = r[UR_RCX];
	c->Rdx = r[UR_RDX], c->Rsi = r[UR_RSI], c->Rdi = r[UR_RDI];
	c->Rsp = r[UR_RSP];
	/* 書き換えられないフラグ (IOPL など) は今のまま。TF (シングルステップ) と RF も受け取らない (後で) */
	c->EFlags = (c->EFlags & ~0xcd5u) | ((DWORD)r[UR_EFLAGS] & 0xcd5u);
	if (in_sys) {
		c->Rip = r[UR_RIP] - 2;
		c->Rax = r[UR_ORIG_RAX];
	} else {
		c->Rip = r[UR_RIP];
		c->Rax = r[UR_RAX];
	}
	memcpy(&c->FltSave, st->fpregs, sizeof st->fpregs);
	c->MxCsr = c->FltSave.MxCsr;
}

/*
 * まだ動き出していない子 (fork / clone の後、ydkproc が動かす前に自動で付けられて止まったもの) のレジスタ: clone を呼んで
 * 応答を待っている親の CONTEXT を元に、Linux の子の最初の状態にする (rax は 0、rip は syscall 命令の次。スタックと TLS は
 * clone / clone3 の引数のもの)。gdb は新しいスレッドの fs_base から libthread_db でスレッドを調べる (0 だと落ちた)
 */
static int child_regs(HANDLE h, u64 at, u64 fs, struct lkl_ptrace_state *st)
{
	CONTEXT c;
	SIZE_T n = 0;
	if (!(at & REGS_AT_SYSCALL) || !ReadProcessMemory(h, (void *)(at & ~3ull), &c, sizeof c, &n) || n != sizeof c)
		return -5;
	u64 nr = c.Rax, flags = c.Rdi, sp = 0;
	if (nr == 56) { /* clone(flags, newsp, ptid, ctid, tls) */
		sp = c.Rsi;
		if (flags & 0x80000 /* CLONE_SETTLS */)
			fs = c.R8;
	} else if (nr == 435) { /* clone3(struct clone_args *, size) */
		u64 ca[8] = {0}; /* flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls */
		if (!ReadProcessMemory(h, (void *)c.Rdi, ca, sizeof ca, &n) || n != sizeof ca)
			return -5;
		flags = ca[0];
		if (ca[5])
			sp = ca[5] + ca[6];
		if (flags & 0x80000)
			fs = ca[7];
	} else if (nr != 57 && nr != 58) { /* fork、vfork */
		return -5;
	}
	ctx_to_state(&c, 1, fs, st);
	st->regs[UR_RAX] = 0;
	if (sp)
		st->regs[UR_RSP] = sp;
	return 0;
}

static int ptrace_state(int tid, struct lkl_ptrace_state *st, int write)
{
	HANDLE h = NULL;
	u64 at = 0, fs = 0;
	DWORD wtid = 0;
	int idle = 0, unstarted = 0;
	long from = 0;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim && !h; i++) {
		struct server *t = slots[i];
		if (!t || t->tid != tid || t->finished || !t->proc || t->gui)
			continue;
		at = __atomic_load_n(&t->sh->regs_at, __ATOMIC_ACQUIRE);
		fs = t->sh->regs_fs;
		wtid = t->sh->wtid;
		idle = t->idle_stop;
		unstarted = !__atomic_load_n(&t->go_set, __ATOMIC_ACQUIRE);
		from = t->from;
		DuplicateHandle(GetCurrentProcess(), t->proc, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
	}
	/* まだ ydkproc のスレッドが付いていない (go の前か、go の後でも Windows のスレッドを作る前で wtid が 0) */
	unstarted = !at && from && (unstarted ? !idle || !wtid : idle && !wtid);
	if (unstarted) {
		/* 親 (clone を呼んだタスク) の CONTEXT から作る。読むのは親の ydkproc */
		if (h)
			CloseHandle(h);
		h = NULL;
		for (unsigned i = 0; i < slot_lim && !h; i++) {
			struct server *t = slots[i];
			if (!t || t->tid != from || t->finished || !t->proc || t->gui)
				continue;
			at = __atomic_load_n(&t->sh->regs_at, __ATOMIC_ACQUIRE);
			fs = t->sh->regs_fs;
			DuplicateHandle(GetCurrentProcess(), t->proc, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
		}
	} else {
		unstarted = 0;
	}
	ReleaseSRWLockShared(&slot_lock);
	if (!h)
		return -5; /* EIO */
	if (unstarted) {
		int r = write ? -5 : child_regs(h, at, fs, st);
		CloseHandle(h);
		return r;
	}
	int ret = -5;
	CONTEXT c;
	if (at & REGS_AT_FAST) {
		/* fast.c の build_ctx と同じ並び: args の 6 語前から r15、r14、r13、r12、rbp、rbx、rdi、rsi、rdx、r10、r8、r9、
		 * (2 語)、rflags、(1 語)、戻り先 (syscall 命令の次)、rsp */
		u64 w[18];
		SIZE_T n = 0;
		if (!write && ReadProcessMemory(h, (void *)((at & ~3ull) - 6 * 8), w, sizeof w, &n) && n == sizeof w) {
			memset(&c, 0, sizeof c);
			c.R15 = w[0], c.R14 = w[1], c.R13 = w[2], c.R12 = w[3], c.Rbp = w[4], c.Rbx = w[5];
			c.Rdi = w[6], c.Rsi = w[7], c.Rdx = w[8], c.R10 = w[9], c.R8 = w[10], c.R9 = w[11];
			c.EFlags = (DWORD)w[14], c.Rip = w[16], c.Rsp = w[17], c.Rcx = w[16], c.R11 = w[14];
			ctx_to_state(&c, 0, fs, st);
			st->regs[UR_RAX] = (u64)-LX_ENOSYS;
			ret = 0;
		}
	} else if (at) {
		int in_sys = (at & REGS_AT_SYSCALL) != 0;
		void *p = (void *)(at & ~3ull);
		SIZE_T n = 0;
		if (ReadProcessMemory(h, p, &c, sizeof c, &n) && n == sizeof c) {
			if (!write) {
				ctx_to_state(&c, in_sys, fs, st);
				ret = 0;
			} else {
				ctx_from_state(&c, in_sys, st);
				ret = WriteProcessMemory(h, p, &c, sizeof c, &n) && n == sizeof c ? 0 : -5;
			}
		}
	} else if (idle && wtid) {
		/* syscall の外で止めてある。スレッドがこのプロセスのものか確かめる (wtid は ydkproc が書く) */
		HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, wtid);
		if (th && GetProcessIdOfThread(th) == GetProcessId(h)) {
			c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;
			if (GetThreadContext(th, &c)) {
				if (!write) {
					ctx_to_state(&c, 0, fs, st);
					ret = 0;
				} else {
					ctx_from_state(&c, 0, st);
					ret = SetThreadContext(th, &c) ? 0 : -5;
				}
			}
		}
		if (th)
			CloseHandle(th);
	}
	CloseHandle(h);
	return ret;
}

/*
 * /proc/<pid>/cmdline (lkl_host_ops.task_cmdline。patches/lkl/0011)。LKL のカーネルの中から呼ばれるので、LKL は
 * 呼ばない。pid は初期の pid 名前空間の tgid
 */
static int task_cmdline(int pid, char *buf, int size)
{
	int n = 0;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slots[i];
		if (t && t->pid == pid && !t->finished && t->cmdlen) {
			n = (int)t->cmdlen < size ? (int)t->cmdlen : size;
			memcpy(buf, t->cmd, n);
			break;
		}
	}
	ReleaseSRWLockShared(&slot_lock);
	if (lkr_verbose >= 2)
		lkr_log("task_cmdline(%d): %d バイト", pid, n);
	return n;
}

/*
 * タスク pid (初期の pid 名前空間の tid) にシグナルが保留になった (lkl_host_ops.signal_wake_up。patches/lkl/0018)。
 * LKL のカーネルの中からシグナルのロックを持って (割り込みのこともある) 呼ばれるので、LKL は呼ばず眠らない
 * (slot_lock を持って LKL を呼ぶところは無い)。そのタスクのサーバースレッドに見直させる
 */
static void signal_wake_up(int pid)
{
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slots[i];
		if (t && t->tid == pid && !t->finished) {
			t->sigcheck = 1;
			SetEvent(t->req); /* 要求を待って眠っていれば起きる */
			break;
		}
	}
	ReleaseSRWLockShared(&slot_lock);
}

/*
 * LKL の外にいるタスクの様子と、Linux のプロセスの CPU 時間とメモリ (lkl_host_ops.task_state / task_nr_running /
 * task_cputime / task_mem。patches/lkl/0033 と 0034)。Linux のスレッドのコードは ydkproc の Windows のスレッドで動き、
 * メモリも ydkproc のものなので、カーネルは知らない。/proc、getrusage、times と負荷のために Windows で測る。
 * LKL のカーネルの中から (task_nr_running はタイマーの割り込みから) 呼ばれるので、LKL は呼ばず眠らない。
 * slot_lock を持つ間は proc を閉じない (ptrace_access と同じ)。ydkproc が書くスロットの値 (wtid、native_wait) は
 * 信用できないので、そのタスクの値にだけ使い、wtid はそのスロットの ydkproc のスレッドか確かめる
 */
static int slot_in_request(const struct server *t)
{
	return __atomic_load_n(&t->sh->req_seq, __ATOMIC_RELAXED) != __atomic_load_n(&t->sh->resp_seq, __ATOMIC_RELAXED);
}

/* 1: Windows で動いている (Linux のコード、ydkd の処理、LKL の CPU の待ち)、0: 眠っている */
static int slot_running(const struct server *t)
{
	return slot_in_request(t) ? !t->host_wait : !__atomic_load_n(&t->sh->native_wait, __ATOMIC_RELAXED);
}

static struct server *slot_live_locked(unsigned i)
{
	struct server *t = slots[i];
	return t && __atomic_load_n(&t->started, __ATOMIC_ACQUIRE) && !t->finished && t->proc ? t : NULL;
}

static int task_state(int pid)
{
	int r = -1;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slot_live_locked(i);
		if (t && t->tid == pid) {
			r = slot_running(t);
			break;
		}
	}
	ReleaseSRWLockShared(&slot_lock);
	return r;
}

/*
 * LKL は idle に入って tick を止めるたびにも負荷を数え直すので (calc_load_nohz_start)、パイプで往復するような眠っては
 * 起きる syscall のたびに呼ばれる。負荷は 5 秒ごとの値なので、GetTickCount64 の刻み (約 16ms) の間は前の数を返す
 * (全部のスロットを見ていたときは、パイプの往復が 8.5µs から 9.1µs になった)。LKL の CPU が複数だと同時に呼ばれる
 * ので、時刻と数を 1 つの 64 ビットの値にまとめて読み書きする (上位 48 ビットに時刻、下位 16 ビットに数)
 */
static int task_nr_running(void)
{
	static unsigned long long packed;
	ULONGLONG now = GetTickCount64();
	unsigned long long p = __atomic_load_n(&packed, __ATOMIC_RELAXED);
	if (p >> 16 == (now & 0xffffffffffffull))
		return (int)(p & 0xffff);
	int n = 0;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slot_live_locked(i);
		/* 要求の中のものは、LKL が自分で数える (要求の中の ydkd の処理と、LKL の CPU の待ちは LKL が数える) */
		if (t && !__atomic_load_n(&t->dead, __ATOMIC_RELAXED) && !slot_in_request(t) && slot_running(t))
			n++;
	}
	ReleaseSRWLockShared(&slot_lock);
	if (n > 0xffff)
		n = 0xffff;
	__atomic_store_n(&packed, ((now & 0xffffffffffffull) << 16) | (unsigned)n, __ATOMIC_RELAXED);
	return n;
}

static unsigned long long ft_ns(FILETIME f)
{
	return (((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime) * 100;
}

/* t の Linux のスレッドを動かす Windows のスレッドの時間 (slot_lock の中) */
static int slot_thread_times(const struct server *t, unsigned long long *ut, unsigned long long *st)
{
	FILETIME c, e, k, u;
	if (t->vshared) {
		/* 親の ydkproc の中の vfork の子: そのスレッド (ydkd が開いて確かめたもの) */
		if (!t->vthread || !GetThreadTimes(t->vthread, &c, &e, &k, &u))
			return -1;
	} else {
		DWORD wtid = __atomic_load_n(&t->sh->wtid, __ATOMIC_RELAXED);
		HANDLE th = wtid ? OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, wtid) : NULL;
		if (!th)
			return -1;
		BOOL ok = GetProcessIdOfThread(th) == GetProcessId(t->proc) && GetThreadTimes(th, &c, &e, &k, &u);
		CloseHandle(th);
		if (!ok)
			return -1;
	}
	*ut = ft_ns(u), *st = ft_ns(k);
	return 0;
}

static int task_cputime(int pid, int group, unsigned long long *utime, unsigned long long *stime)
{
	int r = -3; /* ESRCH */
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slot_live_locked(i);
		if (!t || (group ? t->pid : t->tid) != pid)
			continue;
		FILETIME c, e, k, u;
		if (!group || t->vshared) {
			/* vfork の子のプロセスは、親の中のスレッド 1 つ */
			r = slot_thread_times(t, utime, stime);
		} else if (GetProcessTimes(t->proc, &c, &e, &k, &u)) {
			/* プロセスの全部のスレッド (終わったものと、ydkproc の監視などのスレッドも)。終わったときに
			 * host_task_cputime で知らせる値と同じ (runtime/sys.c の sys_report_cputime) */
			*utime = ft_ns(u), *stime = ft_ns(k);
			r = 0;
		}
		break;
	}
	ReleaseSRWLockShared(&slot_lock);
	return r;
}

static void spare_probe_base(void);

static int task_mem(int pid, struct lkl_task_mem *mem)
{
	int r = -3; /* ESRCH */
	spare_probe_base();
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slot_live_locked(i);
		/* vfork の子 (vshared) は親の ydkproc のメモリ (Linux も CLONE_VM で同じ mm) */
		if (t && t->pid == pid) {
			r = win_task_mem(t->proc, mem);
			break;
		}
	}
	ReleaseSRWLockShared(&slot_lock);
	return r;
}

void server_broadcast(struct server *self)
{
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slots[i];
		if (t && t != self && !__atomic_load_n(&t->dead, __ATOMIC_SEQ_CST)) {
			t->sigcheck = 1;
			SetEvent(t->req); /* 要求を待って眠っていれば起きる */
		}
	}
	ReleaseSRWLockShared(&slot_lock);
}

struct server_ps *server_list(int *n)
{
	struct server_ps *v = calloc(LKP_MAX_SLOTS, sizeof *v);
	int k = 0;
	if (!v) {
		*n = 0;
		return NULL;
	}
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slots[i];
		if (!t || t->pid <= 0 || __atomic_load_n(&t->dead, __ATOMIC_SEQ_CST) || t->finished)
			continue;
		int j = 0;
		while (j < k && v[j].pid != t->pid)
			j++;
		if (j == k) {
			v[k].pid = t->pid;
			k++;
		}
		v[j].threads++;
		/* 同じプロセスのスレッドは同じ ydkproc。execve の途中などで無いものは後のスレッドで埋める */
		if (!v[j].winpid && t->proc)
			v[j].winpid = GetProcessId(t->proc);
		if (!v[j].cmd[0]) {
			/* NUL で区切った argv を空白でつなぐ */
			size_t n = t->cmdlen < sizeof v[j].cmd ? t->cmdlen : sizeof v[j].cmd - 1;
			memcpy(v[j].cmd, t->cmd, n);
			v[j].cmd[n] = 0;
			while (n > 0 && !v[j].cmd[n - 1])
				n--;
			for (size_t c = 0; c < n; c++)
				if (!v[j].cmd[c])
					v[j].cmd[c] = ' ';
		}
	}
	ReleaseSRWLockShared(&slot_lock);
	*n = k;
	return v;
}

/* execfn は execve に渡された名前 (AT_EXECFN。NULL なら exe) */
int server_put_start(struct server *s, const char *exe, const char *execfn, int argc, char *const *argv,
		     char *const *envp)
{
	struct lkp_start *st = lkp_data(s->sh);
	char *p = st->strings, *end = (char *)st + LKP_DATA_SIZE;
	int envc = 0;
	while (envp[envc])
		envc++;
	/* /proc/<pid>/cmdline と ydk --ps のコマンドライン (NUL で区切る。入らない分は切る)。argv はスロットの中を
	 * 指していることがある (execve) ので、書き込む前に作る */
	size_t cl = 0;
	for (int i = 0; i < argc && cl < sizeof s->cmd; i++) {
		size_t n = strlen(argv[i]) + 1;
		if (n > sizeof s->cmd - cl)
			n = sizeof s->cmd - cl;
		memcpy(s->cmd + cl, argv[i], n);
		cl += n;
	}
	s->cmdlen = (unsigned)cl;
	st->argc = argc;
	st->envc = envc;
	for (int i = -2; i < argc + envc; i++) {
		const char *a = i == -2 ? exe : i == -1 ? (execfn ? execfn : exe) : i < argc ? argv[i] : envp[i - argc];
		size_t n = strlen(a) + 1;
		if (p + n > end)
			return -1;
		memcpy(p, a, n);
		p += n;
	}
	s->sh->start_len = (uint32_t)(p - (char *)st);
	s->sh->exec_fd = 0;
	s->sh->interp_fd = 0;
	s->sh->sc_len = 0; /* seccomp のフィルタは execve のときだけ do_execve が後ろに置く */
	return 0;
}

/* --- ydkproc の起動 ------------------------------------------------------- */
/*
 * ydkproc.exe を止めた状態で起動する。args はコマンド行の後ろ (ydkd 自身のハンドルの値は %llx の
 * 位置に入る)、list / nh は引き継がせるハンドル (ydkd 自身と標準エラーは足す)
 */
static int spawn_ydkproc2(const char *fmt, const u64 *v, int nv, HANDLE *list, int nh, HANDLE owner, HANDLE errw,
			  PROCESS_INFORMATION *pi, int gui);

/*
 * 分けたとき (split.c) のカーネル側: broker に起動してもらう。v[] のうち list[] にあるものはハンドルで、broker が
 * 自分に複製して継がせ、値を置き換える。ydkproc が見張るのはカーネル側 (broker が複製する)
 */
static int spawn_via_broker(const char *fmt, const u64 *v, int nv, HANDLE *list, int nh, PROCESS_INFORMATION *pi)
{
	unsigned char data[256];
	size_t fl = strlen(fmt) + 1;
	if (nv > 8 || fl > 64)
		return -1;
	memcpy(data, fmt, fl);
	memcpy(data + fl, v, nv * sizeof *v);
	for (int i = 0; i < nv; i++) {
		int ish = 0;
		for (int j = 0; j < nh; j++)
			ish |= v[i] == (u64)(uintptr_t)list[j];
		data[fl + nv * sizeof *v + i] = (unsigned char)ish;
	}
	long long a[2] = {nv, (long long)(uintptr_t)log_w}, h[4] = {0};
	long long r = bk_call(BK_SPAWN, a, 2, data, (unsigned)(fl + nv * (sizeof *v + 1)), NULL, 0, NULL, h);
	if (r < 0 || !h[0] || !h[1]) {
		lkr_log("broker が ydkproc を起動できません (%lld)", r);
		return -1;
	}
	pi->hProcess = (HANDLE)(uintptr_t)h[0];
	pi->hThread = (HANDLE)(uintptr_t)h[1];
	pi->dwProcessId = (DWORD)h[2];
	pi->dwThreadId = (DWORD)h[3];
	return 0;
}

/* broker: カーネル側の頼みで ydkproc を起動する (spawn_via_broker の受け手) */
static void server_on_spawn(struct bk_slot *c)
{
	c->r = -LX_ENOMEM;
	unsigned nv = (unsigned)c->a[0];
	size_t fl = strnlen((const char *)c->data, c->len < 64 ? c->len : 64);
	if (nv > 8 || fl == 64 || fl + 1 + nv * 9 > c->len)
		return;
	char fmt[64];
	memcpy(fmt, c->data, fl + 1);
	u64 v[8];
	memcpy(v, c->data + fl + 1, nv * sizeof *v);
	const unsigned char *ish = c->data + fl + 1 + nv * sizeof *v;
	/* 起動するのは決まったもの (ydkproc と予備) だけ */
	if (strcmp(fmt, "") && strcmp(fmt, "spare"))
		return;
	HANDLE list[8], errw = NULL;
	int nh = 0, ok = 1;
	for (unsigned i = 0; i < nv && ok; i++) {
		if (!ish[i])
			continue;
		/* 継がせるのはスロットの区画とイベントだけ (カーネル側の言う値は信用しない。split.c の bk_take) */
		HANDLE b = bk_take((long long)v[i]);
		if (b && !bk_handle_type(b, L"Section") && !bk_handle_type(b, L"Event")) {
			lkr_log("broker: ydkproc に継がせるよう頼まれたハンドルがセクションでもイベントでもありません");
			CloseHandle(b);
			b = NULL;
		}
		if (!b || !SetHandleInformation(b, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
			ok = 0;
			if (b)
				CloseHandle(b);
			break;
		}
		list[nh++] = b;
		v[i] = (u64)(uintptr_t)b;
	}
	if (ok && c->a[1]) {
		/* 標準出力と標準エラーにするのは、カーネル側のログのパイプだけ */
		errw = bk_take(c->a[1]);
		if (errw && (!bk_handle_type(errw, L"File") || GetFileType(errw) != FILE_TYPE_PIPE)) {
			lkr_log("broker: ydkproc の標準エラーにするよう頼まれたハンドルがパイプではありません");
			CloseHandle(errw);
			errw = NULL;
			ok = 0;
		}
	}
	PROCESS_INFORMATION pi;
	if (ok && spawn_ydkproc2(fmt, v, (int)nv, list, nh, split_kernel_process(), errw, &pi, 0) == 0) {
		c->h[0] = bk_give(pi.hProcess, 0);
		c->h[1] = bk_give(pi.hThread, 0);
		c->h[2] = pi.dwProcessId;
		c->h[3] = pi.dwThreadId;
		c->r = c->h[0] && c->h[1] ? 0 : -LX_ENOMEM;
	}
	for (int i = 0; i < nh; i++)
		CloseHandle(list[i]);
	if (errw)
		CloseHandle(errw);
	c->len = 0;
}

/* broker: ydkproc を入れるジョブ (カーネル側には問い合わせの権限だけを渡す) */
static void server_on_job(struct bk_slot *c)
{
	HANDLE d = NULL;
	c->len = 0;
	c->r = DuplicateHandle(GetCurrentProcess(), job, split_kernel_process(), &d, JOB_OBJECT_QUERY, FALSE, 0) ? 0 : -LX_ENOMEM;
	c->h[0] = (long long)(uintptr_t)d;
}

/* broker: BK_SPAWN と BK_JOB */
void server_on_broker(struct bk_slot *c)
{
	if (c->op == BK_SPAWN)
		server_on_spawn(c);
	else if (c->op == BK_JOB)
		server_on_job(c);
	else
		c->r = -LX_EINVAL;
}

/* broker: ydkproc を入れるジョブ (broker が終わると中も終わる) と閉じ込めを用意する。作れなければ負 */
int server_broker_init(void)
{
	job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
	memset(&li, 0, sizeof li);
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li))
		return -1;
	if (sandbox_start(job) < 0) {
		lkr_log("サンドボックスを用意できません。Linux のプログラムは動かしません (サンドボックスに入れずに動かすなら ydk.conf に "
			"sandbox = false と書いてください。docs/security.md)");
		return -1;
	}
	return 0;
}

/*
 * win32-rail の Weston (と exec する前の fork の子) を入れるジョブ。ydkproc のジョブと同じく ydkd が終わると中も終わり、
 * UI の制限はクリップボードのほかは同じ (sandbox_limit_gui_job)。閉じ込めないときは ydkproc のジョブ (UI の制限が無い)
 */
static HANDLE gui_job;
static SRWLOCK gui_job_lock = SRWLOCK_INIT;

static HANDLE gui_job_get(void)
{
	if (!sandbox_caps())
		return job;
	AcquireSRWLockExclusive(&gui_job_lock);
	if (!gui_job) {
		HANDLE j = CreateJobObjectA(NULL, NULL);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
		memset(&li, 0, sizeof li);
		li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (j && SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li) &&
		    sandbox_limit_gui_job(j) == 0)
			gui_job = j;
		else if (j)
			CloseHandle(j);
	}
	HANDLE r = gui_job;
	ReleaseSRWLockExclusive(&gui_job_lock);
	return r;
}

static int spawn_ydkproc(const char *fmt, const u64 *v, int nv, HANDLE *list, int nh, PROCESS_INFORMATION *pi)
{
	if (split_is_kernel())
		return spawn_via_broker(fmt, v, nv, list, nh, pi);
	return spawn_ydkproc2(fmt, v, nv, list, nh, GetCurrentProcess(), log_w, pi, 0);
}

/* owner は ydkproc が見張る (終わったら自分も終わる) プロセス、errw は標準出力と標準エラーにするもの。gui なら
 * win32-rail の GUI の ydkproc (sandbox.c の sandbox_create_process_gui。internal/gui.md) */
static int spawn_ydkproc2(const char *fmt, const u64 *v, int nv, HANDLE *list, int nh, HANDLE owner, HANDLE errw,
			  PROCESS_INFORMATION *pi, int gui)
{
	char exe[MAX_PATH];
	DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
	char *slash = strrchr(exe, '\\');
	if (!n || !slash || (size_t)(slash + 1 - exe) + 14 > sizeof exe)
		return -1;
	/* gui が 2 なら i386 の ELF を動かす ydkproc32.exe (TEB を 4GB より下に置く。internal/ia32.md) */
	int ia32 = gui == 2;
	if (ia32)
		gui = 0;
	strcpy(slash + 1, ia32 ? "ydkproc32.exe" : "ydkproc.exe");
	/* win32-rail の Weston は別のジョブ (クリップボードの制限が無い)。ジョブの UI の制限は入れ子にすると重なるので、
	 * ydkproc のジョブには入れない */
	HANDLE pjob = job;
	if (gui && !(pjob = gui_job_get())) {
		lkr_log("win32-rail: Weston のジョブを作れません (err %lu)", GetLastError());
		return -1;
	}

	HANDLE cur = GetCurrentProcess(), self = NULL, err = NULL;
	DuplicateHandle(cur, owner, cur, &self, SYNCHRONIZE, TRUE, 0);
	/* 標準出力と標準エラーは ydkd のログのファイルではなく、ydkd が読むパイプ (log_pipe_thread) */
	if (errw)
		DuplicateHandle(cur, errw, cur, &err, 0, TRUE, DUPLICATE_SAME_ACCESS);

	list[nh++] = self;
	if (err)
		list[nh++] = err;
	/* 作ると同時にジョブに入れる (後で AssignProcessToJobObject すると、その前に ydkd が終わったとき
	 * 止まったままのプロセスが残る。予備は ydkd の終わり際に裏で作ることがある) */
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D
#endif
	/* 閉じ込めるなら、プロセスを作るときのミティゲーションも付ける (sandbox.c) */
	/* 子プロセスを作らせないポリシー (PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY) は fork の RtlCloneUserProcess も
	 * 止める (STATUS_CHILD_PROCESS_BLOCKED) ので付けない */
	DWORD64 mitig = gui ? sandbox_mitigation_gui() : sandbox_mitigation();
	/* ydkproc32: AppContainer のプロセスは exe の印に関係なく高エントロピーの ASLR になり、TEB が 4GB より上に置かれた。
	 * 外して TEB を 4GB より下に置かせる (internal/ia32.md) */
	if (ia32)
		mitig |= PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_OFF;
	/* win32-rail の Weston には kvm の能力を付けない */
	const SECURITY_CAPABILITIES *caps = gui ? sandbox_caps() : sandbox_proc_caps();
	SIZE_T asz = 0;
	BOOL ok = FALSE, inited = FALSE;
	DWORD gle = 0;
	InitializeProcThreadAttributeList(NULL, 4, 0, &asz);
	LPPROC_THREAD_ATTRIBUTE_LIST al = HeapAlloc(GetProcessHeap(), 0, asz);
	if (!al || !(inited = InitializeProcThreadAttributeList(al, 4, 0, &asz)) ||
	    (caps && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, (void *)caps,
						sizeof *caps, NULL, NULL)) ||
	    !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
				       nh * sizeof(HANDLE), NULL, NULL) ||
	    !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &pjob, sizeof pjob, NULL, NULL) ||
	    (mitig && !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitig, sizeof mitig,
						 NULL, NULL))) {
		gle = GetLastError();
		lkr_log("ydkproc を起動する属性を作れません (err %lu)", gle);
		goto out;
	}

	STARTUPINFOEXA si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdOutput = err;
	si.StartupInfo.hStdError = err;
	si.lpAttributeList = al;

	char cmd[MAX_PATH + 160];
	int len = snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, fmt);
	for (int i = 0; i < nv; i++)
		len += snprintf(cmd + len, sizeof cmd - len, " %llx", (unsigned long long)v[i]);
	snprintf(cmd + len, sizeof cmd - len, " %llx", (unsigned long long)(uintptr_t)self);
	/* ydkproc はいつもコンソールなしにする。ydkproc はコンソールを使わない (端末は LKL の pty、ログは上で渡す
	 * 標準エラー)。ydkd にコンソールが無いのに付けないと、Windows がプロセスごとに新しいコンソールのウィンドウを開く。
	 * ydkd にコンソールがあるときにつないでいると、fork の子 (RtlCloneUserProcess) はコンソールのハンドルを受け継が
	 * ないのに kernelbase がそれを覚えていて、子で新しいスレッドを作ると DLL_THREAD_ATTACH がそのハンドルに
	 * NtDeviceIoControlFile (0x500016) を出す。AppContainer の fork の子は厳しいハンドルの確かめが必ず入るので、
	 * それが例外 (0xC0000008) になって子が落ちた (2026-11-13) */
	DWORD flags = CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS;
	ok = gui ? sandbox_create_process_gui(exe, cmd, flags, &si.StartupInfo, pi)
		 : sandbox_create_process(exe, cmd, flags, &si.StartupInfo, pi);
	gle = GetLastError();
	if (!ok)
		lkr_log("%s を起動できません (err %lu)", exe, gle);
out:
	if (inited)
		DeleteProcThreadAttributeList(al);
	if (al)
		HeapFree(GetProcessHeap(), 0, al);
	/* self と err は継承できるハンドルなので、残すとほかの子に渡りうる。失敗の道でも閉じる */
	if (self)
		CloseHandle(self);
	if (err)
		CloseHandle(err);
	if (!ok)
		return -1;
	AssignProcessToJobObject(pjob, pi->hProcess);
	return 0;
}

/*
 * 予備の ydkproc (src/lkp.h の struct lkp_spare)。spare_target 個まで持ち、使ったら裏で次を作る (同時に作るのは
 * その半分まで)。1 つだけだと、続けて exec するとき (シェルのスクリプトなど) は起動の途中の予備を待っていた
 * (/bin/true の fork + exec 1 回 5.3ms のうち 1.9ms)。起動し終えたもの (ready) を先に使う。
 * ふだんは SPARE_MIN 個 (同時に 2 個)。起動し終えた予備が無いまま使われたら (続けて exec して作るのが追いつかない)
 * SPARE_BURST 個 (同時に 4 個) に増やし、SPARE_QUIET_MS の間使い切らなければ SPARE_MIN 個に戻して余りを終わらせる。
 * 3 個のままだと、dash から /bin/true を 200 回で 742〜815ms (WSL1 420〜442ms)、8 個で 519〜580ms (2026-11-21)。
 * 予備 1 個は私有のコミット約 2MB。YDK_SPARE_MIN、YDK_SPARE_MAX で変えられる (比べるため)
 */
#define SPARE_CAP 16
#define SPARE_QUIET_MS 30000
static int SPARE_MIN = 3, SPARE_BURST = 8;
static int spare_target = 3;
static ULONGLONG spare_burst_at;
static SRWLOCK spare_lock = SRWLOCK_INIT;
struct spare {
	HANDLE proc, go;
	DWORD pid;
	struct lkp_spare *ctl;
	HANDLE ctl_section;
};
static struct spare spares[SPARE_CAP]; /* 作った順 */
static int spare_n, spare_making;

/* spare_lock を持って */
static void spare_tune(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	const char *lo = getenv("YDK_SPARE_MIN"), *hi = getenv("YDK_SPARE_MAX");
	if (lo && atoi(lo) >= 1 && atoi(lo) <= SPARE_CAP)
		SPARE_MIN = atoi(lo);
	if (hi && atoi(hi) >= 1 && atoi(hi) <= SPARE_CAP)
		SPARE_BURST = atoi(hi);
	if (SPARE_BURST < SPARE_MIN)
		SPARE_BURST = SPARE_MIN;
	spare_target = SPARE_MIN;
}

static void spare_close(struct spare *sp)
{
	TerminateProcess(sp->proc, 1);
	CloseHandle(sp->proc);
	CloseHandle(sp->go);
	UnmapViewOfFile(sp->ctl);
	CloseHandle(sp->ctl_section);
}

/* しばらく使い切っていなければ、ふだんの数に戻す (余りは新しいものから終わらせる)。spare_lock を持って呼び、終わらせる
 * ものを extra に入れて数を返す (ロックを外してから spare_close する) */
static int spare_shrink(struct spare *extra)
{
	int n = 0;
	if (spare_target > SPARE_MIN && GetTickCount64() - spare_burst_at > SPARE_QUIET_MS) {
		spare_target = SPARE_MIN;
		while (spare_n > spare_target)
			extra[n++] = spares[--spare_n];
	}
	return n;
}

/* 増やした後、exec が来なくても戻すためのタイマー */
static HANDLE spare_timer;

static void CALLBACK spare_quiet(void *arg, BOOLEAN fired)
{
	(void)arg;
	(void)fired;
	struct spare extra[SPARE_CAP];
	AcquireSRWLockExclusive(&spare_lock);
	int n = spare_shrink(extra);
	HANDLE t = spare_timer;
	spare_timer = NULL;
	ULONGLONG left = spare_target > SPARE_MIN ? spare_burst_at + SPARE_QUIET_MS + 1000 - GetTickCount64() : 0;
	if (left && left < SPARE_QUIET_MS + 1000 &&
	    !CreateTimerQueueTimer(&spare_timer, NULL, spare_quiet, NULL, (DWORD)left, 0, WT_EXECUTEONLYONCE))
		spare_timer = NULL;
	ReleaseSRWLockExclusive(&spare_lock);
	if (t)
		DeleteTimerQueueTimer(NULL, t, NULL); /* 自分のコールバックの中なので待たない */
	for (int i = 0; i < n; i++)
		spare_close(&extra[i]);
}

/*
 * 予備のひな形 (src/lkp.h の struct lkp_tmpl)。GPU を使う閉じ込め (YDK_SANDBOX_GPU=1) では、予備を CreateProcess で
 * 作ると user32 の初期化がセッション全体で順番待ちになり、並列の exec が伸びなかった (/bin/true を 8 本で 800 回が
 * 2.5〜2.75 秒、gdi32 を読まなければ 1.64〜1.68 秒)。そこで予備はひな形の複製で作る。複製は 1 回 4〜5ms かかるが、
 * CPU を使うのは約 1ms で、ひな形を分ければ並列に伸びる (8 個で 0.8ms/回)。そこで、ひな形は同時に予備を作る数 (ふだん
 * 2、バーストで 4。YDK_SPARE_MAX を 16 にすると 8) まで、要るときに起動し、ydkd が終わるまで残す。ひな形が起動できない、
 * 複製に失敗するなどのときは CreateProcess の予備に戻る。複製した子は番地の決まり方もひな形と同じなので、Linux から
 * 見える確保の番地は子でランダムに決め直す (src/runtime/ph.c の ASLR)。
 * 複製で作るのは、CreateProcess の予備が追いつかない間だけ (起動し終えた予備が無いまま exec された。起動直後を除く。
 * 最後にそうなってから TMPL_HOLD_MS)。2026-12-14 には 1 本ずつの fork + exec が複製で遅くなったのでこの形にしたが、12-17 に
 * 測り直すと複製は遅くならず、いつも複製 (2) がどの形でもいちばん速いか同じだった (internal/history/perf-log.md)。
 * native_gpu と kvm は fork の子で Windows の DLL を読む用意が要る (src/runtime/dxg.c) ので、ひな形を使わない。
 * 複製した ydkproc で /dev/dxg を使えるようにするのは src/runtime/dxg.c の dxg_clone_child。
 * YDK_SPARE_CLONE=0 で使わない、2 でいつも使う (比べるため)
 */
#define TMPL_MAX ((SPARE_CAP + 1) / 2)
struct tmpl {
	HANDLE proc, req, done, sec;
	struct lkp_tmpl *ctl;
	int busy;
};
static struct tmpl tmpls[TMPL_MAX]; /* busy と proc は spare_lock で守る */
/* 複製で作るのはこの時刻 (GetTickCount64) まで。use_spare が、起動し終えた予備が無いとき (起動直後を除く) に
 * TMPL_HOLD_MS 先まで延ばす。並列の exec の間は、複製で作っていても 10 回に 1 回ほど足りなくなるので続く */
#define TMPL_HOLD_MS 1000
static ULONGLONG tmpl_until;
static int spare_warm; /* 予備が 1 度でもそろった (起動直後の、まだ作っている途中の不足は数えない) */
static int tmpl_fails;              /* 失敗が続いたら使わない */

static int is_forked_child(HANDLE h, HANDLE parent);

static int tmpl_always; /* YDK_SPARE_CLONE=2: 追いつかないときに限らず、いつも複製で作る (試すため) */

static int tmpl_wanted(void)
{
	static int on = -1;
	if (on < 0) {
		char g[4] = "", n[4] = "", k[4] = "", c[4] = "", d[8];
		int cl = GetEnvironmentVariableA("YDK_SPARE_CLONE", c, sizeof c) == 1 ? c[0] : 0;
		on = !split_is_kernel() && GetEnvironmentVariableA("YDK_SANDBOX_GPU", g, sizeof g) == 1 && g[0] == '1' &&
		     !(GetEnvironmentVariableA("YDK_NATIVE_GPU", n, sizeof n) == 1 && n[0] == '1') &&
		     !(GetEnvironmentVariableA("YDK_KVM", k, sizeof k) == 1 && k[0] == '1') &&
		     !GetEnvironmentVariableA("YDK_DBG", d, sizeof d) && cl != '0';
		tmpl_always = on && cl == '2';
	}
	return on;
}

static void tmpl_close(struct tmpl *t)
{
	if (t->proc) {
		TerminateProcess(t->proc, 1);
		CloseHandle(t->proc);
	}
	if (t->ctl)
		UnmapViewOfFile(t->ctl);
	if (t->sec)
		CloseHandle(t->sec);
	if (t->req)
		CloseHandle(t->req);
	if (t->done)
		CloseHandle(t->done);
	t->proc = t->req = t->done = t->sec = NULL;
	t->ctl = NULL;
}

/* ひな形を起動する (t は使用中にしてある)。できなければ負 */
static int tmpl_start(struct tmpl *t)
{
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	t->sec = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, 4096, NULL);
	t->req = CreateEventA(&sa, FALSE, FALSE, NULL);
	t->done = CreateEventA(&sa, FALSE, FALSE, NULL);
	t->ctl = t->sec ? MapViewOfFile(t->sec, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
	PROCESS_INFORMATION pi;
	HANDLE list[5] = {t->sec, t->req, t->done};
	u64 v[3] = {(u64)(uintptr_t)t->sec, (u64)(uintptr_t)t->req, (u64)(uintptr_t)t->done};
	int ok = t->ctl && t->req && t->done && spawn_ydkproc("template", v, 3, list, 3, &pi) == 0;
	/* ydkd の手元の分は、ほかの子に渡らないように継承しないものに戻す */
	for (int i = 0; i < 3; i++)
		if (list[i])
			SetHandleInformation(list[i], HANDLE_FLAG_INHERIT, 0);
	if (!ok) {
		tmpl_close(t);
		return -1;
	}
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	t->proc = pi.hProcess;
	return 0;
}

/* 予備 (制御の区画 sec と go) をひな形の複製で作り、pi に入れる。できなければ負 (CreateProcess で作る) */
static int tmpl_clone(HANDLE sec, HANDLE go, PROCESS_INFORMATION *pi)
{
	struct tmpl *t = NULL;
	AcquireSRWLockExclusive(&spare_lock);
	for (int i = 0; i < TMPL_MAX && !t; i++)
		if (!tmpls[i].busy && (tmpls[i].proc || i == 0 || tmpls[i - 1].proc))
			t = &tmpls[i]; /* 起動してあるものか、次に起動するもの */
	if (t)
		t->busy = 1;
	ReleaseSRWLockExclusive(&spare_lock);
	if (!t)
		return -1;
	int ok = t->proc || tmpl_start(t) == 0;
	HANDLE cur = GetCurrentProcess(), dsec = NULL, dgo = NULL, child = NULL;
	if (ok && (!DuplicateHandle(cur, sec, t->proc, &dsec, 0, TRUE, DUPLICATE_SAME_ACCESS) ||
		   !DuplicateHandle(cur, go, t->proc, &dgo, 0, TRUE, DUPLICATE_SAME_ACCESS)))
		ok = 0;
	if (ok) {
		t->ctl->ctl = (u64)(uintptr_t)dsec;
		t->ctl->go = (u64)(uintptr_t)dgo;
		t->ctl->proc = 0;
		SetEvent(t->req);
		/* 起動したばかりのひな形は、DLL を読み込み終えてから受ける */
		HANDLE hs[2] = {t->done, t->proc};
		ok = WaitForMultipleObjects(2, hs, FALSE, 10000) == WAIT_OBJECT_0 && t->ctl->proc &&
		     DuplicateHandle(t->proc, (HANDLE)(uintptr_t)t->ctl->proc, cur, &child, 0, FALSE,
				     DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
		if (ok && !is_forked_child(child, t->proc)) {
			lkr_log("予備のひな形が知らせたプロセスは、ひな形の複製ではありません");
			TerminateProcess(child, 1);
			CloseHandle(child);
			ok = 0;
		}
	}
	if (!ok)
		tmpl_close(t); /* 複製のハンドルがひな形に残っているかもしれないので、ひな形ごと終わらせる */
	AcquireSRWLockExclusive(&spare_lock);
	t->busy = 0;
	int off = 0;
	if (!ok && ++tmpl_fails == 4)
		off = 1;
	else if (ok)
		tmpl_fails = 0;
	ReleaseSRWLockExclusive(&spare_lock);
	if (off)
		lkr_log("予備のひな形を作れないか複製できないことが続いたので、予備は CreateProcess で作ります");
	if (!ok)
		return -1;
	pi->hProcess = child;
	pi->hThread = NULL;
	pi->dwProcessId = GetProcessId(child);
	pi->dwThreadId = 0;
	return 0;
}

static void refill_spare(void);

static DWORD WINAPI make_spare(void *arg)
{
	(void)arg;
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, 4096, NULL);
	HANDLE go = CreateEventA(&sa, FALSE, FALSE, NULL);
	struct lkp_spare *ctl = sec ? MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
	PROCESS_INFORMATION pi;
	HANDLE list[4] = {sec, go};
	u64 v[2] = {(u64)(uintptr_t)sec, (u64)(uintptr_t)go};
	int cloned = ctl && go && tmpl_wanted() && tmpl_fails < 4 && (tmpl_always || GetTickCount64() < tmpl_until) &&
		     tmpl_clone(sec, go, &pi) == 0;
	if (!cloned && (!ctl || !go || spawn_ydkproc("spare", v, 2, list, 2, &pi) < 0)) {
		if (ctl)
			UnmapViewOfFile(ctl);
		if (sec)
			CloseHandle(sec);
		if (go)
			CloseHandle(go);
		AcquireSRWLockExclusive(&spare_lock);
		spare_making--;
		ReleaseSRWLockExclusive(&spare_lock);
		return 1; /* 作り直しは次に使ったとき */
	}
	/* 予備は動き出して (DLL を読み込み)、ready を立てて go を待つ。ひな形の複製はもう動いている */
	if (!cloned) {
		ResumeThread(pi.hThread);
		CloseHandle(pi.hThread);
	}
	AcquireSRWLockExclusive(&spare_lock);
	int put = spare_n < spare_target;
	if (put)
		spares[spare_n++] = (struct spare){pi.hProcess, go, pi.dwProcessId, ctl, sec};
	if (spare_n >= SPARE_MIN)
		spare_warm = 1;
	spare_making--;
	ReleaseSRWLockExclusive(&spare_lock);
	if (!put) {
		TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hProcess);
		CloseHandle(go);
		UnmapViewOfFile(ctl);
		CloseHandle(sec);
		return 0;
	}
	refill_spare(); /* 足りなければ続けて作る */
	return 0;
}

static void refill_spare(void)
{
	struct spare extra[SPARE_CAP];
	int nextra = 0;
	AcquireSRWLockExclusive(&spare_lock);
	spare_tune();
	nextra = spare_shrink(extra);
	int makers = spare_target > SPARE_MIN ? (spare_target + 1) / 2 : 2;
	int start = spare_target - spare_n - spare_making;
	if (start > makers - spare_making)
		start = makers - spare_making;
	if (start < 0)
		start = 0;
	spare_making += start;
	ReleaseSRWLockExclusive(&spare_lock);
	for (int i = 0; i < nextra; i++)
		spare_close(&extra[i]);
	for (int i = 0; i < start; i++) {
		HANDLE t = CreateThread(NULL, 0, make_spare, NULL, 0, NULL);
		if (t) {
			CloseHandle(t);
		} else {
			AcquireSRWLockExclusive(&spare_lock);
			spare_making--;
			ReleaseSRWLockExclusive(&spare_lock);
		}
	}
}

/* 予備を s につないで pi に入れる。予備が無ければ 0 */
static int use_spare(struct server *s, PROCESS_INFORMATION *pi)
{
	AcquireSRWLockExclusive(&spare_lock);
	spare_tune();
	int ok = spare_n > 0, k = 0, ready = 0;
	for (int i = 0; i < spare_n; i++)
		if (spares[i].ctl->ready) {
			k = i;
			ready = 1;
			break;
		}
	if (!ready && spare_warm)
		tmpl_until = GetTickCount64() + TMPL_HOLD_MS; /* CreateProcess で作るのが追いつかない間は複製で作る */
	if (!ready && SPARE_BURST > SPARE_MIN) {
		/* 起動し終えた予備が無い: 作るのが追いついていないので、しばらく数を増やす */
		spare_target = SPARE_BURST;
		spare_burst_at = GetTickCount64();
		if (!spare_timer &&
		    !CreateTimerQueueTimer(&spare_timer, NULL, spare_quiet, NULL, SPARE_QUIET_MS + 1000, 0, WT_EXECUTEONLYONCE))
			spare_timer = NULL;
	}
	struct spare spare = ok ? spares[k] : (struct spare){0};
	if (ok) {
		memmove(&spares[k], &spares[k + 1], (spare_n - k - 1) * sizeof spares[0]);
		spare_n--;
	}
	ReleaseSRWLockExclusive(&spare_lock);
	if (!ok)
		return 0;
	int alive = WaitForSingleObject(spare.proc, 0) == WAIT_TIMEOUT;
	if (alive && ready)
		win_task_mem_base(spare.proc); /* 起動し終えて go を待つ予備: VmSize から引く Windows の分 (util.c) */
	HANDLE cur = GetCurrentProcess(), h[4] = {s->section, s->req, s->resp, s->sig}, d[4] = {0};
	for (int i = 0; alive && i < 4; i++)
		alive = DuplicateHandle(cur, h[i], spare.proc, &d[i], 0, TRUE, DUPLICATE_SAME_ACCESS);
	if (alive) {
		spare.ctl->slot = (u64)s->sh;
		spare.ctl->section = (u64)(uintptr_t)d[0];
		spare.ctl->req = (u64)(uintptr_t)d[1];
		spare.ctl->resp = (u64)(uintptr_t)d[2];
		spare.ctl->sig = (u64)(uintptr_t)d[3];
		pi->hProcess = spare.proc;
		pi->hThread = spare.go; /* server_resume で鳴らす */
		pi->dwProcessId = spare.pid;
		pi->dwThreadId = 0;     /* 予備の印 */
	} else {
		TerminateProcess(spare.proc, 1);
		CloseHandle(spare.proc);
		CloseHandle(spare.go);
	}
	UnmapViewOfFile(spare.ctl);
	CloseHandle(spare.ctl_section);
	return alive;
}

/* VmSize から引く Windows の分をまだ測っていなければ、起動し終えて go を待つ予備で測る (最初のプロセスは
 * 予備を使わずに作るので、use_spare で測るまで引けない)。待っている予備が無ければ次に読まれたとき */
static void spare_probe_base(void)
{
	if (win_task_mem_has_base())
		return;
	AcquireSRWLockShared(&spare_lock);
	for (int i = 0; i < spare_n; i++)
		if (spares[i].ctl->ready) {
			win_task_mem_base(spares[i].proc);
			break;
		}
	ReleaseSRWLockShared(&spare_lock);
}

int server_spawn(struct server *s, PROCESS_INFORMATION *pi)
{
	int r = 0;
	/* win32-rail の Weston (session.c): 予備は使わず、GUI の ydkproc を作る。印は 1 回だけ。s->gui は作れたときだけ
	 * 変える (execve は server_spawn に失敗すると古い ydkproc のまま続くので、そのときは守りを外さない。作れた後は
	 * 戻れない) */
	int gui = s->gui_spawn;
	s->gui_spawn = 0;
	if (gui) {
		if (split_is_kernel()) {
			lkr_log("win32-rail: 分けたカーネル側からは GUI の ydkproc を作りません");
			return -1;
		}
		HANDLE list[6] = {s->section, s->req, s->resp, s->sig};
		u64 v[5] = {(u64)s->sh, (u64)(uintptr_t)s->section, (u64)(uintptr_t)s->req, (u64)(uintptr_t)s->resp,
			    (u64)(uintptr_t)s->sig};
		r = spawn_ydkproc2("gui", v, 5, list, 4, GetCurrentProcess(), log_w, pi, 1);
		if (r == 0)
			s->gui = 1;
		return r;
	}
	int ia32 = s->ia32_spawn;
	s->ia32_spawn = 0;
	if (ia32) {
		/* i386 の ELF: 予備 (ydkproc.exe) は使わず ydkproc32.exe を作る */
		if (split_is_kernel()) {
			lkr_log("i386: 分けたカーネル側からは ydkproc32 を作りません");
			return -1;
		}
		HANDLE list[6] = {s->section, s->req, s->resp, s->sig};
		u64 v[5] = {(u64)s->sh, (u64)(uintptr_t)s->section, (u64)(uintptr_t)s->req, (u64)(uintptr_t)s->resp,
			    (u64)(uintptr_t)s->sig};
		r = spawn_ydkproc2("", v, 5, list, 4, GetCurrentProcess(), log_w, pi, 2);
		if (r == 0)
			s->gui = 0;
		return r;
	}
	if (!use_spare(s, pi)) {
		/* 引き継ぐのはこのスロットのハンドルと ydkd 自身、標準エラーだけ */
		HANDLE list[6] = {s->section, s->req, s->resp, s->sig};
		u64 v[5] = {(u64)s->sh, (u64)(uintptr_t)s->section, (u64)(uintptr_t)s->req, (u64)(uintptr_t)s->resp,
			    (u64)(uintptr_t)s->sig};
		r = spawn_ydkproc("", v, 5, list, 4, pi);
	}
	refill_spare();
	if (r == 0)
		s->gui = 0; /* execve の後は新しいふつうの ydkproc */
	return r;
}

void server_resume(PROCESS_INFORMATION *pi)
{
	if (pi->dwThreadId)
		ResumeThread(pi->hThread);
	else
		SetEvent(pi->hThread);
	CloseHandle(pi->hThread);
}

/*
 * ydkproc が syscall の途中で終わったとき (強制終了、多スレッドのプロセスの exit_group など)、止まっている
 * syscall を SIGKILL で中断させる。サーバースレッドは中断された syscall から戻ると ydkproc が居ないことに
 * 気づき、タスクを終える。
 *
 * 見張りのコールバックは Windows のスレッドプールのスレッドで走る。そこで LKL を呼ぶとそのスレッドに
 * ホストタスクができ、スレッドプールがスレッドを終えるときに LKL の del_host_task (CPU を持ったまま止まる
 * ことがある。boot_thread_done の説明) を通るので、LKL を呼ぶのはずっと終わらない専用のスレッドに任せる
 */
/* 待ち行列は要るだけ伸ばす。要求はスレッドごとに積まれ、前は 256 個であふれた分を黙って捨てていた。SIGKILL はスレッド
 * グループ全体を止めるので、1 つのプロセスの要求が 1 つでも届けば足りるが、多くのプロセスが一度に落ちて、あるプロセスの
 * 要求が全部捨てられると、そのサーバースレッドは止まった syscall から戻らない */
struct kill_req {
	struct kill_req *next;
	long pid, tid;
};
static SRWLOCK kill_lock = SRWLOCK_INIT;
static struct kill_req *kill_q;

static DWORD WINAPI kill_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(kill_evt, INFINITE);
		for (;;) {
			AcquireSRWLockExclusive(&kill_lock);
			struct kill_req *k = kill_q;
			if (k)
				kill_q = k->next;
			ReleaseSRWLockExclusive(&kill_lock);
			if (!k)
				break;
			S(__lkl__NR_tgkill, k->pid, k->tid, 9, 0);
			free(k);
		}
	}
	return 0;
}

static void CALLBACK on_proc_exit(void *arg, BOOLEAN timeout)
{
	struct server *s = arg;
	(void)timeout;
	if (__atomic_load_n(&s->dead, __ATOMIC_SEQ_CST))
		return;
	struct kill_req *k = malloc(sizeof *k);
	if (!k) {
		lkr_log("tid %ld: 止める要求を積めません (メモリがありません)", s->tid);
		return;
	}
	k->pid = s->pid;
	k->tid = s->tid;
	AcquireSRWLockExclusive(&kill_lock);
	k->next = kill_q;
	kill_q = k;
	ReleaseSRWLockExclusive(&kill_lock);
	SetEvent(kill_evt);
}

/*
 * 片付け役のスレッド: 終わったサーバーの解放 (server_free) と作り置きの補充 (prefab_fill)。前はサーバースレッドが終わった後に
 * 自分でしていて (スロットの写像を外してハンドルを 11 個閉じ、次のスロットを作ってイベントを 8 個作るので 20〜30µs)、
 * その間はプールに戻れず、次のスレッドの作成は眠っているプールのスレッドを起こすことになっていた (pthread の create + join の
 * 遅い回で、プールのスレッドが動き出すまで 10µs 以上)。どちらも LKL は呼ばない。解放を待つ間のサーバーは finished が立って
 * いて、slots を走査するところは今まで通り見ないか、終わったものとして扱う
 */
static SRWLOCK jan_lock = SRWLOCK_INIT;
static struct server *jan_q;
static HANDLE jan_evt;
static volatile LONG jan_sleeping, jan_started;

static DWORD WINAPI jan_thread(void *arg)
{
	(void)arg;
	for (;;) {
		AcquireSRWLockExclusive(&jan_lock);
		struct server *q = jan_q;
		jan_q = NULL;
		ReleaseSRWLockExclusive(&jan_lock);
		while (q) {
			struct server *n = q->jan_next;
			server_free(q);
			q = n;
		}
		prefab_fill();
		if (__atomic_load_n(&nkept, __ATOMIC_RELAXED))
			kept_purge();
		/* jan_kick は列に積んでから sleeping を見る (lkp_post と同じ形)。使い回しに取っておいたスロットがあれば、その ydkproc が
		 * 終わったかを 2 秒ごとに見る (スレッドが終わるたびにも見る) */
		__atomic_store_n(&jan_sleeping, 1, __ATOMIC_SEQ_CST);
		if (!__atomic_load_n(&jan_q, __ATOMIC_SEQ_CST))
			WaitForSingleObject(jan_evt, __atomic_load_n(&nkept, __ATOMIC_RELAXED) ? 2000 : INFINITE);
		__atomic_store_n(&jan_sleeping, 0, __ATOMIC_SEQ_CST);
	}
	return 0;
}

/* 片付け役を起こす (始めていなければ始める)。始められなければ 0 (呼んだ側が自分で片付ける) */
static int jan_kick(void)
{
	if (!__atomic_load_n(&jan_started, __ATOMIC_ACQUIRE)) {
		static SRWLOCK once = SRWLOCK_INIT;
		AcquireSRWLockExclusive(&once);
		if (!jan_started) {
			jan_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
			HANDLE t = jan_evt ? CreateThread(NULL, 0, jan_thread, NULL, 0, NULL) : NULL;
			if (t) {
				CloseHandle(t);
				__atomic_store_n(&jan_started, 1, __ATOMIC_RELEASE);
			} else {
				__atomic_store_n(&jan_started, -1, __ATOMIC_RELEASE);
			}
		}
		ReleaseSRWLockExclusive(&once);
	}
	if (__atomic_load_n(&jan_started, __ATOMIC_ACQUIRE) < 0)
		return 0;
	if (__atomic_load_n(&jan_sleeping, __ATOMIC_SEQ_CST))
		SetEvent(jan_evt);
	return 1;
}

static void jan_free(struct server *s)
{
	AcquireSRWLockExclusive(&jan_lock);
	s->jan_next = jan_q;
	jan_q = s;
	ReleaseSRWLockExclusive(&jan_lock);
	if (!jan_kick()) {
		/* 片付け役がいない: 自分で全部解放する */
		AcquireSRWLockExclusive(&jan_lock);
		struct server *q = jan_q;
		jan_q = NULL;
		ReleaseSRWLockExclusive(&jan_lock);
		while (q) {
			struct server *n = q->jan_next;
			server_free(q);
			q = n;
		}
	}
}

/* サーバースレッドの終わり。execve で die にされたものは、した側が待って解放する。ほかは片付け役が解放する (jan_free) */
static void server_release(struct server *s)
{
	AcquireSRWLockExclusive(&slot_lock);
	s->finished = 1;
	int claimed = s->die;
	ReleaseSRWLockExclusive(&slot_lock);
	if (!claimed)
		jan_free(s);
	else
		SetEvent(s->done); /* した側が待って解放する (このスレッドはもう s を触らない) */
}

/*
 * proc の終わりの知らせは、待ちのスレッドの中で走らせる (WT_EXECUTEINWAITTHREAD。on_proc_exit はキューに入れて起こす
 * だけ)。前は共有のスレッドプールのワーカーで走らせていて、ワーカーが塞がる (hostsock の ICMP の送信が大量に溜まる) と
 * 知らせが走らず、server_free の UnregisterWaitEx (知らせが終わるのを待つ) で 4665 本のサーバースレッドが止まって、
 * スロット (1 つ 2MB の区画) が溜まり Windows のコミットを使い切った (stress-ng の ping-sock の後)
 */
static void attach(struct server *s, HANDLE proc)
{
	s->proc = proc;
	if (proc)
		RegisterWaitForSingleObject(&s->wait, proc, on_proc_exit, s, INFINITE,
					    WT_EXECUTEONLYONCE | WT_EXECUTEINWAITTHREAD);
}

/*
 * サーバースレッドを動かす。proc の終わりの見張り (attach) は、起きたサーバースレッドが要求を受け始める前に自分で登録する
 * (server_thread)。前はここで登録していて、スレッドの作成の応答を返すまでの間 (pthread の create + join の 1 周の中) に
 * 1.5µs ほどかかっていた。go はサーバースレッドが眠っているときだけ鳴らす (回っていれば go_set を見る。lkp_post と同じ形)
 */
void server_go(struct server *s, HANDLE proc)
{
	s->proc = proc;
	__atomic_store_n(&s->go_set, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&s->go_sleeping, __ATOMIC_SEQ_CST))
		SetEvent(s->go);
}

/* --- execve 相当の処理 (LKL のタスクの中で) ---------------------------------- */
/* CLOEXEC の fd を閉じる (ydkd の中継用の fd もこれで子に残らない)。fd の表をほかのプロセスと共有している
 * (CLONE_FILES の子) なら、Linux の exec と同じく先に自分の表に分ける (共有したまま閉じると相手の fd も消える) */
static void close_cloexec(void)
{
	S(__lkl__NR_unshare, LKL_CLONE_FILES, 0, 0, 0);
	struct dirent64 {
		unsigned long long d_ino;
		long long d_off;
		unsigned short d_reclen;
		unsigned char d_type;
		char d_name[];
	};
	long long dfd = S(__lkl__NR_openat, LKL_AT_FDCWD, (long long)"/proc/self/fd",
			  LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
	if (dfd < 0) {
		/* /proc の無い chroot の中 (dockerd は層の展開で自分を chroot して再実行する): 先頭の 4096 個を
		 * 1つずつ調べる (それより大きい番号の fd は閉じられない) */
		for (int fd = 0; fd < 4096; fd++) {
			long long fl = S(__lkl__NR_fcntl, fd, LKL_F_GETFD, 0, 0);
			if (fl >= 0 && (fl & LKL_FD_CLOEXEC))
				S(__lkl__NR_close, fd, 0, 0, 0);
		}
		return;
	}
	int fds[1024], n = 0;
	char buf[4096];
	long long r;
	while ((r = S(__lkl__NR_getdents64, dfd, (long long)buf, sizeof buf, 0)) > 0) {
		for (long long off = 0; off < r;) {
			struct dirent64 *d = (struct dirent64 *)(buf + off);
			off += d->d_reclen;
			if (d->d_name[0] < '0' || d->d_name[0] > '9' || n == 1024)
				continue;
			int fd = 0;
			for (const char *p = d->d_name; *p; p++)
				fd = fd * 10 + (*p - '0');
			if (fd != dfd)
				fds[n++] = fd;
		}
	}
	S(__lkl__NR_close, dfd, 0, 0, 0);
	for (int i = 0; i < n; i++)
		if (S(__lkl__NR_fcntl, fds[i], LKL_F_GETFD, 0, 0) & LKL_FD_CLOEXEC)
			S(__lkl__NR_close, fds[i], 0, 0, 0);
}

/* path の最後の部分を comm の形 (15 文字まで) で name に入れる */
void comm_of(char name[16], const char *path)
{
	const char *b = strrchr(path, '/');
	snprintf(name, 16, "%.15s", b ? b + 1 : path);
}

/* タスクの名前 (ps や /proc/self/comm に出る) を s->comm にする (空なら実行中のファイルの名前) */
static void set_comm(struct server *s)
{
	if (!s->comm[0])
		comm_of(s->comm, s->exe);
	S(__lkl__NR_prctl, 15 /* PR_SET_NAME */, (long long)s->comm, 0, 0);
}

/*
 * 終わらせたが Windows がまだ後始末を終えていない ydkproc (execve の前のプログラム)。ydkproc が持つ区画のハンドルは
 * プロセスが終わりきるまで閉じられず、ydkd はその間ファイルを LKL に開いたまま持つ (shm.c)。Linux では execve から
 * 戻る前に前のプログラムの写像は無くなり、そのファイルシステムを umount できる。server_wait_exited で待つ
 */
static SRWLOCK dying_lock = SRWLOCK_INIT;
static HANDLE *dying;
static int dying_n, dying_cap;

/* 終わりきったものを外す。dying_lock (排他) の下で */
static void dying_prune(void)
{
	int k = 0;
	for (int i = 0; i < dying_n; i++) {
		if (WaitForSingleObject(dying[i], 0) == WAIT_OBJECT_0)
			CloseHandle(dying[i]);
		else
			dying[k++] = dying[i];
	}
	dying_n = k;
}

/* 終わらせた (TerminateProcess) プロセスのハンドルを預かる (閉じるのは dying_prune) */
static void dying_add(HANDLE proc)
{
	AcquireSRWLockExclusive(&dying_lock);
	dying_prune();
	if (dying_n == dying_cap) {
		int cap = dying_cap ? dying_cap * 2 : 16;
		HANDLE *n = realloc(dying, cap * sizeof *n);
		if (n) {
			dying = n;
			dying_cap = cap;
		}
	}
	if (dying_n < dying_cap)
		dying[dying_n++] = proc;
	else
		CloseHandle(proc); /* 預かれない: 待たない */
	ReleaseSRWLockExclusive(&dying_lock);
}

/*
 * LKL のタスクは終わったが、Windows のプロセス (ydkproc) がまだ終わりきっていないものを、ms まで待つ。親の wait は
 * LKL のタスクが終わった時点で返り、ydkproc の写した区画のハンドルはプロセスが終わりきったときに閉じられるので、
 * 子を待った直後の umount (写していたファイルの参照を ydkd が持ったまま) が EBUSY になっていた。待つのは、終わった
 * タスクのプロセス (exit_group、シグナルでの終了。スロットは ydkproc が終わるまで残る) と、execve の前のプログラム
 * だけで、動いているプロセスは待たない (写したままなら Linux と同じくすぐ EBUSY)
 */
/* h の複製を hs (n 個、cap 個分) に足す。足せなければ 0 */
static int handles_push(HANDLE **hs, int *n, int *cap, HANDLE h)
{
	if (*n == *cap) {
		int c = *cap ? *cap * 2 : 16;
		HANDLE *g = realloc(*hs, c * sizeof *g);
		if (!g)
			return 0;
		*hs = g;
		*cap = c;
	}
	if (DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &(*hs)[*n], SYNCHRONIZE, FALSE, 0))
		(*n)++;
	return 1;
}

void server_wait_exited(DWORD ms)
{
	HANDLE *hs = NULL;
	int n = 0, cap = 0;
	AcquireSRWLockShared(&slot_lock);
	for (unsigned i = 0; i < slot_lim; i++) {
		struct server *t = slots[i];
		if (t && __atomic_load_n(&t->dead, __ATOMIC_SEQ_CST) && !t->thread_exit && !t->vshared && t->proc &&
		    !handles_push(&hs, &n, &cap, t->proc))
			break;
	}
	ReleaseSRWLockShared(&slot_lock);
	AcquireSRWLockExclusive(&dying_lock);
	dying_prune();
	for (int i = 0; i < dying_n && handles_push(&hs, &n, &cap, dying[i]); i++)
		;
	ReleaseSRWLockExclusive(&dying_lock);
	ULONGLONG until = GetTickCount64() + ms;
	for (int i = 0; i < n; i += MAXIMUM_WAIT_OBJECTS) {
		int k = n - i < MAXIMUM_WAIT_OBJECTS ? n - i : MAXIMUM_WAIT_OBJECTS;
		ULONGLONG now = GetTickCount64();
		if (now >= until || WaitForMultipleObjects(k, hs + i, TRUE, (DWORD)(until - now)) == WAIT_TIMEOUT) {
			lkr_log("終わった ydkproc が %lu ms 待っても終わりきりません", (unsigned long)ms);
			break;
		}
	}
	for (int i = 0; i < n; i++)
		CloseHandle(hs[i]);
	free(hs);
}

/*
 * execve の実行ファイルを LKL に開かせて持たせる (patches/lkl/0026)。終わったばかりのプロセスが写像に書いていた
 * ファイル (リンカーの出力など) は、ydkd がその区画の書き込める参照を、ydkproc が終わりきって区画を片付けるまで持つ
 * ので、ETXTBSY になる (patches/lkl/0025)。Linux では写像はプロセスと一緒に無くなっているので、そういうプロセスを
 * 待って区画を片付けてから開き直す
 */
static long long exec_open(int dirfd, const char *path, int at_flags)
{
	long long r = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_OPEN, dirfd, (long long)path, at_flags);
	if (r == -LX_ETXTBSY) {
		server_wait_exited(5000);
		shm_file_settle();
		r = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_OPEN, dirfd, (long long)path, at_flags);
	}
	return r;
}

/*
 * Windows のアプリ実行エイリアス (%LOCALAPPDATA%\Microsoft\WindowsApps の winget.exe、wt.exe など。再解析ポイントの
 * IO_REPARSE_TAG_APPEXECLINK) らしいか。hostfs からは 0 バイトの、開くと EACCES になるファイルに見える (中身が無く、
 * 再解析ポイントをたどれない)。interop を入れていれば、MZ と同じく中継に渡す (中継の CreateProcessW はエイリアスを
 * 起動できる)。hostfs の上の、名前が .exe の、0 バイトのふつうのファイルで、このタスクが実行してよいものだけ
 */
static int app_alias(int dirfd, const char *path)
{
	size_t n = strlen(path);
	if (!interop_enabled() || (dirfd != LKL_AT_FDCWD && path[0] != '/') || n < 4 || _stricmp(path + n - 4, ".exe"))
		return 0;
	struct lkl_stat st;
	struct lkl_statfs sf;
	return S(__lkl__NR_newfstatat, dirfd, (long long)path, (long long)&st, 0) == 0 && (st.st_mode & 0170000) == 0100000 &&
	       st.st_size == 0 && S(__lkl__NR_statfs, (long long)path, (long long)&sf, 0, 0) == 0 &&
	       sf.f_type == 0x00c0ffee /* hostfs */ && S(__lkl__NR_faccessat, dirfd, (long long)path, 1 /* X_OK */, 0) == 0;
}

/*
 * execve の実行ファイル (host_task_exec_file で開いて LKL が持つもの。patches/lkl/0026) の off から n バイト読む。
 * 読めたバイト数か負のエラー。実行だけ許されたファイルも読める。fd を介さないので、同じプロセスのほかのスレッドに
 * 読まれない
 */
static long long exec_read(void *buf, size_t n, u64 off)
{
	long long got = 0;
	while ((size_t)got < n) {
		long long k = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_READ, (long long)((char *)buf + got),
				(long long)(n - got), (long long)(off + got));
		if (k < 0 && !got)
			return k;
		if (k <= 0)
			break;
		got += k;
	}
	return got;
}

/*
 * 新しい ydkproc が実行ファイルを読み込む fd (プロセスの実行ファイル。host_task_exec_file の LKL_EXEC_FILE_FD) を、
 * スロットの exec_fd で渡す。ydkproc は読み込んだら、プログラムを動かす前に閉じる。実行だけ許されたファイルも読める
 * fd なので、同じプロセスのほかのスレッドが終わり、fd の表をほかのプロセスと分けた後 (close_cloexec) に作る。
 * 作れなければ ydkproc は名前で開く。ELF のインタプリタを持たせた (check_phdrs) なら、その fd も interp_fd で渡す
 */
static void exec_fd_give(struct server *s)
{
	long long fd = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_FD, 0, 0, 0);
	s->sh->exec_fd = fd >= 0 ? (uint32_t)fd + 1 : 0;
	if (fd < 0)
		lkr_log("tid %ld: 実行ファイルの fd を作れません (%lld)。名前で開きます", s->tid, fd);
	long long ifd = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_INTERP_FD, 0, 0, 0);
	s->sh->interp_fd = ifd >= 0 ? (uint32_t)ifd + 1 : 0;
	if (ifd < 0 && ifd != -LX_ENOENT)
		lkr_log("tid %ld: インタプリタの fd を作れません (%lld)。名前で開きます", s->tid, ifd);
}

/*
 * ELF のプログラムヘッダと PT_INTERP を、戻れなくなる前に確かめる (Linux の load_elf_binary と同じエラー)。
 * ヘッダが読めない・PT_INTERP の長さがおかしい (2 バイト未満、NUL で終わらない) は ENOEXEC、インタプリタが
 * 無ければ ENOENT、空の名前は EACCES (Linux は作業ディレクトリを開いてしまう)。確かめないと、新しい ydkproc が
 * 読み込みに失敗してプロセスが 127 で終わるだけになる (ローダーの無いバイナリなど)
 */
/* check_phdrs の i386 の版 (Elf32: phoff は +28、phentsize は +42、phnum は +44、プログラムヘッダは 32 バイト) */
static long long check_phdrs32(const u8 *eh)
{
	u32 phoff;
	u16 phentsize, phnum;
	memcpy(&phoff, eh + 28, 4);
	memcpy(&phentsize, eh + 42, 2);
	memcpy(&phnum, eh + 44, 2);
	if (phentsize != 32 || phnum == 0 || (u32)phnum * 32 > 65536)
		return -LX_ENOEXEC;
	u8 *ph = malloc((size_t)phnum * 32);
	long long r = exec_read(ph, (size_t)phnum * 32, phoff);
	if (r != (long long)phnum * 32) {
		free(ph);
		return -LX_ENOEXEC;
	}
	r = 0;
	for (int i = 0; i < phnum && r == 0; i++) {
		u32 ptype, poff, fsz;
		memcpy(&ptype, ph + i * 32, 4);
		memcpy(&poff, ph + i * 32 + 4, 4);
		memcpy(&fsz, ph + i * 32 + 16, 4);
		if (ptype != 3 /* PT_INTERP */)
			continue;
		if (fsz < 2 || fsz > LKP_PATH_MAX) {
			r = -LX_ENOEXEC;
			break;
		}
		char interp[LKP_PATH_MAX + 1];
		if (exec_read(interp, fsz, poff) != (long long)fsz || interp[fsz - 1]) {
			r = -LX_ENOEXEC;
			break;
		}
		if (!interp[0]) {
			r = -LX_EACCES;
			break;
		}
		r = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_INTERP, (long long)interp, 0, 0);
		break;
	}
	free(ph);
	return r;
}

static long long check_phdrs(const u8 *eh)
{
	u64 phoff;
	u16 phentsize, phnum;
	memcpy(&phoff, eh + 32, 8);
	memcpy(&phentsize, eh + 54, 2);
	memcpy(&phnum, eh + 56, 2);
	if (phentsize != 56 || phnum == 0 || (u32)phnum * 56 > 65536)
		return -LX_ENOEXEC;
	u8 *ph = malloc((size_t)phnum * 56);
	long long r = exec_read(ph, (size_t)phnum * 56, phoff);
	if (r != (long long)phnum * 56) {
		free(ph);
		return -LX_ENOEXEC;
	}
	r = 0;
	for (int i = 0; i < phnum && r == 0; i++) {
		u32 ptype;
		u64 poff, fsz;
		memcpy(&ptype, ph + i * 56, 4);
		memcpy(&poff, ph + i * 56 + 8, 8);
		memcpy(&fsz, ph + i * 56 + 32, 8);
		if (ptype != 3 /* PT_INTERP */)
			continue;
		if (fsz < 2 || fsz > LKP_PATH_MAX) {
			r = -LX_ENOEXEC;
			break;
		}
		char interp[LKP_PATH_MAX + 1];
		if (exec_read(interp, fsz, poff) != (long long)fsz || interp[fsz - 1]) {
			r = -LX_ENOEXEC;
			break;
		}
		if (!interp[0]) {
			r = -LX_EACCES;
			break;
		}
		/* Linux の open_exec と同じく実行の権限だけで開き、プログラムと一緒に LKL に持たせる (patches/lkl/0026。
		 * 実行だけ許されたインタプリタも読み込める)。ydkproc には exec_fd_give が fd で渡す。PT_INTERP が
		 * 2 つあれば Linux と同じく最初のもの */
		r = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_INTERP, (long long)interp, 0, 0);
		break;
	}
	free(ph);
	return r;
}

/*
 * execveat(dirfd, path, argv, envp, at_flags)。成功したら応答を自分で送り (古い ydkproc はそれを受けて終わる)、新しい
 * ydkproc を動かして 1 を返す (スロットを作り直したときは 2。呼んだ側はスロットを写し直し、要求の番号を 1 から数え
 * 直す)。失敗したら負のエラー (古い ydkproc に返す)。
 */
/*
 * LKP_REQ_SECCOMP: 呼んだタスクが seccomp のフィルタを入れてよいか (Linux の seccomp_prepare_filter と同じく、no_new_privs
 * なら 2、自分のユーザー名前空間の CAP_SYS_ADMIN なら 1、どちらも無ければ 0)。CAP_SYS_ADMIN で入れるものは sc_admin に
 * 覚える (tsync なら同じプロセスのスレッドの全部に)。権限が上がる execve (setuid) にフィルタが付いてよいのは、Linux では
 * no_new_privs が無く CAP_SYS_ADMIN で入れたときだけで、ydkproc が execve で渡すフィルタは偽れるので、ydkd が見たこの印で
 * 確かめる (do_execve。runc は no_new_privs なしに root でフィルタを入れてから uid を変えるので、その後の sudo もこれで通る)
 */
static long long seccomp_may(struct server *s, int tsync)
{
	if (S(__lkl__NR_prctl, 39 /* PR_GET_NO_NEW_PRIVS */, 0, 0, 0) == 1)
		return 2;
	uint32_t hdr[2] = {0x20080522 /* _LINUX_CAPABILITY_VERSION_3 */, 0}, cap[6] = {0};
	if (S(__lkl__NR_capget, (long long)hdr, (long long)cap, 0, 0) != 0 || !(cap[0] & (1u << 21 /* CAP_SYS_ADMIN */)))
		return 0;
	s->sc_admin = 1;
	if (tsync) {
		AcquireSRWLockShared(&slot_lock);
		for (unsigned i = 0; i < slot_lim; i++)
			if (slots[i] && slots[i]->pid == s->pid)
				slots[i]->sc_admin = 1;
		ReleaseSRWLockShared(&slot_lock);
	}
	return 1;
}

static long long do_execve(struct server *s, uint32_t seq, long long len, int dirfd, int at_flags, long long sclen)
{
	struct lkp_slot *sh = s->sh;
	if (len <= (long long)sizeof(struct lkp_start) || len > (long long)LKP_DATA_SIZE)
		return -LX_E2BIG;
	/* seccomp のフィルタ (src/runtime/seccomp.c の形。ydkd は中を見ない) は開始情報の後ろ (lkp.h の LKP_REQ_EXECVE) */
	long long scoff = (len + 7) & ~7ll;
	if (sclen < 0 || sclen > (long long)LKP_DATA_SIZE - scoff)
		return -LX_E2BIG;
	/* スロットのデータ部は新しい開始情報で上書きするうえ、ydkproc のほかのスレッドもいつでも書き換えられるので、
	 * 先にコピーしてからコピーだけを見る。文字列はどれもコピーの中で終わっていなければならない */
	char *copy = malloc(len + (sclen ? scoff - len + sclen : 0));
	if (!copy)
		return -LX_ENOMEM;
	memcpy(copy, lkp_data(sh), len + (sclen ? scoff - len + sclen : 0));
	const char *scb = copy + scoff;
	struct lkp_start *st = (struct lkp_start *)copy;
	char *p = st->strings, *end = copy + len;
	if (st->argc > 65536 || st->envc > 65536 || st->argc + st->envc > 65536) {
		free(copy);
		return -LX_E2BIG;
	}
	u32 n = st->argc + st->envc;
	/* 前の 11 個は argv が空のときの "" と #! で足す分 (1段につき最大2個、Linux と同じく5段まで) */
	enum { FRONT = 11, MAX_INTERP = 5 };
	char **v = calloc(n + FRONT + 1, sizeof(char *));
	char *path = p;
	for (u32 i = 0; i <= n; i++) {
		char *z = memchr(p, 0, end - p);
		if (!z) {
			free(v);
			free(copy);
			return -LX_EFAULT;
		}
		if (i)
			v[i - 1 + FRONT] = p;
		p = z + 1;
	}
	char **argv = v + FRONT, **envp = v + FRONT + st->argc;
	int argc = st->argc;
	envp[st->envc] = NULL;
	if (argc == 0) {
		/* Linux 5.18 からは argv が空なら "" を1つ入れる (do_execveat_common) */
		argv--;
		argv[0] = "";
		argc = 1;
	}

	char exe[LKP_PATH_MAX], interp[MAX_INTERP][256]; /* サーバースレッドごと (static にしない) */
	long long r = 0;
	if (lkr_verbose)
		lkr_log("tid %ld: execve %s (dirfd %d、flags 0x%x) を受けました", s->tid, path, dirfd, at_flags);
	/* 実行ファイルの名前 (スクリプトならインタプリタに渡すスクリプトのパス、comm の元)。Linux の alloc_bprm と同じく、
	 * dirfd からの相対や空のパス (fexecve) は /dev/fd/N/名前、/dev/fd/N。その fd が CLOEXEC なら exec の後にその名前を
	 * たどれないので、スクリプトは ENOENT にする (BINPRM_FLAGS_PATH_INACCESSIBLE) */
	char fname[LKP_PATH_MAX];
	int inaccessible = 0;
	if (dirfd == LKL_AT_FDCWD || path[0] == '/') {
		snprintf(fname, sizeof fname, "%s", path);
	} else {
		int k = path[0] ? snprintf(fname, sizeof fname, "/dev/fd/%d/%s", dirfd, path)
				: snprintf(fname, sizeof fname, "/dev/fd/%d", dirfd);
		if (k < 0 || k >= (int)sizeof fname) {
			r = -LX_ENAMETOOLONG;
			goto fail;
		}
		long long fl = S(__lkl__NR_fcntl, dirfd, LKL_F_GETFD, 0, 0);
		inaccessible = fl > 0 && (fl & LKL_FD_CLOEXEC);
	}
	/* 新しい comm は Linux と同じく実行ファイルの名前の最後の部分 (スクリプトならスクリプト、リンクならリンクの名前) */
	char comm[16];
	comm_of(comm, fname);
	/* 実行ファイルを LKL に execve と同じく開かせ、この execve の間持たせる (patches/lkl/0026)。実行の権限だけで開け、
	 * /proc をたどらない (O_PATH の fd、/proc を tmpfs で隠した後の memfd。nvidia-cdi-hook は CLOEXEC の memfd に写した
	 * ldconfig を AT_EMPTY_PATH で exec する)。/proc/self/exe も LKL がプロセスの実行ファイルからたどる。頭や
	 * プログラムヘッダはこれから読み、戻れない地点で LKL がプロセスの実行ファイル (/proc/<pid>/exe) にする */
	r = exec_open(dirfd, path, at_flags);
	/* Windows のアプリ実行エイリアスは開けない (EACCES)。中身を読まずに MZ と同じく中継に渡す (app_alias) */
	int alias = r == -LX_EACCES && app_alias(dirfd, path);
	if (r < 0 && !alias)
		goto fail;
	const char *cur = fname; /* 今の段の名前 (インタプリタにはスクリプトのパスとして渡す) */
	for (int depth = 0;; depth++) {
		char head[256];
		if (alias && depth == 0) {
			memcpy(head, "MZ", 3);
			r = 2;
		} else {
			r = exec_read(head, sizeof head - 1, 0);
			if (r < 0)
				goto fail;
		}
		head[r] = 0;
		if (r >= 4 && !memcmp(head, "\177ELF", 4)) {
			/* 戻れなくなる前に、ydkproc が読み込める ELF か確かめる (64 ビット、リトルエンディアン、実行ファイルか
			 * 共有オブジェクト、x86-64)。違えば Linux と同じく execve が ENOEXEC で失敗する */
			u16 type, machine;
			memcpy(&type, head + 16, 2);
			memcpy(&machine, head + 18, 2);
			/* i386 (32 ビット、EM_386) は ydkproc32.exe で動かす (internal/ia32.md) */
			int ia32 = r >= 52 && head[4] == 1 && head[5] == 1 && (type == 2 || type == 3) && machine == 3;
			if (!ia32 && (r < 64 || head[4] != 2 || head[5] != 1 || (type != 2 && type != 3) || machine != 62)) {
				r = -LX_ENOEXEC;
				goto fail;
			}
			s->ia32_spawn = ia32;
			r = ia32 ? check_phdrs32((const u8 *)head) : check_phdrs((const u8 *)head);
			if (r < 0)
				goto fail;
			break;
		}
		/* Windows の .exe (MZ): interop を入れていれば、中継 (src/lx/interop.c) を引数なしのインタプリタにする
		 * (WSL が binfmt_misc で /init にするのと同じ。interop.c)。入れていなければ今まで通り ENOEXEC */
		int mz = r >= 2 && head[0] == 'M' && head[1] == 'Z' && interop_enabled();
		if ((!mz && (r < 2 || head[0] != '#' || head[1] != '!')) || depth == MAX_INTERP) {
			r = depth == MAX_INTERP ? -LX_ELOOP : -LX_ENOEXEC;
			goto fail;
		}
		/* #!インタプリタ [引数1つ]。argv は インタプリタ [引数] スクリプト 元の argv[1..] になる */
		char *q = head + 2, *e = strchr(head, '\n');
		if (mz)
			q = strcpy(head, IX_TOOL), e = NULL;
		if (e)
			*e = 0;
		while (*q == ' ' || *q == '\t')
			q++;
		char *ia = q + strcspn(q, " \t");
		if (*ia) {
			*ia++ = 0;
			while (*ia == ' ' || *ia == '\t')
				ia++;
			for (char *t = ia + strlen(ia); t > ia && (t[-1] == ' ' || t[-1] == '\t');)
				*--t = 0;
		}
		if (!*q) {
			r = -LX_ENOEXEC;
			goto fail;
		}
		if (depth == 0 && inaccessible) {
			r = -LX_ENOENT;
			goto fail;
		}
		snprintf(interp[depth], sizeof interp[depth], "%s", q);
		/* argv[0] をスクリプトのパスに置き換え、前にインタプリタ (と引数) を足す */
		argv[0] = strdup(cur);
		if (*ia) {
			argv -= 2;
			argc += 2;
			argv[0] = interp[depth];
			argv[1] = strdup(ia);
		} else {
			argv -= 1;
			argc += 1;
			argv[0] = interp[depth];
		}
		cur = interp[depth];
		/* インタプリタを開き、スクリプトの代わりに持たせる (Linux の open_exec。作業ディレクトリからの相対) */
		r = exec_open(LKL_AT_FDCWD, interp[depth], 0);
		if (r < 0)
			goto fail;
	}
	/* /proc/self/exe と同じ形のパス (LKL の d_path。シンボリックリンクと . / .. をたどった、このタスクのルートからの
	 * もの。memfd なら "/memfd:名前 (deleted)")。新しい ydkproc の /proc/self/maps とログに使う。取れなければ (長すぎる
	 * パス) 今の段の名前にする */
	if (S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_PATH, (long long)exe, sizeof exe, 0) < 0)
		snprintf(exe, sizeof exe, "%s", cur);
	/* 新しいプログラムの資格情報 (setuid / setgid ビット、ファイルの capability。patches/lkl/0026)。開いて持たせた実行
	 * ファイルから計算する (fd -1。パスをたどらない)。失敗したら execve は失敗で、資格情報は変わらない */
	/* seccomp のフィルタを権限が上がる execve に渡してよいか (seccomp_may)。no_new_privs は消せないので今見る */
	int sc_ok = !sclen || s->sc_admin || S(__lkl__NR_prctl, 39 /* PR_GET_NO_NEW_PRIVS */, 0, 0, 0) == 1;
	long long sec = S(__lkl__NR_host_task_exec_creds, 0, -1, 0, 0);
	if (sec < 0) {
		r = sec;
		goto fail;
	}
	if (sec > 0 && !sc_ok) {
		lkr_log("tid %ld: ydkd が入れるのを見ていない seccomp のフィルタを、権限が上がる execve (%s) に渡しません", s->tid, exe);
		sclen = 0;
	}
	/* ここから戻れない地点までに失敗したら、資格情報を前のものに戻す (パッチ 0026。fail の REVERT)。戻さないと、
	 * setuid のプログラムへの exec を後から失敗させれば (開始情報が入らないなど)、元のプログラムが root のまま
	 * 続けられた */
	/* 権限が上がる execve (setuid など): スロットとイベントを作り直し、新しい ydkproc だけに渡す。古いものは、古い
	 * ydkproc、exec の前に fork した子 (引き継いだハンドル)、fork のときに子のスロットを受け取った親が持ち続けられ、
	 * そこに要求を書けば新しい (root の) タスクとして syscall を通せた */
	struct slot_set prev = {0};
	int renewed = 0;
	if (sec > 0) {
		struct slot_set n = {0};
		unsigned idx = slot_reserve(s);
		if (idx == LKP_MAX_SLOTS || slot_open(idx, &n) < 0) {
			if (idx != LKP_MAX_SLOTS)
				slot_close(&n);
			r = -LX_ENOMEM;
			goto fail;
		}
		/* ydkd が用意したものと、execve をまたいで残るもの (シグナルのマスク) だけをコピーする。シグナルのキューは
		 * コピーしない (権限の低いプログラムが書けた場所なので、偽の siginfo を新しいプログラムに渡させない) */
		n.sh->tid = sh->tid;
		n.sh->flags = sh->flags;
		n.sh->ptrace = sh->ptrace;
		n.sh->sigmask = sh->sigmask;
		slot_swap(s, &n, &prev);
		renewed = 1;
	}
	s->sh->secure = (uint32_t)sec;
	PROCESS_INFORMATION pi;
	/* AT_EXECFN は Linux と同じく execve に渡された名前 (fd からなら /dev/fd/N。スクリプトでもスクリプトの名前) */
	if (server_put_start(s, exe, fname, argc, argv, envp) < 0) {
		r = -LX_E2BIG;
		goto fail_slot;
	}
	if (sclen) {
		/* seccomp のフィルタは execve の後も残る。新しい開始情報の後ろに置く (lkp.h の sc_len) */
		unsigned long long off = ((unsigned long long)s->sh->start_len + 7) & ~7ull;
		if (off + (unsigned long long)sclen > LKP_DATA_SIZE) {
			r = -LX_E2BIG;
			goto fail_slot;
		}
		memcpy((char *)lkp_data(s->sh) + off, scb, (size_t)sclen);
		s->sh->sc_len = (uint32_t)sclen;
	}
	if (lkr_verbose)
		lkr_log("tid %ld: ydkproc を作ります", s->tid);
	if (server_spawn(s, &pi) < 0) {
		r = -LX_ENOMEM;
		goto fail_slot;
	}
	if (lkr_verbose)
		lkr_log("tid %ld: ydkproc を作りました", s->tid);

	/* ここから先は戻れない。前の資格情報を捨て、持たせた実行ファイルをプロセスの実行ファイルにし、同じプロセスのほかの
	 * スレッドを終わらせ (Linux の de_thread)、リーダーでなければその tid を引き継ぐ。トレーサーに知らせるのは前の tid
	 * (PTRACE_GETEVENTMSG) */
	S(__lkl__NR_host_task_exec_creds, 0, -1, LKL_EXEC_CREDS_DONE, 0);
	kill_siblings(s);
	long old_vtid = s->vtid;
	if (s->tid != s->pid)
		take_leader(s);
	close_cloexec();
	reset_handlers();
	exec_fd_give(s);
	snprintf(s->exe, sizeof s->exe, "%s", exe);
	memcpy(s->comm, comm, sizeof s->comm);
	set_comm(s);
	HANDLE old = s->proc;
	UnregisterWaitEx(s->wait, INVALID_HANDLE_VALUE);
	s->wait = NULL;
	/* 親の ydkproc の中の vfork の子: 古いプロセスは親のものなので終わらせない (子のスレッドは exec_ack を立てて終わる) */
	int was_vshared = s->vshared;
	s->vshared = 0;
	if (s->vthread) {
		CloseHandle(s->vthread);
		s->vthread = NULL;
	}
	attach(s, pi.hProcess);
	/* 応答は古い ydkproc のスロット (作り直したなら前のもの) に返す */
	struct lkp_slot *osh = renewed ? prev.sh : sh;
	HANDLE oreq = renewed ? prev.req : s->req, oresp = renewed ? prev.resp : s->resp;
	osh->ret = 0;
	__atomic_store_n(&osh->exec_ack, 0, __ATOMIC_SEQ_CST);
	/* 古い ydkproc は exec_ack の前に robust list をたどり、ほかのプロセスと共有の futex の起こす先をここに書く
	 * (ydkproc の rpc.c の lk_execveat、thread.c の thread_robust_exec)。前の SIGKILL の頼みの印も消しておく */
	__atomic_store_n(&osh->robust_req, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&osh->robust_n, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&osh->robust_done, 0, __ATOMIC_SEQ_CST);
	lkp_post(&osh->resp_seq, seq, &osh->cli_waiting, oresp);
	/* 古い ydkproc が応答を読んでから新しいほうを動かす (同じスロットを同時に触らないように)。古いほうは
	 * exec_ack を立てて req を鳴らし、自分を終わらせる。プロセスの後始末 (数 ms) は待たない */
	for (;;) {
		if (__atomic_load_n(&osh->exec_ack, __ATOMIC_SEQ_CST))
			break;
		HANDLE hs[2] = {oreq, old};
		DWORD w = WaitForMultipleObjects(2, hs, FALSE, 5000);
		if (w == WAIT_OBJECT_0)
			continue;
		break;
	}
	uint64_t rwake[LKP_ROBUST_WAKE][2];
	unsigned rn = 0;
	if (__atomic_load_n(&osh->robust_done, __ATOMIC_ACQUIRE)) {
		rn = __atomic_load_n(&osh->robust_n, __ATOMIC_ACQUIRE);
		if (rn > LKP_ROBUST_WAKE)
			rn = LKP_ROBUST_WAKE;
		memcpy(rwake, osh->robust_wake, rn * sizeof rwake[0]);
	}
	/* 新しい ydkproc が同じスロットを使うので戻す (使い回すスロットの memset は execve では通らない) */
	__atomic_store_n(&osh->robust_n, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&osh->robust_done, 0, __ATOMIC_SEQ_CST);
	/* exec_ack を立てても終わらずに居残らないように、いつも終わらせる。vfork の子のときは親のプロセスなので残す
	 * (親は子のスロットのハンドルを fork のときから持てるので、残っても新しく渡すものは無い。権限が上がる execve なら
	 * スロットは作り直してある) */
	if (!was_vshared) {
		TerminateProcess(old, 0);
		dying_add(old); /* 終わりきるまで umount の前に待つ (server_wait_exited) */
	} else {
		CloseHandle(old);
	}
	for (unsigned i = 0; i < rn; i++) {
		long long fa[5] = {LK_FX_WAKE, (long long)rwake[i][0], (long long)rwake[i][1], (long long)~0u, 1};
		futex_request(s, fa);
	}
	if (renewed)
		slot_close(&prev);
	if (lkr_verbose)
		lkr_log("tid %ld: 古い ydkproc が応答を読みました", s->tid);
	/* ptrace: PTRACE_EVENT_EXEC (古いトレーサーには SIGTRAP) は、新しい ydkproc がプログラムを読み込んで最初のスタックを
	 * 積んでから、動き出す前に報告する (LKP_REQ_PTRACE。トレーサーはレジスタとメモリを読める)。止まっている間に
	 * トレーサーが SIGKILL などで終わらせたら、要求の処理 (sig_fetch) がタスクを終える */
	s->auxv_done = 0;
	long long pq = S(__lkl__NR_host_task_ptrace, LKL_PTRACE_QUERY, 0, 0, 0);
	s->sh->exec_report = pq >= 0 && (pq & LKL_PTRACE_TRACED) ? old_vtid + 1 : 0;
	if (pq >= 0)
		__atomic_store_n(&s->sh->ptrace, (uint32_t)pq, __ATOMIC_SEQ_CST);
	server_resume(&pi);
	free(copy);
	free(v);
	return renewed ? 2 : 1;
fail_slot:
	if (renewed) {
		/* 古いスロットに戻して、作ったものを閉じる (失敗は古い ydkproc に返す) */
		struct slot_set made;
		slot_swap(s, &prev, &made);
		slot_close(&made);
	}
fail:
	/* 資格情報を確定していれば戻し、持たせた実行ファイルを閉じる (どちらも無ければ -ENOENT が返るだけ) */
	S(__lkl__NR_host_task_exec_creds, 0, -1, LKL_EXEC_CREDS_REVERT, 0);
	free(copy);
	free(v);
	return r;
}

/*
 * execve したスレッド以外の、同じプロセスのスレッドを終わらせる。それぞれのサーバースレッドに die を
 * 立て、止まっている syscall を SIGSTOP で中断させる (SIGSTOP は、ブロックできず、致命的でなく
 * (グループを終わらせず)、LKL には停止の処理が無いので、syscall を中断させるだけ)。サーバースレッドは
 * die を見てタスクを exit で終える。ここで待って解放する
 */
static void kill_siblings(struct server *s)
{
	struct server **v = calloc(LKP_MAX_SLOTS, sizeof *v);
	int total = 0;
	/* tgkill / kill はこのタスクの pid 名前空間で解釈されるので、名前空間の中の id を使う */
	long long vpid = S(__lkl__NR_getpid, 0, 0, 0, 0);
	/* 別のスレッドが clone の途中だと、新しいタスクの pid が入るのが走査の後になりうるので、
	 * 見つからなくなるまで繰り返す */
	for (;;) {
		int n = 0;
		AcquireSRWLockExclusive(&slot_lock);
		for (unsigned i = 0; i < slot_lim; i++) {
			struct server *t = slots[i];
			if (t && t != s && t->pid == s->pid && t->tid > 0 && !t->finished && !t->die) {
				t->die = 1;
				v[n++] = t;
			}
		}
		ReleaseSRWLockExclusive(&slot_lock);
		if (!n)
			break;
		for (int i = 0; i < n; i++) {
			v[i]->sigcheck = 1;
			SetEvent(v[i]->req); /* 要求を待って眠っていれば起きる */
			S(__lkl__NR_tgkill, vpid, v[i]->vtid, 19 /* SIGSTOP */, 0);
		}
		for (int i = 0; i < n; i++) {
			/* そのサーバースレッドがちょうど host_task_get_signal の中にいると、SIGSTOP を取り出して
			 * 本当に止まる (グループの停止)。終わらなければ SIGCONT で起こす (die を見て終わる) */
			if (WaitForSingleObject(v[i]->done, 200) != WAIT_OBJECT_0) {
				S(__lkl__NR_kill, vpid, 18 /* SIGCONT */, 0, 0);
				WaitForSingleObject(v[i]->done, INFINITE);
			}
			server_free(v[i]);
		}
		total += n;
	}
	if (total && lkr_verbose)
		lkr_log("tid %ld: execve でほかのスレッド %d 個を終わらせました", s->tid, total);
	free(v);
}

/*
 * リーダーでないスレッドの execve: ほかのスレッドが終わった後に、Linux の de_thread と同じく前のリーダー (ゾンビ) の
 * tid を引き継ぐ (patches/lkl/0026)。引き継がないと、新しいプログラムの /proc/self がゾンビのリーダーを指し、ns、fd、
 * exe などが見えない (Go が main でないスレッドから exec した runc の /proc/self/ns/cgroup)。clone の途中だった
 * スレッドがまだいれば EBUSY が返るので、終わらせてからやり直す。新しい ydkproc は動き出す前で、自分の tid を後から
 * gettid で聞く
 */
static void take_leader(struct server *s)
{
	long long r = -LX_EBUSY;
	for (int i = 0; i < 100 && r == -LX_EBUSY; i++) {
		if (i) {
			kill_siblings(s);
			Sleep(1);
		}
		r = S(__lkl__NR_host_task_exec_leader, 0, 0, 0, 0);
	}
	if (r < 0) {
		/* EAGAIN はプロセスが終わるところ (SIGKILL など) */
		if (r != -LX_EAGAIN)
			lkr_log("tid %ld: execve でリーダーの tid を引き継げません (%lld)。tid ≠ pid のまま続けます", s->tid, r);
		return;
	}
	long vtid = (long)S(__lkl__NR_gettid, 0, 0, 0, 0), old = s->tid;
	/* signal_wake_up が tid でサーバーを探すので、slot_lock の中で替える */
	AcquireSRWLockExclusive(&slot_lock);
	s->tid = s->pid;
	s->vtid = vtid;
	ReleaseSRWLockExclusive(&slot_lock);
	s->sh->tid = (int32_t)vtid;
	/* 引き継ぐ間の LKL の知らせ (signal_wake_up) は、新しい tid でこのサーバーを探して見つけられなかった */
	s->sigcheck = 1;
	if (lkr_verbose)
		lkr_log("tid %ld: execve でリーダーの tid %ld を引き継ぎました", old, s->tid);
}

/* --- fork ----------------------------------------------------------------- */
static DWORD WINAPI server_thread(void *arg);
static int server_launch(struct server *s, long from, unsigned long clone_flags, int exec);
static long server_started(struct server *s);

/* 子 (fork / スレッド) の comm は親のいまの comm (prctl(PR_SET_NAME) の後ならその名前)。親のサーバースレッドで
 * 呼ぶ (S は親のタスクとして動く) */
static void inherit_comm(struct server *s, struct server *c)
{
	char name[16] = "";
	if (S(__lkl__NR_prctl, 16 /* PR_GET_NAME */, (long long)name, 0, 0) == 0 && name[0])
		memcpy(c->comm, name, sizeof c->comm);
	else
		memcpy(c->comm, s->comm, sizeof c->comm);
}

/*
 * Windows のコミットの残り (GlobalMemoryStatusEx の ullAvailPageFile。1 回 0.4µs) が上限の 1/16 (1GB 以上) を切ったら、
 * 新しいプロセスとスレッド (fork、vfork、clone) を EAGAIN で断る。ydkproc の私有のメモリ、スロット、区画はどれもコミットを使い、
 * ページファイルの無いマシンではすぐに上限 (RAM と同じ) に届く。届くと Linux のプログラムの mmap や区画を写すのが
 * 失敗して落ちるだけでなく、Windows のほかのアプリもメモリを確保できなくなる (Firefox のサイトの違うタブ 45 個、
 * 62 プロセスで 31.5GB を使い切り、親が落ちた)。共有メモリの区画 (shm.c の new_section) も、want を使うと切るなら作らない。
 * 動いているプロセスの私有のメモリの確保は、ydkproc が同じ見方で断る (src/runtime/sys.c の mem_commit_low)
 */
int commit_low(unsigned long long want, const char *what)
{
	static volatile LONG64 ok_until;
	if (want < (16ull << 20)) {
		unsigned long long now = GetTickCount64();
		if (now < (unsigned long long)__atomic_load_n(&ok_until, __ATOMIC_RELAXED))
			return 0;
	}
	MEMORYSTATUSEX ms = {sizeof ms};
	if (!GlobalMemoryStatusEx(&ms))
		return 0;
	unsigned long long reserve = ms.ullTotalPageFile / 16;
	if (reserve < (1ull << 30))
		reserve = 1ull << 30;
	if (ms.ullAvailPageFile >= reserve && ms.ullAvailPageFile - reserve >= want) {
		if (ms.ullAvailPageFile - reserve >= (256ull << 20))
			__atomic_store_n(&ok_until, (LONG64)(GetTickCount64() + 50), __ATOMIC_RELAXED);
		return 0;
	}
	__atomic_store_n(&ok_until, 0, __ATOMIC_RELAXED);
	static volatile LONG64 logged; /* 最後に出した時刻 (GetTickCount64)。10 秒に 1 回まで */
	unsigned long long now = GetTickCount64(), last = (unsigned long long)logged;
	if (now - last >= 10000 && InterlockedCompareExchange64(&logged, (LONG64)now, (LONG64)last) == (LONG64)last)
		lkr_log("Windows のコミットの残りが %llu MB (上限 %llu MB) なので、%s", ms.ullAvailPageFile >> 20,
			ms.ullTotalPageFile >> 20, what);
	return 1;
}

static long long do_fork(struct server *s, unsigned long long cflags)
{
	/* 前の fork の FORK_DONE がまだ (ydkproc は必ず FORK_DONE を出す)。上書きすると前の子のスロットとタスクが残り続ける */
	if (s->pending)
		return -LX_EINVAL;
	struct server *c = server_take();
	if (!c)
		return -LX_EAGAIN;
	memcpy(c->exe, s->exe, sizeof c->exe);
	memcpy(c->cmd, s->cmd, s->cmdlen);
	c->cmdlen = s->cmdlen;
	inherit_comm(s, c);
	c->sh->flags = s->sh->flags; /* -v、--no-fast */
	/* GUI の ydkproc の fork の子は、親の複製 (同じトークンとデスクトップ) なので印を受け継ぐ (execve で外れる) */
	c->gui = s->gui;
	c->gui_spawn = 0;
	c->ia32_spawn = 0;
	c->sc_admin = s->sc_admin; /* seccomp のフィルタは子に受け継がれる */
	/* 親のサーバースレッド (このスレッド) は LKL の syscall の外にいるので、親のタスクから複製できる */
	/* ydkproc の clone の flags のうち host_task_clone が受けるもの (CLONE_PARENT、終了シグナル、CLONE_NEW*、
	 * CLONE_FILES と CLONE_FS。fd の表と root、作業ディレクトリは LKL の中にあるので、別の ydkproc のプロセスとも
	 * 共有できる)。fs を共有した子や親の setuid の exec は、Linux の check_unsafe_exec と同じく権限を上げない
	 * (パッチ 0026)。Chrome のサンドボックスは CLONE_FS の子に chroot させ、親の root が変わったかを確かめる */
	unsigned long hflags = (unsigned long)(cflags & (LKL_CLONE_PARENT | LKL_CSIGNAL | LKL_CLONE_NEWNS | LKL_CLONE_NEWUTS |
								LKL_CLONE_NEWIPC | LKL_CLONE_NEWPID | LKL_CLONE_NEWNET |
								LKL_CLONE_NEWCGROUP | LKL_CLONE_NEWUSER | LKL_CLONE_FILES |
								LKL_CLONE_FS));
	/* CLONE_VM と一緒の CLONE_SIGHAND (親の ydkproc の中で動かす子。thread.c の thread_vfork): LKL のタスクでも処理方法を
	 * 共有する (親が後から入れたハンドラのシグナルを、LKL が子の既定の動作で終わらせないように) */
	if ((cflags & (LKL_CLONE_VM | LKL_CLONE_SIGHAND)) == (LKL_CLONE_VM | LKL_CLONE_SIGHAND))
		hflags |= LKL_CLONE_SIGHAND;
	long tid = server_start(c, s->tid, hflags, 0);
	if (tid < 0) {
		WaitForSingleObject(c->done, INFINITE);
		server_free(c);
		return tid;
	}
	/* 子のスロットとイベントを、継承可能なハンドルとして親の ydkproc に置く */
	HANDLE cur = GetCurrentProcess(), h[4] = {c->section, c->req, c->resp, c->sig}, d[4] = {0};
	for (int i = 0; i < 4; i++)
		if (!DuplicateHandle(cur, h[i], s->proc, &d[i], 0, TRUE, DUPLICATE_SAME_ACCESS)) {
			lkr_log("スロットのハンドルを ydkproc に渡せません (err %lu)", GetLastError());
			server_go(c, NULL); /* 子のタスクは終わらせる */
			return -LX_ENOMEM;
		}
	struct lkp_fork *f = lkp_data(s->sh);
	f->slot = (uint64_t)c->sh;
	f->section = (uint64_t)(uintptr_t)d[0];
	f->req = (uint64_t)(uintptr_t)d[1];
	f->resp = (uint64_t)(uintptr_t)d[2];
	f->sig = (uint64_t)(uintptr_t)d[3];
	f->tid = c->vtid; /* 子が自分の名前空間で見る tid (子の gettid) */
	/* vfork か CLONE_VM だけの clone (どちらも親のメモリを使う) なら FORK_DONE で、子を親の ydkproc の中で動かすと
	 * 知らせてよい (do_fork_done) */
	c->vfork_ok = (cflags & LKL_CLONE_VM) != 0;
	s->pending = c;
	/* ptrace: トレーサーが PTRACE_O_TRACEFORK なら子を付けて、子のサーバースレッドに停止を処理させる (Linux の子は親と
	 * 関係なく SIGSTOP で止まる。トレーサーは親を続ける前に子の停止を待つことがある)。親を PTRACE_EVENT_FORK で止めるのは、
	 * 子の ydkproc ができた後 (do_fork_done)。前はここで止めていて、子のメモリがまだ無く (gdb がブレークポイントを外す
	 * 書き込みが EIO)、子を動かせないまま親も止まっていて、子を 1 命令進めてから外す gdb が待ち続けた */
	int vfork = (cflags & LKL_CLONE_VFORK) != 0;
	uint32_t pt = ptrace_report_child(s, vfork ? LKL_PTRACE_ATTACH_VFORK : LKL_PTRACE_ATTACH_FORK, tid);
	if (pt & LKL_PTRACE_ATTACHED)
		SetEvent(c->prego);
	s->fork_report = pt & LKL_PTRACE_TRACED ? (vfork ? LKL_PTRACE_REPORT_VFORK : LKL_PTRACE_REPORT_FORK) : 0;
	s->fork_report_tid = tid;
	return 0;
}

/* --- スレッド --------------------------------------------------------------- */
/* 同じプロセスのスレッドのタスクとスロットを作る。スロットのハンドルを ydkproc に複製して lkp_fork で返す */
static long long do_clone_thread(struct server *s)
{
	TT(110);
	struct server *c = server_take();
	TT(111);
	if (!c)
		return -LX_EAGAIN;
	/* 同じ ydkproc の終わったスレッドのスロットを使い回す (kept_put の注釈)。作り置きのスロットと入れ替え、外したほうは
	 * 予備にする (まだ誰にも渡していない) */
	struct slot_set ks;
	int reuse = kept_take(s, &ks);
	if (reuse) {
		/* 頭を新しいスロットと同じにする (コミットした区切りの印は残す)。前のスレッドは応答を読み終えていて (exit_ack)、もう書かない */
		memset(ks.sh, 0, offsetof(struct lkp_slot, committed));
		struct slot_set fresh;
		slot_swap(c, &ks, &fresh);
		AcquireSRWLockExclusive(&slot_lock);
		slots[ks.idx] = c;
		int spare = nspare_ss < SPARE_SS;
		if (spare) {
			spare_ss[nspare_ss++] = fresh;
			slots[fresh.idx] = &slot_dummy;
		}
		ReleaseSRWLockExclusive(&slot_lock);
		if (!spare)
			slot_close(&fresh);
	}
	memcpy(c->exe, s->exe, sizeof c->exe);
	memcpy(c->cmd, s->cmd, s->cmdlen);
	c->cmdlen = s->cmdlen;
	inherit_comm(s, c);
	c->sh->flags = s->sh->flags; /* -v、--no-fast */
	c->gui = s->gui; /* 同じ ydkproc のスレッド */
	c->gui_spawn = 0;
	c->ia32_spawn = 0;
	c->sc_admin = s->sc_admin;
	TT(112);
	if (server_launch(c, s->tid, LKL_CLONE_THREAD | LKL_CLONE_SIGHAND | LKL_CLONE_FILES | LKL_CLONE_FS, 0) < 0) {
		server_free(c);
		return -LX_EAGAIN;
	}
	TT(113);
	/* サーバースレッドがタスクを作る間 (起きるまでが長い) に、スロットのハンドルを ydkproc に複製しておく (使い回しのスロットなら
	 * ydkproc はもう持っている) */
	HANDLE cur = GetCurrentProcess(), h[4] = {c->section, c->req, c->resp, c->sig}, d[4] = {0}, p = NULL;
	int ok = DuplicateHandle(cur, s->proc, cur, &p, 0, FALSE, DUPLICATE_SAME_ACCESS);
	for (int i = 0; ok && !reuse && i < 4; i++)
		/* 継承可能にしておく: このプロセスが fork したとき、子は複製されたハンドルを閉じてスロットを外す */
		ok = DuplicateHandle(cur, h[i], s->proc, &d[i], 0, TRUE, DUPLICATE_SAME_ACCESS);
	if (!ok)
		lkr_log("スレッドのスロットのハンドルを ydkproc に渡せません (err %lu)", GetLastError());
	TT(114);
	long tid = server_started(c);
	TT(115);
	if (tid < 0 || !ok) {
		/* ydkproc に置いた複製は閉じる (-ERESTARTNOINTR はふつうに起きる) */
		for (int i = 0; i < 4; i++)
			if (d[i])
				DuplicateHandle(s->proc, d[i], NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
		if (p)
			CloseHandle(p);
		if (tid < 0) {
			WaitForSingleObject(c->done, INFINITE);
			server_free(c);
			return tid;
		}
		server_go(c, NULL); /* タスクは exit で終わる */
		return -LX_ENOMEM;
	}
	struct lkp_fork *f = lkp_data(s->sh);
	f->slot = (uint64_t)c->sh;
	f->section = (uint64_t)(uintptr_t)d[0];
	f->req = (uint64_t)(uintptr_t)d[1];
	f->resp = (uint64_t)(uintptr_t)d[2];
	f->sig = (uint64_t)(uintptr_t)d[3];
	f->tid = c->vtid;
	uint32_t pt = ptrace_report_child(s, LKL_PTRACE_ATTACH_CLONE, tid);
	TT(116);
	server_go(c, p);
	TT(117);
	if (pt & LKL_PTRACE_TRACED)
		ptrace_report_child(s, LKL_PTRACE_REPORT_CLONE, tid);
	return c->vtid;
}

/* 調査用: 環境変数 YDK_DBG のデバッガ (src/ydkdbg) を fork の子に付ける (子は付くまで待つ。ydkproc の
 * dbg_attach_self) */
static void dbg_launch(DWORD winpid)
{
	char path[MAX_PATH], cmd[MAX_PATH + 32];
	DWORD n = GetEnvironmentVariableA("YDK_DBG", path, sizeof path);
	if (!n || n >= sizeof path)
		return;
	snprintf(cmd, sizeof cmd, "\"%s\" %lu", path, winpid);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

/*
 * h が parent の子 (RtlCloneUserProcess で複製したもの) で、ydkproc のジョブに入っているか。fork の子の pid は
 * ydkproc が知らせてくるので、ほかのプロセス (同じユーザーの explorer など) を ydkd に開かせないように確かめる。
 * win32-rail の Weston の fork の子は Weston のジョブ (gui_job) に入る
 */
static int is_forked_child(HANDLE h, HANDLE parent)
{
	typedef LONG(NTAPI *QueryFn)(HANDLE, int, void *, ULONG, ULONG *);
	static QueryFn query;
	if (!query)
		query = (QueryFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	struct { /* PROCESS_BASIC_INFORMATION */
		LONG_PTR exit_status;
		void *peb;
		ULONG_PTR affinity;
		LONG_PTR base_priority;
		ULONG_PTR pid, parent_pid;
	} bi;
	BOOL in = FALSE, in_gui = FALSE;
	return query && parent && query(h, 0 /* ProcessBasicInformation */, &bi, sizeof bi, NULL) >= 0 &&
	       bi.parent_pid == GetProcessId(parent) &&
	       ((IsProcessInJob(h, job, &in) && in) || (gui_job && IsProcessInJob(h, gui_job, &in_gui) && in_gui));
}

/*
 * LKP_REQ_FORK_DONE: winpid は fork の子の Windows の pid (失敗なら 0)。inproc なら vfork の子を親の ydkproc の中の
 * スレッド (Windows のスレッドの id が wtid) で動かす (ydkproc の thread.c の thread_vfork)。そのときプロセスは親と
 * 同じなので、知らされた pid は使わず ydkd が持つ親のハンドルを複製し、スレッドがそのプロセスのものか確かめる。
 * 子のタスクは親の ydkproc が動かすことになるが、fork でも親は子のスロットのハンドルを受け取って持てるので、
 * 守りの境界は変わらない (docs/security.md)
 */
static long long do_fork_done(struct server *s, DWORD winpid, int inproc, DWORD wtid)
{
	struct server *c = s->pending;
	s->pending = NULL;
	if (!c)
		return -LX_EINVAL;
	HANDLE h = NULL;
	if (inproc && winpid) {
		HANDLE th = NULL;
		if (!c->vfork_ok || winpid != GetProcessId(s->proc)) {
			lkr_log("tid %ld: vfork でない子か別のプロセスを、親の中で動かすと知らされました", s->tid);
		} else if (!DuplicateHandle(GetCurrentProcess(), s->proc, GetCurrentProcess(), &h, 0, FALSE,
					    DUPLICATE_SAME_ACCESS)) {
			lkr_log("tid %ld: ydkproc のハンドルを複製できません (err %lu)", s->tid, GetLastError());
			h = NULL;
		} else if (!(th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION, FALSE, wtid)) ||
			   GetProcessIdOfThread(th) != winpid) {
			lkr_log("tid %ld: vfork の子のスレッド %lu を開けません (err %lu)", s->tid, wtid, GetLastError());
			if (th)
				CloseHandle(th);
			CloseHandle(h);
			h = NULL;
		} else {
			c->vshared = 1;
			c->vthread = th;
		}
	} else if (winpid) {
		/* PROCESS_DUP_HANDLE: この子がさらに fork するとき、孫のスロットのハンドルを置くのに使う */
		/* PROCESS_SUSPEND_RESUME: シグナルの処理の間止める (停止のシグナル。sig_fetch) */
		/* PROCESS_VM_*: ptrace のメモリの読み書き (ptrace_access) */
		h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_SET_QUOTA | PROCESS_DUP_HANDLE |
					PROCESS_SUSPEND_RESUME | PROCESS_VM_READ | PROCESS_VM_WRITE |
					PROCESS_VM_OPERATION | PROCESS_QUERY_LIMITED_INFORMATION,
				FALSE, winpid);
		if (!h) {
			lkr_log("fork した ydkproc (pid %lu) を開けません (err %lu)", winpid, GetLastError());
		} else if (!is_forked_child(h, s->proc)) {
			lkr_log("tid %ld: fork の子として知らされた pid %lu は ydkproc の子ではありません", s->tid, winpid);
			CloseHandle(h);
			h = NULL;
		} else {
			dbg_launch(winpid);
		}
	}
	long vt = h ? (long)S(__lkl__NR_host_task_pid, c->tid, 0, 0, 0) : 0;
	int report = s->fork_report;
	s->fork_report = 0;
	server_go(c, h);
	/* ptrace: 子の ydkproc ができたので、親を PTRACE_EVENT_FORK で止める (do_fork の注釈) */
	if (report && h)
		ptrace_report_child(s, report, s->fork_report_tid);
	return h ? vt : -LX_ENOMEM;
}

/* --- シグナル --------------------------------------------------------------- */
/*
 * LKL のタスクには ydkproc と同じ処理方法とマスクがコピーしてある (ハンドラだけはダミー)。保留中の
 * シグナルは host_task_get_signal (patches/lkl/0005。カーネルの get_signal を走らせる) で処理する。
 * 無視するものは捨てられ、既定の動作が停止なら LKL の中でプロセスごと止まり (親に通知され、SIGCONT で
 * 戻る)、終了ならタスクが終わる。ハンドラを呼ぶものは siginfo と一緒に返るので、スロットのキューに入れる。
 * 処理するのは、syscall が中断されたとき、kill などの後、ほかのタスクから知らされたとき、ydkproc が
 * syscall の外にいる間の 10ms ごと。
 */
#define LX_ERESTARTNOHAND 514
#define LX_EINTR 4
#define LX_EPIPE 32
#define LX_ESRCH 3
#define SIGB(s) (1ull << ((s) - 1))

typedef LONG(NTAPI *NtProcFn)(HANDLE);
static NtProcFn nt_suspend, nt_resume;

static long long S6(long nr, long long a, long long b, long long c, long long d, long long e, long long f)
{
	long long p[6] = {a, b, c, d, e, f};
	return lkl_syscall(nr, p);
}

/* ブロックされていない保留中のシグナルがあるか (timeout 0 の ppoll がシグナルで中断されるか) */
int sig_pending_now(void)
{
	long long ts[2] = {0, 0};
	long long r = S6(__lkl__NR_ppoll, 0, 0, (long long)ts, 0, 8, 0);
	return r == -LX_ERESTARTNOHAND || r == -LX_EINTR;
}

/*
 * ydkproc を終わらせる。vfork の子を親の ydkproc の中で動かしているとき (vshared) は、プロセスは親のものなので終わらせず、
 * スロットの dead を立てて、そのスレッドを応答の待ちから起こす (ydkproc の rpc.c が dead を見て、子のスレッドだけを終える)
 */
static void stop_ydkproc_robust(struct server *s, UINT code, int robust)
{
	if (s->vshared) {
		__atomic_store_n(&s->sh->dead, 1, __ATOMIC_SEQ_CST);
		SetEvent(s->resp);
		SetEvent(s->sig);
	} else if (s->proc && !robust) {
		TerminateProcess(s->proc, code);
	} else if (s->proc) {
		/*
		 * 終わらせる前に、ydkproc の監視スレッドに robust list をたどらせる (lkp.h の robust_req)。Linux は SIGKILL でも
		 * 死んだスレッドの robust list をたどり、持っていたミューテックスに FUTEX_OWNER_DIED を立てて待っているものを
		 * 起こす (ほかのプロセスの pthread_mutex_lock が EOWNERDEAD で戻る)。前は終わらせるだけで、プロセスをまたぐ
		 * robust ミューテックスを待つ側が止まったままになった。ydkproc が答えなくても (止まっている、壊れている) 200ms で
		 * 終わらせる。起こす futex の番号と位置は、ydkproc が LKP_REQ_FUTEX でも渡せるものと同じ
		 */
		struct lkp_slot *sh = s->sh;
		__atomic_store_n(&sh->robust_done, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n(&sh->robust_req, 1, __ATOMIC_SEQ_CST);
		SetEvent(s->sig);
		/* ふつうは数十 µs で答えるので、初めは譲りながら回る (1ms の待ちは Windows の時計の刻みの 15.6ms になりうる) */
		int done = 0;
		ULONGLONG t0 = GetTickCount64();
		for (int i = 0; GetTickCount64() - t0 < 200; i++) {
			if ((done = __atomic_load_n(&sh->robust_done, __ATOMIC_ACQUIRE)))
				break;
			if (WaitForSingleObject(s->proc, i < 5000 ? 0 : 1) == WAIT_OBJECT_0)
				break; /* もう終わった (同じプロセスの別のスレッドのサーバーが先に終わらせた、など) */
			if (i < 5000)
				SwitchToThread();
		}
		/* 終わったのを見て抜けたときも、その前に返していたかもしれない (スロットは ydkd にも写っている) */
		if (!done)
			done = __atomic_load_n(&sh->robust_done, __ATOMIC_ACQUIRE);
		uint64_t wake[LKP_ROBUST_WAKE][2];
		unsigned n = 0;
		if (done) {
			n = __atomic_load_n(&sh->robust_n, __ATOMIC_ACQUIRE);
			if (n > LKP_ROBUST_WAKE)
				n = LKP_ROBUST_WAKE;
			memcpy(wake, sh->robust_wake, n * sizeof wake[0]);
		}
		TerminateProcess(s->proc, code);
		for (unsigned i = 0; i < n; i++) {
			long long a[5] = {LK_FX_WAKE, (long long)wake[i][0], (long long)wake[i][1], (long long)~0u, 1};
			futex_request(s, a);
		}
	}
}

static void stop_ydkproc(struct server *s, UINT code)
{
	stop_ydkproc_robust(s, code, 1);
}

/* LKL のタスクがシグナルで終わった (host_task_get_signal の中で)。このスレッドはもうホストタスクを
 * 持たないので、LKL の syscall は呼ばない。ydkproc を終わらせ、親に知らせる */
static void task_died(struct server *s)
{
	__atomic_store_n(&s->dead, 1, __ATOMIC_SEQ_CST);
	stop_ydkproc(s, 128 + 9);
	server_broadcast(s); /* 親に SIGCHLD */
}

/* --- ptrace (patches/lkl/0008) --------------------------------------------------- */
/*
 * win32-rail の GUI の ydkproc (Weston。ユーザーのデスクトップに窓を出せる) はトレースさせない: トレースされたら
 * ydkproc を終わらせる (on_proc_exit が LKL のタスクを SIGKILL で終わらせる)。Weston は PR_SET_DUMPABLE 0 にするので、
 * ふつうはトレーサーに root の CAP_SYS_PTRACE が要る。メモリの読み書きは ptrace_access が断る
 */
static void gui_traced(struct server *s)
{
	if (!s->gui || !s->proc)
		return;
	lkr_log("win32-rail: GUI の ydkproc (tid %ld) がトレースされたので止めます", s->tid);
	TerminateProcess(s->proc, 128 + 9);
}

/* LKL のタスクの ptrace の状態 (syscall を報告するか) をスロットに書く (ydkproc が見る) */
static void ptrace_refresh(struct server *s)
{
	long long r = S(__lkl__NR_host_task_ptrace, LKL_PTRACE_QUERY, 0, 0, 0);
	if (r >= 0)
		__atomic_store_n(&s->sh->ptrace, (uint32_t)r, __ATOMIC_SEQ_CST);
	if (r >= 0 && (r & LKL_PTRACE_TRACED))
		gui_traced(s);
}

static int sig_fetch(struct server *s, int idle);

/*
 * 今のプログラムの auxv (ydkproc が最初のスタックに積んだもの) を LKL のタスクの mm に入れる (/proc/<pid>/auxv。
 * patches/lkl/0051)。LKL は ydkproc が読み込むプログラムを知らない。デバッガが位置独立のプログラムの読み込み先を知るのに
 * 使うので、トレースされたときだけ入れる (execve の報告と、付けられた後の最初のシグナル)
 */
static void ptrace_auxv(struct server *s)
{
	u64 at = s->sh->auxv_at, v[64];
	SIZE_T n = 0;
	s->auxv_done = 1;
	if (!at || !s->proc || !ReadProcessMemory(s->proc, (void *)at, v, sizeof v, &n) || n != sizeof v)
		return;
	S(__lkl__NR_host_task_ptrace, LKL_PTRACE_SET_AUXV, (long long)v, 0, 0);
}

/*
 * LKP_REQ_PTRACE: ydkproc が syscall の入口 / 出口を報告した。トレーサーが続けるまで LKL の中で止まる。
 * トレーサーが書き換えたレジスタはスロットに戻す。致命的なシグナル (PTRACE_KILL など) が来ていれば処理する。
 * execve の後の最初の停止 (REPORT_EXEC) もここ。新しい ydkproc がプログラムを読み込み、レジスタ (regs_at) を用意してから
 * 報告する (前は ydkd が新しい ydkproc を動かす前に報告していて、メモリもレジスタも無く、gdb は 32 ビットのプログラムと
 * 取り違え、位置独立のプログラムの読み込み先も分からなかった)
 */
static long long ptrace_report(struct server *s, const long long *a)
{
	struct lkp_slot *sh = s->sh;
	long long op = a[0];
	if (op == LKL_PTRACE_MEM) {
		/* /proc/<pid>/mem の読み書き (LKL だけでは EIO になる。patches/lkl/0051): args[1] = fd、[2] = 番地、[3] = 長さ、
		 * [4] = 書くなら 1。中身はデータ部。権限は LKL が開いたときに確かめてある */
		if (a[3] < 0 || (unsigned long long)a[3] > LKP_DATA_SIZE)
			return -LX_EINVAL;
		struct lkl_ptrace_mem m = {(int)a[1], a[4] != 0, (unsigned long long)a[2], lkp_data(sh),
					   (unsigned long long)a[3]};
		return S(__lkl__NR_host_task_ptrace, LKL_PTRACE_MEM, (long long)&m, 0, 0);
	}
	if (s->gui) {
		gui_traced(s);
		return -1; /* EPERM */
	}
	if (op == LKL_PTRACE_REPORT_EXEC) {
		/* ydkd が execve で立てたときだけ (引数の tid は ydkproc からは受け取らない) */
		long long old = sh->exec_report - 1;
		if (old < 0)
			return -LX_EINVAL;
		sh->exec_report = 0;
		ptrace_auxv(s);
		long long r = S(__lkl__NR_host_task_ptrace, LKL_PTRACE_REPORT_EXEC, old, 0, 0);
		if (r >= 0)
			__atomic_store_n(&sh->ptrace, (uint32_t)r, __ATOMIC_SEQ_CST);
		return r;
	}
	/* ほかの op (ATTACH_* など) は ydkd だけが出す。引数の意味が違う (tid) ので ydkproc には出させない */
	if (op != LKL_PTRACE_REPORT_ENTRY && op != LKL_PTRACE_REPORT_EXIT)
		return -LX_EINVAL;
	u64 regs[LKL_PTRACE_REGS_SIZE / 8];
	memcpy(regs, lkp_data(sh), sizeof regs);
	long long r = S(__lkl__NR_host_task_ptrace, op, (long long)regs, 0, 0);
	if (r < 0)
		return r;
	memcpy(lkp_data(sh), regs, sizeof regs);
	__atomic_store_n(&sh->ptrace, (uint32_t)r, __ATOMIC_SEQ_CST);
	return r;
}

/* fork / clone の後で親のタスクから報告する (LKL_PTRACE_ATTACH_* で子を自動で付け、REPORT_* で親が止まる)。
 * 結果 (ATTACHED を含む) はスロットの ptrace に入れる */
static uint32_t ptrace_report_child(struct server *s, int op, long tid)
{
	long long r = S(__lkl__NR_host_task_ptrace, op, tid, 0, 0);
	if (r < 0)
		return 0;
	__atomic_store_n(&s->sh->ptrace, (uint32_t)r, __ATOMIC_SEQ_CST);
	return (uint32_t)r; /* スロットから読み直さない (ydkproc が書き換えられる) */
}

/*
 * 保留中のシグナルを処理し、ハンドラを呼ぶものをキューに入れる。idle なら ydkproc は syscall の外
 * (Linux のコードを実行中) なので、処理の間 ydkproc を止めておき (停止ならプロセスごと止まったままに
 * なる)、キューに入れたらイベントで知らせる。返り値: キューに入れた数、-1 ならタスクは終わった
 * (task_died を済ませてある)
 */
static int sig_fetch(struct server *s, int idle)
{
	struct lkp_slot *sh = s->sh;
	if (!sig_pending_now())
		return 0;
	if (!nt_suspend) {
		HMODULE nt = GetModuleHandleA("ntdll.dll");
		nt_resume = (NtProcFn)GetProcAddress(nt, "NtResumeProcess");
		nt_suspend = (NtProcFn)GetProcAddress(nt, "NtSuspendProcess");
	}
	/* 親の ydkproc の中の vfork の子は、そのスレッドだけを止める (親のほかのスレッドは止めない) */
	int suspended = 0;
	if (idle && s->vshared)
		suspended = s->vthread && SuspendThread(s->vthread) != (DWORD)-1 ? 2 : 0;
	else if (idle && s->proc)
		suspended = nt_suspend(s->proc) >= 0;
	/* 止めている間にトレーサーに止まれば、レジスタはスレッドの CONTEXT (ptrace_state) */
	s->idle_stop = suspended != 0;
	/* 付けられたばかり (PTRACE_ATTACH の SIGSTOP など): 止まる前に /proc/<pid>/auxv を入れる (デバッガが PIE の
	 * 読み込み先を知る) */
	if (!s->auxv_done) {
		long long q = S(__lkl__NR_host_task_ptrace, LKL_PTRACE_QUERY, 0, 0, 0);
		if (q >= 0 && (q & LKL_PTRACE_TRACED))
			ptrace_auxv(s);
	}
	int got = 0, dead = 0;
	for (;;) {
		uint32_t h = sh->sig_head, t = __atomic_load_n(&sh->sig_tail, __ATOMIC_ACQUIRE);
		if (h - t >= LKP_SIGQ)
			break; /* 残りは ydkproc がキューを読んでから */
		struct lkp_sig *q = &sh->sigq[h % LKP_SIGQ];
		long long r = S(__lkl__NR_host_task_get_signal, (long long)q->info, 0, 0, 0);
		if (r == -LX_ESRCH) {
			dead = 1;
			break;
		}
		if (r <= 0)
			break;
		q->sig = (int32_t)r;
		__atomic_store_n(&sh->sig_head, h + 1, __ATOMIC_RELEASE);
		got++;
	}
	s->idle_stop = 0;
	if (suspended && !dead) {
		/* トレーサーが PTRACE_SINGLESTEP で続けた: 止めてあるスレッドに TF を立て、1 命令の後のトラップ (SIGTRAP) を
		 * ydkproc の例外の道でトレーサーに知らせる。syscall の中や例外で止まったときは ydkproc が自分で立てる */
		ptrace_refresh(s);
		DWORD wtid = s->sh->wtid;
		HANDLE th = (sh->ptrace & LKL_PTRACE_STEP) && wtid
				    ? OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, wtid)
				    : NULL;
		if (th && GetProcessIdOfThread(th) == GetProcessId(s->proc)) {
			CONTEXT c;
			c.ContextFlags = CONTEXT_CONTROL;
			if (GetThreadContext(th, &c)) {
				c.EFlags |= 0x100;
				SetThreadContext(th, &c);
			}
		}
		if (th)
			CloseHandle(th);
	}
	if (suspended == 2)
		ResumeThread(s->vthread);
	else if (suspended)
		nt_resume(s->proc);
	if (dead) {
		if (lkr_verbose)
			lkr_log("tid %ld: シグナルで終わりました", s->tid);
		task_died(s);
		return -1;
	}
	/* ptrace で止まっていたら、トレーサーが PTRACE_SYSCALL などで続けた。syscall を報告するかをスロットに書く */
	ptrace_refresh(s);
	if (got && idle)
		SetEvent(s->sig);
	return got;
}

/* LKP_REQ_SIGINIT: このタスクのシグナルの処理方法 (1〜64) とマスクをスロットに書く (lkp.h) */
static long long sig_init_request(struct server *s)
{
	uint64_t *d = lkp_data(s->sh);
	for (int i = 1; i <= 64; i++) {
		uint64_t l[3] = {0, 0, 0}; /* LKL の struct sigaction (handler、flags、mask。sa_restorer は無い) */
		long long r = S(__lkl__NR_rt_sigaction, i, 0, (long long)l, 8);
		uint64_t *o = d + (i - 1) * 4;
		o[0] = (uint64_t)r;
		o[1] = l[0];
		o[2] = l[1];
		o[3] = l[2];
	}
	uint64_t m = 0;
	long long r = S(__lkl__NR_rt_sigprocmask, 0 /* SIG_BLOCK */, 0, (long long)&m, 8);
	d[LKP_SIGINIT_MASK] = m;
	return r < 0 ? r : 0;
}

/* ydkd の側の都合でタスクを終わらせる。ydkproc を終わらせ、exit_group で終える
 * (LKL がグループの終了にしていればその終了状態が優先される) */
static void kill_task(struct server *s, int code)
{
	__atomic_store_n(&s->dead, 1, __ATOMIC_SEQ_CST);
	stop_ydkproc(s, 128 + 9);
	S(__lkl__NR_exit_group, code, 0, 0, 0);
	server_broadcast(s); /* 親に SIGCHLD */
}

/*
 * ydkproc が、既定の動作が終了のシグナルを受けた (例外、ハンドラの無い同期のシグナルなど)。
 * 既定の動作にして自分に送り、host_task_get_signal でそのシグナルによる終了にする
 * (core を吐くシグナルも、終了状態は Linux と同じくシグナルによる終了になる。ブロックと無視を外して既定の動作にするのは
 * Linux の force_sig_info と同じ)。code が 0 でなければ、その si_code と番地 addr の siginfo で送る (例外のもの。
 * トレーサーの PTRACE_GETSIGINFO に見える)。
 * トレースされたタスクは、送ったシグナルで LKL の中でトレーサーに止まる (signal-delivery-stop)。トレーサーがシグナルを
 * 消すか、ハンドラのあるシグナルに替えたら終わらない。cont なら 0 を返し (ydkproc は例外の次から続け、替えたシグナルは
 * キューに入れてあるので配送する)、そうでなければ今まで通り終わらせる。終わらせたら -1。
 * keep (cont と一緒) は、ハンドラのある例外のシグナルをトレースされたタスクに送るとき: 処理方法を変えずに送り、
 * トレーサーに止まった後で配送するもの (トレーサーが替えたものも) をキューに入れる (Linux の force_sig_fault で、
 * ハンドラがあってブロックされていないとき。ydkproc が sig_handled で確かめてある)
 */
static int sig_exit(struct server *s, int sig, int code, unsigned long long addr, int cont, int keep)
{
	struct lkp_slot *sh = s->sh;
	if (sig >= 1 && sig <= 64) {
		struct {
			u64 handler, flags, mask;
		} dfl = {0, 0, 0};
		u64 m = SIGB(sig);
		if (!keep) {
			S(__lkl__NR_rt_sigaction, sig, (long long)&dfl, 0, 8);
			S(__lkl__NR_rt_sigprocmask, 1 /* SIG_UNBLOCK */, (long long)&m, 0, 8);
		}
		long long pid = S(__lkl__NR_getpid, 0, 0, 0, 0);
		uint8_t info[128] = {0};
		memcpy(info, &sig, 4);
		memcpy(info + 8, &code, 4);
		memcpy(info + 16, &addr, 8);
		if (!code || S(__lkl__NR_rt_tgsigqueueinfo, pid, s->vtid, sig, (long long)info) < 0)
			S(__lkl__NR_tgkill, pid, s->vtid, sig, 0);
		for (int i = 0; i < 64; i++) {
			/* トレーサーが替えたシグナル (ハンドラがあり、LKL が返してくるもの) は、ydkproc が配送するようにキューに入れる */
			uint32_t h = sh->sig_head, t = __atomic_load_n(&sh->sig_tail, __ATOMIC_ACQUIRE);
			struct lkp_sig *q = cont && h - t < LKP_SIGQ ? &sh->sigq[h % LKP_SIGQ] : NULL;
			uint8_t junk[128];
			long long r = S(__lkl__NR_host_task_get_signal, (long long)(q ? q->info : junk), 0, 0, 0);
			if (r == -LX_ESRCH) {
				task_died(s);
				return -1;
			}
			if (r <= 0)
				break;
			if (q) {
				q->sig = (int32_t)r;
				__atomic_store_n(&sh->sig_head, h + 1, __ATOMIC_RELEASE);
			}
		}
		if (cont) {
			/* トレーサーがシグナルを消した (Linux ではタスクは例外の命令の次から続く。int3 なら次の命令) */
			if (lkr_verbose)
				lkr_log("tid %ld: トレーサーがシグナル %d を消したので続けます", s->tid, sig);
			ptrace_refresh(s);
			return 0;
		}
	}
	kill_task(s, (128 + sig) & 0xff); /* 終わらなかった (トレーサーがシグナルを消した。cont でない呼び出し) */
	return -1;
}

/* execve: ハンドラを SIG_DFL に戻す (無視はそのまま) */
static void reset_handlers(void)
{
	struct {
		u64 handler, flags, mask;
	} a, dfl = {0, 0, 0};
	/* Linux の flush_signal_handlers と同じく、ハンドラは SIG_DFL に (SIG_IGN はそのまま)、flags と mask はどれも 0 にする。
	 * 前は SIG_DFL や SIG_IGN の flags を残していて、SA_SIGINFO 付きの SIG_DFL が exec をまたいだ (Chrome の zygote の
	 * 子が「Existing signal handler when trying to install SIGSYS」と出した) */
	for (int sig = 1; sig <= 64; sig++) {
		if (sig == 9 || sig == 19)
			continue;
		if (S(__lkl__NR_rt_sigaction, sig, 0, (long long)&a, 8) != 0)
			continue;
		if (a.handler > 1) {
			S(__lkl__NR_rt_sigaction, sig, (long long)&dfl, 0, 8);
		} else if (a.flags || a.mask) {
			typeof(a) keep = {a.handler, 0, 0};
			S(__lkl__NR_rt_sigaction, sig, (long long)&keep, 0, 8);
		}
	}
}

/*
 * 要求を待つ。0: 要求が来た、-1: ydkproc が終わった、1: シグナルを見直す (知らされた)、2: 見直す (1 秒経った)。
 *
 * 保留中のシグナルは LKL が知らせる (signal_wake_up。patches/lkl/0018) ので、時間切れは知らせの漏れへの備え。
 * 前は 10ms ごとに全部のサーバースレッドが起きて LKL に聞いていた (Firefox の数百のスレッドで、何もしていなくても
 * ydkd がコア 1 つ近くを使った)。
 * spin: 応答を返した直後だけ回して待つ (ydkproc はすぐ次の syscall を出すことが多い)。見直しから戻ったときは回さない。
 * 時間切れはスロットごとにずらす: 一緒に作ったスレッド (スレッドプール) が同時に眠ると、1 秒ごとにそろって LKL の
 * CPU を待ち、その間は走っているタスクに数えられるので、負荷 (5 秒ごとに数える) が跳ねた
 */
#define SRV_FALLBACK_MS 1000
static int srv_wait(struct server *s, uint32_t want, int spin)
{
	struct lkp_slot *sh = s->sh;
	DWORD fallback = SRV_FALLBACK_MS + (s->idx % 16) * 47;
	uint64_t t0 = __rdtsc(), cycles = spin == 2 ? LKP_SPIN_LONG : LKP_SPIN_CYCLES;
	if (!spin)
		goto sleep;
	for (;;) {
		/* lkp_wait と同じく、初めの LKP_SPIN_TIGHT は _mm_pause を挟まない */
		for (int i = 0; i < 16; i++)
			if (__atomic_load_n(&sh->req_seq, __ATOMIC_ACQUIRE) == want)
				return 0;
		if (s->sigcheck)
			return 1;
		uint64_t dt = __rdtsc() - t0;
		if (dt > cycles)
			goto sleep;
		if (dt > LKP_SPIN_TIGHT)
			_mm_pause();
	}
sleep:
	for (;;) {
		__atomic_store_n(&sh->srv_waiting, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&sh->req_seq, __ATOMIC_SEQ_CST) == want) {
			__atomic_store_n(&sh->srv_waiting, 0, __ATOMIC_SEQ_CST);
			return 0;
		}
		HANDLE hs[2] = {s->req, s->proc};
		DWORD r = s->sigcheck ? WAIT_OBJECT_0 : WaitForMultipleObjects(2, hs, FALSE, fallback);
		__atomic_store_n(&sh->srv_waiting, 0, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&sh->req_seq, __ATOMIC_SEQ_CST) == want)
			return 0;
		if (r == WAIT_OBJECT_0 + 1)
			return -1;
		if (s->sigcheck)
			return 1;
		if (r == WAIT_TIMEOUT)
			return 2;
		/* 要求の無いまま起こされた: ydkproc がこのスレッドを futex の待ちから起こした (lk_thread_poke) か、前の知らせの残り。
		 * 起きたスレッドはすぐ syscall を出すことが多いので、少し回って待つ */
		for (uint64_t t1 = __rdtsc(); __rdtsc() - t1 < LKP_SPIN_CYCLES;) {
			if (__atomic_load_n(&sh->req_seq, __ATOMIC_ACQUIRE) == want)
				return 0;
			if (s->sigcheck)
				return 1;
			_mm_pause();
		}
	}
}

static int is_kill(long long nr)
{
	return nr == __lkl__NR_kill || nr == __lkl__NR_tkill || nr == __lkl__NR_tgkill ||
	       nr == __lkl__NR_rt_sigqueueinfo || nr == __lkl__NR_rt_tgsigqueueinfo || nr == __lkl__NR_pidfd_send_signal;
}

/*
 * syscall の中で LKL が自分 (のプロセス) にシグナルを送ることがあるか。O_ASYNC の SIGIO (write で相手の fd が
 * 読めるようになる)、F_SETOWN の SIGURG、RLIMIT_FSIZE の SIGXFSZ。Linux はそれを syscall から戻る前に配送する
 * ので、どれかを使ったプロセスがあれば、それからは毎回の syscall の後で保留中のシグナルを見る (見るのは
 * LKL の syscall 1回分かかるので、使っていなければ見ない)
 */
static volatile int async_signals;

/*
 * 書き込みが途中までで終わった (読み手が閉じたパイプやソケット: LKL は書けた分を返して SIGPIPE を保留する。
 * RLIMIT_FSIZE の SIGXFSZ も)。Linux はそのシグナルを syscall から戻る前に配るので、見に行く (見ないと、次の
 * write の EPIPE の SIGPIPE とまとまって1回になる)
 */
static int short_write(struct server *s, long long nr, const long long *a, long long r)
{
	if (r < 0)
		return 0;
	switch (nr) {
	case __lkl__NR_write:
	case __lkl__NR_sendto:
	case __lkl__NR_pwrite64:
		return r < a[2];
	case __lkl__NR_writev:
	case __lkl__NR_pwritev: {
		if ((u64)a[2] > 1024 || !slot_has(s, (u64)a[1], (u64)a[2] * 16))
			return 0;
		const struct { u64 base, len; } *v = (const void *)a[1];
		u64 n = 0;
		for (long long i = 0; i < a[2]; i++)
			n += v[i].len;
		return (u64)r < n;
	}
	}
	return 0;
}

/* 眠るかもしれない syscall (シグナルで中断されるもの) */
static int may_block(long long nr)
{
	switch (nr) {
	case __lkl__NR_rt_sigsuspend: case __lkl__NR_ppoll: case __lkl__NR_pselect6: case __lkl__NR_epoll_pwait:
	case __lkl__NR_epoll_pwait2: case __lkl__NR_nanosleep: case __lkl__NR_clock_nanosleep: case __lkl__NR_read:
	case __lkl__NR_readv: case __lkl__NR_write: case __lkl__NR_writev: case __lkl__NR_recvfrom:
	case __lkl__NR_recvmsg: case __lkl__NR_recvmmsg: case __lkl__NR_sendto: case __lkl__NR_sendmsg:
	case __lkl__NR_sendmmsg: case __lkl__NR_accept4: case __lkl__NR_connect: case __lkl__NR_wait4:
	case __lkl__NR_waitid: case __lkl__NR_msgrcv: case __lkl__NR_msgsnd: case __lkl__NR_semtimedop:
	case __lkl__NR_rt_sigtimedwait: case __lkl__NR_futex: case __lkl__NR_flock: case __lkl__NR_fcntl:
	case __lkl__NR_openat: case __lkl__NR_splice: case __lkl__NR_tee: case __lkl__NR_sendfile:
	case __lkl__NR_mq_timedreceive: case __lkl__NR_mq_timedsend:
		return 1;
	}
	return 0;
}

/*
 * ydkproc がまだ読んでいないシグナルを LKL のタスクに戻す。ydkd は ydkproc が syscall の外にいると見てシグナルを
 * キューに取り出すが、その直後に ydkproc が眠る syscall (pause など) を出すと、LKL にはもうシグナルが無いので
 * 眠ったままになる (キューのシグナルは syscall の外でしか配られない)。眠るかもしれない syscall の前に、キューに
 * 残っているものを自分あての rt_tgsigqueueinfo で戻す (LKL がその syscall を中断し、後でまた取り出す)。
 * ydkproc のスレッドは応答を待っているので、キューを読み進めることはない
 */
static void sig_requeue(struct server *s)
{
	struct lkp_slot *sh = s->sh;
	uint32_t t = __atomic_load_n(&sh->sig_tail, __ATOMIC_ACQUIRE), h = sh->sig_head;
	if (h == t)
		return;
	if (h - t > LKP_SIGQ) {
		/* ydkproc が head / tail を書き換えた (キューより多くは入らない)。約 2^32 回回らないように、戻さずに捨てる */
		__atomic_store_n(&sh->sig_head, t, __ATOMIC_RELEASE);
		return;
	}
	long long tgid = S(__lkl__NR_getpid, 0, 0, 0, 0), tid = S(__lkl__NR_gettid, 0, 0, 0, 0);
	for (uint32_t i = t; i != h; i++) {
		struct lkp_sig *q = &sh->sigq[i % LKP_SIGQ];
		S(__lkl__NR_rt_tgsigqueueinfo, tgid, tid, q->sig, (long long)q->info);
	}
	__atomic_store_n(&sh->sig_head, t, __ATOMIC_RELEASE);
	if (lkr_verbose)
		lkr_log("tid %ld: 読まれていないシグナル %u 個を LKL に戻しました", s->tid, h - t);
}

/*
 * /dev/fuse の read / write。fuse のデバイスは要求と応答をユーザーのページを固定して (get_user_pages) コピーするが、
 * LKL のホストのタスクには mm が無く、受け渡し領域のページも LKL のものではないので EFAULT になる。fuse のデバイスの
 * splice はカーネルのページだけを使うので、パイプを挟んで splice で読み書きする (パイプは呼ぶたびに作って閉じる)。
 * /dev/fuse を開いたプロセスがあるまでは何もしない。返り値: 扱ったら 1 (*r に結果)
 */
static volatile int fuse_used;

static int is_fuse_fd(long long fd)
{
	u8 stx[256];
	if (S6(__lkl__NR_statx, fd, (long long)"", LKL_AT_EMPTY_PATH, 0x2 /* STATX_MODE */, (long long)stx, 0) < 0)
		return 0;
	u16 mode = *(u16 *)(stx + 0x1c);
	return (mode & 0170000) == 0020000 && *(u32 *)(stx + 0x80) == 10 && *(u32 *)(stx + 0x84) == 229;
}

static int fuse_rw(struct server *s, long long nr, const long long *a, long long *r)
{
	if (!fuse_used || (nr != __lkl__NR_read && nr != __lkl__NR_readv && nr != __lkl__NR_write &&
			   nr != __lkl__NR_writev) || !is_fuse_fd(a[0]))
		return 0;
	int wr = nr == __lkl__NR_write || nr == __lkl__NR_writev, iov = nr == __lkl__NR_readv || nr == __lkl__NR_writev;
	u64 n = (u64)a[2];
	if (iov) {
		/* iovec は ydkd が読むので先に確かめる (UIO_MAXIOV は 1024) */
		if ((u64)a[2] > 1024) {
			*r = -LX_EINVAL;
			return 1;
		}
		if (!slot_has(s, (u64)a[1], (u64)a[2] * 16)) {
			*r = -LX_EFAULT;
			return 1;
		}
		const struct { u64 base, len; } *v = (const void *)a[1];
		n = 0;
		for (long long i = 0; i < a[2]; i++)
			n += v[i].len;
	}
	int p[2];
	long long e = S(__lkl__NR_pipe2, (long long)p, 02000000 /* O_CLOEXEC */, 0, 0);
	if (e < 0) {
		*r = e;
		return 1;
	}
	/* カーネルは /dev/fuse の read に「見出し + max_write」以上の大きさを求め、splice ではパイプの空きで切る。libfuse3 は
	 * max_write が 1MB なので、パイプは 2MB にする (pipe-max-size は boot.c が 2MB にしている。一般ユーザーもここまで
	 * 作れる)。1MB のパイプでは最初の INIT の read から EINVAL になり、sshfs が動かなかった */
	long long cap = S(__lkl__NR_fcntl, p[1], 1031 /* F_SETPIPE_SZ */, 2 << 20, 0);
	if (cap < 0)
		cap = S(__lkl__NR_fcntl, p[1], 1031, 1 << 20, 0);
	if (cap < 0)
		cap = 65536;
	if (n > (u64)cap)
		n = (u64)cap; /* 1回の要求と応答は「見出し + 1MB」に収まる */
	if (wr) {
		/* 応答を全部パイプに入れてから、まとめて渡す (fuse は1回の write を1つの応答として読む) */
		e = iov ? SC(s, __lkl__NR_writev, p[1], a[1], a[2], 0) : SC(s, __lkl__NR_write, p[1], a[1], (long long)n, 0);
		*r = e < 0 ? e : S6(__lkl__NR_splice, p[0], 0, a[0], 0, e, 0);
	} else {
		e = S6(__lkl__NR_splice, a[0], 0, p[1], 0, (long long)n, 0);
		*r = e <= 0 ? e : iov ? SC(s, __lkl__NR_readv, p[0], a[1], a[2], 0) : SC(s, __lkl__NR_read, p[0], a[1], e, 0);
	}
	S(__lkl__NR_close, p[0], 0, 0, 0);
	S(__lkl__NR_close, p[1], 0, 0, 0);
	return 1;
}

static void note_async_signals(long long nr, const long long *a, long long r)
{
	if (r < 0 || async_signals)
		return;
	switch (nr) {
	case __lkl__NR_fcntl:
		if ((a[1] == 4 /* F_SETFL */ && (a[2] & 020000 /* O_ASYNC */)) || a[1] == 8 /* F_SETOWN */ ||
		    a[1] == 10 /* F_SETSIG */ || a[1] == 15 /* F_SETOWN_EX */)
			async_signals = 1;
		break;
	case __lkl__NR_ioctl:
		if (a[1] == 0x5452 /* FIOASYNC */ || a[1] == 0x8901 /* FIOSETOWN */ || a[1] == 0x8902 /* SIOCSPGRP */)
			async_signals = 1;
		break;
	case __lkl__NR_prlimit64:
		if (a[1] == 1 /* RLIMIT_FSIZE */ && a[2])
			async_signals = 1;
		break;
	}
}

/* --- サーバースレッド ------------------------------------------------------- */
static DWORD WINAPI server_thread(void *arg)
{
	struct server *s = arg;
	struct lkp_slot *sh = s->sh;

	TT(120);
	long long tid = S(__lkl__NR_host_task_clone, s->from, s->clone_flags, 0, 0);
	TT(121);
	if (tid >= 0 && s->exec) {
		/* 最初のプロセス: 自分のセッションとプロセスグループを持たせる (host0 のものは 0)。
		 * pty なら fd 0 (従側) を制御端末にする。パイプなら Ctrl-C の SIGINT はこのプロセスグループに送る */
		S(__lkl__NR_setsid, 0, 0, 0, 0);
		if (s->ctty) {
			long long r = S(__lkl__NR_ioctl, 0, 0x540e /* TIOCSCTTY */, 0, 0);
			if (r < 0)
				lkr_log("制御端末にできません (%lld)", r);
		}
		struct server_cred *c = s->cred;
		if (c) {
			/* 補助グループ、gid、uid の順 (uid を変えると前の2つは変えられない) */
			if (S(__lkl__NR_setgroups, c->ngroups, (long long)c->groups, 0, 0) < 0 ||
			    S(__lkl__NR_setresgid, c->gid, c->gid, c->gid, 0) < 0 ||
			    S(__lkl__NR_setresuid, c->uid, c->uid, c->uid, 0) < 0)
				lkr_log("uid %d / gid %d にできません", c->uid, c->gid);
			if (c->cwd[0] && S(__lkl__NR_chdir, (long long)c->cwd, 0, 0, 0) < 0)
				S(__lkl__NR_chdir, (long long)"/", 0, 0, 0);
		}
		/* 最初のプログラムも execve と同じく LKL に開かせて持たせ (patches/lkl/0026)、資格情報を計算する (ydk.exe -u で
		 * setuid のプログラムなど)。失敗して戻ることが無いので、すぐ確定してプロセスの実行ファイルにする。開けなければ、
		 * ydkproc が名前で開こうとして失敗を伝える */
		long long sec = S(__lkl__NR_host_task_exec_file, LKL_EXEC_FILE_OPEN, LKL_AT_FDCWD, (long long)s->exe, 0);
		if (sec >= 0) {
			/* ELF のインタプリタも持たせる (patches/lkl/0026)。確かめに失敗しても ydkproc が名前で開いて伝える */
			u8 eh[64];
			if (exec_read(eh, sizeof eh, 0) == (long long)sizeof eh && !memcmp(eh, "\177ELF", 4))
				check_phdrs(eh);
			sec = S(__lkl__NR_host_task_exec_creds, 0, -1, 0, 0);
		}
		sh->secure = sec > 0;
		S(__lkl__NR_host_task_exec_creds, 0, -1, sec >= 0 ? LKL_EXEC_CREDS_DONE : LKL_EXEC_CREDS_REVERT, 0);
		close_cloexec();
		if (sec >= 0)
			exec_fd_give(s);
		set_comm(s);
	} else if (tid >= 0) {
		/* fork / スレッド: 名前は親のもの (do_fork が親の comm をコピーした。host_task_clone では hostN になる) */
		set_comm(s);
	}
	/* tid は初期の pid 名前空間のもの (patches/lkl/0009)。ydkproc にはタスクが自分の名前空間で見る tid を渡す */
	s->tid = (long)tid;
	/* tid が入るまでに届いたシグナルは、LKL の知らせ (signal_wake_up) がこのサーバーを見つけられなかった。最初に見直す */
	s->sigcheck = 1;
	if (tid >= 0) {
		s->pid = (long)S(__lkl__NR_host_task_pid, tid, 2, 0, 0);
		s->vtid = (long)S(__lkl__NR_gettid, 0, 0, 0, 0);
	}
	sh->tid = (int32_t)s->vtid;
	sh->wtid = 0; /* ydkproc のスレッドが書く (lk_thread_owner) */
	sh->regs_at = 0; /* 使い回したスロットに前のスレッドの値 (exit で下ろさないまま終わった) を残さない */
	sh->native_wait = 0;
	int is_thread = (s->clone_flags & LKL_CLONE_THREAD) != 0;
	TT(122);
	__atomic_store_n(&s->started, 1, __ATOMIC_RELEASE);
	SetEvent(s->ready);
	if (tid < 0) {
		/* -ERESTARTNOINTR (親にシグナルが保留中) はふつうに起きる。親がシグナルを処理してからやり直す。
		 * -EPERM (ケーパビリティの無いプロセスの名前空間付きの clone。stress-ng の clone) は Linux と同じ結果で、出さない */
		if (tid != -513 && tid != -1)
			lkr_log("host_task_clone(%ld, 0x%lx) に失敗しました (%lld)", s->from, s->clone_flags, tid);
		SetEvent(s->done); /* 呼んだ側 (do_fork など) が待って解放する */
		return 1;
	}
	/* go を少し回って待ち (スレッドなら親のサーバーがすぐ server_go する)、来なければ眠る */
	for (uint64_t t0 = __rdtsc(); !__atomic_load_n(&s->go_set, __ATOMIC_ACQUIRE) && __rdtsc() - t0 < LKP_SPIN_CYCLES;)
		_mm_pause();
	while (!__atomic_load_n(&s->go_set, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&s->go_sleeping, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&s->go_set, __ATOMIC_SEQ_CST))
			break;
		HANDLE hs[2] = {s->go, s->prego};
		if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0)
			break;
		/* ptrace で付けられた fork の子: ydkproc ができる前に止まる (親の fork はトレーサー次第で後になる) */
		if (!s->dead && sig_pending_now())
			sig_fetch(s, 0);
	}
	__atomic_store_n(&s->go_sleeping, 0, __ATOMIC_SEQ_CST);
	TT(123);
	/* ydkproc の終わりの見張り (server_go の注釈)。要求を受ける前なので、syscall の途中で終わったものは必ず見つかる */
	if (s->proc && !s->wait)
		attach(s, s->proc);
	if (s->dead) {
		/* 止まっている間にシグナルで終わった。このスレッドはまだ動き出しておらず、監視スレッドがいないので robust list を
		 * たどらせない (同じプロセスのほかのスレッドのサーバーがたどらせる) */
		stop_ydkproc_robust(s, 128 + 9, 0);
		goto out;
	}
	if (!s->proc) {
		/* fork / clone が ydkproc の側で失敗したか、親が FORK_DONE の前に終わった (out の do_fork_done)。スレッドなら
		 * exit (exit_group はプロセスを終わらせる)。複製された ydkproc が残っていても ydkd は pid を知らないので、
		 * orphaned を立てて起こし、自分で終わらせる (ydkproc の rpc.c) */
		__atomic_store_n(&sh->orphaned, 1, __ATOMIC_SEQ_CST);
		SetEvent(s->resp);
		S(is_thread ? __lkl__NR_exit : __lkl__NR_exit_group, 0, 0, 0, 0);
		goto out;
	}
	if (!s->exec) {
		/* ptrace で自動で付けられた子 (PTRACE_O_TRACEFORK など) は、SIGSTOP (か PTRACE_SEIZE の停止) で
		 * 止まってから動く。止まっている間は ydkproc も止める */
		ptrace_refresh(s);
		if ((sh->ptrace & LKL_PTRACE_TRACED) && sig_pending_now() && sig_fetch(s, 1) < 0)
			goto out;
	}

	/* スレッドの最初の要求は、ydkproc が Windows のスレッドを作って動き出してから来る (60〜100µs)。長めに回して待つ */
	for (uint32_t seq = 1, spin = is_thread ? 2 : 1;;) {
		if (s->die)
			goto die;
		int w = srv_wait(s, seq, spin);
		/* 最初の要求の前のシグナルの見直し (上の sigcheck) で戻ったときは、回るのをやめない。前はここで眠り、スレッドの
		 * 最初の syscall が起こされるのを待っていた (pthread の create + join で 1 回 5µs ほど) */
		if (!(w == 1 && seq == 1))
			spin = 0;
		if (w > 0) {
			/* ydkproc は syscall の外にいる。保留中のシグナルがあればキューに入れて知らせる */
			s->sigcheck = 0;
			if (s->die)
				goto die;
			int g = sig_fetch(s, 1);
			if (g > 0 && w == 2) {
				/* LKL の知らせ (signal_wake_up) が漏れた。起きないはずなので、-v が無くても (多すぎない数) 出す */
				static volatile LONG missed;
				if (InterlockedIncrement(&missed) <= 20 || lkr_verbose)
					lkr_log("tid %lld: 知らせの無かったシグナルを時間切れで見つけました", tid);
			}
			if (g < 0)
				break; /* タスクはシグナルで終わった */
			continue;
		}
		if (w < 0) {
			/* ydkproc が終わった (強制終了など)。exit / execve を通らずに消えたので、-v が無くても出す
			 * (ただし ydkd 自身が止めたとき (SIGKILL の 137) は出さない) */
			{
				DWORD ec = 0;
				GetExitCodeProcess(s->proc, &ec);
				if (lkr_verbose || ec != 128 + 9)
					lkr_log("tid %lld (%s): ydkproc が syscall の外で終わりました (終了コード 0x%lx)", tid,
						s->exe, (unsigned long)ec);
			}
			/* タスクがもう終わっていれば (task_died の後) LKL を呼ばない (ホストタスクの無いスレッドから呼ぶと、LKL が
			 * host0 のスレッドを作り、exit_group が host0 に SIGKILL を残す) */
			if (!__atomic_exchange_n(&s->dead, 1, __ATOMIC_SEQ_CST)) {
				S(__lkl__NR_exit_group, 128 + 9, 0, 0, 0);
				server_broadcast(s);
			}
			break; /* fork の途中の子は out で終わらせる */
		}
		TT(100);
		long long nr = sh->nr;
		long long a[6], r;
		memcpy(a, sh->args, sizeof a);
		/* ydkproc の番地のまま渡す ioctl (src/lkp.h)。それ以外はいつもの ioctl と同じ */
		int direct = nr == LKP_REQ_IOCTL_DIRECT;
		if (direct)
			nr = __lkl__NR_ioctl;
		if (nr == LKP_REQ_FORK || nr == LKP_REQ_CLONE_THREAD) {
			if (commit_low(0, "新しいプロセスとスレッドを作りません (EAGAIN)"))
				r = -LX_EAGAIN;
			else
				r = nr == LKP_REQ_FORK ? do_fork(s, (unsigned long long)a[0]) : do_clone_thread(s);
			/* 親にシグナルが保留されていると LKL の copy_process は -ERESTARTNOINTR を返す (Linux はシグナルを
			 * 配送してからやり直す)。いつもの syscall と同じくシグナルを取り出し、ydkproc に配送させる */
			if (sig_is_restart(r) || s->sigcheck) {
				s->sigcheck = 0;
				if (sig_fetch(s, 0) < 0)
					break;
			}
		} else if (nr == LKP_REQ_FORK_DONE) {
			r = do_fork_done(s, (DWORD)a[0], a[1] == 1, (DWORD)a[2]);
		} else if (nr == LKP_REQ_EXECVE) {
			r = do_execve(s, seq, a[0], (int)a[1], (int)a[2], a[3]);
			if (r == 3)
				break; /* execve の後、トレーサーに止まっている間にタスクが終わった (応答は送ってある) */
			if (r == 1 || r == 2) {
				if (lkr_verbose)
					lkr_log("tid %lld: execve %s%s", tid, s->exe, r == 2 ? " (スロットを作り直しました)" : "");
				if (r == 2) {
					sh = s->sh; /* 新しいスロット。要求の番号は 0 から */
					seq = 1;
				} else {
					seq++;
				}
				spin = 1;
				continue; /* 応答は送った */
			}
		} else if (nr == LKP_REQ_SHM) {
			r = shm_request(s, a);
		} else if (nr == LKP_REQ_SECCOMP) {
			r = seccomp_may(s, a[0] == 1);
		} else if (nr == LKP_REQ_SCAN) {
			r = scan_request(s, a);
		} else if (nr == LKP_REQ_DXG_EVENT) {
			r = dxg_event_request(s, a);
		} else if (nr == LKP_REQ_DXG_SHARE) {
			r = dxg_share_request(s, a);
		} else if (nr == LKP_REQ_DEBUG) {
			r = debug_request(s, a);
		} else if (nr == LKP_REQ_SIGINIT) {
			r = sig_init_request(s);
		} else if (nr == LKP_REQ_PTRACE) {
			r = ptrace_report(s, a);
			if (s->die)
				goto die;
			/* execve の停止は、古いトレーサーへの SIGTRAP の signal-delivery-stop まで (ydkproc はレジスタを持って待っている) */
			if (r >= 0 && ((r & LKL_PTRACE_FATAL) || (a[0] == LKL_PTRACE_REPORT_EXEC && sig_pending_now()))) {
				s->sigcheck = 0;
				if (sig_fetch(s, 0) < 0)
					break;
			}
		} else if (nr == LKP_REQ_FUTEX) {
			r = futex_request(s, a);
			if (s->die)
				goto die;
			/* シグナルで中断された (-ERESTARTSYS): いつもの syscall と同じく取り出す */
			if (sig_is_restart(r) || s->sigcheck) {
				s->sigcheck = 0;
				if (sig_fetch(s, 0) < 0)
					break;
			}
		} else if (nr == LKP_REQ_SIGEXIT) {
			/* a[1] が 1: 例外の道から (トレーサーがシグナルを消せば続けられる)。トレースされていなければ 1 を返し、ydkproc は
			 * いつもの形 (a[1] が 0) で終わり直す (親が終わりを知る前に区画を外すため。rpc.c の lk_sigexit) */
			int cont = a[1] == 1 || a[1] == 2, keep = a[1] == 2;
			long long pq = cont ? S(__lkl__NR_host_task_ptrace, LKL_PTRACE_QUERY, 0, 0, 0) : 0;
			if (cont && !(pq >= 0 && (pq & LKL_PTRACE_TRACED))) {
				r = 1;
			} else {
				if (lkr_verbose && !keep)
					lkr_log("tid %lld: シグナル %lld で終わります", tid, a[0]);
				if (sig_exit(s, (int)a[0], (int)a[2], (unsigned long long)a[3], cont, keep) < 0)
					break;
				r = 0;
			}
		} else if (nr < 0 || nr >= __lkl__NR_syscalls ||
			   (nr >= __lkl__NR_arch_specific_syscall && nr < __lkl__NR_arch_specific_syscall + 16 &&
			    nr != __lkl__NR_host_task_cputime) ||
			   nr == __lkl__NR_clone || nr == __lkl__NR_clone3 || nr == __lkl__NR_execve ||
			   nr == __lkl__NR_execveat || nr == __lkl__NR_set_tid_address ||
			   nr == __lkl__NR_set_robust_list || nr == __lkl__NR_rseq) {
			/* LKL だけの syscall (host_task_* など) は引数を ydkd のポインタとして信じて受け取るか、ほかのタスクを
			 * 操作するので、ydkproc には出させない (ydkd が自分で出す)。host_task_cputime は値だけを取り、自分の
			 * CPU 時間を知らせるもので、ydkproc が終わるときに出す。
			 * ydkproc が自分で扱い LKL に渡さないものも断る。clone は LKL が NULL の関数をスレッドで呼んで ydkd ごと
			 * 落ちる。set_tid_address などはポインタを覚えて後で使う作りで、ydkd が自分でタスクを終わらせるときは
			 * 範囲を限っていない (今の設定では使われないことを確かめたが、頼らない) */
			r = -LX_ENOSYS;
		} else {
			int exiting = nr == __lkl__NR_exit || nr == __lkl__NR_exit_group;
			if (exiting)
				__atomic_store_n(&s->dead, 1, __ATOMIC_SEQ_CST);
			if (nr == __lkl__NR_exit) {
				s->thread_exit = 1; /* スレッドの終了。ydkproc は続く (最後のスレッドは exit_group にしてくる) */
				/* ydkproc はスレッドの CPU 時間 (ns) を 2 つ目と 3 つ目の引数に載せてくる (lk_thread_exit_call。前は別の
				 * 往復の host_task_cputime だった。値はこのタスクのものにしか使われず、ydkproc が host_task_cputime で
				 * 知らせられるものと同じ) */
				if (a[1] > 0 || a[2] > 0)
					S(__lkl__NR_host_task_cputime, a[1], a[2], 0, 0);
				/* 4 つ目が 1 なら、ydkproc はスロットを使い回しに取っておく (kept_put) */
				s->keep_req = a[3] == 1;
			}
			if (sh->sig_head != __atomic_load_n(&sh->sig_tail, __ATOMIC_ACQUIRE) && may_block(nr)) {
				sig_requeue(s);
				s->sigcheck = 1; /* 中断されなかったときも、終わったら取り出し直す */
			}
			/* 写像に書いた内容を読む前に書き戻す。書き込める写像があるうちの F_SEAL_WRITE は EBUSY (shm.c) */
			long long pre = shm_file_active() ? shm_file_reading(nr, a) : 0;
			if (nr == __lkl__NR_umount2) {
				/* 終わったばかりのプロセスの写した区画と、残しておいた区画 (shm.c の FCACHE) は、ファイルを開いた
				 * まま持っている。プロセスが終わりきるのを待って片付ける */
				server_wait_exited(5000);
				shm_file_cache_flush();
			}
			/* O_DIRECT はそのまま渡す。LKL は読み書きをページキャッシュを通すものにする (patches/lkl/0022。
			 * 直接の入出力はユーザーのページを固定できず EFAULT になる) */
			/* ydkd が後で読むパスはコピーを渡す (ほかに ydkproc のポインタを取らない syscall だけ) */
			char path[LKP_PATH_MAX];
			int pi = nr == __lkl__NR_openat ? 1 : nr == __lkl__NR_truncate ? 0 : -1;
			if (pre < 0) {
				r = pre;
			} else if (pi >= 0 && (r = client_str(s, a[pi], path, sizeof path)) == 0) {
				a[pi] = (long long)path;
				r = lkl_syscall(nr, a);
			} else if (pi < 0 && !fuse_rw(s, nr, a, &r)) {
				TT(101);
				r = client_syscall(s, nr, a, direct);
				TT(102);
			}
			if (nr == __lkl__NR_openat && r >= 0 && !fuse_used) {
				size_t pl = strlen(path);
				if (pl >= 4 && !strcmp(path + pl - 4, "fuse"))
					fuse_used = 1;
			}
			if (nr == __lkl__NR_shmctl && ((int)a[1] & ~0x100) == 0 /* IPC_RMID */ && r == 0)
				shm_sysv_removed((long)a[0]);
			/* PTRACE_TRACEME: すぐにトレースされたことを ydkproc に知らせる (スロットの ptrace)。止まらずに例外を起こすことが
			 * あり (gdb の起動時の確かめ。TRACEME の直後に実行できないページへ ret する)、知らなければトレーサーに止まらずに
			 * ハンドラを呼んでいた */
			if (nr == __lkl__NR_ptrace && a[0] == 0 && r == 0)
				ptrace_refresh(s);
			/* ファイルの中身が変わったら MAP_SHARED の区画にもコピーする (shm.c) */
			if (r >= 0 && shm_file_active())
				shm_file_written(s, nr, a, r);
			/* 送り先 (終わったときは親) が syscall の外にいても、LKL が signal_wake_up で知らせる (patches/lkl/0018)。
			 * 前はここで全部のサーバースレッドを起こしていた (Firefox ではスレッドが終わるたびに数百) */
			if (!exiting && s->die)
				goto die; /* 別のスレッドの execve で中断された */
			/* 取り出すのは: 中断されたとき、kill の後 (自分に送ったかもしれない)、マスクを変えた後
			 * (保留中のものが配送できるようになったかもしれない)、EPIPE (SIGPIPE) */
			note_async_signals(nr, a, r);
			if (!exiting && (s->sigcheck || sig_is_restart(r) || r == -LX_EINTR || r == -LX_EPIPE ||
					 is_kill(nr) || nr == __lkl__NR_rt_sigprocmask || async_signals || short_write(s, nr, a, r))) {
				s->sigcheck = 0;
				if (sig_fetch(s, 0) < 0)
					break; /* タスクはシグナルで終わった */
			}
		}
		if (lkr_verbose >= 2)
			lkr_log("tid %lld: syscall %lld (0x%llx, 0x%llx, 0x%llx) = %lld", tid, nr,
				a[0], a[1], a[2], r);
		sh->ret = r;
		TT(103);
		lkp_post(&sh->resp_seq, seq, &sh->cli_waiting, s->resp);
		seq++;
		spin = 1;
		if (s->dead)
			break; /* ホストタスクは終わり、このスレッドは LKL のタスクを持たなくなった */
	}
out:
	/* fork の途中 (FORK と FORK_DONE の間。ydkproc は複製しているところ) でタスクがシグナルで終わったか ydkproc が
	 * 終わった。子のタスクは go を待っていて LKL に入らないので、SIGKILL を受けても終われず、残り続けて
	 * ydk --shutdown も終わらなかった。ydkproc の無い子として動かし、終わらせる。winpid が 0 なら do_fork_done は
	 * LKL を呼ばない (このスレッドはもうホストタスクを持たないことがある) */
	if (s->pending)
		do_fork_done(s, 0, 0, 0);
	sh->dead = 1;
	/* スレッドの終わりで、ydkproc がスロットを取っておくと知らせてきたら、同じ ydkproc の次のスレッドに使い回す。応答は送った後で、
	 * ydkproc の終わったスレッドが書くのは応答を読んだ印 (exit_ack) だけ。kept_take はそれを見てから渡す */
	if (s->keep_req && s->thread_exit && !s->die && !s->vshared && s->proc)
		kept_put(s);
	/* プロセスの終了なら、ydkproc は応答を受けてすぐ終わる。終わってからスロットを外す
	 * (スレッドの終了なら ydkproc は続いていて、そのスレッドがスロットを外す。親の ydkproc の中の vfork の子は、
	 * そのスレッドが応答か dead を見てスロットを外す。応答を返さずに終わったとき (シグナルで死んだなど) のために起こす) */
	if (s->vshared)
		stop_ydkproc(s, 255);
	else if (!s->thread_exit && s->proc && WaitForSingleObject(s->proc, 10000) != WAIT_OBJECT_0)
		TerminateProcess(s->proc, 255);
	server_release(s);
	return 0;
die:
	/* 同じプロセスの別のスレッドが execve した。タスクを終える (応答はしない。ydkproc は終わる) */
	if (lkr_verbose)
		lkr_log("tid %lld: execve でスレッドを終えます", tid);
	if (s->pending)
		do_fork_done(s, 0, 0, 0);
	__atomic_store_n(&s->dead, 1, __ATOMIC_SEQ_CST);
	S(__lkl__NR_exit, 0, 0, 0, 0);
	sh->dead = 1;
	server_release(s);
	return 0;
}

/*
 * サーバースレッドの作り置き。スレッドを作って動き出すまで (60µs ほど) を、スレッドの作成と fork のたびに待っていたので、
 * 終わったサーバースレッドを SPOOL_MAX 個まで眠らせておいて使い回す。渡すのは LKL のタスクを作る前 (host_task_clone は
 * 使い回したスレッドが要求の後に呼ぶ。資格情報、fd、名前空間はその時の親のもの)。LKL のホストタスクが結び付いたままの
 * スレッド (シグナルで死んだタスクなど) は使い回さずに終わらせる (hostsync_thread_has_task)。スレッドごとの状態は
 * ur_on など syscall ごとに戻すものだけ
 */
#define SPOOL_MAX 32
struct spool {
	struct spool *next;
	HANDLE evt;          /* job が来た (眠っているときだけ鳴らす) */
	struct server *volatile job;
	volatile LONG sleeping; /* evt で眠っている (server_launch が見る) */
};

/*
 * 仕事を終えたサーバースレッドが次の仕事を回って待つ長さ (TSC のサイクル。3GHz で約 100µs)。スレッドを作って終わらせる
 * プログラム (pthread の create + join をくり返すもの、スレッドプールの伸び縮み) では、終わったスレッドのサーバーが
 * 次の clone の仕事をすぐ受け取れる (眠っていると、起こされて動き出すまで 4µs ほどかかっていた)
 */
#define SPOOL_SPIN 300000ull
static SRWLOCK spool_lock = SRWLOCK_INIT;
static struct spool *spool_idle;
static int spool_n;

static DWORD WINAPI pool_thread(void *arg)
{
	struct spool *p = arg;
	for (;;) {
		server_thread(p->job); /* p->job はもう触らない (解放されているかもしれない) */
		if (hostsync_thread_has_task())
			break;
		/* 作り置きの補充は片付け役に任せる (jan_thread)。片付け役がいなければ自分で */
		if (__atomic_load_n(&prefab_n, __ATOMIC_RELAXED) < PREFAB_MAX && !jan_kick())
			prefab_fill();
		AcquireSRWLockExclusive(&spool_lock);
		int keep = spool_n < SPOOL_MAX;
		if (keep) {
			p->job = NULL;
			p->next = spool_idle;
			spool_idle = p;
			spool_n++;
		}
		ReleaseSRWLockExclusive(&spool_lock);
		if (!keep)
			break;
		/* 次の仕事を少し回って待ち、来なければ眠る。server_launch は job を書いてから sleeping を見るので、どちらかが
		 * 相手の書き込みを見る (lkp_post と同じ形) */
		struct server *j = NULL;
		for (uint64_t t0 = __rdtsc(); !(j = __atomic_load_n(&p->job, __ATOMIC_ACQUIRE)) && __rdtsc() - t0 < SPOOL_SPIN;)
			_mm_pause();
		while (!j) {
			__atomic_store_n(&p->sleeping, 1, __ATOMIC_SEQ_CST);
			if (!(j = __atomic_load_n(&p->job, __ATOMIC_SEQ_CST)) && WaitForSingleObject(p->evt, INFINITE) != WAIT_OBJECT_0)
				break;
			__atomic_store_n(&p->sleeping, 0, __ATOMIC_SEQ_CST);
			j = __atomic_load_n(&p->job, __ATOMIC_SEQ_CST); /* 前の知らせの残りで起きたなら NULL のまま (眠り直す) */
		}
		if (!j)
			break;
	}
	CloseHandle(p->evt);
	free(p);
	return 0;
}

/* サーバースレッドに s を渡して始めさせる (待たない)。渡せなければ負 (s はどのスレッドも触らない) */
static int server_launch(struct server *s, long from, unsigned long clone_flags, int exec)
{
	s->from = from;
	s->clone_flags = clone_flags;
	s->exec = exec;
	AcquireSRWLockExclusive(&spool_lock);
	struct spool *p = spool_idle;
	if (p) {
		spool_idle = p->next;
		spool_n--;
	}
	ReleaseSRWLockExclusive(&spool_lock);
	if (p) {
		__atomic_store_n(&p->job, s, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&p->sleeping, __ATOMIC_SEQ_CST)) {
			TT(130);
			SetEvent(p->evt);
		} else {
			TT(131);
		}
	} else {
		p = calloc(1, sizeof *p);
		if (p)
			p->evt = CreateEventA(NULL, FALSE, FALSE, NULL);
		if (!p || !p->evt) {
			free(p);
			return -LX_EAGAIN;
		}
		p->job = s;
		TT(132);
		/* LKL のカーネルのコードはこのスレッドのスタックで動くので、既定の大きさのままにする */
		HANDLE t = CreateThread(NULL, 0, pool_thread, p, 0, NULL);
		if (!t) {
			CloseHandle(p->evt);
			free(p);
			return -LX_EAGAIN;
		}
		CloseHandle(t);
	}
	return 0;
}

/* server_launch したタスクができるまで待つ。tid か負のエラー */
static long server_started(struct server *s)
{
	/* host_task_clone は 10〜40µs で済む。眠ると起こされるまでのほうが長いので、印を見て回って待つ */
	for (uint64_t t0 = __rdtsc(); __rdtsc() - t0 < LKP_SPIN_LONG;) {
		if (__atomic_load_n(&s->started, __ATOMIC_ACQUIRE))
			return s->tid;
		_mm_pause();
	}
	WaitForSingleObject(s->ready, INFINITE);
	return s->tid;
}

long server_start(struct server *s, long from, unsigned long clone_flags, int exec)
{
	int r = server_launch(s, from, clone_flags, exec);
	if (r < 0) {
		SetEvent(s->done); /* 呼んだ側は done を待って解放する */
		return r;
	}
	return server_started(s);
}
