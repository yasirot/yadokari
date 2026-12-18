/*
 * LKL のセマフォと mutex (lkl_host_ops.sem_* / mutex_*) を、LKL のホスト側 (tools/lkl/lib/nt-host.c) のものから
 * 差し替える。
 *
 * nt-host.c はどちらもカーネルのオブジェクト (CreateSemaphore、CreateMutex) で、待つときはすぐカーネルで眠る。
 * LKL の CPU は 1 つで、スレッドの間で受け渡す (arch/lkl/kernel/cpu.c の cpu.sem、threads.c の __switch_to のタスク
 * ごとの sched_sem)。受け取る側が眠っていると、Windows が起こすまでの数十 µs の間、LKL の CPU は誰も使わない。
 * ydkd は Linux のスレッド 1 つにサーバースレッドを 1 つ持つので、複数のプロセスが syscall を出すと受け渡しのたびに
 * これを待っていた (4 プロセスの getppid で合計が毎秒約 4 万回で頭打ち、パイプの往復 1 回に約 100µs)。
 * カーネルのオブジェクトをやめるだけ (回らない) では速くならず、効いたのは眠る前に回ること (internal/history/perf-log.md)。
 *
 * - セマフォと再帰しない mutex: 数を原子操作で増減し、無ければ回ってから WaitOnAddress で眠る。返すのは
 *   WakeByAddressSingle (待っているスレッドがいなければ syscall にならない)。nt-host.c と同じく、取ったのと別の
 *   スレッドが返してよい (再帰しない mutex はセマフォだった)
 * - 再帰する mutex: CRITICAL_SECTION (nt-host.c の Mutex と同じく持ち主のスレッドだけが返す)
 * どれも ydkd の中のスレッドの間だけで使う (ほかのプロセスとは共有しない)。
 *
 * 回るのは LKL のスレッド (idle、ksoftirqd など) も含めた全部。パイプの往復では、読む側が眠ると LKL の CPU が
 * idle (swapper) と idle_host_task に渡り、それが返すまで書く側は CPU を待つので、サーバースレッドだけが回っても
 * 速くならなかった。1 つのプロセスが syscall を回すだけのときは、回ると受け渡しが増えて 1 回 1µs ほどから 3µs ほどに
 * 遅くなる (fork した子の getppid。理由は調べ切っていない)。シェルの作業 (tests/perf/bench.sh) は同じか速い。
 *
 * 環境変数: YDK_NT_SYNC=1 で nt-host.c のもの (比べるとき)。YDK_SYNC_SPIN は回る長さ、YDK_SYNC_SPINNERS は
 * セマフォで同時に回るスレッドの数 (どちらも下の既定)
 */
#include <windows.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <x86intrin.h>
#include <lkl_host.h>
#include "boot.h"

/* 眠る前に回る長さ (TSC のサイクル。3GHz で約 33µs) */
static unsigned long long spin_cycles = 100000;
/* セマフォで同時に回るスレッドの数。多すぎると、LKL の CPU の持ち主や Linux のプログラムのスレッドからコアを奪う
 * (4 と 64 で速さは変わらず、2 では遅かった) */
static LONG max_spinners = 4;
static volatile LONG spinners;

/*
 * 回り切っても取れないことが SPIN_FAILS 回続いたセマフォは、SPIN_PROBE 回に 1 回だけ回る (取れたら元に戻る)。
 * 何もしていないときの長い待ち (idle が次の仕事を待つなど) で毎回回り切ると、待機中の Firefox で ydkd の CPU が
 * 3% から 13% になった。回る長さを取れなかったら縮める形にすると、縮んだ長さでは受け渡しに間に合わず、戻れなかった
 */
#define SPIN_FAILS 3
#define SPIN_PROBE 8
/* 眠ってからこの倍数 (回る長さの) のうちに取れた待ちは、回れば間に合う受け渡しとみなす (sem_wait) */
#define SPIN_NEAR 4

/*
 * 1 つずつ別のキャッシュラインに置く (64 バイトにそろえて取る)。12 バイトのまま malloc で取ると、隣のセマフォ (別の
 * タスクの sched_sem など) と同じラインに入り、回っているスレッドの読み込みと、ほかのスレッドの増減がラインを取り合った
 * (4〜32 プロセスの getppid の合計が、構造体を大きくしただけのビルドで毎秒 33〜56 万回から 73〜85 万回になった)
 */
#define SYNC_ALIGN 64
struct lkl_sem {
	volatile LONG count;
	volatile LONG sleepers; /* WaitOnAddress で眠っている (眠ろうとしている) スレッドの数。sem_post はこれが 0 なら起こさない */
	unsigned fails, probe; /* 続けて回り切った回数と、回らなかった回数 (競合しても目安なので守らない) */
} __attribute__((aligned(SYNC_ALIGN)));

struct lkl_mutex {
	int recursive;
	struct lkl_sem sem;  /* 再帰しないとき (数 1 のセマフォ) */
	CRITICAL_SECTION cs; /* 再帰するとき */
};

static int sem_try(struct lkl_sem *s)
{
	LONG c = s->count;
	while (c > 0) {
		LONG o = InterlockedCompareExchange(&s->count, c - 1, c);
		if (o == c)
			return 1;
		c = o;
	}
	return 0;
}

/* 初めのこの長さ (TSC のサイクル。約 1µs) は _mm_pause を挟まずに見る (src/lkp.h の LKP_SPIN_TIGHT と同じ。Core Ultra 7 155H の P コアでは
 * pause が 1 回 380 サイクルほどかかり、LKL の CPU が空いてから取るまでがその分遅れていた) */
#define SPIN_TIGHT 3000ull

static int spin_for(struct lkl_sem *s, unsigned long long cycles)
{
	unsigned long long t0 = __rdtsc(), dt;
	while ((dt = __rdtsc() - t0) < cycles) {
		if (dt > SPIN_TIGHT)
			_mm_pause();
		if (s->count > 0 && sem_try(s))
			return 1;
	}
	return 0;
}

/* mutex: 持つのはごく短い (CPU のロックの状態を変える間) ので、回る数の上限に数えずに回る */
static void sem_wait(struct lkl_sem *s, int mutex)
{
	if (sem_try(s))
		return;
	if (s->fails < SPIN_FAILS || ++s->probe % SPIN_PROBE == 0) {
		int allowed = mutex || InterlockedIncrement(&spinners) <= max_spinners;
		int ok = allowed && spin_for(s, spin_cycles);
		if (!mutex)
			InterlockedDecrement(&spinners);
		if (ok) {
			s->fails = 0;
			return;
		}
		if (allowed && s->fails < SPIN_FAILS) /* 回る数の上限で回れなかったときは数えない */
			s->fails++;
	}
	unsigned long long t0 = __rdtsc();
	InterlockedIncrement(&s->sleepers);
	for (;;) {
		if (sem_try(s))
			break;
		LONG zero = 0;
		/* 数が 0 の間だけ眠る (比べてから眠るまでに増えたらすぐ戻る)。偽りの起床もあるので数え直す */
		WaitOnAddress(&s->count, &zero, sizeof zero, INFINITE);
	}
	InterlockedDecrement(&s->sleepers);
	/*
	 * 眠ってすぐ (回る長さの SPIN_NEAR 倍のうち) に取れたなら、待ちは受け渡しで、もう少しで回って取れていた。回らない
	 * 癖を付けない。LKL の CPU が複数だと、パイプの相手を起こすのが別の CPU を通る (kick スレッドが CPU を取ってから
	 * 切り替える) 分だけ回る長さを超えやすく、SPIN_FAILS 回で回らなくなったセマフォが、受け渡しのたびに Windows の
	 * 眠りからの起床を待つ形に入って抜けなかった (同じ ydkd で回を重ねるほど遅くなった)
	 */
	if (s->fails && __rdtsc() - t0 < SPIN_NEAR * spin_cycles)
		s->fails = 0;
}

/*
 * 眠っているスレッドがいるときだけ起こす。WakeByAddressSingle は待つ人がいなくても 1 回約 50 サイクルかかり、LKL の
 * syscall 1 回で CPU のロック (cpu.c の cpu.lock) の解放に 2 回呼ばれていた。sem_wait は sleepers を増やしてから数を
 * 見直して眠り、こちらは数を増やしてから sleepers を見る (どちらも原子操作で順序が付く) ので、どちらかが相手を見る。
 * 眠る直前に増えた数は WaitOnAddress が比べて見つける
 */
static void sem_post(struct lkl_sem *s)
{
	InterlockedIncrement(&s->count);
	if (__atomic_load_n(&s->sleepers, __ATOMIC_SEQ_CST))
		WakeByAddressSingle((void *)&s->count);
}

static void *sync_alloc(size_t size)
{
	void *p = _aligned_malloc((size + SYNC_ALIGN - 1) & ~(size_t)(SYNC_ALIGN - 1), SYNC_ALIGN);
	if (p)
		memset(p, 0, size);
	return p;
}

static struct lkl_sem *hs_sem_alloc(int count)
{
	struct lkl_sem *s = sync_alloc(sizeof *s);
	if (s)
		s->count = count;
	return s;
}

static void hs_sem_free(struct lkl_sem *s)
{
	_aligned_free(s);
}

static void hs_sem_up(struct lkl_sem *s)
{
	sem_post(s);
}

static void hs_sem_down(struct lkl_sem *s)
{
	sem_wait(s, 0);
}

static struct lkl_mutex *hs_mutex_alloc(int recursive)
{
	struct lkl_mutex *m = sync_alloc(sizeof *m);
	if (!m)
		return NULL;
	m->recursive = recursive;
	if (recursive)
		InitializeCriticalSectionAndSpinCount(&m->cs, 4000);
	else
		m->sem.count = 1;
	return m;
}

static void hs_mutex_lock(struct lkl_mutex *m)
{
	if (m->recursive)
		EnterCriticalSection(&m->cs);
	else
		sem_wait(&m->sem, 1);
}

static void hs_mutex_unlock(struct lkl_mutex *m)
{
	if (m->recursive)
		LeaveCriticalSection(&m->cs);
	else
		sem_post(&m->sem);
}

static void hs_mutex_free(struct lkl_mutex *m)
{
	if (m->recursive)
		DeleteCriticalSection(&m->cs);
	_aligned_free(m);
}

/*
 * LKL がこのスレッドに結び付けたホストタスク (tls_set。arch/lkl の task_key だけが使う) のコピー。ydkd はサーバースレッドを
 * 使い回すので (server.c の作り置き)、タスクが残っているスレッドは使い回さずに終わらせる (FLS の後始末で LKL の
 * del_host_task が片付ける)。前のタスクの身元のまま、次のタスクの syscall を通さないため
 */
static int (*nt_tls_set)(struct lkl_tls_key *key, void *data);
static __thread void *tls_task;

static int hs_tls_set(struct lkl_tls_key *key, void *data)
{
	int r = nt_tls_set(key, data);
	if (r == 0)
		tls_task = data;
	return r;
}

int hostsync_thread_has_task(void)
{
	return tls_task != NULL;
}

/*
 * 呼んだスレッドの ID。nt-host.c は GetThreadId(GetCurrentThread()) で、ハンドルから引くので毎回 Windows のカーネルに
 * 入る (NtQueryInformationThread)。LKL の syscall 1 回で lkl_cpu_get、switch_to_host_task、lkl_cpu_put から少なくとも
 * 3 回呼ばれ、ydkd での getppid の処理 (約 1,500 サイクル) の大部分だった。GetCurrentThreadId は同じ値を TEB から読む
 * (nt-host.c の thread_create も GetThreadId でスレッドの ID を返すので、比べる値はそろう)
 */
static lkl_thread_t hs_thread_self(void)
{
	return GetCurrentThreadId();
}

void hostsync_install(void)
{
	lkl_host_ops.thread_self = hs_thread_self;
	nt_tls_set = lkl_host_ops.tls_set;
	lkl_host_ops.tls_set = hs_tls_set;
	const char *e = getenv("YDK_NT_SYNC");
	if (e && *e == '1')
		return;
	e = getenv("YDK_SYNC_SPIN");
	if (e)
		spin_cycles = strtoull(e, NULL, 0);
	e = getenv("YDK_SYNC_SPINNERS");
	if (e)
		max_spinners = atol(e);
	lkl_host_ops.sem_alloc = hs_sem_alloc;
	lkl_host_ops.sem_free = hs_sem_free;
	lkl_host_ops.sem_up = hs_sem_up;
	lkl_host_ops.sem_down = hs_sem_down;
	lkl_host_ops.mutex_alloc = hs_mutex_alloc;
	lkl_host_ops.mutex_free = hs_mutex_free;
	lkl_host_ops.mutex_lock = hs_mutex_lock;
	lkl_host_ops.mutex_unlock = hs_mutex_unlock;
}
