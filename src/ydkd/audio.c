/*
 * 音: システムディストリの pulseaudio の出力を Windows で鳴らす (WSLg の RDP の音に当たるもの)。
 *
 * system.img の ydkg-init が pulseaudio の module-simple-protocol-unix で、null-sink (ydk) のモニターを
 * s16le、48kHz、2ch の生の PCM として unix ソケット (AUDIO_SOCK) で流す。ここでは LKL の中でそこにつなぎ
 * (relay.c と同じく、このスレッドはホストタスクになる)、WASAPI の共有モードで既定の出力の機器に書く。Windows の
 * ポートは使わない (前は TCP の 127.0.0.1 で、同じマシンのほかの Windows のユーザーもつないで音を録れた)。
 * null-sink は鳴っていないときも無音を流し続けるので、流れは途切れない。
 * - null-sink は先回りしてまとめて (最大で simple-protocol の要求の 300ms) 出すので、受け取った分は輪のバッファに
 *   ため、機器には TARGET_MS だけ入れておく。足りなければ機器が無音を入れる
 * - 機器の時計と LKL の時計はずれるので、そのままでは遅れがたまり続ける。WINDOW_MS の間ずっと SLACK_MS より
 *   多くたまっていれば、その分を捨てる (まとめて届いた分は捨てず、残り続ける分だけを捨てる)
 * - つながらない (pulseaudio の起動前、落ちて起動し直す間) ときや機器がなくなったときは、間を広げながら
 *   (最大 5 秒) やり直す
 */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "ydkd.h"
#include "../split.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))
#define LX_EAGAIN 11

#define RATE 48000
#define CHANNELS 2
#define FRAME (CHANNELS * 2)
#define BUF_100NS 500000 /* 機器のバッファ 50ms */
#define TARGET_MS 30
#define SLACK_MS 20
#define WINDOW_MS 2000
#define MS_BYTES(ms) ((size_t)RATE * FRAME * (ms) / 1000)
#define RING_BYTES MS_BYTES(1000)
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

struct player {
	IMMDeviceEnumerator *en;
	IMMDevice *dev;
	IAudioClient *ac;
	IAudioRenderClient *rc;
	HANDLE evt;
	UINT32 frames; /* 機器のバッファの大きさ */
};

static void player_close(struct player *p)
{
	if (p->ac)
		IAudioClient_Stop(p->ac);
	if (p->rc)
		IAudioRenderClient_Release(p->rc);
	if (p->ac)
		IAudioClient_Release(p->ac);
	if (p->dev)
		IMMDevice_Release(p->dev);
	if (p->en)
		IMMDeviceEnumerator_Release(p->en);
	if (p->evt)
		CloseHandle(p->evt);
	memset(p, 0, sizeof *p);
}

static HRESULT player_open(struct player *p)
{
	WAVEFORMATEX wf = {WAVE_FORMAT_PCM, CHANNELS, RATE, RATE * FRAME, FRAME, 16, 0};
	HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&p->en);
	if (SUCCEEDED(hr))
		hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(p->en, eRender, eConsole, &p->dev);
	if (SUCCEEDED(hr))
		hr = IMMDevice_Activate(p->dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&p->ac);
	/* 機器の形式と違えば Windows に変換させる */
	if (SUCCEEDED(hr))
		hr = IAudioClient_Initialize(p->ac, AUDCLNT_SHAREMODE_SHARED,
					     AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
						     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
					     BUF_100NS, 0, &wf, NULL);
	if (SUCCEEDED(hr) && !(p->evt = CreateEventA(NULL, FALSE, FALSE, NULL)))
		hr = HRESULT_FROM_WIN32(GetLastError());
	if (SUCCEEDED(hr))
		hr = IAudioClient_SetEventHandle(p->ac, p->evt);
	if (SUCCEEDED(hr))
		hr = IAudioClient_GetBufferSize(p->ac, &p->frames);
	if (SUCCEEDED(hr))
		hr = IAudioClient_GetService(p->ac, &IID_IAudioRenderClient, (void **)&p->rc);
	if (SUCCEEDED(hr))
		hr = IAudioClient_Start(p->ac);
	if (FAILED(hr))
		player_close(p);
	return hr;
}

struct ring {
	BYTE b[RING_BYTES];
	size_t head, len;
};

static void ring_drop(struct ring *r, size_t n)
{
	n -= n % FRAME;
	if (n > r->len)
		n = r->len - r->len % FRAME;
	r->head = (r->head + n) % RING_BYTES;
	r->len -= n;
}

static void ring_put(struct ring *r, const BYTE *d, size_t n)
{
	if (r->len + n > RING_BYTES)
		ring_drop(r, r->len + n - RING_BYTES + FRAME - 1);
	for (size_t i = 0; i < n;) {
		size_t tail = (r->head + r->len) % RING_BYTES;
		size_t k = RING_BYTES - tail < n - i ? RING_BYTES - tail : n - i;
		memcpy(r->b + tail, d + i, k);
		r->len += k;
		i += k;
	}
}

/* 機器にたまっている量が TARGET_MS になるまで、輪のバッファから書く */
static HRESULT player_feed(struct player *p, struct ring *r)
{
	UINT32 pad;
	HRESULT hr = IAudioClient_GetCurrentPadding(p->ac, &pad);
	if (FAILED(hr))
		return hr;
	UINT32 target = RATE * TARGET_MS / 1000;
	if (target > p->frames)
		target = p->frames;
	UINT32 k = (UINT32)(r->len / FRAME);
	if (pad >= target || !k)
		return S_OK;
	if (k > target - pad)
		k = target - pad;
	BYTE *dst;
	if (FAILED(hr = IAudioRenderClient_GetBuffer(p->rc, k, &dst)))
		return hr;
	size_t n = (size_t)k * FRAME, first = RING_BYTES - r->head < n ? RING_BYTES - r->head : n;
	memcpy(dst, r->b + r->head, first);
	memcpy(dst + first, r->b, n - first);
	ring_drop(r, n);
	return IAudioRenderClient_ReleaseBuffer(p->rc, k, 0);
}

/*
 * 読む元: LKL の中の非ブロッキングの fd (分けないとき) か、分けたときの broker ではカーネル側からのパイプ。
 * 0 なら閉じた、-LX_EAGAIN なら今は無い
 */
static long long src_read(long long fd, HANDLE pipe, void *buf, size_t n)
{
	if (pipe) {
		DWORD avail = 0, got = 0;
		if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL))
			return 0;
		if (!avail)
			return -LX_EAGAIN;
		if (!ReadFile(pipe, buf, avail < n ? avail : (DWORD)n, &got, NULL))
			return 0;
		return got;
	}
	return L(__lkl__NR_read, fd, buf, n, 0);
}

/* ソケット (LKL の中の非ブロッキングの fd) かパイプが閉じるか、機器が使えなくなるまで流す */
static void play(long long fd, HANDLE pipe, struct player *p)
{
	static struct ring r;
	static BYTE tmp[MS_BYTES(20)];
	r.head = r.len = 0;
	ULONGLONG win_start = GetTickCount64();
	size_t win_min = (size_t)-1, dropped = 0;
	for (;;) {
		/* 機器の周期 (約 10ms) ごとに起きて、届いている分を読んで入れる (LKL の fd は Windows の待ちに使えない) */
		WaitForSingleObject(p->evt, 20);
		for (;;) {
			long long n = src_read(fd, pipe, tmp, sizeof tmp);
			if (n > 0) {
				ring_put(&r, tmp, (size_t)n);
				continue;
			}
			if (n == -LX_EAGAIN)
				break;
			if (boot_interrupted(n)) {
				boot_host0_drain(); /* host0 に保留されたシグナルで中断されただけ (boot.h) */
				continue;
			}
			return; /* 閉じた (pulseaudio が終わった) */
		}
		HRESULT hr = player_feed(p, &r);
		if (FAILED(hr)) {
			lkr_log("音: 機器に書けません (0x%08lx)。開き直します", (unsigned long)hr);
			break;
		}
		if (r.len < win_min)
			win_min = r.len;
		if (GetTickCount64() - win_start >= WINDOW_MS) {
			if (win_min > MS_BYTES(SLACK_MS)) {
				ring_drop(&r, win_min - MS_BYTES(SLACK_MS));
				if (!dropped++ || lkr_verbose)
					lkr_log("音: 遅れがたまったので %zu ms 分を捨てました (機器と LKL の時計のずれ)",
						(win_min - MS_BYTES(SLACK_MS)) * 1000 / MS_BYTES(1000));
			}
			win_start = GetTickCount64();
			win_min = (size_t)-1;
		}
	}
}

/* システムディストリの pulseaudio の unix ソケットに LKL の中でつなぐ (ydkd のホストタスクは root)。負なら失敗 */
static long long audio_connect(int nonblock)
{
	/* 100 番以上に移す (セッションが 0〜2 番を上書きする。boot_hi_fd) */
	long long fd = boot_hi_fd(L(__lkl__NR_socket, 1 /* AF_UNIX */,
				    1 /* SOCK_STREAM */ | (nonblock ? 04000 /* NONBLOCK */ : 0) | 02000000 /* CLOEXEC */, 0, 0));
	if (fd < 0)
		return fd;
	struct {
		unsigned short family;
		char path[108];
	} sa;
	memset(&sa, 0, sizeof sa);
	sa.family = 1;
	snprintf(sa.path, sizeof sa.path, "%s", YDKG_ROOT AUDIO_SOCK);
	long long r = L(__lkl__NR_connect, fd, &sa, sizeof sa, 0);
	if (r < 0) {
		L(__lkl__NR_close, fd, 0, 0, 0);
		return r;
	}
	return fd;
}

static DWORD WINAPI audio_thread(void *arg)
{
	(void)arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	/* 機器に入れておく量が少ないので、LKL のスレッドより先に動かす */
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	DWORD delay = 100;
	int warned = 0;
	for (;;) {
		long long fd = audio_connect(1);
		if (fd < 0) {
			Sleep(delay);
			delay = delay * 2 > 5000 ? 5000 : delay * 2;
			continue;
		}
		struct player p = {0};
		HRESULT hr = player_open(&p);
		if (FAILED(hr)) {
			if (!warned++)
				lkr_log("音: 出力の機器を開けません (0x%08lx)。間をおいてやり直します", (unsigned long)hr);
			L(__lkl__NR_close, fd, 0, 0, 0);
			Sleep(delay);
			delay = delay * 2 > 5000 ? 5000 : delay * 2;
			continue;
		}
		/* 最初と、失敗から戻ったときだけ書く (pulseaudio を起動し直すたびには書かない) */
		static int started;
		if (!started++ || warned || lkr_verbose)
			lkr_log("音: システムディストリの %s の PCM を既定の出力の機器で鳴らします", AUDIO_SOCK);
		warned = 0;
		delay = 100;
		play(fd, NULL, &p);
		player_close(&p);
		L(__lkl__NR_close, fd, 0, 0, 0);
		Sleep(delay);
	}
	return 0;
}

/*
 * 分けたとき (split.c): カーネル側は LKL の中のソケットから読んで、broker からもらったパイプに書くだけ。broker は
 * パイプから読んで WASAPI で鳴らす (閉じ込めたカーネル側は機器を開けない)
 */
static DWORD WINAPI forward_thread(void *arg)
{
	HANDLE pipe = arg;
	static char buf[MS_BYTES(20)];
	DWORD delay = 100;
	for (;;) {
		long long fd = audio_connect(0);
		if (fd < 0) {
			Sleep(delay);
			delay = delay * 2 > 5000 ? 5000 : delay * 2;
			continue;
		}
		delay = 100;
		for (;;) {
			long long n = L(__lkl__NR_read, fd, buf, sizeof buf, 0);
			if (boot_interrupted(n)) {
				boot_host0_drain();
				continue;
			}
			if (n <= 0)
				break;
			DWORD w;
			if (!WriteFile(pipe, buf, (DWORD)n, &w, NULL)) {
				L(__lkl__NR_close, fd, 0, 0, 0);
				boot_thread_done();
				return 0;
			}
		}
		L(__lkl__NR_close, fd, 0, 0, 0);
		Sleep(delay);
	}
}

static DWORD WINAPI broker_thread(void *arg)
{
	HANDLE pipe = arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	DWORD delay = 100;
	int warned = 0;
	static BYTE junk[MS_BYTES(100)];
	for (;;) {
		DWORD avail = 0;
		if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL))
			return 0; /* カーネル側が終わった */
		if (!avail) {
			Sleep(20);
			continue;
		}
		struct player p = {0};
		HRESULT hr = player_open(&p);
		if (FAILED(hr)) {
			if (!warned++)
				lkr_log("音: 出力の機器を開けません (0x%08lx)。間をおいてやり直します", (unsigned long)hr);
			/* 届いた分は捨てる (カーネル側を止めない) */
			for (ULONGLONG until = GetTickCount64() + delay; GetTickCount64() < until;) {
				if (src_read(-1, pipe, junk, sizeof junk) == 0)
					return 0;
				Sleep(20);
			}
			delay = delay * 2 > 5000 ? 5000 : delay * 2;
			continue;
		}
		static int started;
		if (!started++ || warned || lkr_verbose)
			lkr_log("音: システムディストリの %s の PCM を既定の出力の機器で鳴らします", AUDIO_SOCK);
		warned = 0;
		delay = 100;
		play(-1, pipe, &p);
		player_close(&p);
	}
}

/* broker: パイプを作って読み手のスレッドを始め、書く側をカーネル側に渡す (1 度だけ) */
void audio_on_broker(struct bk_slot *c)
{
	static HANDLE w;
	static volatile LONG once;
	c->len = 0;
	c->r = -12;
	/* 1 度だけ (乗っ取られたカーネル側が別の枠から同時に頼んでも、読み手のスレッドを増やさない) */
	if (InterlockedExchange(&once, 1))
		return;
	HANDLE r;
	if (!CreatePipe(&r, &w, NULL, 256 << 10))
		return;
	HANDLE t = CreateThread(NULL, 0, broker_thread, r, 0, NULL);
	if (!t)
		return;
	CloseHandle(t);
	c->h[0] = bk_give(w, 0);
	c->r = c->h[0] ? 0 : -12;
}

int audio_start(void)
{
	HANDLE arg = NULL;
	LPTHREAD_START_ROUTINE fn = audio_thread;
	if (split_is_kernel()) {
		long long h[4] = {0};
		if (bk_call(BK_AUDIO, NULL, 0, NULL, 0, NULL, 0, NULL, h) < 0 || !h[0])
			return -1;
		arg = (HANDLE)(uintptr_t)h[0];
		fn = forward_thread;
	}
	HANDLE t = CreateThread(NULL, 0, fn, arg, 0, NULL);
	if (!t)
		return -1;
	CloseHandle(t);
	return 0;
}
