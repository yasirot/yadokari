/*
 * Windows の名前付きパイプと LKL の中の unix ソケットの中継 (ydkd serve --pipe 名前=パス)。
 *
 * 例: --pipe docker_engine=/var/run/docker.sock で、Windows の docker.exe / compose / VS Code などが
 * 既定の //./pipe/docker_engine のまま LKL の中の dockerd を使える (DOCKER_HOST の設定も TCP の口も要らない)。
 *
 * - パイプの接続ごとに、LKL の中で AF_UNIX のソケットを開いて path につなぎ、2つのスレッドで両方向に流す。
 *   LKL を呼ぶスレッドはホストタスクになるので、終わる前に boot_thread_done で終える
 * - パイプは非同期 (FILE_FLAG_OVERLAPPED) で開く。同期のハンドルでは、1つのスレッドの ReadFile が終わるまで
 *   別のスレッドの WriteFile が待たされる
 * - パイプはメッセージモードで、長さ 0 のメッセージを片側の終わり (EOF) とする (Windows の dockerd や
 *   Docker Desktop と同じ。docker.exe の go-winio はメッセージモードのパイプなら CloseWrite を長さ 0 の
 *   メッセージで送り、受け取った長さ 0 のメッセージを EOF として扱う)。クライアントからの EOF はソケットの
 *   shutdown(SHUT_WR)、ソケットの EOF は長さ 0 のメッセージにする。両方向が終わったら閉じる。
 *   クライアントが切ったときはソケットを shutdown(SHUT_RDWR) して、もう片方の read を 0 で戻らせる
 * - パイプに触れるのは、いまのユーザー、SYSTEM、Administrators だけ (pipesec.c。既定では Everyone が読める)
 * - LKL の中では ydkd のホストタスク (root) としてつなぐ
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define BUFSZ (64 << 10)

struct relay {
	char pipe[256]; /* \\.\pipe\名前 */
	char path[108]; /* LKL の中の unix ソケット */
	int idx;        /* 分けたとき (split.c): broker の待ち受けの番号 (1 から。ydk.conf の pipe の順) */
};
static int nrelays;

/* パイプ: broker が待つ (分けたとき) か、自分で作って待つ。つながったら返す。作れなければ INVALID_HANDLE_VALUE */
static HANDLE relay_accept(struct relay *r, int *first)
{
	if (split_is_kernel()) {
		for (;;) {
			long long a[1] = {r->idx}, h[4] = {0};
			long long e = bk_call(BK_RELAY_ACCEPT, a, 1, NULL, 0, NULL, 0, NULL, h);
			if (e == 0 && h[0])
				return (HANDLE)(uintptr_t)h[0];
			if (e == -22)
				return INVALID_HANDLE_VALUE;
			Sleep(100);
		}
	}
	for (;;) {
		HANDLE p = CreateNamedPipeA(r->pipe, RELAY_PIPE_OPEN | (*first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
					    RELAY_PIPE_MODE, PIPE_UNLIMITED_INSTANCES, BUFSZ, BUFSZ, 0, pipe_user_sa());
		if (p == INVALID_HANDLE_VALUE) {
			lkr_log("%s を作れません (err %lu。ほかのプログラム (Docker Desktop など) が使っているかもしれません)", r->pipe,
				GetLastError());
			return p;
		}
		*first = 0;
		OVERLAPPED ov;
		memset(&ov, 0, sizeof ov);
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		BOOL ok = ConnectNamedPipe(p, &ov);
		DWORD e = ok ? 0 : GetLastError(), dummy;
		if (e == ERROR_IO_PENDING)
			ok = GetOverlappedResult(p, &ov, &dummy, TRUE);
		else if (e == ERROR_PIPE_CONNECTED)
			ok = TRUE;
		CloseHandle(ov.hEvent);
		if (ok)
			return p;
		CloseHandle(p);
	}
}

struct conn {
	HANDLE pipe;
	long long fd;
	volatile LONG refs;
	volatile LONG closing;
};

static void conn_put(struct conn *c)
{
	if (InterlockedDecrement(&c->refs) == 0) {
		L(__lkl__NR_close, c->fd, 0, 0, 0);
		DisconnectNamedPipe(c->pipe);
		CloseHandle(c->pipe);
		free(c);
	}
}

/* 非同期のパイプの読み書き。成功したバイト数 (読みの 0 は長さ 0 のメッセージ = EOF) か、-1 */
static long pipe_rw(HANDLE h, void *buf, DWORD len, int write)
{
	OVERLAPPED ov;
	memset(&ov, 0, sizeof ov);
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	DWORD done = 0;
	BOOL ok = write ? WriteFile(h, buf, len, NULL, &ov) : ReadFile(h, buf, len, NULL, &ov);
	if (ok || GetLastError() == ERROR_IO_PENDING || GetLastError() == ERROR_MORE_DATA)
		ok = GetOverlappedResult(h, &ov, &done, TRUE);
	/* メッセージがバッファより長い: 読めた分を返し、残りは次の読みで */
	if (!ok && GetLastError() == ERROR_MORE_DATA)
		ok = TRUE;
	CloseHandle(ov.hEvent);
	return ok ? (long)done : -1;
}

/* ソケット → パイプ */
static DWORD WINAPI sock_to_pipe(void *arg)
{
	struct conn *c = arg;
	char *buf = malloc(BUFSZ);
	for (;;) {
		long long n = L(__lkl__NR_read, c->fd, buf, BUFSZ, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain(); /* host0 に保留されたシグナルで中断されただけ (boot.h) */
			continue;
		}
		if (n == 0) {
			/* ソケットの EOF (dockerd が書き終えた): 長さ 0 のメッセージで知らせる。クライアントが閉じるか
			 * EOF を返すまで、もう片方は続ける */
			pipe_rw(c->pipe, buf, 0, 1);
			break;
		}
		if (n < 0)
			goto broken;
		long long off = 0;
		while (off < n) {
			long w = pipe_rw(c->pipe, buf + off, (DWORD)(n - off), 1);
			if (w <= 0)
				goto broken;
			off += w;
		}
	}
	free(buf);
	conn_put(c);
	boot_thread_done();
	return 0;
broken:
	/* パイプかソケットが壊れた: もう片方 (パイプの読み) を起こして終わらせる */
	free(buf);
	InterlockedExchange(&c->closing, 1);
	CancelIoEx(c->pipe, NULL);
	conn_put(c);
	boot_thread_done();
	return 0;
}

/* パイプ → ソケット (接続ごとのスレッド)。ソケットにつないでから、逆向きのスレッドを作る */
static DWORD WINAPI conn_thread(void *arg)
{
	struct conn *c = arg;
	char *buf = malloc(BUFSZ);
	HANDLE t = CreateThread(NULL, 0, sock_to_pipe, c, 0, NULL);
	if (t)
		CloseHandle(t);
	else
		conn_put(c); /* 逆向きの分 */
	int how = 2; /* SHUT_RDWR */
	for (;;) {
		long n = pipe_rw(c->pipe, buf, BUFSZ, 0);
		if (n == 0) {
			/* 長さ 0 のメッセージ: クライアントの CloseWrite。書く側だけ閉じ、応答は流し続ける */
			how = 1; /* SHUT_WR */
			break;
		}
		if (n < 0)
			break;
		long long off = 0;
		while (off < n) {
			long long w = L(__lkl__NR_write, c->fd, buf + off, n - off, 0);
			if (boot_interrupted(w)) {
				boot_host0_drain();
				continue;
			}
			if (w <= 0)
				goto out;
			off += w;
		}
	}
out:
	free(buf);
	/* クライアントが切った (SHUT_RDWR でソケットの読みを 0 で戻らせる) か、書き終えた (SHUT_WR) */
	L(__lkl__NR_shutdown, c->fd, how, 0, 0);
	conn_put(c);
	boot_thread_done();
	return 0;
}

/* パイプで待ち、つながるたびに LKL の中のソケットにつなぐ */
static DWORD WINAPI listen_thread(void *arg)
{
	struct relay *r = arg;
	int first = 1;
	for (;;) {
		HANDLE p = relay_accept(r, &first);
		if (p == INVALID_HANDLE_VALUE)
			break;
		/* LKL の中の unix ソケットにつなぐ */
		/* 100 番以上に移す。ホストのタスクは fd の表を共有し、セッションが子の標準入出力を 0〜2 番に置くので、
		 * 低い番号のままだと中継の途中で上書きされる (boot_hi_fd) */
		long long fd = boot_hi_fd(L(__lkl__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */ | 02000000 /* CLOEXEC */, 0, 0));
		struct {
			unsigned short family;
			char path[108];
		} sa;
		memset(&sa, 0, sizeof sa);
		sa.family = 1;
		strcpy(sa.path, r->path);
		long long cr = fd >= 0 ? L(__lkl__NR_connect, fd, &sa, sizeof sa, 0) : fd;
		if (cr < 0) {
			lkr_log("%s: %s に接続できません (%lld)", r->pipe, r->path, cr);
			if (fd >= 0)
				L(__lkl__NR_close, fd, 0, 0, 0);
			DisconnectNamedPipe(p);
			CloseHandle(p);
			continue;
		}
		struct conn *c = calloc(1, sizeof *c);
		c->pipe = p;
		c->fd = fd;
		c->refs = 2;
		HANDLE t = CreateThread(NULL, 0, conn_thread, c, 0, NULL);
		if (t) {
			CloseHandle(t);
		} else {
			L(__lkl__NR_close, fd, 0, 0, 0);
			CloseHandle(p);
			free(c);
		}
	}
	boot_thread_done();
	return 0;
}

/* "名前=パス"。名前は \\.\pipe\ を付けても付けなくてもよい */
int relay_pipe_name(const char *spec, char *out, size_t n)
{
	const char *eq = strchr(spec, '=');
	if (!eq || eq == spec || eq[1] != '/' || strlen(eq + 1) >= sizeof((struct relay *)0)->path)
		return -1;
	char name[200];
	snprintf(name, sizeof name, "%.*s", (int)(eq - spec), spec);
	if (!strncmp(name, "\\\\.\\pipe\\", 9) || !strncmp(name, "//./pipe/", 9))
		snprintf(out, n, "\\\\.\\pipe\\%s", name + 9);
	else
		snprintf(out, n, "\\\\.\\pipe\\%s", name);
	return 0;
}

int relay_start(const char *spec)
{
	struct relay *r = calloc(1, sizeof *r);
	if (!r || relay_pipe_name(spec, r->pipe, sizeof r->pipe) < 0) {
		free(r);
		return -1;
	}
	strcpy(r->path, strchr(spec, '=') + 1);
	/* 分けたときは broker が ydk.conf の pipe の順に 1 から番号を付けて待つ (serve.c の split_serve) */
	r->idx = ++nrelays;
	if (!split_is_kernel() && !pipe_user_sa()) {
		free(r);
		return -1;
	}
	HANDLE t = CreateThread(NULL, 0, listen_thread, r, 0, NULL);
	if (!t)
		return -1;
	CloseHandle(t);
	lkr_log("%s を LKL の中の %s に中継します", r->pipe, r->path);
	return 0;
}
