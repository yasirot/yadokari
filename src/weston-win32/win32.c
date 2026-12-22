/*
 * yadokari の win32-rail: Weston (weston-mirror) の Win32 のバックエンド (win32-backend.so)。internal/gui.md
 *
 * Weston のアプリの窓を 1 枚ずつ、本物の Windows の窓にする。RDP の RAIL (rdp-backend.so と rdprail-shell) と
 * 同じ考えで、シェルは rdprail-shell をそのまま使い (weston_rdprail_api の口を実装する)、窓の中身を RDP で送る
 * 代わりに、Weston のプロセスから user32 と gdi32 を直接呼んで出す。yadokari の Linux のプロセス (ydkproc) は
 * Windows のプロセスなので、Linux のコードから Windows の関数を呼べる (w32api.c)。
 *
 * - 窓: 主のサーフェス (サブサーフェスでないもの) ごとに、枠の無い layered window (WS_POPUP) を 1 枚作る。サブ
 *   サーフェスはその窓の絵に重ねて描く。中身は weston_surface_copy_content で premultiplied ARGB として取り出し、
 *   UpdateLayeredWindow で出す (Wayland の ARGB8888 と Windows の 32 ビットの DIB は同じ並び)。透明な所 (影) は
 *   クリックが下の窓に抜ける。タスクバーに出すかと題は、rdprail-shell の付けるラベルで決める (rdprail.c と同じ)
 * - 座標: Weston の出力を Windows のモニターごとに作る。DPI は Per-Monitor v2 で、Windows の座標は画面の画素。
 *   Weston の大域の座標は論理の画素 (モニターの中では、画面の画素をそのモニターの表示倍率で割ったもの。並べ方は
 *   monitors.c) で、窓ごとに 1 つのモニターの直し方 (win_px_x と w32_mon_lg_x など) で、窓、入力、IME の位置を直す。wl_output の
 *   倍率は表示倍率を切り上げた整数で、wp_fractional_scale_v1 (fracscale.c) で窓のモニターの表示倍率そのものも知らせる。
 *   サーフェスの中身は窓の画面の画素の大きさに伸び縮みさせて出す
 * - 入力: 窓のメッセージを Weston の notify_* に渡す。キーはスキャンコードを evdev の番号にする。窓を Windows が
 *   前面にしたら、シェルにその窓を前に出させる (request_window_activate)
 * - 待ち: 窓のメッセージは窓を作ったスレッド (Weston の主のスレッド) に来るので、Weston の epoll の待ちの代わりに
 *   Windows のメッセージで待つ (w32_run。main.c がパッチで wl_display_run の代わりに呼ぶ)。epoll の fd は起こし役の
 *   スレッドが poll(2) で見張り、読めたら PostMessage で主のスレッドを起こす。WndProc は Weston を直接呼ばず、出来事を
 *   積むだけにする (SetWindowPos などが Weston の処理の中から WndProc を呼ぶことがあるため)。積んだものは回しの上で渡す
 * - 移動と大きさの変更は Weston の側で行う (rdprail-shell の local-move は使わない)。ボタンを押している間は
 *   SetCapture で窓の外のマウスも受ける。自分で枠を描かない窓 (Waydroid など。frame.c) には Windows の枠を付け、
 *   その移動と大きさの変更は Windows に任せる (window_update_frame)
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT (weston-mirror と同じ)
 */
#include "config.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <ucontext.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <xkbcommon/xkbcommon.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include <libweston/backend-win32.h>
#include <libweston/backend-rdp.h> /* weston_rdprail_api、weston_surface_rail_state (rdprail-shell と同じ形) */
#include "shared/helpers.h"
#include "backend.h"
#include "libweston-internal.h"
#include "pixman-renderer.h"
#include "presentation-time-server-protocol.h"
#include "w32api.h"
#include "clip.h"
#include "textinput.h"
#include "gpubuf.h"
#include "fracscale.h"
#include "singlepix.h"
#include "monitors.h"
#include "frame.h"

#define WM_APP_WAKE (W32_WM_APP + 1)
#define MAX_VIEWS 32

struct w32_backend;

struct w32_window {
	/* 先頭に置く: rdprail-shell は surface->backend_state をこの型として読み書きする (最小化や最大化の要求) */
	struct weston_surface_rail_state rail;
	struct wl_list link;
	struct w32_backend *b;
	struct weston_surface *surface;
	struct wl_listener destroy_listener;
	uint32_t id;
	w32_handle hwnd, dc, dib, old_bmp;
	uint32_t *bits;
	pixman_image_t *image;
	int dib_w, dib_h;
	int x, y, w, h; /* 今の Windows の窓 (画面の座標) */
	bool shown, popup, seen, dirty;
	bool retry; /* アプリの GPU の絵がまだ描き終わっていなかった (少し後に出し直す) */
	unsigned gpu_frames; /* 出したアプリの GPU の絵の数 (1、120、600 枚目の点をログに出す) */
	bool iconic; /* Windows の側で最小化されている (WM_SIZE で覚える) */
	int px_logged_w; /* window_update_px_scale が最後に記録した面の幅 */
	int px_scale_logged; /* buffer_scale のために画素で描く形にしないことを記録した (1。小数の倍率とみて 1:1 なら 2) */
	int frac_kicked;     /* この buffer_scale で描き始めたので configure を送り直した (window_update_px_scale) */
	uint32_t self_scale120; /* 倍率を自分で見る入れ子のコンポジタに、この倍率で configure を送り直した (同じ所) */
	bool framed;   /* Windows の枠を付けた (window_update_frame)。x、y、w、h は中身 (クライアントの四角) */
	bool nest;     /* 入れ子のコンポジタの窓 (ydk_nest_v1.set_frame か gui-frame の +app_id。枠のほか、画素で描かせ、
	                * Windows キーを渡す) */
	bool nest_by_app_id; /* nest は gui-frame の +app_id による (ydk-nest がいない。閉じたら xdg_toplevel.close だけ) */
	char app_id_logged[256]; /* weston.log に最後に出した app_id (window_update_frame の app_id と同じ大きさ。短いと
	                          * 長い app_id で毎回出る) */
	bool sizemove; /* Windows の移動か大きさの変更のループの中 (WM_ENTERSIZEMOVE から WM_EXITSIZEMOVE まで) */
	bool size_dirty;      /* ループの中で大きさが変わり、まだ頼んでいない (入れ子のコンポジタの窓。live_resize) */
	uint64_t size_sent_ms; /* ループの中で最後に大きさを頼んだとき */
	/* 全画面 (入れ子のコンポジタの窓。Alt+Enter とシステムメニュー。window_set_fullscreen) と、戻す窓の四角 */
	bool fullscreen;
	struct w32_rect restore_rect;
	bool sysmenu_added;
	bool self_pos; /* 自分で SetWindowPos している (その WM_MOVE を Weston に返さない) */
	unsigned size_logs; /* 枠を付けた窓の大きさが変わったときに weston.log に出した回数 (log_frame_size) */
	uint64_t size_sig;  /* 前に出したときのビューの大きさと位置の印 (log_frame_size) */
	/* 枠の端で変えて snap で頼んだ中身の大きさ (画面の画素) と、その大きさを保つ期限 (CLOCK_MONOTONIC の ms。0 なら無し。
	 * frame_hold) */
	int want_w, want_h;
	uint64_t want_ms;
	uint32_t ex;   /* 拡張スタイル */
	bool tracking; /* WM_MOUSELEAVE を頼んである */
	w32_handle icon;
	uint32_t last_want; /* 最後に当てたシェルの要求 (rail.showState_requested) */
	int z;
	int nviews;
	struct weston_view *views[MAX_VIEWS]; /* 上から下の順 */
	char label[1024]; /* 長い日本語の題でも閉じる ' が切れないように (256 だと Firefox の題で切れた) */
	/* win32-gpu-rail: DirectComposition で出す (ydkproc.exe の ydk_present_*)。NULL なら layered window */
	void *pw;
	pixman_region32_t input; /* 窓の形にした入力の範囲 (窓の座標) */
	bool input_set;
	/* 主のサーフェスの絵の大きさと窓の中の大きさを weston.log に出した回数と、そのときの形 (HiDPI の確かめ) */
	int scale_logs, scale_kind;
	/* 窓を出す倍率と座標の直し方のモニター (b->mons の添字。まだ決めていなければ -1。window_pick_mon) */
	int mon;
	int painted_mon;      /* 最後に描いたときの mon */
	bool moving;          /* ボタンを押したまま窓の位置が変わった (動かしている間はカーソルのあるモニターにする) */
	pixman_box32_t lbox;  /* ビューを合わせた四角 (論理の画素。sync_windows が作る) */
	/* win32-gpu-rail: 段ごとに今出しているもの。段が減ったり中身が替わったりしたら weston.log に出す (中身の段が抜けて
	 * 窓が透ける件の調べ。internal/history/win32-rail-log.md) */
	struct w32_layer_note {
		uintptr_t surface; /* 比べるだけ (指す先は見ない)。0 なら段が無い */
		int w, h;
		char kind; /* 'g' アプリの GPU の絵、'c' CPU の絵 */
	} lay[MAX_VIEWS];
	int nlay, lay_logs;
};

/* ydkproc.exe が出す DirectComposition の口 (src/ydkproc/present.cpp) */
struct w32_present {
	long (W32 *init)(void);
	void *(W32 *window)(void *hwnd);
	long (W32 *layer)(void *pw, int idx, int x, int y, int w, int h, int opaque, const void *bits, int stride);
	/* bits (bw x bh) を w x h に伸び縮みさせて出す (HiDPI。DWM が伸び縮みさせる)。古い ydkproc には無い */
	long (W32 *layer_scaled)(void *pw, int idx, int x, int y, int w, int h, int opaque, const void *bits, int bw, int bh,
				 int stride);
	void (W32 *trim)(void *pw, int n);
	long (W32 *commit)(void);
	void (W32 *window_destroy)(void *pw);
	/* アプリの GPU の絵 (gpubuf.c)。古い ydkproc には無い */
	long (W32 *layer_gpu)(void *pw, int idx, int x, int y, int w, int h, int opaque, void *tex, void *acquire,
			      uint64_t acq_value, void *release, uint64_t rel_value);
	long (W32 *probe)(void *tex, unsigned *out); /* 確かめ用 (無くてもよい) */
	long (W32 *read)(void *tex, void *acquire, uint64_t acq_value, void *release, uint64_t rel_value, void *bits,
			 int stride); /* layered window に戻った窓のため */
	struct w32_gpu_ops gpu;
};

/* 枠を付けた窓のスタイル (window_update_frame) */
#define FRAME_STYLE ((uint32_t)W32_WS_CAPTION | W32_WS_SYSMENU | W32_WS_MINIMIZEBOX | W32_WS_MAXIMIZEBOX | W32_WS_THICKFRAME)

enum ev_type {
	E_MOTION, E_BUTTON, E_AXIS, E_KEY, E_FOCUS_IN, E_FOCUS_OUT, E_CLOSE, E_MINIMIZE, E_RESTORE, E_CLIP,
	E_IME_PREEDIT, E_IME_COMMIT, E_LEAVE, E_MOVED, E_RESIZED
};

struct w32_event {
	enum ev_type type;
	struct timespec t;
	double x, y;
	uint32_t a, b;
	uint32_t win;  /* 窓の id (WndProc が積んだ後に窓が無くなっていることがある) */
	w32_handle other; /* E_FOCUS_OUT: フォーカスが移る先 */
	/* E_IME_*: IME の文字 (UTF-16、n 単位)、変換の文節の印 (1 単位に 1 バイト)、カーソル。drain が解放する */
	uint16_t *s;
	uint8_t *attr;
	int n, cursor;
};

struct w32_output {
	struct weston_output base;
	struct weston_mode mode;
	struct wl_event_source *finish_frame_timer;
	int64_t vblank; /* 次に finish_frame で渡す「表示した時刻」(ns。w32_output_repaint) */
	pixman_image_t *dummy;
	uint32_t dummy_px;
	int mon; /* b->mons の添字 */
};

struct w32_head {
	struct weston_head base;
	int mon;
};

struct w32_backend {
	struct weston_backend base;
	struct weston_compositor *compositor;
	struct weston_seat seat;
	bool seat_ready;
	const struct weston_rdprail_shell_api *shell_api;
	void *shell_context;
	bool self_show; /* 自分で ShowWindow している (その WM_SIZE をシェルに返さない) */
	struct w32_clip *clip; /* クリップボード (clip.c) */
	struct w32_ti *ti;     /* 日本語入力 (textinput.c) */
	uint32_t focus_win;    /* Windows のフォーカスのある窓の id */
	uint64_t keys_down[4]; /* Weston に押したと渡したキー (IME が使ったキーを離したことにしない) */
	struct wl_list pending_icons; /* 窓より先に来たアイコン (struct pending_icon) */
	struct wl_list windows;
	uint32_t next_id;
	w32_handle inst, msg_hwnd, arrow;
	int vx, vy, vw, vh; /* 仮想スクリーン (画面の画素) */
	/* HiDPI: モニターごとの表示倍率と、Weston の出力の並び (論理の画素。monitors.c)。[0] が主モニター。起動したときに
	 * 調べ、後から変わっても追わない */
	struct w32_mon mons[W32_MAX_MONS];
	struct w32_output *outputs[W32_MAX_MONS];
	int nmon;
	int cursor_mon; /* カーソルの絵の倍率のモニター (ポインターのある窓のもの) */
	/* ボタンを押した窓と、そのときの主のサーフェスの位置と大きさ (窓を動かしているかを見る) */
	uint32_t press_win;
	int32_t press_x, press_y, press_w, press_h;
	int ptr_px, ptr_py; /* 最後に受けたマウスの位置 (画面の画素。窓を動かしている間のモニターを決める) */
	bool ptr_seen;
	bool dpi_logged, display_logged;
	struct w32_frac *frac; /* wp_fractional_scale_v1 (fracscale.c) */
	struct wl_global *singlepix; /* wp_single_pixel_buffer_manager_v1 (singlepix.c) */
	struct w32_frame *frame; /* どの窓に Windows の枠を付けるか (frame.c) */
	/* カーソル (Linux 側の pointer の sprite から作る) */
	w32_handle cursor;
	bool cursor_hidden, cursor_dirty;
	struct weston_surface *cursor_surface;
	struct wl_listener cursor_commit_listener, cursor_destroy_listener;
	/* 起こし役 */
	pthread_t waker;
	bool waker_started;
	int ack[2], stop[2];
	bool wake_pending, quit;
	/* Windows の移動のループ (題の帯や枠の端をつかんでいる間) の中の窓の数と、回しの 1 回分を行っている間 (pump)。
	 * ループの中は w32_run が回らないので、起こされたときとタイマーで pump を呼ぶ */
	int modal;
	bool in_pump;
	void (*prev_exit)(struct weston_compositor *);
	/* WndProc が積んだ出来事 */
	struct w32_event *ev;
	int nev, cap;
	bool keyboard_in;
	uint32_t buttons; /* 押しているボタンの数 (SetCapture を外す目安) */
	uint32_t zorder[256];
	int nz;
	/* win32-gpu-rail (YDK_W32_PRESENT=gpu。ydkd が付ける) */
	bool gpu;
	struct w32_present present;
	uint32_t *scratch; /* サーフェスの中身を取り出す所 */
	size_t scratch_size;
	uint32_t *scratch2; /* 伸び縮みさせる前の中身 */
	size_t scratch2_size;
	bool present_err_logged;
	struct w32_gpu *gpubuf; /* アプリの GPU の絵を受ける (ydk_gpu_v1。gpubuf.c) */
	struct wl_event_source *retry_timer; /* 描き終わっていなかった絵を出し直す */
};

static struct w32_backend *the_backend; /* WndProc から (1 プロセスに 1 つ) */
static const w32_wchar CLASS_NAME[] = u"ydk-weston";

static inline struct w32_backend *to_w32_backend(struct weston_compositor *c)
{
	return container_of(c->backend, struct w32_backend, base);
}

static inline struct w32_output *to_w32_output(struct weston_output *base)
{
	return container_of(base, struct w32_output, base);
}

/* --- 論理の画素と画面の画素 (HiDPI) ------------------------------------------------------------- */

static inline int iround(double v)
{
	return v < 0 ? -(int)(-v + 0.5) : (int)(v + 0.5);
}

static inline int ifloor(double v)
{
	int i = (int)v;
	return v < i ? i - 1 : i;
}

static inline int iceil(double v)
{
	int i = (int)v;
	return v > i ? i + 1 : i;
}

/* 窓を出すモニター (まだ決めていなければ主モニター) */
static inline const struct w32_mon *win_mon(const struct w32_window *win)
{
	return &win->b->mons[win->mon >= 0 && win->mon < win->b->nmon ? win->mon : 0];
}

/* Weston の大域の座標 (論理の画素) を、窓のモニターの直し方で画面の画素に */
static inline int win_px_x(const struct w32_window *win, double x)
{
	return iround(w32_mon_px_x(win_mon(win), x));
}

static inline int win_px_y(const struct w32_window *win, double y)
{
	return iround(w32_mon_px_y(win_mon(win), y));
}

/* 論理の画素の長さ (サーフェスの大きさ) を画面の画素に */
static inline int win_px_len(const struct w32_window *win, double v)
{
	return iround(v * win_mon(win)->scale);
}

/* 画面の点を含むモニター。どれにも入らなければいちばん近いもの */
static int mon_at_px(const struct w32_backend *b, int x, int y)
{
	int best = 0;
	int64_t bd = INT64_MAX;
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		int64_t dx = x < m->px ? m->px - x : x >= m->px + m->pw ? x - (m->px + m->pw - 1) : 0;
		int64_t dy = y < m->py ? m->py - y : y >= m->py + m->ph ? y - (m->py + m->ph - 1) : 0;
		if (dx * dx + dy * dy < bd) {
			bd = dx * dx + dy * dy;
			best = i;
		}
	}
	return best;
}

/* --- 出来事の列 --------------------------------------------------------------------------- */

static struct w32_event *push(struct w32_backend *b, enum ev_type type)
{
	if (b->nev == b->cap) {
		int cap = b->cap ? b->cap * 2 : 64;
		struct w32_event *n = realloc(b->ev, cap * sizeof *n);
		if (!n)
			return NULL;
		b->ev = n;
		b->cap = cap;
	}
	struct w32_event *e = &b->ev[b->nev++];
	memset(e, 0, sizeof *e);
	e->type = type;
	clock_gettime(CLOCK_MONOTONIC, &e->t);
	return e;
}

static struct w32_window *find_hwnd(struct w32_backend *b, w32_handle hwnd)
{
	struct w32_window *win;
	wl_list_for_each(win, &b->windows, link)
		if (win->hwnd == hwnd)
			return win;
	return NULL;
}

static struct w32_window *find_id(struct w32_backend *b, uint32_t id)
{
	struct w32_window *win;
	wl_list_for_each(win, &b->windows, link)
		if (win->id == id)
			return win;
	return NULL;
}

/* Windows のスキャンコード (lParam の 16〜23 と拡張の 24) を evdev のキーの番号に。拡張でない 1〜88 は同じ番号 */
static uint32_t scancode_to_evdev(int64_t lp, uint64_t vk)
{
	uint32_t sc = (lp >> 16) & 0xff;
	bool ext = (lp >> 24) & 1;
	if (vk == W32_VK_PAUSE)
		return KEY_PAUSE;
	if (vk == W32_VK_NUMLOCK)
		return KEY_NUMLOCK; /* Windows は NumLock を拡張の 0x45 で渡す */
	if (ext) {
		switch (sc) {
		case 0x1c: return KEY_KPENTER;
		case 0x1d: return KEY_RIGHTCTRL;
		case 0x35: return KEY_KPSLASH;
		case 0x37: return KEY_SYSRQ;
		case 0x38: return KEY_RIGHTALT;
		case 0x47: return KEY_HOME;
		case 0x48: return KEY_UP;
		case 0x49: return KEY_PAGEUP;
		case 0x4b: return KEY_LEFT;
		case 0x4d: return KEY_RIGHT;
		case 0x4f: return KEY_END;
		case 0x50: return KEY_DOWN;
		case 0x51: return KEY_PAGEDOWN;
		case 0x52: return KEY_INSERT;
		case 0x53: return KEY_DELETE;
		case 0x5b: return KEY_LEFTMETA;
		case 0x5c: return KEY_RIGHTMETA;
		case 0x5d: return KEY_COMPOSE;
		default: return 0;
		}
	}
	switch (sc) {
	case 0x70: return KEY_KATAKANAHIRAGANA;
	case 0x73: return KEY_RO;
	case 0x79: return KEY_HENKAN;
	case 0x7b: return KEY_MUHENKAN;
	case 0x7d: return KEY_YEN;
	}
	return sc >= 1 && sc <= 88 ? sc : 0;
}

/* --- WndProc (Weston を呼ばずに積むだけ) ------------------------------------------------------ */

static bool is_ours(struct w32_backend *b, w32_handle h)
{
	return h && find_hwnd(b, h) != NULL;
}

/* 押しているボタンは自分で覚える (押していないボタンを離すと、Weston のボタンの数が狂う)。押している間は SetCapture で
 * 窓の外のマウスも受ける */
static void push_button(struct w32_backend *b, struct w32_window *win, uint32_t button, bool down)
{
	uint32_t bit = 1u << (button - BTN_LEFT);
	if (down == !!(b->buttons & bit))
		return;
	struct w32_event *e = push(b, E_BUTTON);
	if (!e)
		return;
	e->a = button;
	e->b = down;
	e->win = win->id;
	e->x = down && !b->buttons; /* 最初のボタン (drain が窓の位置を覚える) */
	if (down) {
		if (!b->buttons)
			w32.SetCapture(win->hwnd);
		b->buttons |= bit;
	} else {
		b->buttons &= ~bit;
		if (!b->buttons)
			w32.ReleaseCapture();
	}
}

/* IME の文字 (what は GCS_*。attr なら 1 単位 1 バイトの印) を読む。*n は UTF-16 の単位の数 */
static void *ime_string(w32_handle himc, uint32_t what, bool attr, int *n)
{
	*n = 0;
	int32_t bytes = w32.ImmGetCompositionStringW(himc, what, NULL, 0);
	if (bytes <= 0 || bytes > (1 << 20))
		return NULL;
	void *s = malloc((size_t)bytes + 2);
	if (!s)
		return NULL;
	bytes = w32.ImmGetCompositionStringW(himc, what, s, (uint32_t)bytes);
	if (bytes < 0) {
		free(s);
		return NULL;
	}
	*n = attr ? bytes : bytes / 2;
	return s;
}

/* WM_IME_COMPOSITION: 確定した文字と変換中の文字を積む (Weston の処理の外で textinput.c に渡す) */
static void ime_composition(struct w32_backend *b, w32_handle hwnd, int64_t lp)
{
	w32_handle himc = w32.ImmGetContext(hwnd);
	if (!himc)
		return;
	struct w32_event *e;
	int n, an;
	if (lp & W32_GCS_RESULTSTR) {
		uint16_t *s = ime_string(himc, W32_GCS_RESULTSTR, false, &n);
		if (s && (e = push(b, E_IME_COMMIT))) {
			e->s = s;
			e->n = n;
		} else {
			free(s);
		}
	}
	if (lp & W32_GCS_COMPSTR) {
		uint16_t *s = ime_string(himc, W32_GCS_COMPSTR, false, &n);
		uint8_t *attr = lp & W32_GCS_COMPATTR ? ime_string(himc, W32_GCS_COMPATTR, true, &an) : NULL;
		if (attr && an != n) {
			free(attr);
			attr = NULL;
		}
		int cursor = lp & W32_GCS_CURSORPOS ? w32.ImmGetCompositionStringW(himc, W32_GCS_CURSORPOS, NULL, 0) : n;
		if ((e = push(b, E_IME_PREEDIT))) {
			e->s = s;
			e->n = s ? n : 0;
			e->attr = attr;
			e->cursor = cursor;
		} else {
			free(s);
			free(attr);
		}
	} else if (!(lp & W32_GCS_RESULTSTR)) {
		push(b, E_IME_PREEDIT); /* 変換中の文字が消えた */
	}
	w32.ImmReleaseContext(hwnd, himc);
}

/*
 * 入れ子のコンポジタの窓 (枠を付けた窓) が前面にある間は、Windows キーとその組み合わせ (Hyprland の Super+Q など) を
 * Windows のシェルより先に横取りして Linux に渡す (リモートデスクトップの「Windows キーの組み合わせをリモートに」と同じ)。
 * 低レベルのキーボードフックは、掛けたスレッド (Weston の回し) の上で呼ばれる。Win+L と Ctrl+Alt+Del は取れない
 */
static w32_handle kb_hook;
static bool kb_win_down; /* Windows キーを Linux に渡して押したまま */

static int64_t W32 kb_hook_proc(int32_t code, uint64_t wp, int64_t lp)
{
	struct w32_backend *b = the_backend;
	if (code == 0 /* HC_ACTION */ && b) {
		/* KBDLLHOOKSTRUCT: vkCode, scanCode, flags, time */
		const uint32_t *k = (const uint32_t *)(uintptr_t)lp;
		uint32_t vk = k[0], sc = k[1], fl = k[2];
		bool up = fl & 0x80 /* LLKHF_UP */, winkey = vk == 0x5b || vk == 0x5c;
		struct w32_window *win = find_hwnd(b, w32.GetForegroundWindow());
		if (win && win->nest && (winkey || kb_win_down)) {
			if (winkey)
				kb_win_down = !up;
			int64_t klp = (int64_t)(sc & 0xff) << 16 | (int64_t)(fl & 1 /* LLKHF_EXTENDED */) << 24;
			uint32_t key = scancode_to_evdev(klp, vk);
			struct w32_event *e;
			if (key && (e = push(b, E_KEY))) {
				e->a = key;
				e->b = !up;
			}
			return 1; /* Windows のシェルに渡さない */
		}
		if (winkey && up)
			kb_win_down = false;
	}
	return w32.CallNextHookEx(kb_hook, code, wp, lp);
}

static void kb_hook_install(struct w32_backend *b)
{
	kb_hook = w32.SetWindowsHookExW(13 /* WH_KEYBOARD_LL */, (void *)kb_hook_proc, b->inst, 0);
	if (kb_hook)
		weston_log("win32: 入れ子のコンポジタのウィンドウに Windows キーの組み合わせを渡せます (低レベルのキーボードフック)\n");
	else
		weston_log("win32: 低レベルのキーボードフックを掛けられません (err %u)。Windows キーの組み合わせは Windows が取ります\n",
			   w32.GetLastError());
}

/* 枠を付けた窓の中身の四角 (画面の画素) が Weston の窓と違えば、E_RESIZED を積む (drain がシェルの snap で頼む) */
static uint64_t mono_ms(void);
static bool frame_geometry(struct w32_backend *b, struct w32_window *win, struct weston_geometry *g);

static void push_resized(struct w32_backend *b, struct w32_window *win, w32_handle hwnd)
{
	struct w32_point o = {0, 0};
	struct w32_rect cr;
	struct w32_event *e;
	if (w32.ClientToScreen(hwnd, &o) && w32.GetClientRect(hwnd, &cr) && cr.right > 0 && cr.bottom > 0 &&
	    (cr.right != win->w || cr.bottom != win->h) && (e = push(b, E_RESIZED))) {
		e->win = win->id;
		e->x = o.x, e->y = o.y;
		e->a = (uint32_t)cr.right, e->b = (uint32_t)cr.bottom;
	}
}

/*
 * Windows の移動のループ: 題の帯や枠の端をつかむと、Windows は離すまで自分のループでメッセージを回すので、w32_run は
 * 回らない (前は離すまで Weston ごと止まり、どの窓の絵も止まった)。ループの中では、起こし役の WM_APP_WAKE と、つかんだ
 * 窓のタイマー (TIMER_MODAL) で pump を呼ぶ。入れ子のコンポジタの窓は、つかんでいる間も大きさを間引いて頼む (live_resize)。
 * ほかの窓 (Waydroid など) は離したときに 1 回 (Android は configure のたびにディスプレイを作り直すので)
 */
#define TIMER_MODAL 0x59444bu
#define LIVE_RESIZE_MS 50
static void pump(struct w32_backend *b);
static void window_set_fullscreen(struct w32_window *win, bool on);
#define SC_YDK_FULLSCREEN 0x1010 /* システムメニューの「全画面」(0xf000 より小さい 16 の倍数) */

static void live_resize(struct w32_backend *b, struct w32_window *win)
{
	uint64_t now = mono_ms();
	if (win->size_dirty && win->nest && now - win->size_sent_ms >= LIVE_RESIZE_MS) {
		win->size_dirty = false;
		win->size_sent_ms = now;
		push_resized(b, win, win->hwnd);
	}
}

static int64_t W32 wndproc(w32_handle hwnd, uint32_t m, uint64_t wp, int64_t lp)
{
	struct w32_backend *b = the_backend;
	if (!b)
		return w32.DefWindowProcW(hwnd, m, wp, lp);
	if (hwnd == b->msg_hwnd) {
		if (m == WM_APP_WAKE) {
			b->wake_pending = true;
			if (b->modal)
				pump(b);
			return 0;
		}
		if (m == W32_WM_CLIPBOARDUPDATE) {
			push(b, E_CLIP);
			return 0;
		}
		return w32.DefWindowProcW(hwnd, m, wp, lp);
	}
	struct w32_window *win = find_hwnd(b, hwnd);
	if (!win)
		return w32.DefWindowProcW(hwnd, m, wp, lp);
	struct w32_event *e;
	switch (m) {
	case W32_WM_MOUSEMOVE:
		/* 画面の画素で積み、drain が窓のモニターの直し方で論理の画素にする */
		if ((e = push(b, E_MOTION))) {
			e->x = win->x + (int16_t)(lp & 0xffff);
			e->y = win->y + (int16_t)((lp >> 16) & 0xffff);
			e->win = win->id;
		}
		/* 窓から出たら知らせてもらう (Weston のポインターのフォーカスを外す。外さないとホバーが残る)。本物のカーソルが
		 * 窓の上にあるときだけ頼む (窓のメッセージで送った動き (試験) では、カーソルが外にあるのですぐに出たことになる) */
		if (!win->tracking) {
			struct w32_point c;
			if (w32.GetCursorPos(&c) && c.x >= win->x && c.x < win->x + win->w && c.y >= win->y &&
			    c.y < win->y + win->h) {
				struct w32_trackmouseevent tme = {sizeof tme, W32_TME_LEAVE, hwnd, 0, 0};
				win->tracking = w32.TrackMouseEvent(&tme) != 0;
			}
		}
		return 0;
	case W32_WM_MOUSELEAVE:
		win->tracking = false;
		push(b, E_LEAVE);
		return 0;
	case W32_WM_LBUTTONDOWN:
	case W32_WM_LBUTTONUP:
		push_button(b, win, BTN_LEFT, m == W32_WM_LBUTTONDOWN);
		return 0;
	case W32_WM_RBUTTONDOWN:
	case W32_WM_RBUTTONUP:
		push_button(b, win, BTN_RIGHT, m == W32_WM_RBUTTONDOWN);
		return 0;
	case W32_WM_MBUTTONDOWN:
	case W32_WM_MBUTTONUP:
		push_button(b, win, BTN_MIDDLE, m == W32_WM_MBUTTONDOWN);
		return 0;
	case W32_WM_XBUTTONDOWN:
	case W32_WM_XBUTTONUP:
		push_button(b, win, ((wp >> 16) & 0xffff) == 1 ? BTN_SIDE : BTN_EXTRA, m == W32_WM_XBUTTONDOWN);
		return 1;
	case W32_WM_MOUSEWHEEL:
	case W32_WM_MOUSEHWHEEL:
		/* ホイールの座標は画面の座標 (窓の外のマウスの位置のこともある)。先にポインターをそこへ動かす */
		if ((e = push(b, E_MOTION))) {
			e->x = (int16_t)(lp & 0xffff);
			e->y = (int16_t)((lp >> 16) & 0xffff);
			e->win = win->id;
		}
		if ((e = push(b, E_AXIS))) {
			int delta = (int16_t)((wp >> 16) & 0xffff);
			e->a = m == W32_WM_MOUSEWHEEL ? WL_POINTER_AXIS_VERTICAL_SCROLL : WL_POINTER_AXIS_HORIZONTAL_SCROLL;
			/* Windows の上向きは正、Wayland の下向きは正。1 段 (120) を 10 にする (libinput と同じ) */
			e->x = (m == W32_WM_MOUSEWHEEL ? -delta : delta) * 10.0 / 120;
			e->b = (uint32_t)(int32_t)((m == W32_WM_MOUSEWHEEL ? -delta : delta) / 120);
		}
		return 0;
	case W32_WM_CAPTURECHANGED:
		/* ほかに取られた (Alt+Tab など): 押していたボタンを離したことにする */
		if (b->buttons && !is_ours(b, (w32_handle)lp)) {
			for (uint32_t btn = BTN_LEFT; btn <= BTN_EXTRA; btn++)
				if ((b->buttons & (1u << (btn - BTN_LEFT))) && (e = push(b, E_BUTTON)))
					e->a = btn, e->b = 0;
			b->buttons = 0;
		}
		return 0;
	case W32_WM_KEYDOWN:
	case W32_WM_KEYUP:
	case W32_WM_SYSKEYDOWN:
	case W32_WM_SYSKEYUP: {
		bool down = m == W32_WM_KEYDOWN || m == W32_WM_SYSKEYDOWN;
		/* IME が使ったキー (変換中の入力) は Linux の側に渡さない */
		if (wp == W32_VK_PROCESSKEY)
			return 0;
		if (m == W32_WM_SYSKEYDOWN && wp == W32_VK_F4) {
			/* Alt+F4 は Windows と同じく窓を閉じる */
			if ((e = push(b, E_CLOSE)))
				e->win = win->id;
			return 0;
		}
		if (m == W32_WM_SYSKEYDOWN && wp == W32_VK_RETURN && win->nest && win->framed) {
			/* Alt+Enter: 入れ子のコンポジタの窓の全画面を切り替える (Enter は Linux に渡さない。離しは key_track が捨てる) */
			if (!((lp >> 30) & 1))
				window_set_fullscreen(win, !win->fullscreen);
			return 0;
		}
		/* キーの繰り返しは Wayland のアプリが自分で行う (wl_keyboard.repeat_info) */
		if (down && ((lp >> 30) & 1))
			return 0;
		uint32_t key = scancode_to_evdev(lp, wp);
		if (key && (e = push(b, E_KEY))) {
			e->a = key;
			e->b = down;
		}
		return 0; /* Alt で Windows のメニューに入らない */
	}
	case W32_WM_CHAR:
	case W32_WM_SYSCHAR:
	case W32_WM_IME_CHAR:
		return 0;
	/* IME (text-input を有効にしたアプリの窓にだけ付く。textinput.c) */
	case W32_WM_IME_SETCONTEXT:
		/* 変換中の文字は IME の窓に描かせない (アプリが preedit として描く)。候補の窓は IME が出す */
		lp &= ~(int64_t)0x80000000LL; /* ISC_SHOWUICOMPOSITIONWINDOW */
		return w32.DefWindowProcW(hwnd, m, wp, lp);
	case W32_WM_IME_STARTCOMPOSITION:
		return 0;
	case W32_WM_IME_COMPOSITION:
		ime_composition(b, hwnd, lp);
		return 0;
	case W32_WM_IME_ENDCOMPOSITION:
		push(b, E_IME_PREEDIT); /* 変換中の文字を消す (n = 0) */
		return 0;
	case W32_WM_SETFOCUS:
		if ((e = push(b, E_FOCUS_IN)))
			e->win = win->id;
		return 0;
	case W32_WM_KILLFOCUS:
		if ((e = push(b, E_FOCUS_OUT))) {
			e->win = win->id;
			e->other = (w32_handle)wp;
		}
		return 0;
	case W32_WM_MOUSEACTIVATE:
		return win->popup ? W32_MA_NOACTIVATE : 1 /* MA_ACTIVATE */;
	case W32_WM_SETCURSOR:
		if ((lp & 0xffff) == W32_HTCLIENT) {
			w32.SetCursor(b->cursor_hidden ? NULL : b->cursor ? b->cursor : b->arrow);
			return 1;
		}
		break;
	case W32_WM_NCHITTEST:
		/* 枠を付けた窓は、題の帯とボタンを Windows に任せる */
		if (win->framed)
			break;
		return W32_HTCLIENT;
	case W32_WM_PAINT:
		/* win32-rail の枠を付けた窓 (layered window でない): 中身を描いた DIB から写す (window_present が描いた後に、
		 * 隠れていた所が出たときなど) */
		if (win->framed && !win->pw && win->dc) {
			uint64_t ps[9]; /* PAINTSTRUCT (72 バイト) */
			w32_handle dc = w32.BeginPaint(hwnd, ps);
			if (dc)
				w32.BitBlt(dc, 0, 0, win->dib_w, win->dib_h, win->dc, 0, 0, W32_SRCCOPY);
			w32.EndPaint(hwnd, ps);
			return 0;
		}
		break;
	case W32_WM_ENTERSIZEMOVE:
		/* 移動のループに入った (上の「Windows の移動のループ」) */
		if (!win->sizemove) {
			win->sizemove = true;
			win->size_dirty = false;
			b->modal++;
			w32.SetTimer(hwnd, TIMER_MODAL, 16, NULL);
		}
		break;
	case W32_WM_EXITSIZEMOVE:
		/* 移動のループを出た。中身の四角 (画面の画素) を Weston に知らせる (入れ子のコンポジタでない窓は、ここで初めて) */
		if (win->sizemove) {
			win->sizemove = false;
			win->size_dirty = false;
			b->modal--;
			w32.KillTimer(hwnd, TIMER_MODAL);
		}
		if (win->framed)
			push_resized(b, win, hwnd);
		break;
	case W32_WM_TIMER:
		if (wp == TIMER_MODAL) {
			if (win->sizemove)
				live_resize(b, win);
			if (b->modal)
				pump(b);
			return 0;
		}
		break;
	case W32_WM_MOVE: {
		/* 枠を付けた窓をユーザーが題の帯で動かした。中身の左上 (画面の画素) を Weston に知らせる。最小化の WM_MOVE
		 * (-32000, -32000) は WM_SIZE より先に来る (win->iconic はまだ立っていない) ので、窓のスタイルで見る。知らせると
		 * Weston の窓がそこへ動き、戻したときに窓が画面の外に出る */
		struct w32_point o = {0, 0};
		if (win->framed && !win->self_pos && !w32.IsIconic(hwnd) && w32.ClientToScreen(hwnd, &o) && (e = push(b, E_MOVED))) {
			e->win = win->id;
			e->x = o.x, e->y = o.y;
		}
		break;
	}
	case W32_WM_SIZE: {
		/* タスクバーのボタン、Win+D などで Windows の側が最小化した、または戻した。シェルに知らせる (自分の
		 * ShowWindow から来たものは返さない) */
		bool min = wp == W32_SIZE_MINIMIZED;
		if (min != win->iconic) {
			win->iconic = min;
			if (!b->self_show && !win->popup && (e = push(b, min ? E_MINIMIZE : E_RESTORE)))
				e->win = win->id;
		}
		/* 枠を付けた窓の大きさを、移動のループの外で Windows が変えた (Win+矢印や画面の端への Aero Snap、Windows の
		 * 最大化)。ループの中のものは WM_EXITSIZEMOVE で知らせる */
		if (win->framed && !min && !win->sizemove && !win->self_pos && !b->self_show && win->w > 0)
			push_resized(b, win, hwnd);
		/* ループの中: 入れ子のコンポジタの窓は、タイマーで間引いて頼む (live_resize) */
		if (win->framed && !min && win->sizemove)
			win->size_dirty = true;
		break;
	}
	case W32_WM_CLOSE:
		if ((e = push(b, E_CLOSE)))
			e->win = win->id;
		return 0;
	case W32_WM_SYSCOMMAND:
		/* 枠を付けた窓の最大化と元に戻す (ボタン、題の帯のダブルクリック、Win+↑↓) は Windows に任せる。変わった中身の
		 * 四角は WM_SIZE (SIZE_MAXIMIZED、SIZE_RESTORED) でシェルの snap で頼む。Windows が最大化の状態を持つので、ボタンが
		 * 「元に戻す」の形になり、戻す大きさも Windows が覚えている (枠の端で変えた後の大きさ) */
		if ((wp & 0xfff0) == W32_SC_CLOSE) {
			if ((e = push(b, E_CLOSE)))
				e->win = win->id;
			return 0;
		}
		if ((wp & 0xfff0) == SC_YDK_FULLSCREEN) {
			window_set_fullscreen(win, !win->fullscreen);
			return 0;
		}
		break;
	case W32_WM_DPICHANGED:
		/* Windows が窓の DPI を変えた (窓の大部分が倍率の違うモニターに入った)。窓の倍率と大きさは Weston の側で
		 * 決める (window_pick_mon) ので、勧められた四角は使わない */
		if (!b->dpi_logged) {
			b->dpi_logged = true;
			weston_log("win32: ウィンドウ %u の Windows の DPI が %u になりました (倍率は Weston の側で決めます。以後は出しません)\n",
				   win->id, (unsigned)(wp & 0xffff));
		}
		return 0;
	case W32_WM_DISPLAYCHANGE:
		if (!b->display_logged) {
			b->display_logged = true;
			weston_log("win32: 画面の構成が変わりました。モニターの並びと倍率は、Weston を起動し直すまで前のままです\n");
		}
		break;
	}
	return w32.DefWindowProcW(hwnd, m, wp, lp);
}

/* --- 出来事を Weston に渡す (回しの上で、Weston の処理の外から) ----------------------------------- */

/* Weston に押したと渡したキーか (IME が使ったキー (VK_PROCESSKEY) は渡さないので、その離しも渡さない) */
static bool key_track(struct w32_backend *b, uint32_t key, bool down)
{
	uint64_t bit = 1ull << (key & 63), *w = &b->keys_down[(key >> 6) & 3];
	if (down) {
		*w |= bit;
		return true;
	}
	if (!(*w & bit))
		return false;
	*w &= ~bit;
	return true;
}

static void drain(struct w32_backend *b)
{
	struct weston_seat *seat = &b->seat;
	for (int i = 0; i < b->nev; i++) {
		/* 写してから扱う: ここから IME を付け外しすると WndProc が同期で呼ばれ、出来事を積んで b->ev を広げ直す
		 * ことがある */
		struct w32_event ev = b->ev[i], *e = &ev;
		struct w32_window *win = e->win ? find_id(b, e->win) : NULL;
		switch (e->type) {
		case E_MOTION: {
			/* WndProc は画面の画素で積む。受けた窓の直し方で論理の画素にする (窓の中の点が、Weston の上でもその窓の
			 * ビューに入る。窓が消えていたら、点のあるモニターの直し方) */
			int mi = win && win->mon >= 0 ? win->mon : mon_at_px(b, iround(e->x), iround(e->y));
			const struct w32_mon *m = &b->mons[mi];
			b->ptr_px = iround(e->x), b->ptr_py = iround(e->y), b->ptr_seen = true;
			if (mi != b->cursor_mon) {
				b->cursor_mon = mi;
				b->cursor_dirty = true; /* カーソルの絵をそのモニターの倍率で作り直す */
			}
			notify_motion_absolute(seat, &e->t, w32_mon_lg_x(m, e->x), w32_mon_lg_y(m, e->y));
			notify_pointer_frame(seat);
			break;
		}
		case E_BUTTON:
			if (e->b && e->x && win) {
				/* 最初のボタン: 窓の位置と大きさを覚える (この後に位置だけが変われば、窓を動かしている) */
				struct weston_view *mv;
				b->press_win = 0;
				wl_list_for_each(mv, &win->surface->views, surface_link) {
					b->press_win = win->id;
					b->press_x = (int32_t)mv->geometry.x;
					b->press_y = (int32_t)mv->geometry.y;
					b->press_w = win->surface->width;
					b->press_h = win->surface->height;
					break;
				}
			}
			notify_button(seat, &e->t, e->a,
				      e->b ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
			notify_pointer_frame(seat);
			break;
		case E_AXIS: {
			struct weston_pointer_axis_event ax = {
				.axis = e->a,
				.value = e->x,
				.has_discrete = true,
				.discrete = (int32_t)e->b,
			};
			notify_axis(seat, &e->t, &ax);
			notify_pointer_frame(seat);
			break;
		}
		case E_KEY:
			if (!b->keyboard_in || !key_track(b, e->a, e->b))
				break;
			notify_key(seat, &e->t, e->a, e->b ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
				   STATE_UPDATE_AUTOMATIC);
			break;
		case E_FOCUS_IN:
			if (win)
				b->focus_win = win->id;
			if (!b->keyboard_in) {
				memset(b->keys_down, 0, sizeof b->keys_down);
				struct wl_array keys;
				wl_array_init(&keys);
				notify_keyboard_focus_in(seat, &keys, STATE_UPDATE_AUTOMATIC);
				wl_array_release(&keys);
				b->keyboard_in = true;
			}
			if (win && b->shell_api && b->shell_api->request_window_activate && !win->popup)
				b->shell_api->request_window_activate(b->shell_context, seat, win->surface);
			break;
		case E_FOCUS_OUT:
			/* ほかの Weston の窓に移るなら、続く E_FOCUS_IN で足りる */
			if (b->keyboard_in && !is_ours(b, e->other)) {
				notify_keyboard_focus_out(seat);
				b->keyboard_in = false;
				memset(b->keys_down, 0, sizeof b->keys_down);
				/* ほかのアプリに移ったら、開いているメニュー (ポップアップの掴み) を閉じる。Windows のほかの所を押しても
				 * Weston には届かないので、掴みが残る (weston_seat_break_desktop_grabs と同じく掴みの cancel を呼ぶ) */
				struct weston_pointer *p = weston_seat_get_pointer(seat);
				if (p && p->grab != &p->default_grab && p->grab->interface->cancel)
					p->grab->interface->cancel(p->grab);
			}
			break;
		case E_LEAVE: {
			/* マウスが Weston の窓から出た (ほかの Weston の窓に入れば、続く動きでフォーカスが戻る) */
			struct weston_pointer *p = weston_seat_get_pointer(seat);
			if (p && !b->buttons && p->grab == &p->default_grab && p->focus)
				weston_pointer_clear_focus(p);
			break;
		}
		case E_CLOSE:
			if (win && b->shell_api && b->shell_api->request_window_close)
				b->shell_api->request_window_close(win->surface);
			/* 入れ子のコンポジタの窓: その親か子 (ydk-nest) にも知らせ、コンポジタごと終わらせる。ydk-nest がいない
			 * (gui-frame の +app_id) ときは、上の xdg_toplevel.close だけ。Aquamarine (Hyprland) は出力を捨てるので、
			 * 終わらせるのはコンポジタの設定 (Hyprland の monitor.removed。internal/gui.md)。Weston は ydkg の uid
			 * なので signal を送れない。Wayland のつながりを切ると、Hyprland は終わらずに CPU を 1 つ使い切って回った */
			if (win && win->nest && !win->nest_by_app_id && win->surface->resource)
				w32_ti_frame_closed(b->ti, wl_resource_get_client(win->surface->resource));
			break;
		case E_RESIZED:
			/* 枠の端で大きさを変えた、または Windows が最大化した・元に戻した: 中身の四角を論理の画素にして、シェルの snap
			 * で頼む。窓のモニターは直すのに使ったものにする (ほかのモニターの直し方で置き直すと、離した所から窓が跳ぶ) */
			if (win && b->shell_api && b->shell_api->request_window_snap) {
				int mi = mon_at_px(b, iround(e->x), iround(e->y));
				const struct w32_mon *m = &b->mons[mi];
				win->mon = mi;
				/* 中身は窓の幾何に当たる。シェルの snap は、渡した四角をサーフェスの四角とみて、configure の大きさから
				 * (サーフェス − 窓の幾何) を引き、ビュー (サーフェスの左上) を渡した位置に置くので、その分を足して渡す
				 * (足さないと、Waydroid の窓は最大化のたびに画面の大きさと Android の画面の大きさの差だけ縮んだ) */
				struct weston_geometry g;
				frame_geometry(b, win, &g);
				int lw = iround(e->a / m->scale), lh = iround(e->b / m->scale);
				win->want_w = (int)e->a, win->want_h = (int)e->b, win->want_ms = mono_ms() + 1000;
				if (win->size_logs < 12) {
					win->size_logs++;
					weston_log("win32: ウィンドウ %u の大きさを頼みます: 中身 %ux%u (物理ピクセル) → 論理 %dx%d。主のサーフェス %dx%d、"
						   "ウィンドウの幾何 (%d,%d) %dx%d\n", win->id, (unsigned)e->a, (unsigned)e->b, lw, lh,
						   win->surface->width, win->surface->height, g.x, g.y, g.width, g.height);
				}
				b->shell_api->request_window_snap(win->surface, iround(w32_mon_lg_x(m, e->x)) - g.x,
								  iround(w32_mon_lg_y(m, e->y)) - g.y,
								  lw + (win->surface->width - g.width), lh + (win->surface->height - g.height));
				/* 窓を別のモニターへ一度に移すと (試験は SetWindowPos。150% と 100% の行き来)、ビューを動かしただけでは
				 * 移った先の出力が描かれず、マウスが動くまで倍率の切り替えも絵も止まることがあった (入れ子の KWin 6.8)。全部の
				 * 出力を描き直させる */
				weston_compositor_schedule_repaint(b->compositor);
			}
			break;
		case E_MOVED:
			/* 枠を付けた窓を題の帯で動かした: 中身の左上を論理の画素にして、シェルのビューを動かす */
			if (win && b->shell_api && b->shell_api->request_window_move) {
				int mi = mon_at_px(b, iround(e->x), iround(e->y));
				const struct w32_mon *m = &b->mons[mi];
				win->mon = mi; /* E_RESIZED と同じ */
				struct weston_geometry g; /* 中身は窓の幾何に当たるので、ビュー (サーフェスの左上) はその分ずらす */
				frame_geometry(b, win, &g);
				b->shell_api->request_window_move(win->surface, iround(w32_mon_lg_x(m, e->x)) - g.x,
								  iround(w32_mon_lg_y(m, e->y)) - g.y, win->surface->width,
								  win->surface->height);
				weston_compositor_schedule_repaint(b->compositor); /* E_RESIZED と同じ */
			}
			break;
		case E_MINIMIZE:
			/* シェルは今の showState を戻すときの形として覚える (最小化のままを覚えさせない) */
			if (win && b->shell_api && b->shell_api->request_window_minimize &&
			    win->rail.showState_requested != RDP_WINDOW_SHOW_MINIMIZED) {
				if (win->rail.showState == RDP_WINDOW_SHOW_MINIMIZED)
					win->rail.showState = RDP_WINDOW_SHOW;
				b->shell_api->request_window_minimize(win->surface);
			}
			break;
		case E_RESTORE:
			/* request_window_restore は showState が最小化のときだけ最小化を解く */
			if (win && b->shell_api && b->shell_api->request_window_restore &&
			    win->rail.showState_requested == RDP_WINDOW_SHOW_MINIMIZED) {
				win->rail.showState = RDP_WINDOW_SHOW_MINIMIZED;
				b->shell_api->request_window_restore(win->surface);
			}
			break;
		case E_CLIP:
			if (b->clip)
				w32_clip_windows_changed(b->clip);
			break;
		case E_IME_PREEDIT:
			if (b->ti)
				w32_ti_preedit(b->ti, e->s, e->n, e->attr, e->cursor);
			break;
		case E_IME_COMMIT:
			if (b->ti)
				w32_ti_commit(b->ti, e->s, e->n);
			break;
		}
		free(e->s);
		free(e->attr);
	}
	b->nev = 0;
}

/* --- 窓 ---------------------------------------------------------------------------------------- */

static void window_free_dib(struct w32_window *win)
{
	if (win->image)
		pixman_image_unref(win->image);
	if (win->dc) {
		w32.SelectObject(win->dc, win->old_bmp);
		w32.DeleteDC(win->dc);
	}
	if (win->dib)
		w32.DeleteObject(win->dib);
	win->image = NULL;
	win->dc = win->dib = win->old_bmp = NULL;
	win->bits = NULL;
	win->dib_w = win->dib_h = 0;
}

static void window_destroy(struct w32_window *win)
{
	if (win->surface && win->surface->backend_state == &win->rail)
		win->surface->backend_state = NULL;
	if (win->destroy_listener.notify)
		wl_list_remove(&win->destroy_listener.link);
	window_free_dib(win);
	if (win->pw)
		win->b->present.window_destroy(win->pw);
	pixman_region32_fini(&win->input);
	if (win->b->ti && win->hwnd)
		w32_ti_window_destroyed(win->b->ti, win->hwnd);
	/* 移動のループの中で壊れた (アプリが閉じた)。この窓の WM_EXITSIZEMOVE はもう受けられない */
	if (win->sizemove) {
		win->sizemove = false;
		win->b->modal--;
	}
	if (win->hwnd)
		w32.DestroyWindow(win->hwnd);
	if (win->icon)
		w32.DestroyIcon(win->icon);
	pixman_region32_fini(&win->rail.damage);
	wl_list_remove(&win->link);
	free(win);
}

static void window_surface_destroyed(struct wl_listener *l, void *data)
{
	struct w32_window *win = container_of(l, struct w32_window, destroy_listener);
	struct weston_surface *s = data;
	/* この後に回る listener (シェルのフォーカスなど、窓の後で付いたもの) が、解放した rail の状態を読まないように */
	if (s && s->backend_state == &win->rail)
		s->backend_state = NULL;
	weston_log("win32: ウィンドウ %u のサーフェスが消えました\n", win->id);
	win->surface = NULL;
	wl_list_remove(&win->destroy_listener.link);
	win->destroy_listener.notify = NULL;
	window_destroy(win);
}

/* rdprail-shell のラベル: 「top-level window 'Title'」「child window 'Title'」など。無いもの、child window は
 * タスクバーに出さない (rdprail.c と同じ) */
static bool label_of(struct weston_surface *s, char *out, size_t n)
{
	out[0] = 0;
	return s->get_label && s->get_label(s, out, n) > 0;
}

static bool is_popup_label(struct weston_surface *s, const char *label, bool has)
{
	return !s->get_label || !has || !strncmp(label, "child window", 12);
}

/* 終わりの、途中で切れた UTF-8 の字を落とす */
static void trim_utf8_tail(char *s)
{
	size_t len = strlen(s), i = len;
	/* 終わりから続きのバイト (10xxxxxx) を戻り、字の初めのバイトを探す */
	while (i > 0 && ((unsigned char)s[i - 1] & 0xc0) == 0x80 && len - i < 3)
		i--;
	if (i == 0)
		return;
	unsigned char c = (unsigned char)s[i - 1];
	size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
	if (len - (i - 1) < need)
		s[i - 1] = 0;
}

/* ラベル (「XWayland window 'Title' of AppId」) の題。閉じる ' が無い (ラベルが長くて切れた) ときは、開く ' の後ろを
 * 全部。切れた UTF-8 の字は落とす (前は閉じる ' が無いとラベルごと題になり、終わりの字も化けた) */
static void title_from_label(const char *label, char *out, size_t n)
{
	const char *a = strchr(label, '\''), *z = strrchr(label, '\'');
	if (a && (!z || z == a))
		z = label + strlen(label);
	if (a && z > a) {
		size_t len = (size_t)(z - a - 1);
		if (len >= n)
			len = n - 1;
		memcpy(out, a + 1, len);
		out[len] = 0;
	} else {
		snprintf(out, n, "%s", label);
	}
	trim_utf8_tail(out);
}

/* ラベルの app_id (「... 'Title' of AppId」の AppId)。無ければ NULL。題に ' と " of " があっても、最後の ' の後を見る */
static const char *app_id_from_label(const char *label, char *out, size_t n)
{
	const char *q = strrchr(label, '\'');
	const char *a = q ? q + 1 : strstr(label, "window") ? strstr(label, "window") + 6 : label;
	if (strncmp(a, " of ", 4) || !a[4])
		return NULL;
	snprintf(out, n, "%s", a + 4);
	return out;
}

/* --- アイコン ----------------------------------------------------------------------------------- */

/*
 * 窓のアイコン。今来るのは X のアプリの _NET_WM_ICON だけ (XWM がシェル経由で渡す。Wayland のアプリのアイコンは
 * .desktop のファイルを読む必要があるので出さない。internal/gui.md)。XWM はサーフェスを結びつけたとき (この
 * バックエンドが窓を作るより前) と、属性が変わったときに渡す。前のものは窓ができるまで取っておく。XWM に取り直させ
 * ない (XWM の X の処理の外から同期で問い合わせると、返事を待つ間に読んだ X の出来事が xcb の中に残り、XWM の
 * 構成が止まる)
 */
struct pending_icon {
	struct wl_list link;
	struct weston_surface *surface;
	w32_handle icon;
	struct wl_listener destroy_listener;
};

/* 中身はアプリの渡した ARGB (premultiplied でない。Windows の 32 ビットのアイコンと同じ)。大きいものは 256 に縮める */
static w32_handle icon_from_image(pixman_image_t *img)
{
	int iw = pixman_image_get_width(img), ih = pixman_image_get_height(img);
	if (iw <= 0 || ih <= 0 || pixman_image_get_format(img) != PIXMAN_a8r8g8b8)
		return NULL;
	int w = MIN(iw, 256), h = MIN(ih, 256);
	struct w32_bitmapinfoheader bi = {40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0};
	void *bits = NULL;
	w32_handle color = w32.CreateDIBSection(NULL, &bi, 0, &bits, NULL, 0);
	w32_handle mask = w32.CreateBitmap(w, h, 1, 1, NULL);
	w32_handle hicon = NULL;
	pixman_image_t *dst = color && bits && mask ? pixman_image_create_bits(PIXMAN_a8r8g8b8, w, h, bits, w * 4) : NULL;
	if (dst) {
		if (w != iw || h != ih) {
			pixman_transform_t t;
			pixman_transform_init_scale(&t, pixman_double_to_fixed((double)iw / w), pixman_double_to_fixed((double)ih / h));
			pixman_image_set_transform(img, &t);
			pixman_image_set_filter(img, PIXMAN_FILTER_BILINEAR, NULL, 0);
		}
		pixman_image_composite32(PIXMAN_OP_SRC, img, NULL, dst, 0, 0, 0, 0, 0, 0, w, h);
		pixman_image_set_transform(img, NULL);
		pixman_image_unref(dst);
		struct w32_iconinfo ii = {1 /* アイコン */, 0, 0, mask, color};
		hicon = w32.CreateIconIndirect(&ii);
	}
	if (color)
		w32.DeleteObject(color);
	if (mask)
		w32.DeleteObject(mask);
	return hicon;
}

static void window_set_icon(struct w32_window *win, w32_handle icon)
{
	w32.SendMessageW(win->hwnd, W32_WM_SETICON, W32_ICON_BIG, (int64_t)(intptr_t)icon);
	w32.SendMessageW(win->hwnd, W32_WM_SETICON, W32_ICON_SMALL, (int64_t)(intptr_t)icon);
	if (win->icon)
		w32.DestroyIcon(win->icon);
	win->icon = icon;
}

static void pending_icon_free(struct pending_icon *p)
{
	wl_list_remove(&p->link);
	wl_list_remove(&p->destroy_listener.link);
	if (p->icon)
		w32.DestroyIcon(p->icon);
	free(p);
}

static void pending_icon_surface_destroyed(struct wl_listener *l, void *data)
{
	weston_log("win32: ウィンドウのできる前にサーフェスが消えました (%p)\n", data);
	pending_icon_free(container_of(l, struct pending_icon, destroy_listener));
}

static void pending_icon_put(struct w32_backend *b, struct weston_surface *s, w32_handle icon)
{
	struct pending_icon *p;
	wl_list_for_each(p, &b->pending_icons, link) {
		if (p->surface == s) {
			w32.DestroyIcon(p->icon);
			p->icon = icon;
			return;
		}
	}
	if (!(p = zalloc(sizeof *p))) {
		w32.DestroyIcon(icon);
		return;
	}
	weston_log("win32: ウィンドウより先にアイコンが来ました (%p)\n", (void *)s);
	p->surface = s;
	p->icon = icon;
	p->destroy_listener.notify = pending_icon_surface_destroyed;
	wl_signal_add(&s->destroy_signal, &p->destroy_listener);
	wl_list_insert(&b->pending_icons, &p->link);
}

static void window_take_pending_icon(struct w32_backend *b, struct w32_window *win)
{
	struct pending_icon *p;
	wl_list_for_each(p, &b->pending_icons, link) {
		if (p->surface == win->surface) {
			if (!win->popup)
				window_set_icon(win, p->icon);
			else
				w32.DestroyIcon(p->icon);
			p->icon = NULL;
			pending_icon_free(p);
			return;
		}
	}
}

/*
 * Windows の標準の枠 (題の帯、最小化・最大化・閉じるのボタン、端での大きさの変更)。付けるのは、自分で枠を描かない
 * トップレベルの窓: 入れ子のコンポジタ (ydk_nest_v1.set_frame。textinput.c) と、frame.c の決まり (Waydroid の窓、
 * サーバー側の枠を求めたアプリ) に合う窓。中身 (クライアントの四角) が Weston の窓の位置と大きさになるよう、窓の
 * 四角を広げる。
 * - win32-gpu-rail: DirectComposition の窓のまま、スタイルだけ替える
 * - win32-rail: layered window (UpdateLayeredWindow) には Windows が枠を描かないので、枠を付ける間は layered window を
 *   やめ、中身を GDI で描く (window_present、WM_PAINT)。透明な所は黒くなる (枠を付けるのは自分で影を描かない窓)
 * - 移動 (WM_MOVE)、大きさの変更 (WM_EXITSIZEMOVE、WM_SIZE)、最大化と元に戻す (Windows が行い、WM_SIZE) は、Windows の
 *   座標を論理の画素に直してシェルに頼む (request_window_move と request_window_snap)。最小化と閉じるは枠の無い窓と同じ
 */

static void outer_rect(struct w32_window *win, int *x, int *y, int *w, int *h)
{
	if (!win->framed || win->fullscreen) /* 全画面は枠の無い WS_POPUP */
		return;
	struct w32_rect r = {*x, *y, *x + *w, *y + *h};
	uint32_t dpi = w32.GetDpiForWindow(win->hwnd);
	if (w32.AdjustWindowRectExForDpi(&r, FRAME_STYLE, 0, win->ex, dpi ? dpi : 96))
		*x = r.left, *y = r.top, *w = r.right - r.left, *h = r.bottom - r.top;
}

/*
 * 入れ子のコンポジタの窓の全画面 (Alt+Enter と、システムメニューの「全画面」)。枠を外した WS_POPUP にして窓のモニター
 * いっぱいに置き、中身の大きさを snap で頼む (最大化と同じ道)。戻すときは枠を付け直して前の四角に置く。クライアントの
 * xdg_toplevel.set_fullscreen は見ない
 */
static void window_set_fullscreen(struct w32_window *win, bool on)
{
	if (on == win->fullscreen || !win->framed || win->popup)
		return;
	w32_handle h = win->hwnd;
	uint32_t vis = w32.IsWindowVisible(h) ? 0x10000000u /* WS_VISIBLE */ : 0;
	if (on) {
		struct w32_monitorinfo mi = {sizeof mi};
		if (w32.IsIconic(h) || !w32.GetWindowRect(h, &win->restore_rect) ||
		    !w32.GetMonitorInfoW(w32.MonitorFromWindow(h, W32_MONITOR_DEFAULTTONEAREST), &mi))
			return;
		win->fullscreen = true;
		w32.SetWindowLongPtrW(h, W32_GWL_STYLE, (int64_t)((uint32_t)W32_WS_POPUP | W32_WS_SYSMENU | W32_WS_MINIMIZEBOX | vis));
		w32.SetWindowPos(h, NULL /* HWND_TOP */, mi.mon.left, mi.mon.top, mi.mon.right - mi.mon.left,
				 mi.mon.bottom - mi.mon.top, W32_SWP_FRAMECHANGED | W32_SWP_NOOWNERZORDER);
	} else {
		win->fullscreen = false;
		struct w32_rect r = win->restore_rect;
		w32.SetWindowLongPtrW(h, W32_GWL_STYLE, (int64_t)(FRAME_STYLE | vis));
		w32.SetWindowPos(h, NULL, r.left, r.top, r.right - r.left, r.bottom - r.top,
				 W32_SWP_FRAMECHANGED | W32_SWP_NOZORDER | W32_SWP_NOOWNERZORDER);
	}
	push_resized(win->b, win, h);
	weston_log("win32: ウィンドウ %u の全画面を%s\n", win->id, on ? "始めました" : "やめました");
}

/* 入れ子のコンポジタの窓のシステムメニュー (Alt+Space、題の帯の右クリック) に「全画面」を足す */
static void window_add_sysmenu(struct w32_window *win)
{
	w32_handle menu = w32.GetSystemMenu(win->hwnd, 0);
	if (!menu)
		return;
	w32.AppendMenuW(menu, W32_MF_SEPARATOR, 0, NULL);
	w32.AppendMenuW(menu, W32_MF_STRING, SC_YDK_FULLSCREEN, u"全画面\tAlt+Enter");
	win->sysmenu_added = true;
}

/* 入れ子のコンポジタ (Aquamarine) は倍率を見ず、configure の大きさの画素で描く。枠を付けた窓だけ、Weston が configure を
 * 画面の画素で送り、受けた絵を論理の大きさとして扱う (weston-mirror のパッチ 0014)。絵は窓に 1:1 で出る。
 * 自分で buffer_scale を付ける入れ子のコンポジタ (KWin 5.27 の wayland backend は wl_output の倍率 2 で描く) は倍率を
 * 見ているので、この形にしない。画素の configure を論理の大きさと受け取り、さらに倍率を掛けて描くので、窓と中の画面の
 * 大きさが食い違い、絵とカーソルがずれる (パッチ 0014 の viewport も buffer_scale 1 のときだけ)。ふつうの窓と同じく
 * 論理の configure を送り、Weston が倍率を合わせて出す */
/* 今の窓 (中身の四角 = 窓の幾何) の論理の大きさで configure を送る。シェルの snap は、サーフェスと同じ大きさなら何も送らない
 * ので、libweston-desktop の ydk_set_size (weston-mirror のパッチ 0016) で頼む */
static void window_request_current_size(struct w32_window *win)
{
	struct weston_surface *s = win->surface;
	if (!s->ydk_set_size)
		return;
	const struct w32_mon *m = win_mon(win);
	int lw = iround(win->w / m->scale), lh = iround(win->h / m->scale);
	weston_log("win32: ウィンドウ %u は buffer_scale %d で描き始めたので、今の大きさ (論理 %dx%d) で configure を送り直します\n",
		   win->id, s->buffer_viewport.buffer.scale, lw, lh);
	s->ydk_set_size(s, lw, lh);
}

/* 倍率を自分で見る入れ子のコンポジタ (KWin 6.8) の窓か: 主のサーフェスに wp_fractional_scale_v1 を作り、wp_viewport で論理の
 * 大きさを付けている (パッチ 0014 と 0016 が付けた暗黙の viewport は数えない)。configure は論理の大きさと受け取り、知らせた
 * 倍率を自分で掛けて描く */
static bool window_self_scaled(const struct w32_window *win)
{
	struct weston_surface *s = win->surface;
	return win->nest && !s->ydk_px_applied && !s->ydk_frac_applied && s->buffer_viewport.surface.width != -1 &&
	       w32_frac_has(win->b->frac, s);
}

static void window_update_px_scale(struct w32_window *win)
{
	struct weston_surface *s = win->surface;
	int32_t bscale = s->buffer_viewport.buffer.scale;
	bool self = window_self_scaled(win);
	uint32_t scale120 = win_mon(win)->scale120;
	uint32_t want = win->nest && bscale == 1 && !self ? scale120 : 0;
	/* KWin 6.8 は、知らせた倍率を次の configure から使う。初めの絵は倍率 1 で描くので、窓ができたときと、倍率の違うモニターに
	 * 移ったときに、最後に頼んだ大きさ (まだ頼んでいなければ今のサーフェスの大きさ) の configure を 1 度送る (パッチ 0017 の
	 * ydk_force_configure。論理の大きさは同じで、描く画素だけが変わる) */
	if (self && win->framed && win->w > 0 && win->h > 0 && win->self_scale120 != scale120) {
		bool first = !win->self_scale120;
		win->self_scale120 = scale120;
		weston_log("win32: ウィンドウ %u は wp_fractional_scale_v1 を見て自分で倍率を掛けるので、論理の大きさで頼みます (%d%%)\n",
			   win->id, (int)(scale120 * 100 / 120));
		if ((!first || scale120 != 120) && s->ydk_px_reconfigure) {
			s->ydk_force_configure = true;
			s->ydk_px_reconfigure(s);
		}
	}
	/* KWin の小数の倍率 (150% など) は、configure の大きさに倍率 r を掛けた画素で描き、buffer_scale には切り上げの 2 を付ける。
	 * 絵が最後の configure の r 倍 (1 < r < buffer_scale) なら、libweston が buffer_scale を見ずに configure の大きさとして
	 * 出す (weston-mirror のパッチ 0016。モニターの倍率と KWin の倍率が同じなら 1:1)。200% など整数の倍率の絵は
	 * buffer_scale に合うので今まで通り */
	s->ydk_frac_enabled = win->nest;
	if (win->nest && bscale != 1 && win->px_scale_logged != (s->ydk_frac_applied ? 2 : 1)) {
		win->px_scale_logged = s->ydk_frac_applied ? 2 : 1;
		weston_log("win32: ウィンドウ %u は buffer_scale %d で描くので、画素で描く形にしません%s\n", win->id, bscale,
			   s->ydk_frac_applied ? "。絵は configure の大きさの小数倍なので、その大きさとして出します" : "");
		if (s->ydk_frac_applied)
			weston_log("win32: ウィンドウ %u: 絵 %dx%d、configure %dx%d (倍率 %.3f)、面 %dx%d\n", win->id,
				   s->ydk_px_buffer_width, s->ydk_px_buffer_height, s->ydk_cfg_width, s->ydk_cfg_height,
				   s->ydk_frac_r1000 / 1000.0, s->width, s->height);
	}
	/* 自分で大きさを決めたクライアントの初めの絵には、比べる configure が無い (窓はその絵の論理の大きさ、小数の倍率なら 3/4 で
	 * 作られ、そのままになる)。buffer_scale 2 以上で描き始めたら、今の窓の論理の大きさで configure を 1 度送る。小数の倍率
	 * なら、それに倍率を掛けた絵が来て上の形になり、整数の倍率なら同じ大きさで描き直すだけ */
	if (win->nest && win->framed && bscale > 1 && !s->ydk_frac_applied && win->frac_kicked != bscale &&
	    s->ydk_px_buffer_width > 0 && win->w > 0 && win->h > 0) {
		win->frac_kicked = bscale;
		window_request_current_size(win);
	} else if (bscale == 1)
		win->frac_kicked = 0;
	if (want && s->width != win->px_logged_w) {
		win->px_logged_w = s->width;
		weston_log("win32: ウィンドウ %u はピクセルで描く: 面 %dx%d、バッファ %dx%d (viewport %s)\n", win->id, s->width, s->height,
			   s->ydk_px_buffer_width, s->ydk_px_buffer_height, s->ydk_px_applied ? "あり" : "無し");
	}
	if (s->ydk_px_scale120 == want)
		return;
	s->ydk_px_scale120 = want;
	if (s->ydk_px_reconfigure)
		s->ydk_px_reconfigure(s);
}

static void window_update_frame(struct w32_window *win)
{
	struct w32_backend *b = win->b;
	struct wl_client *client = win->surface->resource ? wl_resource_get_client(win->surface->resource) : NULL;
	bool nest = !win->popup && b->ti && client && w32_ti_framed(b->ti, client);
	bool want = nest, by_app_id = false;
	if (!win->popup && b->frame) {
		/* app_id はシェルのラベル (「top-level window 'Title' of AppId」。子の窓は popup) から取る */
		char label[512], app_id[256];
		if (label_of(win->surface, label, sizeof label) && !strncmp(label, "top-level", 9)) {
			const char *id = app_id_from_label(label, app_id, sizeof app_id);
			if (id && strcmp(id, win->app_id_logged)) {
				/* gui-frame に書く app_id を調べられるように、変わったときだけ出す */
				snprintf(win->app_id_logged, sizeof win->app_id_logged, "%s", id);
				weston_log("win32: ウィンドウ %u の app_id は '%s'\n", win->id, id);
			}
			/* gui-frame の +app_id: ydk-nest 無しで起動した入れ子のコンポジタ (internal/gui.md) */
			if (!nest && w32_frame_nest(b->frame, id))
				nest = by_app_id = true;
			want = nest || w32_frame_wanted(b->frame, client, id);
		}
	}
	win->nest_by_app_id = by_app_id;
	if (nest != win->nest) {
		win->nest = nest;
		window_update_px_scale(win);
		if (nest)
			weston_log("win32: ウィンドウ %u を入れ子のコンポジタの窓とみる (%s)\n", win->id,
				   by_app_id ? "gui-frame の +app_id" : "ydk_nest_v1.set_frame");
	}
	if (want == win->framed) {
		if (win->nest && win->framed && !win->sysmenu_added)
			window_add_sysmenu(win);
		return;
	}
	win->framed = want;
	/* win32-rail: 枠を付ける間は layered window をやめる (Windows が枠を描かない)。外したら戻す */
	if (!win->pw) {
		uint32_t ex = want ? win->ex & ~(uint32_t)W32_WS_EX_LAYERED : win->ex | W32_WS_EX_LAYERED;
		if (ex != win->ex) {
			win->ex = ex;
			w32.SetWindowLongPtrW(win->hwnd, W32_GWL_EXSTYLE, (int64_t)ex);
			win->dirty = true; /* 描き直す (UpdateLayeredWindow か GDI) */
		}
	}
	/* 形 (SetWindowRgn) の付いた窓には、Windows は DWM の枠 (見えない縁と余白) を使わず、古い細い枠で描く。枠を付ける前に
	 * 外しておく (付けた後は window_set_input_shape が形を付けない) */
	if (want && win->input_set) {
		w32.SetWindowRgn(win->hwnd, NULL, 1);
		win->input_set = false;
	}
	uint32_t style = want ? FRAME_STYLE : (uint32_t)W32_WS_POPUP | W32_WS_MINIMIZEBOX | W32_WS_SYSMENU;
	if (w32.IsWindowVisible(win->hwnd))
		style |= 0x10000000; /* WS_VISIBLE */
	if (w32.IsIconic(win->hwnd))
		style |= 0x20000000; /* WS_MINIMIZE */
	w32.SetWindowLongPtrW(win->hwnd, W32_GWL_STYLE, (int64_t)style);
	win->self_pos = true;
	w32.SetWindowPos(win->hwnd, NULL, 0, 0, 0, 0,
			 W32_SWP_NOMOVE | W32_SWP_NOSIZE | W32_SWP_NOZORDER | W32_SWP_NOACTIVATE | W32_SWP_NOOWNERZORDER |
				 W32_SWP_FRAMECHANGED);
	win->self_pos = false;
	win->w = win->h = 0; /* 次に出すときに、窓の四角を当て直す */
	weston_log("win32: ウィンドウ %u に Windows の枠を%s (%s)\n", win->id, want ? "付けました" : "外しました",
		   nest ? "入れ子のコンポジタ" : win->pw ? "DirectComposition" : "GDI");
}

static struct w32_window *window_create(struct w32_backend *b, struct weston_surface *s)
{
	struct w32_window *win = zalloc(sizeof *win);
	if (!win)
		return NULL;
	char label[256];
	bool has = label_of(s, label, sizeof label);
	win->b = b;
	win->surface = s;
	win->id = ++b->next_id;
	win->mon = win->painted_mon = -1;
	win->popup = is_popup_label(s, label, has);
	pixman_region32_init(&win->input);
	/* win32-gpu-rail は DirectComposition で出す (リダイレクトの絵を持たない窓)。作れなければ layered window */
	uint32_t ex = (b->gpu ? W32_WS_EX_NOREDIRECTIONBITMAP : W32_WS_EX_LAYERED) |
		      (win->popup ? W32_WS_EX_TOOLWINDOW | W32_WS_EX_NOACTIVATE : W32_WS_EX_APPWINDOW);
	uint32_t style = (uint32_t)W32_WS_POPUP | (win->popup ? 0 : W32_WS_MINIMIZEBOX | W32_WS_SYSMENU);
	win->ex = ex;
	win->hwnd = w32.CreateWindowExW(ex, CLASS_NAME, u"", style, 0, 0, 1, 1, NULL, NULL, b->inst, NULL);
	if (win->hwnd && b->gpu && !(win->pw = b->present.window(win->hwnd))) {
		weston_log("win32: ウィンドウを DirectComposition で出せません。layered window にします\n");
		w32.DestroyWindow(win->hwnd);
		ex = (ex & ~(uint32_t)W32_WS_EX_NOREDIRECTIONBITMAP) | W32_WS_EX_LAYERED;
		win->ex = ex;
		win->hwnd = w32.CreateWindowExW(ex, CLASS_NAME, u"", style, 0, 0, 1, 1, NULL, NULL, b->inst, NULL);
	}
	if (!win->hwnd) {
		weston_log("win32: CreateWindowExW (err %u)\n", w32.GetLastError());
		pixman_region32_fini(&win->input);
		free(win);
		return NULL;
	}
	/* Windows の IME は今は使わない (日本語は Linux 側の入力方式で)。キーはスキャンコードのまま Weston に渡す */
	w32.ImmAssociateContext(win->hwnd, NULL);
	pixman_region32_init(&win->rail.damage);
	win->rail.window_id = win->id;
	win->rail.showState = RDP_WINDOW_HIDE;
	win->rail.showState_requested = RDP_WINDOW_SHOW;
	win->last_want = RDP_WINDOW_SHOW;
	win->rail.isWindowCreated = true;
	win->dirty = true;
	window_take_pending_icon(b, win);
	s->backend_state = &win->rail;
	win->destroy_listener.notify = window_surface_destroyed;
	wl_signal_add(&s->destroy_signal, &win->destroy_listener);
	wl_list_insert(&b->windows, &win->link);
	weston_log("win32: ウィンドウ %u (%s、%p) を作りました: %s\n", win->id, win->popup ? "ポップアップ" : "トップレベル", (void *)s,
		   has ? label : "(ラベルなし)");
	/* アプリは窓のできる前 (フォーカスが来たとき) に text-input を有効にすることがある */
	if (b->ti)
		w32_ti_refresh(b->ti);
	return win;
}

static int window_ensure_dib(struct w32_window *win, int w, int h)
{
	if (win->dib && win->dib_w == w && win->dib_h == h)
		return 0;
	window_free_dib(win);
	struct w32_bitmapinfoheader bi = {40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0};
	void *bits = NULL;
	win->dib = w32.CreateDIBSection(NULL, &bi, 0 /* DIB_RGB_COLORS */, &bits, NULL, 0);
	win->dc = w32.CreateCompatibleDC(NULL);
	if (!win->dib || !bits || !win->dc) {
		window_free_dib(win);
		return -1;
	}
	win->bits = bits;
	win->old_bmp = w32.SelectObject(win->dc, win->dib);
	win->image = pixman_image_create_bits(PIXMAN_a8r8g8b8, w, h, win->bits, w * 4);
	win->dib_w = w;
	win->dib_h = h;
	return 0;
}

/*
 * ビューの、画面の画素での四角。左上は Weston の大域の座標 (論理の画素) を窓のモニターの直し方で直したもの。サブ
 * サーフェスのビューは親に付いていて、geometry.x/y は親からの相対なので、変換を通す (Firefox は中身をサブサーフェスに
 * 描く。geometry をそのまま使うと、窓の範囲も中身の置き場所もずれ、Weston が入力を振り分ける位置と見えているものが
 * 食い違った)。大きさはサーフェスの大きさに倍率を掛けて丸める (wp_fractional_scale_v1 のアプリはこの大きさの
 * バッファを描くので、そのままコピーできる)
 */
static bool surface_source(struct weston_surface *s, int *sx, int *sy, int *sw, int *sh);

static void view_px(struct w32_window *win, struct weston_view *v, int *x, int *y, int *w, int *h)
{
	float fx, fy;
	weston_view_to_global_float(v, 0, 0, &fx, &fy);
	*x = win_px_x(win, fx);
	*y = win_px_y(win, fy);
	*w = win_px_len(win, v->surface->width);
	*h = win_px_len(win, v->surface->height);
	/* アプリの丸めが 1 画素違うだけなら、バッファの大きさにする (1 画素の伸び縮みで全体をぼやけさせない) */
	int sx, sy, bw, bh;
	if (surface_source(v->surface, &sx, &sy, &bw, &bh) && abs(bw - *w) <= 1 && abs(bh - *h) <= 1)
		*w = bw, *h = bh;
}

static bool grow(uint32_t **buf, size_t *cap, size_t size)
{
	if (size <= *cap)
		return true;
	uint32_t *p = realloc(*buf, size);
	if (!p)
		return false;
	*buf = p;
	*cap = size;
	return true;
}

/*
 * サーフェスの中身のうち、窓に出すバッファの範囲 (バッファの画素)。wp_viewport の切り出し (set_source) があれば、その
 * 範囲だけ。中身が無ければ false
 */
static bool surface_source(struct weston_surface *s, int *sx, int *sy, int *sw, int *sh)
{
	int cw, ch;
	weston_surface_get_content_size(s, &cw, &ch);
	if (cw <= 0 || ch <= 0)
		return false;
	*sx = 0, *sy = 0, *sw = cw, *sh = ch;
	const struct weston_buffer_viewport *vp = &s->buffer_viewport;
	if (vp->buffer.src_width != wl_fixed_from_int(-1) && vp->buffer.transform == WL_OUTPUT_TRANSFORM_NORMAL) {
		/* 切り出しはバッファの倍率で割った座標 */
		int k = vp->buffer.scale > 0 ? vp->buffer.scale : 1;
		int x = iround(wl_fixed_to_double(vp->buffer.src_x) * k), y = iround(wl_fixed_to_double(vp->buffer.src_y) * k);
		int w = iround(wl_fixed_to_double(vp->buffer.src_width) * k);
		int h = iround(wl_fixed_to_double(vp->buffer.src_height) * k);
		if (x >= 0 && y >= 0 && w > 0 && h > 0 && x + w <= cw && y + h <= ch)
			*sx = x, *sy = y, *sw = w, *sh = h;
	}
	return true;
}

/* サーフェスの中身を、バッファの画素のまま *buf に取り出す (premultiplied ARGB、stride は *bw * 4)。NULL なら出せない */
static uint32_t *surface_buffer_pixels(struct weston_surface *s, uint32_t **buf, size_t *cap, int *bw, int *bh)
{
	int sx, sy, sw, sh;
	if (!surface_source(s, &sx, &sy, &sw, &sh))
		return NULL;
	size_t stride = (size_t)sw * 4, size = stride * sh;
	if (!grow(buf, cap, size) || weston_surface_copy_content(s, *buf, size, stride, sw, sh, sx, sy, sw, sh, false, true) != 0)
		return NULL;
	*bw = sw;
	*bh = sh;
	return *buf;
}

/* 主のサーフェスの絵 (bw x bh) を窓の中の dw x dh で出すことを、形 (buffer_scale と、そのままか) が変わったときに
 * weston.log に出す (窓ごとに 4 回まで。fractional-scale のアプリがそのままコピーできる大きさで描いているかの確かめ) */
static void note_scale(struct w32_window *win, struct weston_surface *s, int bw, int bh, int dw, int dh)
{
	int kind = s->buffer_viewport.buffer.scale * 2 + (bw == dw && bh == dh) + 1;
	if (s != win->surface || kind == win->scale_kind || win->scale_logs >= 4)
		return;
	win->scale_kind = kind;
	win->scale_logs++;
	weston_log("win32: ウィンドウ %u の絵 %dx%d (論理 %dx%d、buffer_scale %d) を %dx%d で出します (%s)\n", win->id, bw, bh, s->width,
		   s->height, s->buffer_viewport.buffer.scale, dw, dh, bw == dw && bh == dh ? "そのまま" : "伸び縮み");
}

/* src (sw x sh、stride は sw * 4) を dst (dw x dh) に伸び縮みさせる (バイリニア) */
static void resample(uint32_t *src, int sw, int sh, pixman_format_code_t fmt, pixman_image_t *dst, int dx, int dy, int dw,
		     int dh, pixman_op_t op)
{
	pixman_image_t *s = pixman_image_create_bits(fmt, sw, sh, src, sw * 4);
	if (!s)
		return;
	if (sw != dw || sh != dh) {
		pixman_transform_t t;
		pixman_transform_init_scale(&t, pixman_double_to_fixed((double)sw / dw), pixman_double_to_fixed((double)sh / dh));
		pixman_image_set_transform(s, &t);
		pixman_image_set_filter(s, PIXMAN_FILTER_BILINEAR, NULL, 0);
		pixman_image_set_repeat(s, PIXMAN_REPEAT_PAD); /* 端は外の透明でなく端の色で */
	}
	pixman_image_composite32(op, s, NULL, dst, 0, 0, 0, 0, dx, dy, dw, dh);
	pixman_image_unref(s);
}

/*
 * サーフェスの中身を、画面の画素の dw x dh にして取り出す (stride は dw * 4)。バッファが同じ大きさ (fractional-scale の
 * アプリ、倍率がちょうど合うアプリ) ならそのまま、違えば (wl_output の整数の倍率で描いたアプリ、X のアプリ) 伸び
 * 縮みさせる。NULL なら出せない
 */
static uint32_t *surface_pixels(struct w32_backend *b, struct weston_surface *s, int dw, int dh)
{
	int sx, sy, bw, bh;
	if (dw <= 0 || dh <= 0 || !surface_source(s, &sx, &sy, &bw, &bh))
		return NULL;
	if (bw == dw && bh == dh)
		return surface_buffer_pixels(s, &b->scratch, &b->scratch_size, &bw, &bh);
	/* scratch2 に取り出し、scratch に伸び縮みさせる */
	if (!surface_buffer_pixels(s, &b->scratch2, &b->scratch2_size, &bw, &bh) ||
	    !grow(&b->scratch, &b->scratch_size, (size_t)dw * dh * 4))
		return NULL;
	pixman_image_t *dst = pixman_image_create_bits(PIXMAN_a8r8g8b8, dw, dh, b->scratch, dw * 4);
	if (!dst)
		return NULL;
	resample(b->scratch2, bw, bh, PIXMAN_a8r8g8b8, dst, 0, 0, dw, dh, PIXMAN_OP_SRC);
	pixman_image_unref(dst);
	return b->scratch;
}

/* layered window の窓に、アプリの GPU の絵のビューを重ねる (CPU に読む。窓の中のビューの大きさに伸び縮みさせる) */
static void paint_gpu_view(struct w32_window *win, struct weston_view *v, const struct w32_gpu_frame *gf, bool bottom,
			   int bx, int by)
{
	struct w32_backend *b = win->b;
	struct weston_surface *s = v->surface;
	int vx, vy, sw, sh;
	view_px(win, v, &vx, &vy, &sw, &sh);
	if (!gf->tex || !b->present.read || sw <= 0 || sh <= 0)
		return;
	size_t stride = (size_t)gf->width * 4;
	uint32_t *bits = malloc(stride * gf->height);
	if (!bits)
		return;
	long hr = b->present.read(gf->tex, gf->acquire, gf->point, gf->release, gf->point, bits, (int)stride);
	if (hr == 1) {
		win->retry = true; /* アプリの GPU がまだ描いている */
	} else if (hr >= 0) {
		w32_gpu_copied(b->gpubuf, s, gf->point);
		/* 不透明な絵 (XRGB) のアルファは決まっていないので使わない */
		resample(bits, gf->width, gf->height, gf->opaque ? PIXMAN_x8r8g8b8 : PIXMAN_a8r8g8b8, win->image, vx - bx, vy - by,
			 sw, sh, bottom ? PIXMAN_OP_SRC : PIXMAN_OP_OVER);
	}
	free(bits);
}

/* 窓の絵を作り直す: 下のビューから順に、サーフェスの中身を重ねる */
static void window_paint(struct w32_window *win, int bx, int by, int bw, int bh)
{
	if (window_ensure_dib(win, bw, bh) < 0)
		return;
	pixman_image_t *clear = pixman_image_create_solid_fill(&(pixman_color_t){0, 0, 0, 0});
	pixman_image_composite32(PIXMAN_OP_SRC, clear, NULL, win->image, 0, 0, 0, 0, 0, 0, bw, bh);
	pixman_image_unref(clear);
	for (int i = win->nviews - 1; i >= 0; i--) {
		struct weston_view *v = win->views[i];
		struct weston_surface *s = v->surface;
		struct w32_gpu_frame gf;
		if (win->b->gpubuf && w32_gpu_frame(win->b->gpubuf, s, &gf)) {
			/* アプリの GPU の絵 (DirectComposition を使えずに layered window に戻った窓): CPU に読んで重ねる */
			paint_gpu_view(win, v, &gf, i == win->nviews - 1, bx, by);
			continue;
		}
		/* バッファの画素のまま取り出し、窓の中のビューの大きさ (画面の画素) に伸び縮みさせて重ねる */
		int vx, vy, dw, dh, bw2, bh2;
		view_px(win, v, &vx, &vy, &dw, &dh);
		uint32_t *p = dw > 0 && dh > 0 ? surface_buffer_pixels(s, &win->b->scratch, &win->b->scratch_size, &bw2, &bh2)
					      : NULL;
		if (p) {
			note_scale(win, s, bw2, bh2, dw, dh);
			resample(p, bw2, bh2, PIXMAN_a8r8g8b8, win->image, vx - bx, vy - by, dw, dh,
				 i == win->nviews - 1 ? PIXMAN_OP_SRC : PIXMAN_OP_OVER);
		}
	}
}

/*
 * 窓を中身の四角 (画面の画素) に置く (枠を付けた窓は枠の分だけ広げる)。枠を付けた窓の題の帯が、窓のモニターの作業領域の
 * 上にはみ出すときは下へずらし、ずらした中身の左上を Weston に知らせる (E_MOVED)。シェルは新しい窓の中身を画面の上の
 * 端の近くに置くことがあり、題の帯がつかめなかった (X のセッションの窓で 21 画素)。最大化と全画面の窓はずらさない
 */
static void place_window(struct w32_window *win, int bx, int by, int bw, int bh)
{
	int ox = bx, oy = by, ow = bw, oh = bh;
	outer_rect(win, &ox, &oy, &ow, &oh);
	int dy = 0;
	if (win->framed && !win->popup && !win->fullscreen && !w32.IsZoomed(win->hwnd)) {
		const struct w32_mon *m = win_mon(win);
		if (oy < m->wy && oy + oh > m->wy)
			dy = m->wy - oy;
	}
	win->self_pos = true;
	w32.SetWindowPos(win->hwnd, NULL, ox, oy + dy, ow, oh, W32_SWP_NOZORDER | W32_SWP_NOACTIVATE | W32_SWP_NOOWNERZORDER);
	win->self_pos = false;
	struct w32_event *e;
	if (dy && (e = push(win->b, E_MOVED))) {
		e->win = win->id;
		e->x = bx, e->y = by + dy;
	}
}

static void window_present(struct w32_window *win, int bx, int by, int bw, int bh, bool paint)
{
	struct w32_point dst = {bx, by}, src = {0, 0};
	int32_t size[2] = {bw, bh};
	struct w32_blendfunction blend = {0 /* AC_SRC_OVER */, 0, 255, 1 /* AC_SRC_ALPHA */};
	if (win->framed) {
		/* 枠を付けた窓 (layered window でない): 窓の四角を枠の分だけ広げて置き、中身を GDI で写す */
		bool placed = false;
		/* 移動のループの中は、窓の四角はユーザーのドラッグに任せる (置き直すと取り合う) */
		if (!win->sizemove && (bx != win->x || by != win->y || bw != win->w || bh != win->h)) {
			place_window(win, bx, by, bw, bh);
			placed = true;
		}
		if (paint && win->dc) {
			w32_handle dc = w32.GetDC(win->hwnd);
			if (dc) {
				w32.BitBlt(dc, 0, 0, bw, bh, win->dc, 0, 0, W32_SRCCOPY);
				w32.ReleaseDC(win->hwnd, dc);
			}
		}
		win->x = bx, win->y = by, win->w = bw, win->h = bh;
		/* Windows が窓を頼んだより小さくした (画面より大きい窓は WM_GETMINMAXINFO の ptMaxTrackSize で縮める。
		 * Waydroid の窓は画面全体の大きさで来るので、題の帯の分だけ収まらない) なら、その中身の大きさをアプリに頼み直す。
		 * 自分の SetWindowPos の WM_SIZE は Weston に返さない (self_pos) ので、ここで見る */
		if (placed)
			push_resized(win->b, win, win->hwnd);
		return;
	}
	if (paint && win->dc) {
		if (!w32.UpdateLayeredWindow(win->hwnd, NULL, &dst, size, win->dc, &src, 0, &blend, W32_ULW_ALPHA))
			weston_log("win32: UpdateLayeredWindow (ウィンドウ %u, err %u)\n", win->id, w32.GetLastError());
	} else if (bx != win->x || by != win->y) {
		w32.SetWindowPos(win->hwnd, NULL, bx, by, 0, 0,
				 W32_SWP_NOSIZE | W32_SWP_NOZORDER | W32_SWP_NOACTIVATE | W32_SWP_NOOWNERZORDER);
	}
	win->x = bx, win->y = by, win->w = bw, win->h = bh;
}

/*
 * win32-gpu-rail: 窓の形を、ビューの入力の範囲 (Wayland の input region。サーフェスの大きさで切ってある) を合わせた
 * ものにする。DirectComposition の窓は layered window と違って透明な所のクリックも受けるので、影の所が下の窓の
 * クリックをふさがないように (SetWindowRgn の外は下の窓に抜ける)。範囲が空なら形を付けない (ツールチップなど)
 */
static void window_set_input_shape(struct w32_window *win, int bx, int by)
{
	/* 枠を付けた窓は形を付けない (形の座標は枠を含む窓の座標で、題の帯を切ってしまう)。入れ子のコンポジタの絵は
	 * 窓いっぱいで、透明な所が無い */
	if (win->framed) {
		if (win->input_set) {
			w32.SetWindowRgn(win->hwnd, NULL, 1);
			win->input_set = false;
		}
		return;
	}
	pixman_region32_t r;
	pixman_region32_init(&r);
	for (int i = 0; i < win->nviews; i++) {
		struct weston_view *v = win->views[i];
		/* 入力の範囲はサーフェスの論理の画素。四角ごとに画面の画素に直す */
		float fx, fy;
		weston_view_to_global_float(v, 0, 0, &fx, &fy);
		int n = 0;
		pixman_box32_t *bx2 = pixman_region32_rectangles(&v->surface->input, &n);
		for (int k = 0; k < n; k++) {
			int x1 = win_px_x(win, fx + bx2[k].x1) - bx, y1 = win_px_y(win, fy + bx2[k].y1) - by;
			int x2 = win_px_x(win, fx + bx2[k].x2) - bx, y2 = win_px_y(win, fy + bx2[k].y2) - by;
			if (x2 > x1 && y2 > y1)
				pixman_region32_union_rect(&r, &r, x1, y1, (unsigned)(x2 - x1), (unsigned)(y2 - y1));
		}
	}
	if (win->input_set && pixman_region32_equal(&r, &win->input)) {
		pixman_region32_fini(&r);
		return;
	}
	int n = 0;
	pixman_box32_t *box = pixman_region32_rectangles(&r, &n);
	w32_handle rgn = NULL;
	if (n > 0) {
		rgn = w32.CreateRectRgn(box[0].x1, box[0].y1, box[0].x2, box[0].y2);
		for (int i = 1; rgn && i < n; i++) {
			w32_handle t = w32.CreateRectRgn(box[i].x1, box[i].y1, box[i].x2, box[i].y2);
			if (t) {
				w32.CombineRgn(rgn, rgn, t, W32_RGN_OR);
				w32.DeleteObject(t);
			}
		}
	}
	/* 窓が持つ (DeleteObject しない) */
	w32.SetWindowRgn(win->hwnd, rgn, 1);
	pixman_region32_copy(&win->input, &r);
	win->input_set = true;
	pixman_region32_fini(&r);
}

#define LAYER_LOGS 40

static void __attribute__((format(printf, 3, 4))) layer_event(char *ev, size_t cap, const char *fmt, ...)
{
	size_t n = strlen(ev);
	if (n + 1 >= cap)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(ev + n, cap - n, fmt, ap);
	va_end(ap);
}

static bool layer_same(const struct w32_layer_note *a, const struct w32_layer_note *b)
{
	return a->surface == b->surface && a->w == b->w && a->h == b->h && a->kind == b->kind;
}

/* 段の並び (下から) を "主 c3094x2610、子 g2243x1879" の形にする */
static void layer_desc(const struct w32_window *win, const struct w32_layer_note *l, int n, char *out, size_t cap)
{
	out[0] = '\0';
	for (int i = 0; i < n; i++)
		layer_event(out, cap, "%s%s %c%dx%d", i ? "、" : "",
			    !l[i].surface ? "無し" : l[i].surface == (uintptr_t)win->surface ? "主" : "子", l[i].kind ? l[i].kind : '-',
			    l[i].w, l[i].h);
}

/* 段が変わったか、出せないものがあったときに weston.log に出す (窓ごとに LAYER_LOGS 回まで) */
static void note_layers(struct w32_window *win, const struct w32_layer_note *now, int n, int nviews, const char *ev)
{
	bool same = n == win->nlay;
	for (int i = 0; same && i < n; i++)
		same = layer_same(&now[i], &win->lay[i]);
	if ((!same || ev[0]) && win->lay_logs < LAYER_LOGS) {
		char before[256], after[256];
		layer_desc(win, win->lay, win->nlay, before, sizeof before);
		layer_desc(win, now, n, after, sizeof after);
		weston_log("win32: ウィンドウ %u の段 %d → %d (ビュー %d 個) [%s] → [%s]%s%s\n", win->id, win->nlay, n, nviews, before, after,
			   ev[0] ? "。" : "", ev);
		if (++win->lay_logs == LAYER_LOGS)
			weston_log("win32: ウィンドウ %u の段の変化はこれより後は出しません\n", win->id);
	}
	memcpy(win->lay, now, sizeof *now * n);
	win->nlay = n;
}

/* win32-gpu-rail: ビューを下から順に 1 段ずつ DirectComposition に出し、窓を動かす。DWM に渡すもの (Commit) が
 * あれば true */
static bool window_present_gpu(struct w32_window *win, int bx, int by, int bw, int bh, bool paint)
{
	struct w32_backend *b = win->b;
	bool changed = false;
	if (paint) {
		int idx = 0;
		struct w32_layer_note now[MAX_VIEWS];
		char ev[512] = "";
		/* hr が 1 か失敗で段に写さなかったとき、段は前のまま (無ければ無いまま) */
		const struct w32_layer_note none = {0};
#define KEEP_LAYER(k) (now[k] = (k) < win->nlay ? win->lay[k] : none)
		for (int i = win->nviews - 1; i >= 0; i--) {
			struct weston_view *v = win->views[i];
			struct weston_surface *s = v->surface;
			struct w32_gpu_frame gf;
			int vx, vy, dw, dh;
			view_px(win, v, &vx, &vy, &dw, &dh);
			if (dw <= 0 || dh <= 0) {
				layer_event(ev, sizeof ev, "ビュー %d (%s) を大きさ %dx%d で飛ばした。", i, s == win->surface ? "主" : "子", dw,
					    dh);
				continue;
			}
			if (b->gpubuf && w32_gpu_frame(b->gpubuf, s, &gf)) {
				/* アプリの GPU の絵: GPU の上でスワップチェーンに写す (読み戻さない) */
				if (!gf.tex) {
					layer_event(ev, sizeof ev, "ビュー %d のテクスチャが無いので飛ばした。", i);
					continue;
				}
				if (abs(gf.width - dw) <= 1 && abs(gf.height - dh) <= 1)
					dw = gf.width, dh = gf.height; /* 丸めの 1 画素の違いでは伸び縮みさせない */
				long hr = b->present.layer_gpu(win->pw, idx, vx - bx, vy - by, dw, dh, gf.opaque, gf.tex, gf.acquire,
							      gf.point, gf.release, gf.point);
				now[idx] = (struct w32_layer_note){(uintptr_t)s, gf.width, gf.height, 'g'};
				if (hr == 1 || hr < 0) {
					bool fresh = idx >= win->nlay || !layer_same(&now[idx], &win->lay[idx]);
					if (hr < 0)
						layer_event(ev, sizeof ev, "段 %d に GPU の絵を出せない (0x%08lx)。", idx, (unsigned long)hr);
					else if (fresh)
						layer_event(ev, sizeof ev, "段 %d の GPU の絵 %dx%d はまだ描けていない (段は前のまま)。", idx,
							    gf.width, gf.height);
					KEEP_LAYER(idx);
				}
				if (hr == 1) {
					/* アプリの GPU がまだ描いている: 少し後にもう一度 (前の絵は段に残っている) */
					win->retry = true;
				} else if (hr >= 0) {
					/* 写した (Present の DXGI_STATUS_OCCLUDED など、成功の値も含む) */
					w32_gpu_copied(b->gpubuf, s, gf.point);
					/* 向きと色の並びの確かめ (tests/linux/eglbench.c は左上が赤、右上が緑、左下が青)。最初の 1 枚は
					 * アプリが消しただけのことが多いので、120 枚目と 600 枚目も出す */
					unsigned pt[4];
					win->gpu_frames++;
					if ((win->gpu_frames == 1 || win->gpu_frames == 120 || win->gpu_frames == 600) && b->present.probe &&
					    b->present.probe(gf.tex, pt) == 0)
						weston_log("win32: ウィンドウ %u のアプリの GPU の絵の %u 枚目 (%dx%d) の 4 分の 1 ごとの点: 左上 %08x 右上 %08x "
							   "左下 %08x 右下 %08x (AARRGGBB)\n",
							   win->id, win->gpu_frames, gf.width, gf.height, pt[0], pt[1], pt[2], pt[3]);
				} else if (!b->present_err_logged) {
					weston_log("win32: アプリの GPU の絵を出せません (ウィンドウ %u, 0x%08lx)\n", win->id, (unsigned long)hr);
					b->present_err_logged = true;
				}
				idx++;
				continue;
			}
			/* バッファの大きさが窓の中のビューの大きさと違えば (整数の倍率のアプリ、X のアプリ)、DWM に伸び縮み
			 * させる (layer_scaled。無い古い ydkproc では CPU で) */
			long hr;
			int bw2, bh2;
			uint32_t *p;
			if (b->present.layer_scaled) {
				if (!(p = surface_buffer_pixels(s, &b->scratch, &b->scratch_size, &bw2, &bh2))) {
					layer_event(ev, sizeof ev, "ビュー %d (%s) の絵を取り出せないので飛ばした。", i,
						    s == win->surface ? "主" : "子");
					continue;
				}
				note_scale(win, s, bw2, bh2, dw, dh);
				hr = bw2 == dw && bh2 == dh
					     ? b->present.layer(win->pw, idx, vx - bx, vy - by, dw, dh, s->is_opaque, p, dw * 4)
					     : b->present.layer_scaled(win->pw, idx, vx - bx, vy - by, dw, dh, s->is_opaque, p, bw2, bh2,
								       bw2 * 4);
			} else {
				if (!(p = surface_pixels(b, s, dw, dh))) {
					layer_event(ev, sizeof ev, "ビュー %d (%s) の絵を取り出せないので飛ばした。", i,
						    s == win->surface ? "主" : "子");
					continue;
				}
				bw2 = dw, bh2 = dh;
				hr = b->present.layer(win->pw, idx, vx - bx, vy - by, dw, dh, s->is_opaque, p, dw * 4);
			}
			now[idx] = (struct w32_layer_note){(uintptr_t)s, bw2, bh2, 'c'};
			if (hr < 0) {
				layer_event(ev, sizeof ev, "段 %d に CPU の絵を出せない (0x%08lx)。", idx, (unsigned long)hr);
				KEEP_LAYER(idx);
			}
			if (hr < 0 && !b->present_err_logged) {
				weston_log("win32: DirectComposition に出せません (ウィンドウ %u, 0x%08lx)\n", win->id, (unsigned long)hr);
				b->present_err_logged = true;
			}
			idx++;
		}
#undef KEEP_LAYER
		b->present.trim(win->pw, idx);
		note_layers(win, now, idx, win->nviews, ev);
		changed = true;
	}
	/* 移動のループの中は、窓の四角はユーザーのドラッグに任せる (置き直すと取り合う) */
	if (!win->sizemove && (bx != win->x || by != win->y || bw != win->w || bh != win->h)) {
		place_window(win, bx, by, bw, bh);
		changed = true;
	}
	window_set_input_shape(win, bx, by);
	win->x = bx, win->y = by, win->w = bw, win->h = bh;
	return changed;
}

static void window_update_title(struct w32_window *win)
{
	char label[sizeof win->label];
	if (!label_of(win->surface, label, sizeof label) || !strcmp(label, win->label))
		return;
	snprintf(win->label, sizeof win->label, "%s", label);
	char title[sizeof win->label];
	w32_wchar t16[sizeof win->label];
	title_from_label(label, title, sizeof title);
	w32_utf8_to_utf16(title, t16, sizeof win->label);
	w32.SetWindowTextW(win->hwnd, t16);
}

static struct w32_window *window_for(struct w32_backend *b, struct weston_surface *main)
{
	if (main->backend_state) {
		struct w32_window *win = container_of((struct weston_surface_rail_state *)main->backend_state,
						      struct w32_window, rail);
		return win;
	}
	return window_create(b, main);
}

/* --- 窓のモニター (倍率と座標の直し方) ------------------------------------------------------------------ */

static bool box_meets_mon(const struct w32_mon *m, const pixman_box32_t *box)
{
	return box->x1 < m->lx + m->lw && m->lx < box->x2 && box->y1 < m->ly + m->lh && m->ly < box->y2;
}

/* 論理の画素の四角といちばん広く重なる出力のモニター。どれとも重ならなければ、真ん中にいちばん近いもの */
static int mon_for_box(const struct w32_backend *b, const pixman_box32_t *box)
{
	int best = -1;
	int64_t barea = 0;
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		int64_t w = (int64_t)MIN(box->x2, m->lx + m->lw) - MAX(box->x1, m->lx);
		int64_t h = (int64_t)MIN(box->y2, m->ly + m->lh) - MAX(box->y1, m->ly);
		if (w > 0 && h > 0 && w * h > barea) {
			barea = w * h;
			best = i;
		}
	}
	if (best >= 0)
		return best;
	int64_t cx = ((int64_t)box->x1 + box->x2) / 2, cy = ((int64_t)box->y1 + box->y2) / 2, bd = INT64_MAX;
	best = 0;
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		int64_t dx = cx < m->lx ? m->lx - cx : cx > m->lx + m->lw ? cx - (m->lx + m->lw) : 0;
		int64_t dy = cy < m->ly ? m->ly - cy : cy > m->ly + m->lh ? cy - (m->ly + m->lh) : 0;
		if (dx * dx + dy * dy < bd) {
			bd = dx * dx + dy * dy;
			best = i;
		}
	}
	return best;
}

/*
 * ポップアップの持ち主の窓: 左上を含む、いちばん上のトップレベルの窓。無ければ Windows のフォーカスのある窓。
 * rdprail-shell は weston_surface_rail_state の parent_surface を埋めないので、位置で決める。ポップアップは持ち主と
 * 同じ直し方で出さないと、モニターの境目の近くで持ち主から離れる
 */
static struct w32_window *popup_owner(struct w32_backend *b, struct w32_window *pop)
{
	struct w32_window *o, *best = NULL;
	wl_list_for_each(o, &b->windows, link) {
		if (o->popup || !o->seen || !o->nviews || o->mon < 0)
			continue;
		if (pop->lbox.x1 >= o->lbox.x1 && pop->lbox.x1 < o->lbox.x2 && pop->lbox.y1 >= o->lbox.y1 &&
		    pop->lbox.y1 < o->lbox.y2 && (!best || o->z < best->z))
			best = o;
	}
	if (!best && b->focus_win && (o = find_id(b, b->focus_win)) && !o->popup && o->mon >= 0)
		best = o;
	return best;
}

/*
 * 窓を出すモニターを決める。窓の中はみな 1 つのモニターの倍率と直し方で出す (窓が 2 つのモニターにまたがっても、
 * Windows の窓の DPI と同じく 1 つ)。
 * - 動かしている間 (ボタンを押した窓の、大きさは同じまま位置だけが変わった) は、カーソルのあるモニター (最後に受けた
 *   マウスの位置。GetCursorPos でなく、窓のメッセージで動かす試験でも同じに動く)。窓の重なりで
 *   決めると、倍率が変わると入力の直し方が変わって窓が動き、また重なりが変わって行き来することがある。カーソルの
 *   ある所で替えれば、カーソルの下の点はどちらの直し方でも同じ所に出る
 * - ポップアップは持ち主の窓のモニター
 * - ほかは、今のモニターと重なる間はそのまま (動かし終えた所に残す)。重ならなくなったら (最大化やアプリの動かし)、
 *   いちばん広く重なるモニター
 */
static void window_pick_mon(struct w32_backend *b, struct w32_window *win)
{
	int old = win->mon;
	const char *why = NULL;
	struct weston_view *mv = NULL, *v;
	wl_list_for_each(v, &win->surface->views, surface_link) {
		mv = v;
		break;
	}
	if (!b->buttons || b->press_win != win->id)
		win->moving = false;
	else if (mv && ((int32_t)mv->geometry.x != b->press_x || (int32_t)mv->geometry.y != b->press_y) &&
		 win->surface->width == b->press_w && win->surface->height == b->press_h)
		win->moving = true;
	struct w32_window *o;
	if (win->moving && b->ptr_seen) {
		win->mon = mon_at_px(b, b->ptr_px, b->ptr_py);
		why = "動かしているウィンドウのカーソルのある所";
	} else if (win->popup && (o = popup_owner(b, win))) {
		win->mon = o->mon;
		why = "持ち主のウィンドウ";
	} else if (win->mon < 0 || win->mon >= b->nmon || !box_meets_mon(&b->mons[win->mon], &win->lbox)) {
		win->mon = mon_for_box(b, &win->lbox);
		why = "いちばん広く重なる所";
	}
	if (win->mon != old && b->nmon > 1) {
		const struct w32_mon *m = &b->mons[win->mon];
		weston_log("win32: ウィンドウ %u をモニター %d の倍率 %d%% で出します (%s)\n", win->id, win->mon + 1,
			   iround(m->scale * 100), why ? why : "");
	}
	/* fractional-scale のアプリに、窓のモニターの倍率を知らせる (変わったときだけ送る) */
	for (int i = 0; i < win->nviews; i++)
		w32_frac_set(b->frac, win->views[i]->surface, win_mon(win)->scale120);
	window_update_px_scale(win);
}

/* fracscale.c から: 新しい wp_fractional_scale_v1 に最初に送る倍率 (窓がまだ無ければ主モニターのもの) */
static uint32_t frac_initial(void *data, struct weston_surface *s)
{
	struct w32_backend *b = data;
	struct weston_surface *main = weston_surface_get_main_surface(s);
	if (main && main->backend_state) {
		struct w32_window *win = container_of((struct weston_surface_rail_state *)main->backend_state, struct w32_window,
						      rail);
		return win_mon(win)->scale120;
	}
	return b->mons[0].scale120;
}

static uint64_t mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/*
 * 枠を付けた窓の中身にする四角: 主のサーフェスの中の窓の幾何 (xdg_surface.set_window_geometry。シェルが主のサーフェスの
 * 大きさで切る。決めていなければサーフェスの大きさ)。Waydroid の窓は、主のサーフェスが画面の大きさの黒い背景 (1x1 の
 * 絵を wp_viewport で伸ばしたもの) で、Android の画面はサブサーフェス、窓の幾何は Android の画面の大きさ
 */
static bool frame_geometry(struct w32_backend *b, struct w32_window *win, struct weston_geometry *g)
{
	g->x = 0, g->y = 0, g->width = win->surface->width, g->height = win->surface->height;
	if (b->shell_api && b->shell_api->get_window_geometry)
		b->shell_api->get_window_geometry(win->surface, g);
	return g->width > 0 && g->height > 0;
}

/*
 * 枠の端で大きさを変えて snap で頼んだ後、アプリが新しい大きさで描くまで (1 秒まで) は、Windows の窓を頼んだ大きさのまま
 * にする (前の大きさの絵で一度窓を戻してから変わる、を避ける)。1 画素の違いは丸めとみる
 */
static void frame_hold(struct w32_window *win, int *bw, int *bh)
{
	if (!win->want_ms)
		return;
	if ((abs(*bw - win->want_w) <= 1 && abs(*bh - win->want_h) <= 1) || mono_ms() > win->want_ms) {
		win->want_ms = 0;
		return;
	}
	*bw = win->want_w, *bh = win->want_h;
}

/*
 * 枠を付けた窓の大きさが変わるとき、窓を作るビュー (主のサーフェスとサブサーフェス) の大きさと位置を weston.log に出す
 * (窓ごとに 12 回まで。窓の幾何とビューの食い違いの確かめ)
 */
static void log_frame_size(struct w32_window *win, int x, int y, int w, int h)
{
	if (!win->framed || win->size_logs >= 12)
		return;
	/* 窓の四角か、ビューのどれかの大きさか位置が変わったときだけ出す */
	uint64_t sig = 1469598103934665603ull;
	for (int i = 0; i < win->nviews; i++) {
		struct weston_view *v = win->views[i];
		float fx, fy;
		weston_view_to_global_float(v, 0, 0, &fx, &fy);
		int32_t k[4] = {v->surface->width, v->surface->height, (int32_t)fx, (int32_t)fy};
		for (int j = 0; j < 4; j++)
			sig = (sig ^ (uint32_t)k[j]) * 1099511628211ull;
	}
	if (sig == win->size_sig && w == win->w && h == win->h)
		return;
	win->size_sig = sig;
	win->size_logs++;
	weston_log("win32: ウィンドウ %u の大きさ %dx%d → %dx%d (%d,%d)。主のサーフェス %dx%d、ビュー %d 個\n", win->id, win->w, win->h,
		   w, h, x, y, win->surface->width, win->surface->height, win->nviews);
	for (int i = 0; i < win->nviews; i++) {
		struct weston_view *v = win->views[i];
		float fx, fy;
		weston_view_to_global_float(v, 0, 0, &fx, &fy);
		int32_t bw = 0, bh = 0;
		if (v->surface->buffer_ref.buffer)
			bw = v->surface->buffer_ref.buffer->width, bh = v->surface->buffer_ref.buffer->height;
		weston_log("win32:   ビュー %d: %s %dx%d (絵 %dx%d、buffer_scale %d) 位置 (%.0f,%.0f)\n", i,
			   v->surface == win->surface ? "主" : "子", v->surface->width, v->surface->height, bw, bh,
			   v->surface->buffer_viewport.buffer.scale, fx, fy);
	}
}

/* Weston のビューの並びに Windows の窓を合わせる (出力の repaint から) */
static void sync_windows(struct w32_backend *b, pixman_region32_t *damage)
{
	struct weston_compositor *c = b->compositor;
	struct weston_view *view;
	struct w32_window *win, *tmp;
	bool commit = false; /* win32-gpu-rail: DirectComposition に渡すものがある */
	bool retry = false;  /* アプリの GPU の絵が描き終わっていなかった */
	wl_list_for_each(win, &b->windows, link) {
		win->seen = false;
		win->nviews = 0;
	}
	/* view_list は上から下の順。サブサーフェスのビューは主のサーフェスのビューの前に来ることがあるので、窓は先に作る。
	 * 見るのはビューの印 (weston_view_is_mapped) だけ: ポップアップ (メニュー) のビューは libweston-desktop が印を立てるが、
	 * 面の is_mapped は立てない (面の印も要るとしていたので、メニューが窓にならず、開いているのに見えなかった) */
	wl_list_for_each(view, &c->view_list, link) {
		struct weston_surface *main = weston_surface_get_main_surface(view->surface);
		if (view->layer_link.layer != &c->cursor_layer && weston_view_is_mapped(view) && !main->backend_state)
			window_for(b, main);
	}
	int z = 0;
	wl_list_for_each(view, &c->view_list, link) {
		if (view->layer_link.layer == &c->cursor_layer)
			continue;
		struct weston_surface *main = weston_surface_get_main_surface(view->surface);
		if (!weston_view_is_mapped(view) || !main->backend_state)
			continue;
		win = window_for(b, main);
		if (!win->seen) {
			win->seen = true;
			win->z = z++;
		}
		if (win->nviews < MAX_VIEWS)
			win->views[win->nviews++] = view;
	}
	/* 窓の四角 (論理の画素。主のサーフェスとサブサーフェスのビューを合わせたもの) と、窓を出すモニター。ポップアップは
	 * 持ち主の窓のモニターにするので後で */
	wl_list_for_each(win, &b->windows, link) {
		if (!win->seen || !win->nviews)
			continue;
		pixman_box32_t box = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
		for (int i = 0; i < win->nviews; i++) {
			struct weston_view *v = win->views[i];
			float fx, fy;
			weston_view_to_global_float(v, 0, 0, &fx, &fy);
			box.x1 = MIN(box.x1, ifloor(fx)), box.y1 = MIN(box.y1, ifloor(fy));
			box.x2 = MAX(box.x2, iceil(fx + v->surface->width)), box.y2 = MAX(box.y2, iceil(fy + v->surface->height));
		}
		win->lbox = box;
	}
	for (int pass = 0; pass < 2; pass++)
		wl_list_for_each(win, &b->windows, link)
			if (win->seen && win->nviews && win->popup == (pass == 1))
				window_pick_mon(b, win);
	bool order_changed = false;
	int nz = 0;
	wl_list_for_each_safe(win, tmp, &b->windows, link) {
		if (!win->seen || !win->nviews) {
			/* シェルの最小化 (アプリの最小化のボタン、タスクバーから) は、ビューを合成しない層に移すので、ここに
			 * 来る。隠すとタスクバーから消えて戻せないので、Windows の窓を最小化して残す */
			if (win->rail.showState_requested == RDP_WINDOW_SHOW_MINIMIZED && win->shown && !win->popup) {
				if (!w32.IsIconic(win->hwnd)) {
					b->self_show = true;
					w32.ShowWindow(win->hwnd, W32_SW_MINIMIZE);
					b->self_show = false;
				}
				win->iconic = true;
				win->last_want = RDP_WINDOW_SHOW_MINIMIZED;
				win->rail.showState = RDP_WINDOW_SHOW_MINIMIZED;
				continue;
			}
			if (win->shown) {
				b->self_show = true;
				w32.ShowWindow(win->hwnd, W32_SW_HIDE);
				b->self_show = false;
				win->shown = false;
				win->rail.showState = RDP_WINDOW_HIDE;
			}
			continue;
		}
		/* 窓の範囲: 主のサーフェスとサブサーフェスのビューを合わせた四角 (画面の画素)。傷み (damage) と比べる四角は
		 * 論理の画素 (lbox) */
		int x1 = INT32_MAX, y1 = INT32_MAX, x2 = INT32_MIN, y2 = INT32_MIN;
		for (int i = 0; i < win->nviews; i++) {
			struct weston_view *v = win->views[i];
			int vx, vy, vw, vh;
			view_px(win, v, &vx, &vy, &vw, &vh);
			x1 = MIN(x1, vx), y1 = MIN(y1, vy);
			x2 = MAX(x2, vx + vw), y2 = MAX(y2, vy + vh);
		}
		int bw = x2 - x1, bh = y2 - y1;
		if (bw <= 0 || bh <= 0)
			continue;
		/* 倍率が変わると、傷みが無くても描き直す (大きさが同じでも中身の伸び縮みが違う) */
		bool rescaled = win->mon != win->painted_mon;
		win->painted_mon = win->mon;
		window_update_frame(win);
		/* 枠を付けた窓は、全部のビューを囲む四角でなく窓の幾何を中身にする (はみ出したビューは描くときに切る)。囲む四角に
		 * すると、Waydroid の窓は画面の大きさの背景のせいで、小さくしても Windows の窓が画面の大きさに戻され、描く範囲
		 * (Android の画面) だけが小さくなった */
		if (win->framed && !win->popup) {
			struct weston_view *mv = NULL;
			for (int i = 0; i < win->nviews && !mv; i++)
				if (win->views[i]->surface == win->surface)
					mv = win->views[i];
			struct weston_geometry g;
			if (mv && frame_geometry(b, win, &g)) {
				float fx, fy;
				weston_view_to_global_float(mv, g.x, g.y, &fx, &fy);
				x1 = win_px_x(win, fx), y1 = win_px_y(win, fy);
				bw = win_px_len(win, g.width), bh = win_px_len(win, g.height);
			}
			frame_hold(win, &bw, &bh);
		}
		log_frame_size(win, x1, y1, bw, bh);
		if (win->pw) {
			bool paint = win->dirty || rescaled || bw != win->w || bh != win->h ||
				     pixman_region32_contains_rectangle(damage, &win->lbox) != PIXMAN_REGION_OUT;
			commit |= window_present_gpu(win, x1, y1, bw, bh, paint);
		} else {
			bool paint = win->dirty || rescaled || bw != win->dib_w || bh != win->dib_h ||
				     pixman_region32_contains_rectangle(damage, &win->lbox) != PIXMAN_REGION_OUT;
			if (paint)
				window_paint(win, x1, y1, bw, bh);
			window_present(win, x1, y1, bw, bh, paint);
		}
		win->dirty = false;
		if (win->retry) {
			win->retry = false;
			win->dirty = true;
			retry = true;
		}
		window_update_title(win);
		/* シェルの要求した見え方 (rdprail-shell が最小化のボタンなどで書く)。変わったときだけ当てる (ユーザーが
		 * タスクバーで戻した後に、また最小化しない) */
		uint32_t want = win->rail.showState_requested;
		b->self_show = true;
		if (want != win->last_want) {
			if (want == RDP_WINDOW_SHOW_MINIMIZED)
				w32.ShowWindow(win->hwnd, W32_SW_MINIMIZE);
			else if (win->last_want == RDP_WINDOW_SHOW_MINIMIZED && w32.IsIconic(win->hwnd))
				w32.ShowWindow(win->hwnd, W32_SW_RESTORE);
			win->last_want = want;
			win->shown = true;
		}
		if (!win->shown) {
			/* ポップアップは前面にせずに、重なりのいちばん上に出す (SW_SHOWNA は隠す前の重なりの位置のまま出すので、
			 * 同じ面で出し直すメニューが親の窓の後ろに隠れる) */
			if (win->popup)
				w32.SetWindowPos(win->hwnd, NULL /* HWND_TOP */, 0, 0, 0, 0,
						 W32_SWP_NOMOVE | W32_SWP_NOSIZE | W32_SWP_NOACTIVATE | W32_SWP_SHOWWINDOW);
			else
				w32.ShowWindow(win->hwnd, W32_SW_SHOW);
			win->shown = true;
		}
		b->self_show = false;
		/* 当てた形 (最大化なども)。シェルは最小化のときにこれを戻す形として覚える */
		win->rail.showState = w32.IsIconic(win->hwnd)		  ? RDP_WINDOW_SHOW_MINIMIZED
				      : want == RDP_WINDOW_SHOW_MINIMIZED ? RDP_WINDOW_SHOW
									  : want;
		if (nz < (int)ARRAY_LENGTH(b->zorder)) {
			if (b->zorder[win->z] != win->id)
				order_changed = true;
		}
		nz++;
	}
	/* 重なりの順: Weston の上から下の順に、1 つ上の窓のすぐ下に置く (いちばん上はほかのアプリとの順を変えない) */
	if (order_changed || nz != b->nz) {
		struct w32_window *byz[ARRAY_LENGTH(b->zorder)] = {0};
		wl_list_for_each(win, &b->windows, link)
			if (win->seen && win->nviews && win->z < (int)ARRAY_LENGTH(byz))
				byz[win->z] = win;
		w32_handle above = NULL;
		memset(b->zorder, 0, sizeof b->zorder);
		for (int i = 0; i < (int)ARRAY_LENGTH(byz); i++) {
			if (!byz[i])
				continue;
			b->zorder[i] = byz[i]->id;
			if (above)
				w32.SetWindowPos(byz[i]->hwnd, above, 0, 0, 0, 0,
						 W32_SWP_NOMOVE | W32_SWP_NOSIZE | W32_SWP_NOACTIVATE | W32_SWP_NOOWNERZORDER);
			above = byz[i]->hwnd;
		}
		b->nz = nz;
	}
	if (commit) {
		long hr = b->present.commit();
		if (hr && !b->present_err_logged) {
			weston_log("win32: DirectComposition の Commit (0x%08lx)\n", (unsigned long)hr);
			b->present_err_logged = true;
		}
	}
	/* 出力の repaint の中で repaint を頼むと、repaint の終わりで消されるので、少し後に頼む */
	if (retry && b->retry_timer)
		wl_event_source_timer_update(b->retry_timer, 2);
}

static int retry_handler(void *data)
{
	struct w32_backend *b = data;
	weston_compositor_schedule_repaint(b->compositor);
	return 0;
}

/* --- カーソル ------------------------------------------------------------------------------------ */

static void cursor_commit(struct wl_listener *l, void *data)
{
	struct w32_backend *b = container_of(l, struct w32_backend, cursor_commit_listener);
	b->cursor_dirty = true;
}

static void cursor_forget(struct w32_backend *b)
{
	if (b->cursor_surface) {
		wl_list_remove(&b->cursor_commit_listener.link);
		wl_list_remove(&b->cursor_destroy_listener.link);
	}
	b->cursor_surface = NULL;
}

static void cursor_destroyed(struct wl_listener *l, void *data)
{
	struct w32_backend *b = container_of(l, struct w32_backend, cursor_destroy_listener);
	cursor_forget(b);
	b->cursor_dirty = true;
}

/* 大きさと hotspot は論理の画素なので、ポインターのある窓のモニターの倍率で画面の画素に直す (中身は伸び縮みさせる) */
static w32_handle cursor_from_surface(struct w32_backend *b, struct weston_surface *s, int hx, int hy)
{
	double k = b->mons[b->cursor_mon >= 0 && b->cursor_mon < b->nmon ? b->cursor_mon : 0].scale;
	/* 画素で描く入れ子のコンポジタ (window_update_px_scale) のカーソルは、もう画面の画素 */
	struct weston_pointer *ptr = weston_seat_get_pointer(&b->seat);
	struct weston_surface *fs = ptr && ptr->focus ? ptr->focus->surface : NULL;
	if (fs && weston_surface_ydk_px_scale(fs) && fs->resource && s->resource &&
	    wl_resource_get_client(fs->resource) == wl_resource_get_client(s->resource))
		k = 1;
	int w = iround(s->width * k), h = iround(s->height * k);
	if (w <= 0 || h <= 0 || w > 256 || h > 256)
		return NULL;
	struct w32_bitmapinfoheader bi = {40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0};
	void *bits = NULL;
	w32_handle color = w32.CreateDIBSection(NULL, &bi, 0, &bits, NULL, 0);
	w32_handle mask = w32.CreateBitmap(w, h, 1, 1, NULL);
	w32_handle cur = NULL;
	uint32_t *p = color && bits && mask ? surface_pixels(b, s, w, h) : NULL;
	if (p) {
		memcpy(bits, p, (size_t)w * h * 4);
		struct w32_iconinfo ii = {0, (uint32_t)MAX(iround(hx * k), 0), (uint32_t)MAX(iround(hy * k), 0), mask, color};
		cur = w32.CreateIconIndirect(&ii);
	}
	if (color)
		w32.DeleteObject(color);
	if (mask)
		w32.DeleteObject(mask);
	return cur;
}

/* Linux 側のカーソル (wl_pointer.set_cursor の面) を Windows のカーソルにする */
static void sync_cursor(struct w32_backend *b)
{
	struct weston_pointer *p = weston_seat_get_pointer(&b->seat);
	struct weston_surface *s = p && p->sprite ? p->sprite->surface : NULL;
	if (s != b->cursor_surface) {
		cursor_forget(b);
		if (s) {
			b->cursor_surface = s;
			b->cursor_commit_listener.notify = cursor_commit;
			wl_signal_add(&s->commit_signal, &b->cursor_commit_listener);
			b->cursor_destroy_listener.notify = cursor_destroyed;
			wl_signal_add(&s->destroy_signal, &b->cursor_destroy_listener);
		}
		b->cursor_dirty = true;
	}
	if (!b->cursor_dirty)
		return;
	b->cursor_dirty = false;
	w32_handle old = b->cursor;
	b->cursor = s ? cursor_from_surface(b, s, p->hotspot_x, p->hotspot_y) : NULL;
	/* 焦点のあるアプリがカーソルを消した (sprite が無い) ときは消す。焦点が無いときは矢印 */
	b->cursor_hidden = p && p->focus && !s;
	w32.SetCursor(b->cursor_hidden ? NULL : b->cursor ? b->cursor : b->arrow);
	if (old)
		w32.DestroyIcon(old);
}

/* --- 出力 ------------------------------------------------------------------------------------------ */

static int w32_output_start_repaint_loop(struct weston_output *output)
{
	struct timespec ts;
	weston_compositor_read_presentation_clock(output->compositor, &ts);
	weston_output_finish_frame(output, &ts, WP_PRESENTATION_FEEDBACK_INVALID);
	return 0;
}

#define FRAME_NSEC 16666667LL /* 60 Hz (mode.refresh) */

static int64_t ts_nsec(const struct timespec *t)
{
	return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec;
}

static int finish_frame_handler(void *data)
{
	struct w32_output *output = data;
	struct timespec ts = {output->vblank / 1000000000LL, output->vblank % 1000000000LL};
	weston_output_finish_frame(&output->base, &ts, 0);
	return 1;
}

/*
 * 窓の絵は Windows に渡したら終わり (DWM が合成する) なので、出力の「表示した時刻」は 60 Hz の目盛りで作る。その目盛り
 * (vblank) に finish_frame を呼ぶと、Weston は次の repaint を次の目盛りの repaint_msec 前に置くので、1 回が 16.7ms に
 * なる (前は repaint から 16ms 後を表示した時刻にしていて、次の repaint はさらに 9.7ms 後になり、1 回が 26ms だった)
 */
static int w32_output_repaint(struct weston_output *base, pixman_region32_t *damage, void *repaint_data)
{
	struct w32_output *output = to_w32_output(base);
	struct weston_compositor *ec = base->compositor;
	struct w32_backend *b = to_w32_backend(ec);
	sync_windows(b, damage);
	pixman_region32_subtract(&ec->primary_plane.damage, &ec->primary_plane.damage, damage);
	struct timespec now;
	weston_compositor_read_presentation_clock(ec, &now);
	int64_t n = ts_nsec(&now);
	int64_t next = output->vblank + FRAME_NSEC;
	if (next <= n || next > n + 2 * FRAME_NSEC)
		next = n + FRAME_NSEC / 2; /* 休んでいた後 (目盛りを今から取り直す) */
	output->vblank = next;
	int ms = (int)((next - n + 999999) / 1000000);
	wl_event_source_timer_update(output->finish_frame_timer, ms > 0 ? ms : 1);
	return 0;
}

static int w32_output_enable(struct weston_output *base)
{
	struct w32_output *output = to_w32_output(base);
	struct wl_event_loop *loop = wl_display_get_event_loop(base->compositor->wl_display);
	output->finish_frame_timer = wl_event_loop_add_timer(loop, finish_frame_handler, output);
	/* 出力の全体を合成することはしない (窓ごとに出す)。pixman の出力の状態だけ作る */
	const struct pixman_renderer_output_options options = {.use_shadow = false};
	if (pixman_renderer_output_create(base, &options) < 0) {
		wl_event_source_remove(output->finish_frame_timer);
		return -1;
	}
	output->dummy = pixman_image_create_bits(PIXMAN_x8r8g8b8, 1, 1, &output->dummy_px, 4);
	pixman_renderer_output_set_buffer(base, output->dummy);
	return 0;
}

static int w32_output_disable(struct weston_output *base)
{
	struct w32_output *output = to_w32_output(base);
	if (!base->enabled)
		return 0;
	wl_event_source_remove(output->finish_frame_timer);
	pixman_renderer_output_destroy(base);
	pixman_image_unref(output->dummy);
	return 0;
}

static void w32_output_destroy(struct weston_output *base)
{
	struct w32_output *output = to_w32_output(base);
	struct w32_backend *b = to_w32_backend(base->compositor);
	if (b->outputs[output->mon] == output)
		b->outputs[output->mon] = NULL;
	w32_output_disable(base);
	weston_output_release(base);
	free(output);
}

/* 出力はモニターごと (Weston の main.c の simple head が、head ごとに head の名前で作らせる) */
static struct weston_output *w32_output_create(struct weston_compositor *c, const char *name)
{
	struct w32_backend *b = to_w32_backend(c);
	struct weston_head *head;
	int mon = -1;
	wl_list_for_each(head, &c->head_list, compositor_link)
		if (!strcmp(weston_head_get_name(head), name))
			mon = container_of(head, struct w32_head, base)->mon;
	if (mon < 0 || mon >= b->nmon || b->outputs[mon]) {
		weston_log("win32: 出力 %s のモニターがありません\n", name);
		return NULL;
	}
	const struct w32_mon *m = &b->mons[mon];
	struct w32_output *output = zalloc(sizeof *output);
	if (!output)
		return NULL;
	output->mon = mon;
	weston_output_init(&output->base, c, name);
	output->base.destroy = w32_output_destroy;
	output->base.disable = w32_output_disable;
	output->base.enable = w32_output_enable;
	output->base.attach_head = NULL;
	output->mode.flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED;
	/* Weston は出力の論理の大きさを mode / 整数の倍率にする。表示倍率が整数でないとき (150% など) も論理の大きさが
	 * モニター / 表示倍率になるよう、mode を論理の大きさ x 整数の倍率にする (画面の画素とは違う) */
	output->mode.width = m->lw * m->out_scale;
	output->mode.height = m->lh * m->out_scale;
	output->mode.refresh = 60000;
	wl_list_insert(&output->base.mode_list, &output->mode.link);
	output->base.current_mode = &output->mode;
	output->base.start_repaint_loop = w32_output_start_repaint_loop;
	output->base.repaint = w32_output_repaint;
	output->base.assign_planes = NULL;
	output->base.set_backlight = NULL;
	output->base.set_dpms = NULL;
	output->base.switch_mode = NULL;
	b->outputs[mon] = output;
	weston_compositor_add_pending_output(&output->base, c);
	return &output->base;
}

/* --- rdprail-shell との口 (weston_rdprail_api) ------------------------------------------------------- */

static void *rail_shell_initialize_notify(struct weston_compositor *c, const struct weston_rdprail_shell_api *api,
					  void *context, char *name)
{
	struct w32_backend *b = to_w32_backend(c);
	b->shell_api = api;
	b->shell_context = context;
	return b;
}

static void rail_start_window_move(struct weston_surface *surface, int x, int y)
{
}

static void rail_end_window_move(struct weston_surface *surface)
{
}

static void rail_send_window_minmax_info(struct weston_surface *surface, struct weston_rdp_rail_window_pos *pos,
					 struct weston_size *min, struct weston_size *max)
{
}

/* icon は戻った後に捨てられる (X の属性の中を指している) ので、ここで写す */
static void rail_set_window_icon(struct weston_surface *surface, pixman_image_t *icon)
{
	struct w32_backend *b = the_backend;
	if (!b || !surface || !icon)
		return;
	w32_handle hicon = icon_from_image(icon);
	if (!hicon)
		return;
	if (!surface->backend_state) {
		pending_icon_put(b, surface, hicon);
		return;
	}
	struct w32_window *win = container_of((struct weston_surface_rail_state *)surface->backend_state, struct w32_window,
					      rail);
	if (win->popup)
		w32.DestroyIcon(hicon);
	else
		window_set_icon(win, hicon);
}

static bool rail_notify_app_list(void *backend, struct weston_rdprail_app_list_data *data)
{
	return false;
}

static struct weston_output *rail_get_primary_output(void *backend)
{
	struct w32_backend *b = backend;
	return b->outputs[0] ? &b->outputs[0]->base : NULL;
}

static void rail_notify_window_zorder_change(struct weston_compositor *c)
{
}

static void rail_notify_window_proxy_surface(struct weston_surface *s)
{
}

/* rdprail-shell は主の出力を weston_rdp_output_api から引く (get_default_output)。使うのは output_get_primary だけ */
static rdpMonitor *rdp_out_head_get_rdpmonitor(const struct weston_head *head)
{
	return NULL;
}

static void rdp_out_set_mode(struct weston_output *base, struct weston_mode *mode)
{
}

static struct weston_output *rdp_out_get_primary(struct weston_compositor *c)
{
	struct w32_backend *b = to_w32_backend(c);
	return b->outputs[0] ? &b->outputs[0]->base : NULL;
}

static const struct weston_rdp_output_api rdp_output_api = {
	.head_get_rdpmonitor = rdp_out_head_get_rdpmonitor,
	.output_set_mode = rdp_out_set_mode,
	.output_get_primary = rdp_out_get_primary,
};

static const struct weston_rdprail_api rail_api = {
	.shell_initialize_notify = rail_shell_initialize_notify,
	.start_window_move = rail_start_window_move,
	.end_window_move = rail_end_window_move,
	.send_window_minmax_info = rail_send_window_minmax_info,
	.set_window_icon = rail_set_window_icon,
	.notify_app_list = rail_notify_app_list,
	.get_primary_output = rail_get_primary_output,
	.notify_window_zorder_change = rail_notify_window_zorder_change,
	.notify_window_proxy_surface = rail_notify_window_proxy_surface,
};

/* --- 待ちの回し ------------------------------------------------------------------------------------- */

static void *waker_main(void *arg)
{
	struct w32_backend *b = arg;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL); /* シグナルは主のスレッドの signalfd で受ける */
	int fd = wl_event_loop_get_fd(wl_display_get_event_loop(b->compositor->wl_display));
	for (;;) {
		struct pollfd p[2] = {{fd, POLLIN, 0}, {b->stop[0], POLLIN, 0}};
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents)
			break;
		w32.PostMessageW(b->msg_hwnd, WM_APP_WAKE, 0, 0);
		/* 主のスレッドが dispatch を終えるまで待つ (epoll の fd は読めるままなので) */
		struct pollfd q[2] = {{b->ack[0], POLLIN, 0}, {b->stop[0], POLLIN, 0}};
		while (poll(q, 2, -1) < 0 && errno == EINTR)
			;
		if (q[1].revents)
			break;
		char c;
		if (read(b->ack[0], &c, 1) < 0)
			break;
	}
	return NULL;
}

static void w32_exit(struct weston_compositor *c)
{
	struct w32_backend *b = to_w32_backend(c);
	b->quit = true;
	if (b->prev_exit)
		b->prev_exit(c);
}

static void w32_terminate(struct weston_compositor *c)
{
	struct w32_backend *b = to_w32_backend(c);
	b->quit = true;
}

/* 最大化の広さ (モニターごとの作業領域)。シェルには論理の画素で渡す (rdp のバックエンドも Weston の座標に直して渡す) */
static void set_workarea(struct w32_backend *b)
{
	if (!b->shell_api || !b->shell_api->set_desktop_workarea)
		return;
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		if (!b->outputs[i])
			continue;
		int x1 = MAX(iceil(w32_mon_lg_x(m, m->wx)), m->lx), y1 = MAX(iceil(w32_mon_lg_y(m, m->wy)), m->ly);
		int x2 = MIN(ifloor(w32_mon_lg_x(m, m->wx + m->ww)), m->lx + m->lw);
		int y2 = MIN(ifloor(w32_mon_lg_y(m, m->wy + m->wh)), m->ly + m->lh);
		if (x2 <= x1 || y2 <= y1)
			continue;
		pixman_rectangle32_t wa = {x1, y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1)};
		b->shell_api->set_desktop_workarea(&b->outputs[i]->base, b->shell_context, &wa);
	}
}

/*
 * 入力の seat。シェル (rdprail-shell) を読み込んだ後に作る: シェルは読み込みの前からある seat を
 * handle_seat_created(NULL, seat) で拾い、NULL の listener から container_of で自分を引いて壊れた値を使う
 * (RDP のバックエンドはつながったときに seat を作るので、この道を通らない)。キーボードの配列は機械の種類で決める
 * (7 は日本語の配列)
 */
static void seat_create(struct w32_backend *b)
{
	struct weston_compositor *c = b->compositor;
	weston_seat_init(&b->seat, c, "default");
	weston_seat_init_pointer(&b->seat);
	/* 閉じ込めた ydkproc の中では GetKeyboardType が機械の種類を返さない (日本語のキーボードでも us になる) ので、
	 * ydkd が調べて YDK_KEYBOARD で渡す (src/ydkd/session.c) */
	const char *kb = getenv("YDK_KEYBOARD");
	bool jp = kb ? !strcmp(kb, "jp") : w32.GetKeyboardType(0) == 7;
	struct xkb_rule_names names = {
		.rules = "evdev",
		.model = "pc105",
		.layout = jp ? "jp" : "us",
	};
	struct xkb_keymap *km = c->xkb_context ? xkb_keymap_new_from_names(c->xkb_context, &names, 0) : NULL;
	weston_seat_init_keyboard(&b->seat, km);
	if (km)
		xkb_keymap_unref(km);
	b->seat_ready = true;
	weston_log("win32: キーボードの配列 %s\n", names.layout);
}

/* textinput.c から: s を出している窓 (IME を付ける窓) と、s の原点の、その窓のクライアントの座標 (画面の画素) での
 * 位置と倍率。ポップアップ
 * (メニューなど) は Windows のフォーカスを取らないので、フォーカスのある窓に IME を付け、その窓からの位置を返す */
static w32_handle ti_window(void *data, struct weston_surface *s, int32_t *ox, int32_t *oy, double *scale)
{
	struct w32_backend *b = data;
	struct weston_surface *main = weston_surface_get_main_surface(s);
	if (!main || !main->backend_state)
		return NULL;
	struct w32_window *win = container_of((struct weston_surface_rail_state *)main->backend_state, struct w32_window,
					      rail);
	if (win->popup) {
		struct w32_window *f = b->focus_win ? find_id(b, b->focus_win) : NULL;
		if (!f)
			return NULL;
		win = f;
	}
	if (!win->hwnd)
		return NULL;
	float gx = 0, gy = 0;
	struct weston_view *v;
	wl_list_for_each(v, &s->views, surface_link) {
		weston_view_to_global_float(v, 0, 0, &gx, &gy);
		break;
	}
	*ox = win_px_x(win, gx) - win->x;
	*oy = win_px_y(win, gy) - win->y;
	*scale = win_mon(win)->scale;
	return win->hwnd;
}

/*
 * 回しの 1 回分: WndProc が積んだ出来事を渡し、起こされていれば Weston の待ちを回して起こし役に返し、描いて送る。
 * w32_run のほか、Windows の移動のループの中 (wndproc の WM_APP_WAKE と TIMER_MODAL) から呼ぶ。この中から同期で呼ばれた
 * WndProc (自分の SetWindowPos の WM_SIZE など) では回さない (in_pump)
 */
static void pump(struct w32_backend *b)
{
	if (b->in_pump)
		return;
	b->in_pump = true;
	struct weston_compositor *c = b->compositor;
	struct wl_event_loop *loop = wl_display_get_event_loop(c->wl_display);
	drain(b);
	if (b->wake_pending) {
		b->wake_pending = false;
		wl_event_loop_dispatch(loop, 0);
		char one = 1;
		if (write(b->ack[1], &one, 1) < 0)
			weston_log("win32: 起こし役に返せません\n");
	}
	wl_event_loop_dispatch_idle(loop);
	drain(b); /* Weston の処理の中で WndProc が積んだもの (窓を出したときのフォーカスなど) */
	sync_cursor(b);
	wl_display_flush_clients(c->wl_display);
	b->in_pump = false;
}

static void w32_run(struct weston_compositor *c)
{
	struct w32_backend *b = to_w32_backend(c);
	seat_create(b);
	b->clip = w32_clip_create(&b->seat, b->msg_hwnd);
	b->ti = w32_ti_create(&b->seat, b->clip, ti_window, b);
	weston_log("win32: 日本語入力 (text-input-v3) %s\n", b->ti ? "を出します" : "を出せません");
	b->frac = w32_frac_create(c, frac_initial, b);
	weston_log("win32: 表示スケール (wp_fractional_scale_v1) %s\n", b->frac ? "を知らせます" : "を知らせられません");
	b->singlepix = w32_singlepix_create(c);
	if (!b->singlepix)
		weston_log("win32: wp_single_pixel_buffer_manager_v1 を出せません (入れ子の KWin 6.8 は起動しません)\n");
	b->frame = w32_frame_create(c, getenv("YDK_W32_FRAME"));
	b->prev_exit = c->exit;
	c->exit = w32_exit;
	/* 出力は Weston が横に並べて作ったので、monitors.c の並びに置き直す */
	for (int i = 0; i < b->nmon; i++)
		if (b->outputs[i])
			weston_output_move(&b->outputs[i]->base, b->mons[i].lx, b->mons[i].ly);
	set_workarea(b);
	weston_compositor_wake(c);
	if (pipe2(b->ack, O_CLOEXEC) < 0 || pipe2(b->stop, O_CLOEXEC) < 0 ||
	    pthread_create(&b->waker, NULL, waker_main, b) != 0) {
		weston_log("win32: 起こし役のスレッドを作れません\n");
		return;
	}
	b->waker_started = true;
	while (!b->quit) {
		struct w32_msg m;
		while (w32.PeekMessageW(&m, NULL, 0, 0, W32_PM_REMOVE)) {
			if (m.message == W32_WM_QUIT) {
				b->quit = true;
				break;
			}
			/* IME の付いた窓では、IME が使ったキー (VK_PROCESSKEY) から WM_IME_* を作る (WM_CHAR は捨てる) */
			w32.TranslateMessage(&m);
			w32.DispatchMessageW(&m);
		}
		pump(b);
		/* WaitMessage は使わない: ほかの関数が PeekMessage で見ただけの (取り出していない) メッセージでは戻らないので、
		 * 起こし役の WM_APP_WAKE がそうなると、起こし役は ack を、主のスレッドはメッセージを待って両方が止まる
		 * (win32rail-check で、窓を全部閉じた後に出したアプリの窓が出なかった。外から WM_NULL を送ると動き出した)。
		 * MWMO_INPUTAVAILABLE は、見ただけのメッセージが残っていても戻る */
		if (!b->quit && !b->nev && !b->wake_pending)
			w32.MsgWaitForMultipleObjectsEx(0, NULL, (uint32_t)W32_INFINITE, W32_QS_ALLINPUT, W32_MWMO_INPUTAVAILABLE);
	}
}

static int w32_output_scale(struct weston_output *o)
{
	struct w32_backend *b = to_w32_backend(o->compositor);
	int mon = to_w32_output(o)->mon;
	return mon >= 0 && mon < b->nmon ? b->mons[mon].out_scale : 1;
}

static const struct weston_win32_run_api run_api = {
	.run = w32_run,
	.terminate = w32_terminate,
	.output_scale = w32_output_scale,
};

/* --- 落ちたときの手がかり ----------------------------------------------------------------------------- */

/* SIGSEGV などで、落ちた番地と呼び出しの並びを モジュール+オフセット で標準エラーに出す (yadokari の上では gdb が
 * 使えないことがある)。ビルドの木の、strip していない .so で addr2line に掛ける */
static void crash_handler(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	void *frames[32];
	int n = backtrace(frames, 32);
	uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
	char line[512];
	int len = snprintf(line, sizeof line, "win32: シグナル %d、番地 %p、rip %#lx\n", sig, si->si_addr, (unsigned long)rip);
	if (write(2, line, len) < 0)
		_exit(128 + sig);
	for (int i = -1; i < n; i++) {
		uintptr_t pc = i < 0 ? rip : (uintptr_t)frames[i];
		Dl_info di;
		if (dladdr((void *)pc, &di) && di.dli_fname)
			len = snprintf(line, sizeof line, "  %s+%#lx (%s)\n", di.dli_fname, (unsigned long)(pc - (uintptr_t)di.dli_fbase),
				       di.dli_sname ? di.dli_sname : "?");
		else
			len = snprintf(line, sizeof line, "  %#lx\n", (unsigned long)pc);
		if (write(2, line, len) < 0)
			break;
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void catch_crashes(void)
{
	struct sigaction sa = {0};
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);
}

/* --- バックエンド ------------------------------------------------------------------------------------- */

static void w32_destroy(struct weston_compositor *ec)
{
	struct w32_backend *b = to_w32_backend(ec);
	struct w32_window *win, *tmp;
	struct weston_head *base, *next;
	if (b->waker_started) {
		char one = 1;
		if (write(b->stop[1], &one, 1) < 0)
			weston_log("win32: 起こし役を止められません\n");
		pthread_join(b->waker, NULL);
	}
	cursor_forget(b);
	w32_clip_destroy(b->clip);
	b->clip = NULL;
	w32_ti_destroy(b->ti);
	b->ti = NULL;
	w32_frac_destroy(b->frac);
	b->frac = NULL;
	if (b->singlepix)
		wl_global_destroy(b->singlepix);
	b->singlepix = NULL;
	w32_frame_destroy(b->frame);
	b->frame = NULL;
	for (int i = 0; i < b->nev; i++) {
		free(b->ev[i].s);
		free(b->ev[i].attr);
	}
	b->nev = 0;
	struct pending_icon *pi, *pnext;
	wl_list_for_each_safe(pi, pnext, &b->pending_icons, link)
		pending_icon_free(pi);
	wl_list_for_each_safe(win, tmp, &b->windows, link)
		window_destroy(win);
	if (b->retry_timer)
		wl_event_source_remove(b->retry_timer);
	b->retry_timer = NULL;
	w32_gpu_destroy(b->gpubuf);
	b->gpubuf = NULL;
	weston_compositor_shutdown(ec);
	wl_list_for_each_safe(base, next, &ec->head_list, compositor_link) {
		weston_head_release(base);
		free(container_of(base, struct w32_head, base));
	}
	if (kb_hook)
		w32.UnhookWindowsHookEx(kb_hook);
	kb_hook = NULL;
	if (b->msg_hwnd)
		w32.DestroyWindow(b->msg_hwnd);
	if (b->cursor)
		w32.DestroyIcon(b->cursor);
	if (b->seat_ready)
		weston_seat_release(&b->seat);
	free(b->ev);
	free(b->scratch);
	free(b->scratch2);
	the_backend = NULL;
	free(b);
}

/*
 * win32-gpu-rail (ydkd が YDK_W32_PRESENT=gpu を付ける): 窓を DirectComposition で出す。D3D11 と DirectComposition は
 * ydkproc.exe (この Weston のプロセスの EXE。src/ydkproc/present.cpp) が持ち、ydk_present_* を出している。使えなければ
 * layered window (UpdateLayeredWindow) で出す
 */
static void present_load(struct w32_backend *b)
{
	const char *want = getenv("YDK_W32_PRESENT");
	if (!want || strcmp(want, "gpu"))
		return;
	w32_handle exe = w32.GetModuleHandleW(NULL);
	struct w32_present *p = &b->present;
	p->init = w32.GetProcAddress(exe, "ydk_present_init");
	p->window = w32.GetProcAddress(exe, "ydk_present_window");
	p->layer = w32.GetProcAddress(exe, "ydk_present_layer");
	p->trim = w32.GetProcAddress(exe, "ydk_present_trim");
	p->commit = w32.GetProcAddress(exe, "ydk_present_commit");
	p->window_destroy = w32.GetProcAddress(exe, "ydk_present_window_destroy");
	if (!p->init || !p->window || !p->layer || !p->trim || !p->commit || !p->window_destroy) {
		weston_log("win32: ydkproc.exe に ydk_present_* がありません (古い ydkproc)。ウィンドウは layered window で出します\n");
		return;
	}
	long hr = p->init();
	if (hr) {
		weston_log("win32: D3D11 と DirectComposition を用意できません (0x%08lx)。ウィンドウは layered window で出します\n",
			   (unsigned long)hr);
		return;
	}
	b->gpu = true;
	weston_log("win32: ウィンドウを DirectComposition (GPU) で出します\n");
	p->layer_scaled = w32.GetProcAddress(exe, "ydk_present_layer_scaled");
	/* アプリの GPU の絵を読み戻さずに受ける口 (gpubuf.c)。無ければアプリは今までどおり wl_shm で渡す */
	p->layer_gpu = w32.GetProcAddress(exe, "ydk_present_layer_gpu");
	p->probe = w32.GetProcAddress(exe, "ydk_present_probe");
	p->read = w32.GetProcAddress(exe, "ydk_present_read");
	p->gpu.open_texture = w32.GetProcAddress(exe, "ydk_present_open_texture");
	p->gpu.open_fence = w32.GetProcAddress(exe, "ydk_present_open_fence");
	p->gpu.close = w32.GetProcAddress(exe, "ydk_present_close");
	p->gpu.signal = w32.GetProcAddress(exe, "ydk_present_signal");
	p->gpu.adapter = w32.GetProcAddress(exe, "ydk_present_adapter");
}

/* ydk_gpu_v1 (アプリの GPU の絵) を出す。YDK_W32_GPUBUF=0 なら出さない */
static void gpubuf_start(struct w32_backend *b)
{
	struct w32_present *p = &b->present;
	const char *off = getenv("YDK_W32_GPUBUF");
	if (!b->gpu || (off && !strcmp(off, "0")))
		return;
	if (!p->layer_gpu || !p->gpu.open_texture || !p->gpu.open_fence || !p->gpu.close || !p->gpu.signal ||
	    !p->gpu.adapter) {
		weston_log("win32: ydkproc.exe に ydk_present_layer_gpu などがありません (古い ydkproc)。アプリの GPU の絵は読み戻して受けます\n");
		return;
	}
	b->gpubuf = w32_gpu_create(b->compositor, &p->gpu);
	if (b->gpubuf)
		b->retry_timer = wl_event_loop_add_timer(wl_display_get_event_loop(b->compositor->wl_display), retry_handler, b);
}

/* --- モニター (HiDPI) ------------------------------------------------------------------------------------ */

/* MONITORINFO は w32api.h (flags の 1 は主モニター、MONITORINFOF_PRIMARY) */
struct mon_enum {
	struct w32_backend *b;
	int32_t (W32 *get_info)(w32_handle, struct w32_monitorinfo *);
	int32_t (W32 *get_dpi)(w32_handle, int32_t, uint32_t *, uint32_t *);
};

static int32_t W32 mon_enum_proc(w32_handle h, w32_handle dc, struct w32_rect *r, int64_t lp)
{
	struct mon_enum *me = (struct mon_enum *)(intptr_t)lp;
	struct w32_backend *b = me->b;
	if (b->nmon >= W32_MAX_MONS)
		return 0;
	struct w32_monitorinfo mi = {sizeof mi};
	if (!me->get_info(h, &mi) || mi.mon.right <= mi.mon.left || mi.mon.bottom <= mi.mon.top)
		return 1;
	struct w32_mon *m = &b->mons[b->nmon++];
	memset(m, 0, sizeof *m);
	m->px = mi.mon.left, m->py = mi.mon.top, m->pw = mi.mon.right - mi.mon.left, m->ph = mi.mon.bottom - mi.mon.top;
	m->wx = mi.work.left, m->wy = mi.work.top, m->ww = mi.work.right - mi.work.left, m->wh = mi.work.bottom - mi.work.top;
	m->primary = mi.flags & 1;
	uint32_t dx = 0, dy = 0;
	if (me->get_dpi && me->get_dpi(h, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy) == 0)
		m->dpi = (int)dx;
	return 1;
}

/* Windows の環境変数 (ydkd から引き継いだもの。Linux の環境変数は ydkd が決まったものだけにする) */
static bool windows_env(const char *name, char *out, uint32_t n)
{
	w32_handle k = w32.GetModuleHandleW(u"kernel32.dll");
	uint32_t (W32 *get)(const char *, char *, uint32_t) = k ? w32.GetProcAddress(k, "GetEnvironmentVariableA") : NULL;
	uint32_t got = get ? get(name, out, n) : 0;
	return got > 0 && got < n;
}

/*
 * 試験用の仮のモニター: YDK_W32_TEST_MONITORS=x,y,幅,高さ,DPI;... (画面の画素。最初のものが主モニター)。モニターが
 * 1 つの PC で、倍率の違うモニターの並びを試す (Windows の側は本物のモニターのまま)。作業領域は本物の作業領域と
 * 重なる所
 */
static int test_monitors(struct w32_backend *b, const char *s)
{
	struct w32_rect wa = {b->vx, b->vy, b->vx + b->vw, b->vy + b->vh};
	w32.SystemParametersInfoW(W32_SPI_GETWORKAREA, 0, &wa, 0);
	b->nmon = 0;
	while (*s && b->nmon < W32_MAX_MONS) {
		int x, y, w, h, d, n = 0;
		if (sscanf(s, "%d,%d,%d,%d,%d%n", &x, &y, &w, &h, &d, &n) != 5 || w <= 0 || h <= 0)
			return -1;
		struct w32_mon *m = &b->mons[b->nmon];
		memset(m, 0, sizeof *m);
		m->px = x, m->py = y, m->pw = w, m->ph = h, m->dpi = d;
		m->primary = b->nmon == 0;
		int l = MAX(x, wa.left), t = MAX(y, wa.top), r = MIN(x + w, wa.right), bo = MIN(y + h, wa.bottom);
		if (r > l && bo > t)
			m->wx = l, m->wy = t, m->ww = r - l, m->wh = bo - t;
		else
			m->wx = x, m->wy = y, m->ww = w, m->wh = h;
		b->nmon++;
		s += n;
		if (*s == ';')
			s++;
		else if (*s)
			return -1;
	}
	return b->nmon ? 0 : -1;
}

/*
 * モニターと表示倍率を調べ、Weston の出力の並びを決める (Per-Monitor v2 にして、仮想スクリーンを調べた後で呼ぶ)。
 * 倍率は GetDpiForMonitor の MDT_EFFECTIVE_DPI。YDK_W32_SCALE (ydkd が ydk.conf の gui-scale から付ける。% の数) が
 * あれば、どのモニターもその倍率にする。関数は w32_load で引かない (無ければ仮想スクリーンを 1 つのモニターとして
 * 動く)。shcore.dll は ydkproc が先に読んでいる
 */
static void monitors_init(struct w32_backend *b)
{
	const char *src = "Windows";
	char test[512];
	const char *t = getenv("YDK_W32_TEST_MONITORS");
	if (!t && windows_env("YDK_W32_TEST_MONITORS", test, sizeof test))
		t = test;
	b->nmon = 0;
	if (t && *t) {
		if (test_monitors(b, t) == 0)
			src = "試験用の仮のモニター (YDK_W32_TEST_MONITORS)";
		else
			weston_log("win32: YDK_W32_TEST_MONITORS=%s を読めません (x,y,幅,高さ,DPI;...)。本物のモニターにします\n", t);
	}
	w32_handle sh = w32.LoadLibraryA("shcore.dll");
	w32_handle u = w32.GetModuleHandleW(u"user32.dll");
	if (!b->nmon) {
		struct mon_enum me = {b, u ? w32.GetProcAddress(u, "GetMonitorInfoW") : NULL,
				      sh ? w32.GetProcAddress(sh, "GetDpiForMonitor") : NULL};
		int32_t (W32 *enum_monitors)(w32_handle, const struct w32_rect *, void *, int64_t) =
			u ? w32.GetProcAddress(u, "EnumDisplayMonitors") : NULL;
		if (enum_monitors && me.get_info)
			enum_monitors(NULL, NULL, (void *)mon_enum_proc, (int64_t)(intptr_t)&me);
	}
	if (!b->nmon) {
		/* モニターを調べられない: 仮想スクリーンを 1 つのモニターにする */
		src = "仮想スクリーン (モニターを調べられません)";
		struct w32_mon *m = &b->mons[0];
		memset(m, 0, sizeof *m);
		m->px = b->vx, m->py = b->vy, m->pw = b->vw, m->ph = b->vh;
		m->wx = b->vx, m->wy = b->vy, m->ww = b->vw, m->wh = b->vh;
		struct w32_rect wa;
		if (w32.SystemParametersInfoW(W32_SPI_GETWORKAREA, 0, &wa, 0) && wa.right > wa.left && wa.bottom > wa.top)
			m->wx = wa.left, m->wy = wa.top, m->ww = wa.right - wa.left, m->wh = wa.bottom - wa.top;
		uint32_t (W32 *dpi_for_system)(void) = u ? w32.GetProcAddress(u, "GetDpiForSystem") : NULL;
		m->dpi = dpi_for_system ? (int)dpi_for_system() : 96;
		m->primary = true;
		b->nmon = 1;
	}
	/* 主モニターを [0] に (Weston の主の出力、新しい窓の置き場所) */
	for (int i = 1; i < b->nmon; i++) {
		if (b->mons[i].primary && !b->mons[0].primary) {
			struct w32_mon tmp = b->mons[0];
			b->mons[0] = b->mons[i];
			b->mons[i] = tmp;
		}
	}
	b->mons[0].primary = true;
	for (int i = 1; i < b->nmon; i++)
		b->mons[i].primary = false;
	int forced = 0;
	const char *e = getenv("YDK_W32_SCALE");
	if (e && *e) {
		int pct = atoi(e);
		if (pct >= 100 && pct <= 500)
			forced = (pct * 96 + 50) / 100;
		else
			weston_log("win32: YDK_W32_SCALE=%s は使えません (100〜500)。モニターの表示スケールにします\n", e);
	}
	for (int i = 0; i < b->nmon; i++) {
		struct w32_mon *m = &b->mons[i];
		if (forced)
			m->dpi = forced;
		else if (m->dpi && m->dpi < 96)
			weston_log("win32: モニター %d の DPI %d は 100%% より小さいので 100%% にします\n", i + 1, m->dpi);
		else if (!m->dpi)
			weston_log("win32: モニター %d の DPI を調べられないので 100%% にします\n", i + 1);
	}
	enum w32_mon_how how = w32_mon_layout(b->mons, b->nmon);
	weston_log("win32: モニター %d 個 (%s)%s\n", b->nmon, src,
		   b->nmon < 2 ? ""
		   : how == W32_MON_JOINED ? "。辺で接する所で論理ピクセルの座標が続くように並べました"
					   : "。続けて並べると重なるので、すきまを空けて並べました");
	/* 主モニターを先に出す (tests/win32rail-check.ps1 は最初の「(N DPI」を主モニターの DPI として読む) */
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		weston_log("win32: モニター %d%s: 物理ピクセル (%d,%d) %dx%d、表示スケール %d%% (%d DPI%s)。論理ピクセル (%d,%d) %dx%d、"
			   "wl_output の倍率 %d\n",
			   i + 1, i == 0 ? " (主)" : "", m->px, m->py, m->pw, m->ph, iround(m->scale * 100), m->dpi,
			   forced ? "、gui-scale" : "", m->lx, m->ly, m->lw, m->lh, m->out_scale);
	}
}

static struct w32_backend *w32_backend_create(struct weston_compositor *c, struct weston_win32_backend_config *config)
{
	const char *missing;
	if (w32_load(&missing) < 0) {
		weston_log("win32: Windows の関数が使えません (%s)。yadokari の win32-rail の ydkproc で動かしてください\n", missing);
		return NULL;
	}
	struct w32_backend *b = zalloc(sizeof *b);
	if (!b)
		return NULL;
	catch_crashes();
	b->compositor = c;
	c->backend = &b->base;
	wl_list_init(&b->windows);
	wl_list_init(&b->pending_icons);
	the_backend = b;
	/* ほかの Linux のプロセスから ptrace や /proc/pid/mem で書き換えられないように (この Weston は Windows の
	 * ユーザーの画面に窓を出せる)。root からは ydkd が断る (internal/gui.md) */
	prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	/* 戻り値は前の文脈 (失敗なら NULL)。失敗すると、座標が Windows の倍率で縮めたものになる */
	void *dpi_prev = w32.SetProcessDpiAwarenessContext((void *)(intptr_t)-4 /* PER_MONITOR_AWARE_V2 */);
	weston_log("win32: Per-Monitor v2 の DPI の扱いに%s\n", dpi_prev ? "しました" : "できませんでした");
	/* Windows の IME は、使い始めたときに TIP (Microsoft IME なら IMJPTIP.DLL) と辞書を読む。閉じ込めのトークンで
	 * 読めるかを記録する (読めなければ日本語入力は動かない) */
	w32_handle tip = w32.LoadLibraryExA("C:\\Windows\\System32\\IME\\IMEJP\\IMJPTIP.DLL", NULL, 0x2 /* AS_DATAFILE */);
	weston_log("win32: IME の部品 (IMJPTIP.DLL) を%s (err %u)\n", tip ? "読めます" : "読めません", tip ? 0 : w32.GetLastError());
	if (tip)
		w32.FreeLibrary(tip);
	b->vx = w32.GetSystemMetrics(W32_SM_XVIRTUALSCREEN);
	b->vy = w32.GetSystemMetrics(W32_SM_YVIRTUALSCREEN);
	b->vw = w32.GetSystemMetrics(W32_SM_CXVIRTUALSCREEN);
	b->vh = w32.GetSystemMetrics(W32_SM_CYVIRTUALSCREEN);
	if (b->vw <= 0 || b->vh <= 0)
		b->vw = 1920, b->vh = 1080;
	weston_log("win32: 仮想スクリーン (%d,%d) %dx%d\n", b->vx, b->vy, b->vw, b->vh);
	monitors_init(b);
	b->inst = w32.GetModuleHandleW(NULL);
	b->arrow = w32.LoadCursorW(NULL, (const w32_wchar *)(uintptr_t)32512 /* IDC_ARROW */);
	present_load(b);
	struct w32_wndclassexw wc = {sizeof wc, 0, (void *)wndproc, 0, 0, b->inst, NULL, NULL, NULL, NULL, CLASS_NAME, NULL};
	if (!w32.RegisterClassExW(&wc)) {
		weston_log("win32: RegisterClassExW (err %u)\n", w32.GetLastError());
		goto err;
	}
	b->msg_hwnd = w32.CreateWindowExW(0, CLASS_NAME, u"", 0, 0, 0, 0, 0, (w32_handle)(intptr_t)-3 /* HWND_MESSAGE */,
					  NULL, b->inst, NULL);
	if (!b->msg_hwnd) {
		weston_log("win32: メッセージ用のウィンドウ (err %u)\n", w32.GetLastError());
		goto err;
	}
	if (weston_compositor_set_presentation_clock_software(c) < 0 || pixman_renderer_init(c) < 0)
		goto err;
	gpubuf_start(b);
	kb_hook_install(b);
	b->base.destroy = w32_destroy;
	b->base.create_output = w32_output_create;

	/* head (と出力) はモニターごと。主モニターは前と同じ名前の win32、ほかは win32-2、win32-3… */
	for (int i = 0; i < b->nmon; i++) {
		const struct w32_mon *m = &b->mons[i];
		struct w32_head *head = zalloc(sizeof *head);
		if (!head)
			goto err;
		char name[32];
		if (i)
			snprintf(name, sizeof name, "win32-%d", i + 1);
		else
			snprintf(name, sizeof name, "win32");
		head->mon = i;
		weston_head_init(&head->base, name);
		weston_head_set_monitor_strings(&head->base, "yadokari", name, NULL);
		/* mm。表示倍率の DPI から (foot の dpi-aware などが使う) */
		weston_head_set_physical_size(&head->base, m->pw * 254 / (m->dpi * 10), m->ph * 254 / (m->dpi * 10));
		weston_head_set_connection_status(&head->base, true);
		weston_compositor_add_head(c, &head->base);
	}

	if (weston_plugin_api_register(c, WESTON_RDPRAIL_API_NAME, &rail_api, sizeof rail_api) < 0 ||
	    weston_plugin_api_register(c, WESTON_RDP_OUTPUT_API_NAME, &rdp_output_api, sizeof rdp_output_api) < 0 ||
	    weston_plugin_api_register(c, WESTON_WIN32_RUN_API_NAME, &run_api, sizeof run_api) < 0) {
		weston_log("win32: API を登録できません\n");
		goto err;
	}
	return b;
err:
	if (b->msg_hwnd)
		w32.DestroyWindow(b->msg_hwnd);
	the_backend = NULL;
	c->backend = NULL;
	free(b);
	return NULL;
}

WL_EXPORT int weston_backend_init(struct weston_compositor *c, struct weston_backend_config *config_base)
{
	struct weston_win32_backend_config config = {{0}};
	if (!config_base || config_base->struct_version != WESTON_WIN32_BACKEND_CONFIG_VERSION ||
	    config_base->struct_size > sizeof config) {
		weston_log("win32 の設定の構造体が違います\n");
		return -1;
	}
	memcpy(&config, config_base, config_base->struct_size);
	return w32_backend_create(c, &config) ? 0 : -1;
}
