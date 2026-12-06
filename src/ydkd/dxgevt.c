/*
 * /dev/dxg の非同期の待ち (LKP_REQ_DXG_EVENT。src/runtime/dxg.c)。
 *
 * WSL2 の dxgkrnl の WaitForSynchronizationObjectFromCpu は、async_event に eventfd を渡すと待たずに戻り、
 * フェンスが届いたらその eventfd に書く。ydkproc は D3DKMT に Windows のイベントを渡し、ここに「鳴ったら
 * eventfd に書く」よう頼む。ydkproc の Windows のスレッドは LKL を呼べない (スロットを持たない) ので、ydkd の
 * 見張りのスレッドがやる: pidfd_getfd でそのプロセスの eventfd を自分の fd として持ち、イベントが鳴ったら
 * 8 バイト (1) を書いて閉じる。
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define MAX_WAIT (MAXIMUM_WAIT_OBJECTS - 1)

struct item {
	long pid;
	long long fd;  /* そのプロセスの eventfd */
	long long lfd; /* 見張りのスレッドの fd (pidfd_getfd で作る) */
	HANDLE h;
	HANDLE taken; /* 見張りのスレッドが eventfd を持った (要求はそれまで返さない。アプリが先に閉じないように) */
	struct item *next;
};

static CRITICAL_SECTION lock;
static HANDLE wake;
static struct item *pending;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

static long long S3(long nr, long long a, long long b, long long c)
{
	long long p[6] = {a, b, c, 0, 0, 0};
	return lkl_syscall(nr, p);
}

static DWORD WINAPI waiter(void *arg)
{
	(void)arg;
	struct item *act[MAX_WAIT];
	int n = 0;
	for (;;) {
		/* 新しく頼まれたものを見張りに加える */
		EnterCriticalSection(&lock);
		while (pending && n < MAX_WAIT) {
			struct item *it = pending;
			pending = it->next;
			LeaveCriticalSection(&lock);
			long long pfd = S3(__lkl__NR_pidfd_open, it->pid, 0, 0);
			it->lfd = pfd >= 0 ? S3(__lkl__NR_pidfd_getfd, pfd, it->fd, 0) : pfd;
			if (pfd >= 0)
				S3(__lkl__NR_close, pfd, 0, 0);
			SetEvent(it->taken);
			CloseHandle(it->taken);
			if (it->lfd < 0) {
				/* 頼んだプロセスが先に eventfd を閉じた (EBADF) など */
				if (lkr_verbose)
					lkr_log("/dev/dxg: pid %ld の eventfd %lld を持てません (%lld)", it->pid, it->fd, it->lfd);
				CloseHandle(it->h);
				free(it);
			} else {
				act[n++] = it;
			}
			EnterCriticalSection(&lock);
		}
		LeaveCriticalSection(&lock);
		HANDLE hs[MAXIMUM_WAIT_OBJECTS];
		hs[0] = wake;
		for (int i = 0; i < n; i++)
			hs[i + 1] = act[i]->h;
		DWORD w = WaitForMultipleObjects((DWORD)n + 1, hs, FALSE, INFINITE);
		if (w == WAIT_OBJECT_0 || w < WAIT_OBJECT_0 || w > WAIT_OBJECT_0 + (DWORD)n)
			continue;
		struct item *it = act[w - WAIT_OBJECT_0 - 1];
		unsigned long long one = 1;
		S3(__lkl__NR_write, it->lfd, (long long)&one, 8);
		S3(__lkl__NR_close, it->lfd, 0, 0);
		CloseHandle(it->h);
		free(it);
		act[w - WAIT_OBJECT_0 - 1] = act[--n];
	}
	return 0;
}

static BOOL CALLBACK start(INIT_ONCE *o, void *p, void **c)
{
	(void)o, (void)p, (void)c;
	InitializeCriticalSection(&lock);
	wake = CreateEventA(NULL, FALSE, FALSE, NULL);
	HANDLE t = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
	return TRUE;
}

long long dxg_event_request(struct server *s, const long long *a)
{
	InitOnceExecuteOnce(&once, start, NULL, NULL);
	HANDLE h = NULL;
	if (!DuplicateHandle(s->proc, (HANDLE)(uintptr_t)a[1], GetCurrentProcess(), &h, SYNCHRONIZE, FALSE, 0))
		return -22; /* EINVAL */
	struct item *it = calloc(1, sizeof *it);
	it->pid = s->pid;
	it->fd = a[0];
	it->h = h;
	HANDLE taken = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE mine;
	DuplicateHandle(GetCurrentProcess(), taken, GetCurrentProcess(), &mine, 0, FALSE, DUPLICATE_SAME_ACCESS);
	it->taken = mine; /* 見張りのスレッドが閉じる */
	EnterCriticalSection(&lock);
	it->next = pending;
	pending = it;
	LeaveCriticalSection(&lock);
	SetEvent(wake);
	WaitForSingleObject(taken, 2000);
	CloseHandle(taken);
	return 0;
}
