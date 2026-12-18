/*
 * ydkd との往復 (src/lkp.h の手順) と、fork / execve / スレッド。
 *
 * 通信路 (struct rpc: スロットとイベント) は Linux のスレッドごとに1つで、スレッドローカルに
 * いまのスレッドのものを持つ。ydkd へのプロセスのハンドルはプロセスで1つ。
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkproc.h"
#include "../tt.h"

#define LX_ENOMEM 12
#define LX_E2BIG 7

struct rpc {
	struct lkp_slot *slot;
	HANDLE section, req, resp, sig;
	/* 親のプロセスの中で動かしている vfork の子の通信路 (thread.c の thread_vfork)。ydkd は子のタスクが終わっても
	 * このプロセスを終わらせない (親のもの) ので、スロットの dead を見て待ちを抜ける (vwait) */
	int vchild;
};

__thread struct lkp_slot *rpc_slot;
static __thread struct rpc *cur;
static HANDLE srv_proc;

static struct rpc *rpc_make(struct lkp_slot *slot, HANDLE section, HANDLE req, HANDLE resp, HANDLE sig)
{
	struct rpc *r = calloc(1, sizeof *r);
	r->slot = slot;
	r->section = section;
	r->req = req;
	r->resp = resp;
	r->sig = sig;
	return r;
}

static void rpc_close(struct rpc *r)
{
	UnmapViewOfFile(r->slot);
	CloseHandle(r->section);
	CloseHandle(r->req);
	CloseHandle(r->resp);
	CloseHandle(r->sig);
	free(r);
}

void *rpc_init(struct lkp_slot *slot, HANDLE section, HANDLE req, HANDLE resp, HANDLE sig, HANDLE srv)
{
	srv_proc = srv;
	struct rpc *r = rpc_make(slot, section, req, resp, sig);
	lk_thread_attach(r);
	return r;
}

void lk_thread_attach(void *p)
{
	cur = p;
	rpc_slot = cur ? cur->slot : NULL;
}

void lk_thread_owner(void)
{
	if (rpc_slot) {
		__atomic_store_n(&rpc_slot->wtid, (uint32_t)GetCurrentThreadId(), __ATOMIC_RELAXED);
		/* ptrace (ydkd の ptrace_state と ptrace_auxv) が読む */
		rpc_slot->regs_fs = trap_get_fsbase();
		rpc_slot->auxv_at = (u64)lkr_auxv;
	}
}

void lk_native_wait(int on)
{
	if (rpc_slot)
		__atomic_store_n(&rpc_slot->native_wait, (uint32_t)on, __ATOMIC_RELAXED);
}

/*
 * その通信路のスレッドがもうすぐ syscall を出しそうなとき (futex の待ちから起こした。futex.c の wake_locked): ydkd の
 * サーバーが眠っていれば起こしておく。起こされたサーバーは要求が無くても少し回って待つ (server.c の srv_wait)。起こされた
 * スレッドが動き出すまでの間にサーバーも起きるので、次の syscall で起こされるのを待たない (pthread_join の後の 1 回目で 6µs
 * ほどかかっていた)
 */
void lk_thread_poke(void *p)
{
	struct rpc *r = p;
	if (r && !r->vchild && __atomic_load_n(&r->slot->srv_waiting, __ATOMIC_SEQ_CST))
		SetEvent(r->req);
}

void *lk_thread_sigevent(void *p)
{
	return ((struct rpc *)p)->sig;
}

/*
 * vfork の子の応答を待つ。lkp_wait と同じだが、スロットの dead (ydkd がタスクの終わりに立て、resp を鳴らす。server.c の
 * stop_ydkproc) が立ったら -1。鳴らし損ねても 100ms ごとに見る。ydkd が終わったらこのプロセスも終わる
 */
static int vwait(struct lkp_slot *s, uint32_t want, HANDLE resp)
{
	uint64_t t0 = __rdtsc();
	while (__atomic_load_n(&s->resp_seq, __ATOMIC_ACQUIRE) != want) {
		if (__atomic_load_n(&s->dead, __ATOMIC_ACQUIRE))
			return -1;
		if (__rdtsc() - t0 > LKP_SPIN_CYCLES)
			goto sleep;
		_mm_pause();
	}
	return 0;
sleep:
	for (;;) {
		__atomic_store_n(&s->cli_waiting, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&s->resp_seq, __ATOMIC_SEQ_CST) == want) {
			__atomic_store_n(&s->cli_waiting, 0, __ATOMIC_SEQ_CST);
			return 0;
		}
		if (__atomic_load_n(&s->dead, __ATOMIC_SEQ_CST)) {
			__atomic_store_n(&s->cli_waiting, 0, __ATOMIC_SEQ_CST);
			return -1;
		}
		HANDLE hs[2] = {resp, srv_proc};
		DWORD w = WaitForMultipleObjects(srv_proc ? 2 : 1, hs, FALSE, 100);
		__atomic_store_n(&s->cli_waiting, 0, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&s->resp_seq, __ATOMIC_SEQ_CST) == want)
			return 0;
		if (w == WAIT_OBJECT_0 + 1)
			TerminateProcess(GetCurrentProcess(), 255); /* ydkd が終わった */
	}
}

/*
 * syscall の外 (vDSO の関数、例外やシグナルの配送の途中など) から LKL を呼んだ間に来たシグナル: ydkd は要求を
 * 処理している間に来たものを「syscall から戻るときに受け取る」と見てキューに入れるだけで、知らせない (server.c の
 * sig_fetch の idle が 0)。syscall の外なら戻っても誰もキューを見ないので、監視スレッドを起こす。前は、time() の
 * 粗い時計を LKL に聞く間に来た stress-ng の SIGALRM がキューに残り、syscall を出さずに回る子が止まらなかった
 */
static i64 rpc_done(struct rpc *r)
{
	struct lkp_slot *s = r->slot;
	i64 ret = s->ret;
	struct lthread *t = lkr_cur;
	if (r == cur && t && !__atomic_load_n(&t->in_sys, __ATOMIC_SEQ_CST) &&
	    s->sig_tail != __atomic_load_n(&s->sig_head, __ATOMIC_ACQUIRE))
		SetEvent(r->sig);
	return ret;
}

static i64 rpc_call_on(struct rpc *r, long nr, const i64 *args)
{
	struct lkp_slot *s = r->slot;

	if (r->vchild) {
		/* 子のタスクが終わっていれば、子のスレッドを終える (片付けの中から呼ばれたときは戻る) */
		if (__atomic_load_n(&s->dead, __ATOMIC_ACQUIRE))
			goto vdead;
		s->nr = nr;
		memcpy(s->args, args, sizeof s->args);
		uint32_t seq = s->req_seq + 1;
		lkp_post(&s->req_seq, seq, &s->srv_waiting, r->req);
		if (vwait(s, seq, r->resp) == 0)
			return rpc_done(r);
	vdead:
		if (r == cur)
			thread_vfork_dead();
		return -3; /* ESRCH */
	}
	s->nr = nr;
	memcpy(s->args, args, sizeof s->args);
	uint32_t seq = s->req_seq + 1;
	TT(11);
	lkp_post(&s->req_seq, seq, &s->srv_waiting, r->req);
	if (lkp_wait(&s->resp_seq, seq, &s->cli_waiting, r->resp, srv_proc,
		     nr == LKP_REQ_CLONE_THREAD ? LKP_SPIN_LONG : LKP_SPIN_CYCLES, &s->orphaned) < 0) {
		/* ydkd が終わったか、fork の子で、親が FORK_DONE を出す前に終わったので ydkd がタスクを終えた
		 * (server.c の server_thread)。Linux のプロセスも続けられない */
		TerminateProcess(GetCurrentProcess(), 255);
	}
	TT(12);
	return rpc_done(r);
}

i64 rpc_call(long nr, const i64 *args)
{
	return rpc_call_on(cur, nr, args);
}

/* --- runtime から使う口 --------------------------------------------------- */
i64 lk_syscall(long nr, i64 *args)
{
	return marshal_call(nr, args);
}

/* --- シグナル: ydkd がスロットのキューに入れたものを受け取る ----------------------- */
int lk_sig_fetch(struct lk_siginfo *out)
{
	struct lkp_slot *s = rpc_slot;
	uint32_t t = s->sig_tail;
	if (t == __atomic_load_n(&s->sig_head, __ATOMIC_ACQUIRE))
		return 0;
	_Static_assert(sizeof(struct lk_siginfo) == sizeof(struct lkp_sig), "同じ形");
	memcpy(out, &s->sigq[t % LKP_SIGQ], sizeof *out);
	__atomic_store_n(&s->sig_tail, t + 1, __ATOMIC_RELEASE);
	return 1;
}

int lk_sig_queued(void)
{
	struct lkp_slot *s = rpc_slot;
	return s->sig_tail != __atomic_load_n(&s->sig_head, __ATOMIC_ACQUIRE);
}

int lk_sig_init(u64 act[64][4], u64 *mask)
{
	i64 a[6] = {0};
	i64 r = rpc_call(LKP_REQ_SIGINIT, a);
	if (r < 0)
		return (int)r;
	const u64 *d = lkp_data(rpc_slot);
	memcpy(act, d, 64 * 4 * sizeof(u64));
	*mask = d[LKP_SIGINIT_MASK];
	return 0;
}

void lk_sig_mask_changed(u64 mask)
{
	rpc_slot->sigmask = mask;
}

int lk_kill_robust_requested(void)
{
	return rpc_slot && __atomic_load_n(&rpc_slot->robust_req, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&rpc_slot->robust_done, __ATOMIC_ACQUIRE);
}

void lk_kill_robust_done(const u64 (*wake)[2], int n)
{
	struct lkp_slot *s = rpc_slot;
	if (!s)
		return;
	if (n > LKP_ROBUST_WAKE)
		n = LKP_ROBUST_WAKE;
	memcpy(s->robust_wake, wake, (size_t)n * sizeof wake[0]);
	s->robust_n = (uint32_t)n;
	__atomic_store_n(&s->robust_done, 1, __ATOMIC_RELEASE);
}

void lk_sigexit(int sig)
{
	/* ydkd が LKL のタスクをそのシグナルで終わらせ (親の wait4 にシグナルによる終了が届く)、
	 * このプロセスを終わらせる。応答は来ない */
	/* robust list (exit_group と同じ。親の中で動かしている vfork の子は、自分のスレッドの分だけ) */
	if (cur && cur->vchild) {
		if (lkr_cur)
			futex_robust_exit(lkr_cur);
	} else {
		thread_robust_exit_all();
	}
	sys_report_cputime(1);
	if (!(cur && cur->vchild))
		shm_exit(); /* 親が終わりを受け取る前に区画を外したことにする (親の中の vfork の子は親のものなので除く) */
	i64 a[6] = {sig, 0, 0, 0, 0, 0};
	rpc_call(LKP_REQ_SIGEXIT, a);
	/* 親の中で動かしている vfork の子: ydkd は子のタスクだけを終わらせ、スロットの dead で知らせる (rpc_call_on がそれを
	 * 見て子のスレッドを終えるので、ふつうはここに来ない)。このプロセスは親のものなので終わらせない */
	if (cur && cur->vchild)
		thread_vfork_end(128 + sig, 2);
	TerminateProcess(GetCurrentProcess(), 128 + sig);
	for (;;)
		;
}

int lk_sigexit_traced(int sig, int code, u64 addr)
{
	/* トレースされていなければ ydkd は 1 を返す (呼んだ側が lk_sigexit で終わる)。トレースされていれば、トレーサーが
	 * シグナルを消すか替えたときだけ 0 が返る。終わるなら応答は来ない (ydkd がこのプロセスを終わらせる)。
	 * 止まっている間のレジスタは呼んだ側が lk_ptrace_publish で出しておく */
	i64 a[6] = {sig, 1, code, (i64)addr, 0, 0};
	return rpc_call(LKP_REQ_SIGEXIT, a) == 0 ? 0 : 1;
}

void lk_exit(int code)
{
	i64 a[6] = {code, 0, 0, 0, 0, 0};
	shm_exit(); /* 親が終わりを受け取る前に区画を外したことにする */
	tt_dump();
	/* ydkd の側で LKL のタスクが終わり (fd が閉じられ、親が wait4 で受け取れる)、応答が来る */
	rpc_call(__lkl__NR_exit_group, a);
	TerminateProcess(GetCurrentProcess(), code);
	for (;;)
		;
}

/* --- 共有メモリ (Phase 3) ------------------------------------------------------ */
i64 lk_shm_get(int kind, i64 a, i64 b, HANDLE *section, u64 *gid, u64 *size)
{
	i64 args[6] = {kind, a, b, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_SHM, args);
	if (r < 0)
		return r;
	struct lkp_shm *q = lkp_data(rpc_slot);
	*section = (HANDLE)(uintptr_t)q->section;
	*gid = q->gid;
	*size = q->size;
	return 0;
}

/* 直前の lk_shm_get がファイルの区画を返したときの、区画を作ったときのファイルの大きさ (次の往復までだけ読める) */
u64 lk_shm_fsize(void)
{
	return ((struct lkp_shm *)lkp_data(rpc_slot))->fsize;
}

u64 lk_shm_lazy(void)
{
	return ((struct lkp_shm *)lkp_data(rpc_slot))->lazy;
}

u64 lk_shm_nowrite(void)
{
	return ((struct lkp_shm *)lkp_data(rpc_slot))->nowrite;
}

i64 lk_shm_remap(u64 gid, u64 need, HANDLE have, HANDLE *section, u64 *ngid, u64 *size)
{
	i64 args[6] = {LK_SHM_REMAP, (i64)gid, (i64)need, (i64)(uintptr_t)have, 0, 0};
	i64 r = rpc_call(LKP_REQ_SHM, args);
	if (r < 0)
		return r;
	struct lkp_shm *q = lkp_data(rpc_slot);
	*section = (HANDLE)(uintptr_t)q->section;
	*ngid = q->gid;
	*size = q->size;
	return 0;
}

i64 lk_shm_sync(u64 gid, u64 off, u64 len)
{
	i64 args[6] = {LK_SHM_SYNC, (i64)gid, (i64)off, (i64)len, 0, 0};
	return rpc_call(LKP_REQ_SHM, args);
}

i64 lk_shm_detached(void)
{
	i64 args[6] = {LK_SHM_DETACH, 0, 0, 0, 0, 0};
	return rpc_call(LKP_REQ_SHM, args);
}

i64 lk_shm_fault(u64 gid, u64 off, u64 len)
{
	i64 args[6] = {LK_SHM_FAULT, (i64)gid, (i64)off, (i64)len, 0, 0};
	return rpc_call(LKP_REQ_SHM, args);
}

i64 lk_futex_shared(int op, u64 gid, u64 off, u32 bitset, i64 n_or_timeout)
{
	i64 args[6] = {op, (i64)gid, (i64)off, bitset, n_or_timeout, 0};
	return rpc_call(LKP_REQ_FUTEX, args);
}

/* --- ptrace (sys.c) ---------------------------------------------------------------- */
int lk_exec_secure(void)
{
	return rpc_slot ? (int)rpc_slot->secure : 0;
}

u32 lk_ptrace_flags(void)
{
	return rpc_slot ? __atomic_load_n(&rpc_slot->ptrace, __ATOMIC_RELAXED) : 0;
}

i64 lk_ptrace_report(int op, u64 *regs)
{
	memcpy(lkp_data(rpc_slot), regs, 27 * 8);
	i64 a[6] = {op, 0, 0, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_PTRACE, a);
	if (r >= 0)
		memcpy(regs, lkp_data(rpc_slot), 27 * 8);
	return r;
}

/*
 * 応答を待つ間のこのスレッドの Linux のレジスタのありか (lkp.h の regs_at。tag は REGS_AT_*)。トレーサーに止まったとき、
 * ydkd が読み書きする (server.c の ptrace_state)。at が 0 なら下ろす
 */
void lk_ptrace_publish(const void *at, int tag)
{
	struct lkp_slot *s = rpc_slot;
	if (s) /* FS base (regs_fs) は trap_set_fsbase と lk_thread_owner が書いておく */
		__atomic_store_n(&s->regs_at, at ? (u64)at | (u64)tag : 0, __ATOMIC_RELEASE);
}

void lk_ptrace_fsbase(u64 v)
{
	if (rpc_slot)
		rpc_slot->regs_fs = v;
}

/* /proc/<pid>/mem の fd の読み書き (lkp.h の LKP_REQ_PTRACE の LKL_PTRACE_MEM)。buf は ydkproc のメモリ。len はデータ部まで */
i64 lk_ptrace_mem(int fd, u64 addr, void *buf, u64 len, int write)
{
	if (len > LKP_DATA_SIZE)
		len = LKP_DATA_SIZE;
	if (write)
		memcpy(lkp_data(rpc_slot), buf, len);
	i64 a[6] = {LKL_PTRACE_MEM, fd, (i64)addr, (i64)len, write, 0};
	i64 r = rpc_call(LKP_REQ_PTRACE, a);
	if (r > 0 && !write)
		memcpy(buf, lkp_data(rpc_slot), (size_t)r);
	return r;
}

/* execve の後、トレーサーに知らせる停止がある (ydkd が立てた exec_report) */
int lk_ptrace_exec_pending(void)
{
	return rpc_slot && rpc_slot->exec_report != 0;
}

/* execve の後の最初の停止 (PTRACE_EVENT_EXEC か古いトレーサーへの SIGTRAP)。c は動き出すときのレジスタで、トレーサーが
 * 書き換えたらそこに入る */
i64 lk_ptrace_exec(CONTEXT *c)
{
	rpc_slot->auxv_at = (u64)lkr_auxv;
	lk_ptrace_publish(c, 0);
	i64 a[6] = {LKL_PTRACE_REPORT_EXEC, 0, 0, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_PTRACE, a);
	lk_ptrace_publish(NULL, 0);
	return r;
}

/* トレースされたタスクの、ハンドラのある例外のシグナル: LKL に送り、トレーサーに止まる。配送するシグナル (トレーサーが
 * 替えたものも) は ydkd がキューに入れる。c は例外の CONTEXT (止まっている間のレジスタ) */
void lk_sigfault_traced(CONTEXT *c, int sig, int code, u64 addr)
{
	lk_ptrace_publish(c, 0);
	i64 a[6] = {sig, 2, code, (i64)addr, 0, 0};
	rpc_call(LKP_REQ_SIGEXIT, a);
	lk_ptrace_publish(NULL, 0);
}

/* --- 走査の結果のキャッシュ (elf.c) --------------------------------------------- */
/* id (SCAN_ID_N 個。NULL でもよい) に ydkd が fstat したファイルの同一性を入れる (分からなければ全部 0) */
static void scan_id_out(i64 r, u64 *id)
{
	if (!id)
		return;
	if (r >= 0 || r == -2 /* ENOENT */)
		memcpy(id, (u64 *)lkp_data(rpc_slot) + SCAN_ID_SLOT, SCAN_ID_N * sizeof(u64));
	else
		memset(id, 0, SCAN_ID_N * sizeof(u64));
}

i64 lk_scan_get(int fd, u64 key, u64 **out, u64 *id)
{
	i64 a[6] = {1, fd, (i64)key, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_SCAN, a);
	scan_id_out(r, id);
	if (r < 0)
		return r;
	*out = malloc((r + 1) * sizeof(u64));
	memcpy(*out, lkp_data(rpc_slot), r * sizeof(u64));
	return r;
}

void lk_scan_put(int fd, u64 key, const u64 *ents, u64 n, u64 *id)
{
	if (n > SCAN_MAX_ENTS) {
		scan_id_out(-1, id);
		return;
	}
	memcpy(lkp_data(rpc_slot), ents, n * sizeof(u64));
	i64 a[6] = {2, fd, (i64)key, (i64)n, 0, 0};
	scan_id_out(rpc_call(LKP_REQ_SCAN, a), id);
}

i64 lk_scan_get_id(const u64 *id, u64 key, u64 **out)
{
	memcpy((u64 *)lkp_data(rpc_slot) + SCAN_ID_SLOT, id, SCAN_ID_N * sizeof(u64));
	i64 a[6] = {3, 0, (i64)key, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_SCAN, a);
	if (r < 0)
		return r;
	*out = malloc((r + 1) * sizeof(u64));
	memcpy(*out, lkp_data(rpc_slot), r * sizeof(u64));
	return r;
}

i64 lk_scan_get_many(const u64 *q, u64 k, i64 *cnt, u64 **ents)
{
	if (!k || k > SCAN_MAX_ENTS / 6)
		return -22;
	memcpy(lkp_data(rpc_slot), q, k * 6 * sizeof(u64));
	i64 a[6] = {5, (i64)k, 0, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_SCAN, a);
	if (r < 0)
		return r;
	const u64 *d = lkp_data(rpc_slot);
	u64 tot = 0;
	for (u64 i = 0; i < k; i++) {
		cnt[i] = (i64)d[i];
		if (cnt[i] > 0)
			tot += (u64)cnt[i];
	}
	if (tot > SCAN_MAX_ENTS - k)
		return -22;
	*ents = malloc((tot + 1) * sizeof(u64));
	if (!*ents)
		return -12;
	memcpy(*ents, d + k, tot * sizeof(u64));
	return 0;
}

void lk_scan_put_id(const u64 *id, u64 key, const u64 *ents, u64 n)
{
	if (n > SCAN_MAX_ENTS)
		return;
	memcpy(lkp_data(rpc_slot), ents, n * sizeof(u64));
	memcpy((u64 *)lkp_data(rpc_slot) + SCAN_ID_SLOT, id, SCAN_ID_N * sizeof(u64));
	i64 a[6] = {4, 0, (i64)key, (i64)n, 0, 0};
	rpc_call(LKP_REQ_SCAN, a);
}

i64 lk_dxg_event(i64 efd, void *event)
{
	i64 a[6] = {efd, (i64)(uintptr_t)event, 0, 0, 0, 0};
	return rpc_call(LKP_REQ_DXG_EVENT, a);
}

i64 lk_dxg_share(void *nt, u64 size)
{
	i64 a[6] = {LKP_DXG_SHARE, (i64)(uintptr_t)nt, (i64)size, 0, 0, 0};
	return rpc_call(LKP_REQ_DXG_SHARE, a);
}

i64 lk_dxg_import(i64 fd)
{
	i64 a[6] = {LKP_DXG_IMPORT, fd, 0, 0, 0, 0};
	return rpc_call(LKP_REQ_DXG_SHARE, a);
}

i64 lk_dxg_size(i64 fd)
{
	i64 a[6] = {LKP_DXG_SIZE, fd, 0, 0, 0, 0};
	return rpc_call(LKP_REQ_DXG_SHARE, a);
}

i64 lk_debug_me(u64 teb_off, u64 trap, u64 kstack_size)
{
	i64 a[6] = {(i64)teb_off, (i64)trap, (i64)kstack_size, 0, 0, 0};
	return rpc_call(LKP_REQ_DEBUG, a);
}

/* --- スレッド ----------------------------------------------------------------- */
static struct rpc *kept_take(uint64_t slot);

/*
 * ydkd が渡したスロットの番地に写す。ydkd はスロットの番号を 1024 個から順繰りに使うが、スレッドを大量に作って壊すと
 * (stress-ng の pthread)、このプロセスの終わりかけのスレッドがまだビューを外していない番号が 1 周して回ってきて、
 * ERROR_INVALID_ADDRESS になる (pthread_create が失敗し、ydkd の側のタスクが残っていた)。そのスレッドはすぐ外すので、
 * 少し待って写し直す (200ms ほどまで)
 */
static struct lkp_slot *map_slot(HANDLE sec, uint64_t slot)
{
	for (int i = 0;; i++) {
		struct lkp_slot *s = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)slot);
		if (s || GetLastError() != ERROR_INVALID_ADDRESS || i >= 220)
			return s;
		Sleep(i < 20 ? 0 : 1);
	}
}

void *lk_thread_new(long *tid)
{
	i64 a[6] = {0};
	i64 r = rpc_call(LKP_REQ_CLONE_THREAD, a);
	if (r < 0) {
		*tid = (long)r;
		return NULL;
	}
	struct lkp_fork f = *(struct lkp_fork *)lkp_data(rpc_slot);
	if (!f.section) {
		/* 使い回しのスロット (このプロセスの終わったスレッドのもの。exit_call) */
		struct rpc *k = kept_take(f.slot);
		if (!k) {
			lkr_log("使い回しのスロット %p がありません", (void *)f.slot);
			*tid = -LX_ENOMEM;
			return NULL;
		}
		*tid = (long)f.tid;
		return k;
	}
	HANDLE sec = (HANDLE)(uintptr_t)f.section, req = (HANDLE)(uintptr_t)f.req,
	       resp = (HANDLE)(uintptr_t)f.resp, sig = (HANDLE)(uintptr_t)f.sig;
	struct lkp_slot *s = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)f.slot);
	if (!s) {
		/* 取っておいたつもりのスロットを ydkd が使い回さずに手放し (スレッドの作成に失敗したときなど)、同じ番地を新しい
		 * スロットに使った: 取っておいたものを外して写し直す */
		struct rpc *k = kept_take(f.slot);
		if (k)
			rpc_close(k);
		s = map_slot(sec, f.slot);
	}
	if (!s) {
		lkr_log("スレッドのスロットを %p にマップできません (err %lu)", (void *)f.slot, GetLastError());
		/* 作ってもらったタスクは終わらせられない (スロットが無い)。ydkd の側で残る */
		CloseHandle(sec);
		CloseHandle(req);
		CloseHandle(resp);
		CloseHandle(sig);
		*tid = -LX_ENOMEM;
		return NULL;
	}
	*tid = (long)f.tid;
	return rpc_make(s, sec, req, resp, sig);
}

/*
 * 使い回しに取っておくスロット (ydkd の server.c の kept_put の注釈)。終わるスレッドは exit の要求を送る前にここへ入れ、
 * 4 つ目の引数で ydkd に知らせる。ydkd は同じプロセスの次のスレッドの作成で、ハンドルを複製せずにそのスロットの番地を
 * 返し (lkp_fork の section が 0)、lk_thread_new はここから取り出す。ydkd の KEEP_PER_PROC と同じ数まで。ydkd は
 * このプロセスが終わるまでその番号を別のスロットに使わない。exit の往復の間は exit_fork_lock を共有で持つので (thread.c)、
 * fork の子から見て、ここにあるものとスレッドの一覧のスロットは重ならない (kept_after_fork が閉じる)
 */
#define RPC_KEEP 4
static struct rpc *rpc_kept[RPC_KEEP];
static SRWLOCK kept_lock = SRWLOCK_INIT;

static int exit_call(struct rpc *r, int code, u64 utime_ns, u64 stime_ns, int may_keep)
{
	int keep = 0;
	/* データ部を 2 区切り (128KB) より多くコミットしたスロットは取っておかない。区画のコミットは外せないので、大きな読み書きを
	 * したスレッドのスロットを取っておくと、そのプロセスが終わるまでコミットが残る */
	if (may_keep && !r->vchild && __builtin_popcount(__atomic_load_n(&r->slot->committed, __ATOMIC_RELAXED)) <= 2) {
		AcquireSRWLockExclusive(&kept_lock);
		for (int i = 0; i < RPC_KEEP && !keep; i++)
			if (!rpc_kept[i]) {
				rpc_kept[i] = r;
				keep = 1;
			}
		ReleaseSRWLockExclusive(&kept_lock);
	}
	/* LKL のタスクが exit で終わる (最後のスレッドなら lk_exit で exit_group にしている)。応答を受けたら ydkd は
	 * このスロットを外すか、使い回しに取っておく。utime_ns と stime_ns はスレッドの CPU 時間で、ydkd が exit の前に
	 * host_task_cputime で知らせる (前は別の往復だった。exit は 2 つ目からの引数を見ない) */
	i64 a[6] = {code, (i64)utime_ns, (i64)stime_ns, keep, 0, 0};
	rpc_call_on(r, __lkl__NR_exit, a);
	/* 応答を読んだ: ydkd はこれを見てから次のスレッドに渡す (渡すときに頭を 0 に戻すので、先に渡すと応答を見失って止まる) */
	if (keep)
		__atomic_store_n(&r->slot->exit_ack, 1, __ATOMIC_RELEASE);
	return keep;
}

int lk_thread_exit_call(void *p, int code, u64 utime_ns, u64 stime_ns)
{
	return exit_call(p, code, utime_ns, stime_ns, 1);
}

void lk_thread_close(void *p)
{
	struct rpc *r = p;
	if (r == cur)
		lk_thread_attach(NULL);
	rpc_close(r);
}

void lk_thread_detach(void *p)
{
	if (p == cur)
		lk_thread_attach(NULL);
}

void lk_thread_exit(void *p, int code)
{
	exit_call(p, code, 0, 0, 0);
	lk_thread_close(p);
}

/* 取っておいたスロットのうち、番地 slot のものを取り出す (無ければ NULL) */
static struct rpc *kept_take(uint64_t slot)
{
	struct rpc *r = NULL;
	AcquireSRWLockExclusive(&kept_lock);
	for (int i = 0; i < RPC_KEEP && !r; i++)
		if (rpc_kept[i] && (uint64_t)(uintptr_t)rpc_kept[i]->slot == slot) {
			r = rpc_kept[i];
			rpc_kept[i] = NULL;
		}
	ReleaseSRWLockExclusive(&kept_lock);
	return r;
}

/* fork の子: 親が取っておいたスロットのビューとハンドル (受け継いだもの) を外す。ロックは親の別のスレッドが持ったまま
 * 複製されたかもしれないので作り直す */
static void kept_after_fork(void)
{
	InitializeSRWLock(&kept_lock);
	for (int i = 0; i < RPC_KEEP; i++)
		if (rpc_kept[i]) {
			rpc_close(rpc_kept[i]);
			rpc_kept[i] = NULL;
		}
}

void lk_thread_drop(void *p)
{
	/* fork の子。親のスレッドのスロットのビューとハンドル (継承されたもの) を外す。スロットを閉じ終えたスレッドは無い */
	if (p)
		rpc_close(p);
}

/* --- fork ----------------------------------------------------------------- */
typedef LONG NTSTATUS;
typedef struct {
	HANDLE UniqueProcess;
	HANDLE UniqueThread;
} CLIENT_ID_;
typedef struct {
	ULONG Length;
	HANDLE Process;
	HANDLE Thread;
	CLIENT_ID_ ClientId;
	BYTE ImageInformation[0x40]; /* SECTION_IMAGE_INFORMATION */
} RTL_USER_PROCESS_INFORMATION_;
typedef NTSTATUS(NTAPI *RtlCloneUserProcess_t)(ULONG, PVOID, PVOID, HANDLE,
						RTL_USER_PROCESS_INFORMATION_ *);
#define RTL_CLONE_INHERIT_HANDLES 0x2
#define STATUS_PROCESS_CLONED 0x129

int rpc_sandboxed;

/*
 * fork の子 (RtlCloneUserProcess) は、作るときに付けたミティゲーションのうち、DLL の読み込みと win32k のものは受け継ぐが、
 * 拡張ポイントとフォントのものは受け継がない (外から GetProcessMitigationPolicy で確かめた)。この 2 つは自分に掛けられる
 * (戻せない) ので、子が Linux のコードに戻る前に掛け直す。子は Win32 の初期化が無いので ntdll を直接呼ぶ。掛けられなければ
 * 終わる。すでに乗っ取られたプロセスが、ここを飛ばした子を作ることは防げない (docs/security.md)
 */
static void fork_child_mitigations(void)
{
	typedef LONG(NTAPI * set_t)(HANDLE, ULONG, PVOID, ULONG);
	static set_t set;
	if (!set)
		set = (set_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtSetInformationProcess");
	struct {
		ULONG policy; /* PROCESS_MITIGATION_POLICY */
		ULONG flags;
	} p[2] = {{6 /* ProcessExtensionPointDisablePolicy */, 1}, {9 /* ProcessFontDisablePolicy */, 1}};
	for (int i = 0; i < 2; i++)
		if (!set || set(GetCurrentProcess(), 52 /* ProcessMitigationPolicy */, &p[i], sizeof p[i]) < 0)
			TerminateProcess(GetCurrentProcess(), 255);
}

/*
 * 1. ydkd に子のスロットとタスクを作ってもらう (子のスロットのハンドルが継承可能な形で届く)
 * 2. RtlCloneUserProcess で自分を複製する (私有メモリは COW、継承可能なハンドルは同じ値で子へ。
 *    複製されるのは呼んだスレッドだけ)
 * 3. 子: 親のスロットを外して自分のスロットを写し、ほかのスレッドの分を外す。親: 子の Windows の pid を
 *    ydkd に知らせる
 */
i64 lk_fork(u64 flags)
{
	static RtlCloneUserProcess_t clone;
	if (!clone)
		clone = (RtlCloneUserProcess_t)GetProcAddress(GetModuleHandleA("ntdll.dll"),
							      "RtlCloneUserProcess");
	if (!clone)
		return -LX_ENOMEM;
	dxg_fork_before(); /* native_gpu のときだけ。スレッドを作るので fork の錠より前 */

	i64 a[6] = {(i64)flags, 0, 0, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_FORK, a);
	if (r < 0)
		return r;
	struct lkp_fork f = *(struct lkp_fork *)lkp_data(rpc_slot);
	HANDLE csec = (HANDLE)(uintptr_t)f.section, creq = (HANDLE)(uintptr_t)f.req,
	       cresp = (HANDLE)(uintptr_t)f.resp, csig = (HANDLE)(uintptr_t)f.sig;

	RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
	if (lkr_verbose)
		lkr_log("fork: 子のタスク %lld を複製します", (long long)f.tid);
	struct tp_fork tpf;
	tp_fork_before(&tpf); /* Windows の既定のスレッドプールのハンドル (子で作り直す。tpfork.c) */
	thread_fork_lock(1); /* 終わりかけのスレッドのスロットを閉じている途中で複製しない */
	elf_fork_lock(1);
	mem_fork_lock(1); /* 遅延コミットの表を変えている途中で複製しない */
	NTSTATUS st = clone(RTL_CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
	if (st != STATUS_PROCESS_CLONED)
		mem_fork_lock(0); /* 子は sys_after_fork で作り直す */
	elf_fork_lock(0);
	thread_fork_lock(0);
	if (lkr_verbose)
		lkr_log("fork: 複製しました (%s)", st == STATUS_PROCESS_CLONED ? "子" : "親");
	if (st == STATUS_PROCESS_CLONED) {
		/* 子。親のスロット (共有のまま引き継がれている) は触らない。スレッドプールのハンドルは、ほかのハンドルを作る前に
		 * 作り直す (同じ番号が要る) */
		dxg_clone_child();
		tp_fork_child(&tpf);
		if (rpc_sandboxed)
			fork_child_mitigations();
		dxg_fork_child();
		kept_after_fork();
		u64 mask = rpc_slot->sigmask;
		UnmapViewOfFile(cur->slot);
		CloseHandle(cur->section);
		CloseHandle(cur->req);
		CloseHandle(cur->resp);
		CloseHandle(cur->sig);
		struct lkp_slot *s = MapViewOfFileEx(csec, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)f.slot);
		if (!s && GetLastError() == ERROR_INVALID_ADDRESS) {
			/* 親の終わりかけのスレッドがまだ外していなかったスロットのビューが、同じ番地に複製されている (map_slot の注釈。
			 * 子にはそのスレッドが無いので、ここで外す。ほかのスレッドの分は thread_after_fork が外す) */
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQuery((void *)f.slot, &mi, sizeof mi) && mi.Type == MEM_MAPPED && (uint64_t)mi.AllocationBase == f.slot)
				UnmapViewOfFile((void *)f.slot);
			s = MapViewOfFileEx(csec, FILE_MAP_ALL_ACCESS, 0, 0, 0, (void *)f.slot);
		}
		if (!s)
			TerminateProcess(GetCurrentProcess(), 255);
		cur->slot = s;
		cur->section = csec;
		cur->req = creq;
		cur->resp = cresp;
		cur->sig = csig;
		cur->vchild = 0; /* vfork の子が fork した: 子はふつうのプロセス (thread_after_fork) */
		rpc_slot = s;
		s->sigmask = mask; /* マスクは子に引き継がれる (LKL のタスクも同じ) */
		lk_thread_owner();
		lkr_cur->tid = (long)f.tid;
		thread_after_fork();
		dbg_attach_self(1);
		return 0;
	}
	/* 親。子のスロットのハンドルは子に渡ったので閉じる */
	CloseHandle(csec);
	CloseHandle(creq);
	CloseHandle(cresp);
	CloseHandle(csig);
	a[0] = st == 0 ? (i64)(uintptr_t)pi.ClientId.UniqueProcess : 0;
	r = rpc_call(LKP_REQ_FORK_DONE, a);
	if (st != 0) {
		lkr_log("RtlCloneUserProcess に失敗しました (0x%08lx)", (unsigned long)st);
		return -LX_ENOMEM;
	}
	CloseHandle(pi.Process);
	CloseHandle(pi.Thread);
	return r;
}

/* --- 予備のひな形 (src/lkp.h の struct lkp_tmpl) --------------------------------------- */
/*
 * ひな形は Linux のコードを動かさず、ここで ydkd の頼みを待つだけ。頼みは 1 つずつ来る (ydkd は done を待ってから次を
 * 出す) ので、複製に渡るのはひな形自身の継承可能なハンドル (制御の区画、req、done、ydkd、標準エラー) と、その頼みの
 * 制御の区画と go だけ。子はひな形のための 3 つを閉じる。ひな形は Linux のプログラムを動かしていないので、fork の
 * 前の用意 (lk_fork の錠、スレッドプール) は要らない
 */
int tmpl_serve(HANDLE tctl, HANDLE req, HANDLE done, HANDLE srv, HANDLE *ctl, HANDLE *go)
{
	RtlCloneUserProcess_t clone = (RtlCloneUserProcess_t)GetProcAddress(GetModuleHandleA("ntdll.dll"),
									      "RtlCloneUserProcess");
	struct lkp_tmpl *t = MapViewOfFile(tctl, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
	if (!clone || !t)
		return -1;
	HANDLE hs[2] = {req, srv};
	while (WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0) {
		HANDLE c = (HANDLE)(uintptr_t)t->ctl, g = (HANDLE)(uintptr_t)t->go;
		RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
		NTSTATUS st = clone(RTL_CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
		if (st == STATUS_PROCESS_CLONED) {
			/* 子 */
			dxg_clone_child();
			if (rpc_sandboxed)
				fork_child_mitigations();
			lkr_no_throttle(); /* 電力スロットリングを外したのが子に残るかは確かめていない */
			lkr_aslr_seed();   /* Linux から見える確保の番地をひな形と違えるため (src/runtime/ph.c) */
			UnmapViewOfFile(t);
			CloseHandle(tctl);
			CloseHandle(req);
			CloseHandle(done);
			*ctl = c;
			*go = g;
			return 0;
		}
		CloseHandle(c);
		CloseHandle(g);
		if (st == 0) {
			CloseHandle(pi.Thread);
			t->proc = (u64)(uintptr_t)pi.Process; /* ydkd が自分に移して閉じる */
		} else {
			lkr_log("予備のひな形: RtlCloneUserProcess に失敗しました (0x%08lx)", (unsigned long)st);
			t->proc = 0;
		}
		SetEvent(done);
	}
	return -1;
}

/* --- vfork を同じプロセスの中で (thread.c の thread_vfork) ---------------------------- */
void *lk_vfork_new(u64 flags, long *tid)
{
	i64 a[6] = {(i64)flags, 0, 0, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_FORK, a);
	if (r < 0) {
		*tid = (long)r;
		return NULL;
	}
	struct lkp_fork f = *(struct lkp_fork *)lkp_data(rpc_slot);
	HANDLE sec = (HANDLE)(uintptr_t)f.section, req = (HANDLE)(uintptr_t)f.req, resp = (HANDLE)(uintptr_t)f.resp,
	       sig = (HANDLE)(uintptr_t)f.sig;
	struct lkp_slot *s = map_slot(sec, f.slot);
	if (!s) {
		lkr_log("vfork の子のスロットを %p にマップできません (err %lu)", (void *)f.slot, GetLastError());
		CloseHandle(sec);
		CloseHandle(req);
		CloseHandle(resp);
		CloseHandle(sig);
		i64 d[6] = {0};
		rpc_call(LKP_REQ_FORK_DONE, d); /* 子のタスクは ydkd が終わらせる */
		*tid = -LX_ENOMEM;
		return NULL;
	}
	struct rpc *c = rpc_make(s, sec, req, resp, sig);
	c->vchild = 1;
	*tid = (long)f.tid;
	return c;
}

i64 lk_vfork_done(void *child, unsigned long wtid)
{
	i64 a[6] = {wtid ? (i64)GetCurrentProcessId() : 0, 1, (i64)wtid, 0, 0, 0};
	i64 r = rpc_call(LKP_REQ_FORK_DONE, a);
	if (r < 0 || !wtid) {
		rpc_close(child);
		return r < 0 ? r : -LX_ENOMEM;
	}
	return r;
}

void lk_vfork_release(void *p, int how, int code)
{
	struct rpc *r = p;
	if (how == 0) {
		/* LKL のタスクを終える (1 スレッドのプロセスなので exit_group と同じ)。応答を受けたら ydkd はスロットを外す */
		i64 a[6] = {code, 0, 0, 0, 0, 0};
		rpc_call_on(r, __lkl__NR_exit_group, a);
	} else if (how == 1) {
		/* execve の成功の応答を読んだ。ydkd は exec_ack を見てから新しい ydkproc を動かす (このスロットはもう触らない) */
		__atomic_store_n(&r->slot->exec_ack, 1, __ATOMIC_SEQ_CST);
		SetEvent(r->req);
	}
	if (r == cur)
		lk_thread_attach(NULL);
	rpc_close(r);
}

/* --- seccomp (src/runtime/seccomp.c) -------------------------------------- */
i64 lk_seccomp_may(int tsync)
{
	i64 a[6] = {tsync, 0, 0, 0, 0, 0};
	return rpc_call(LKP_REQ_SECCOMP, a);
}

/* --- execve --------------------------------------------------------------- */
i64 lk_execveat(int dirfd, const char *path, char *const *argv, char *const *envp, int flags)
{
	struct lkp_start *st = lkp_data(rpc_slot);
	char *p = st->strings, *end = (char *)st + LKP_DATA_SIZE;
	/* path / argv / envp はプログラムのメモリ。不正なポインタは EFAULT (ucopy.c) */
	if (!path)
		return -14;
	u32 argc = 0, envc = 0;
	char *const *vec[2] = {argv, envp};
	u32 *cnt[2] = {&argc, &envc};
	for (int k = 0; k < 2; k++) {
		for (const char *s; vec[k]; (*cnt[k])++) {
			if (uc_copy(&s, &vec[k][*cnt[k]], sizeof s) < 0)
				return -14;
			if (!s)
				break;
			if (*cnt[k] > 0x100000)
				return -LX_E2BIG;
		}
	}
	st->argc = argc;
	st->envc = envc;
	for (i64 i = -1; i < (i64)(argc + envc); i++) {
		const char *s = i < 0 ? path : i < argc ? argv[i] : envp[i - argc];
		i64 n = uc_strnlen(s, end - p);
		if (n < 0)
			return -14;
		if (p + n + 1 > end)
			return -LX_E2BIG;
		if (uc_copy(p, s, n + 1) < 0)
			return -14;
		p += n + 1;
	}
	/* seccomp のフィルタは execve の後も残る。開始情報の後ろに置いて ydkd に渡す (lkp.h の LKP_REQ_EXECVE) */
	u64 off = ((u64)(p - (char *)st) + 7) & ~7ull;
	i64 sc = off <= LKP_DATA_SIZE ? sc_exec_put((u8 *)st + off, LKP_DATA_SIZE - off) : -1;
	if (sc < 0)
		return -LX_E2BIG;
	i64 a[6] = {p - (char *)st, dirfd, flags, sc, 0, 0};
	i64 r = rpc_call(LKP_REQ_EXECVE, a);
	if (r == 0 && cur->vchild) {
		/* 親の中で動かしている vfork の子: 子のスレッドだけが終わる (監視スレッドを止めてから exec_ack を立て、
		 * スロットを外して親を起こす。thread.c の vfork_end_on_own_stack と lk_vfork_release) */
		thread_vfork_end(0, 1);
	}
	if (r == 0) {
		/* ydkd が新しい ydkproc を同じスロットにつないだ。このプロセス (ほかのスレッドも) は終わる。robust list を
		 * たどり、起こす先をスロットに書いてから (thread.c の thread_robust_exec)、スロットをもう触らないことを知らせる
		 * (ydkd はそれを見て起こし、新しいほうを動かす) */
		thread_robust_exec();
		__atomic_store_n(&rpc_slot->exec_ack, 1, __ATOMIC_SEQ_CST);
		SetEvent(cur->req);
		TerminateProcess(GetCurrentProcess(), 0);
	}
	return r;
}
