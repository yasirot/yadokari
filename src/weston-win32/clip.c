/*
 * win32-rail の Weston のクリップボード。Windows のクリップボードの文字 (CF_UNICODETEXT) と、Wayland の選択
 * (XWM を通して X の CLIPBOARD も) をつなぐ。internal/gui.md
 *
 * - Windows → Linux: WM_CLIPBOARDUPDATE を受けたら、Windows のクリップボードを表すデータソースを Wayland の選択に
 *   する。中身は読まず、Linux のアプリが貼り付けるとき (send) に初めて読む。weston の clipboard.c は新しい選択の最初の
 *   形をすぐ読んで取っておくので、最初の形は中身の無い印にする (Windows でコピーしたものを、貼り付けないうちに Weston
 *   に読ませない)
 * - Linux → Windows: 選択が Linux のアプリのものに変わったら、文字の形を読んで Windows のクリップボードに書く
 *   (Windows のアプリが貼り付けるときに Linux のアプリに頼む形は、X のアプリが相手だと XWM の処理を待つことに
 *   なり、Windows の側を止めるので取らない)
 * - 改行は Windows では CRLF、Linux では LF にする
 * - 読むのをやめたパイプは閉じずに読み捨てる。書いている側が Weston の中 (clipboard.c の控え、XWM) だと、閉じた読み口への
 *   write の SIGPIPE で Weston ごと落ちる (Firefox で 2 度コピーすると落ちた。GTK は前の選択を捨ててから新しいものを
 *   選ぶので、選択が一度空になり、clipboard.c が控えを選択にし直す。その知らせで同じ控えを 2 度読み始め、1 度目を閉じていた)
 * - Weston の ydkproc は、クリップボードの UI の制限の無い別のジョブに入っている (src/ydkd/server.c の gui_job)
 *
 * データソースの寿命は clipboard.c と同じ形にする: cancel では何もせず、選択が変わったのを selection_signal で
 * 見てから手放す (seat は cancel を呼んだ後に destroy_signal の listener を外すので、cancel の中で解放すると
 * 外す前の listener を回すことになる)
 *
 * 入れ子のコンポジタ (sway など) は自分の選択を持ち、Weston の wl_data_device を使わない。ydk-nest が ydk_nest_clipboard_v1
 * (ydk-nest-v1.xml) と子の ext-data-control-v1 で両方をつなぐ。ここでは中身を読まず、fd を渡すだけにする (Windows の
 * クリップボードは、子の中のアプリが貼り付けるときに初めて読む)。Weston の選択を知らせるのは、wl_data_device と同じく、その
 * コンポジタの窓にキーボードのフォーカスがある間だけ
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "ydk-nest-v1-server-protocol.h"
#include "clip.h"

#define CLIP_MAX (16u << 20) /* これより大きい文字はやり取りしない */

static const char MARK_MIME[] = "application/x-yadokari-windows-clipboard";
static const char *const TEXT_MIMES[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"};

struct win_source {
	struct weston_data_source base;
	struct w32_clip *clip;
	int refcount;
};

struct writer {
	struct wl_list link;
	struct wl_event_source *src;
	int fd;
	char *data;
	size_t len, off;
};

struct w32_clip {
	struct weston_seat *seat;
	struct wl_display *display;
	struct wl_event_loop *loop;
	w32_handle hwnd;
	bool listening;
	struct wl_listener selection_listener;
	struct win_source *source; /* Windows のクリップボードを表す、今の選択 (選択が変わったら NULL) */
	/* Linux のアプリの選択を読んでいるところ (in_from は読んでいる相手。同じ相手を読み直さないため) */
	struct wl_event_source *in_src;
	int in_fd;
	char *in_buf;
	size_t in_len, in_cap;
	struct weston_data_source *in_from;
	struct wl_list writers;
	struct wl_list drains;
	struct wl_list nests;
	struct wl_client *focus; /* キーボードのフォーカスのあるクライアント (比べるだけ) */
	uint32_t gen;            /* 選択が変わるたびに増える */
};

#define NEST_MIMES 64     /* 中継する形の数 */
#define NEST_MIME_MAX 256 /* 形の名前の長さ (Wayland の 1 つのメッセージは 4096 バイトまで) */

/* ydk-nest が子のコンポジタの選択を表すデータソース */
struct nest_source {
	struct weston_data_source base;
	struct nest_clip *nc;
	uint32_t serial;
};

/* ydk_nest_clipboard_v1 */
struct nest_clip {
	struct wl_list link;
	struct wl_resource *resource;
	struct w32_clip *clip;   /* 壊した後は NULL */
	struct wl_client *owner; /* 入れ子のコンポジタ (無くなったら NULL) */
	struct wl_listener owner_destroy;
	struct wl_array pending;    /* offer で受けた形 (char *) */
	struct nest_source *source; /* 今の選択 (ほかのものに変わったら NULL) */
	uint32_t sent;              /* 最後に知らせた選択 (clip->gen)。自分の選択のときも進める */
};

/* 読むのをやめたパイプ: 閉じると、書いている側が Weston の中 (clipboard.c の控え、XWM) なら SIGPIPE で Weston ごと
 * 落ちる (Weston は SIGPIPE を無視していない)。書き終わるまで読み捨ててから閉じる */
struct drain {
	struct wl_list link;
	struct wl_event_source *src;
	int fd;
};

/* --- 文字の変換 ------------------------------------------------------------------------------------- */

static bool is_text_mime(const char *m)
{
	for (size_t i = 0; i < ARRAY_LENGTH(TEXT_MIMES); i++)
		if (!strcmp(m, TEXT_MIMES[i]))
			return true;
	return false;
}

/* UTF-16 (n 単位まで、NUL で止まる) を UTF-8 に。CRLF は LF にする */
static char *utf16_to_utf8(const uint16_t *w, size_t n, size_t *out_len)
{
	char *o = malloc(n * 3 + 1);
	size_t k = 0;
	if (!o)
		return NULL;
	for (size_t i = 0; i < n && w[i]; i++) {
		uint32_t c = w[i];
		if (c == '\r' && i + 1 < n && w[i + 1] == '\n')
			continue;
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (w[i + 1] - 0xdc00);
			i++;
		} else if (c >= 0xd800 && c < 0xe000) {
			c = 0xfffd;
		}
		if (c < 0x80) {
			o[k++] = (char)c;
		} else if (c < 0x800) {
			o[k++] = (char)(0xc0 | c >> 6);
			o[k++] = (char)(0x80 | (c & 0x3f));
		} else if (c < 0x10000) {
			o[k++] = (char)(0xe0 | c >> 12);
			o[k++] = (char)(0x80 | ((c >> 6) & 0x3f));
			o[k++] = (char)(0x80 | (c & 0x3f));
		} else {
			o[k++] = (char)(0xf0 | c >> 18);
			o[k++] = (char)(0x80 | ((c >> 12) & 0x3f));
			o[k++] = (char)(0x80 | ((c >> 6) & 0x3f));
			o[k++] = (char)(0x80 | (c & 0x3f));
		}
	}
	o[k] = 0;
	*out_len = k;
	return o;
}

/* UTF-8 (len バイトまで、NUL で止まる) を UTF-16 に。LF は CRLF にする。壊れた並びは U+FFFD */
static uint16_t *utf8_to_utf16(const char *in, size_t len, size_t *out_n)
{
	const unsigned char *s = (const unsigned char *)in;
	uint16_t *o = malloc((2 * len + 1) * sizeof *o);
	size_t k = 0, i = 0;
	if (!o)
		return NULL;
	while (i < len && s[i]) {
		uint32_t c = s[i++];
		int more = c >= 0xf0 && c < 0xf8 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
		if (c >= 0x80 && !more) {
			c = 0xfffd;
		} else if (more) {
			c &= more == 3 ? 0x07 : more == 2 ? 0x0f : 0x1f;
			for (int j = 0; j < more; j++) {
				if (i >= len || (s[i] & 0xc0) != 0x80) {
					c = 0xfffd;
					break;
				}
				c = c << 6 | (s[i++] & 0x3f);
			}
			if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
				c = 0xfffd;
		}
		if (c == '\n' && (k == 0 || o[k - 1] != '\r'))
			o[k++] = '\r';
		if (c >= 0x10000) {
			c -= 0x10000;
			o[k++] = (uint16_t)(0xd800 | c >> 10);
			o[k++] = (uint16_t)(0xdc00 | (c & 0x3ff));
		} else {
			o[k++] = (uint16_t)c;
		}
	}
	o[k] = 0;
	*out_n = k;
	return o;
}

/* --- Windows のクリップボード -------------------------------------------------------------------------- */

static char *read_windows_text(struct w32_clip *clip, size_t *len)
{
	*len = 0;
	if (!w32.OpenClipboard(clip->hwnd)) {
		weston_log("win32: クリップボードを開けません (読み取り。err %u)\n", w32.GetLastError());
		return NULL;
	}
	char *r = NULL;
	w32_handle h = w32.GetClipboardData(W32_CF_UNICODETEXT);
	if (!h)
		weston_log("win32: クリップボードに文字が無いか、読めません (err %u)\n", w32.GetLastError());
	uint64_t size = h ? w32.GlobalSize(h) : 0;
	const uint16_t *p = h && size / 2 <= CLIP_MAX ? w32.GlobalLock(h) : NULL;
	if (p) {
		r = utf16_to_utf8(p, size / 2, len);
		w32.GlobalUnlock(h);
	}
	w32.CloseClipboard();
	return r;
}

static void write_windows_text(struct w32_clip *clip, const char *s, size_t len)
{
	size_t n;
	uint16_t *w = utf8_to_utf16(s, len, &n);
	if (!w)
		return;
	w32_handle h = w32.GlobalAlloc(W32_GMEM_MOVEABLE, (n + 1) * sizeof *w);
	void *p = h ? w32.GlobalLock(h) : NULL;
	if (p) {
		memcpy(p, w, (n + 1) * sizeof *w);
		w32.GlobalUnlock(h);
	}
	free(w);
	if (!p) {
		if (h)
			w32.GlobalFree(h);
		return;
	}
	if (!w32.OpenClipboard(clip->hwnd)) {
		weston_log("win32: クリップボードを開けません (書き込み。err %u)\n", w32.GetLastError());
		w32.GlobalFree(h);
		return;
	}
	/* 持ち主はこの窓になる (WM_CLIPBOARDUPDATE で自分の書いたものを見分ける) */
	w32.EmptyClipboard();
	if (!w32.SetClipboardData(W32_CF_UNICODETEXT, h)) {
		weston_log("win32: クリップボードに書けません (err %u)\n", w32.GetLastError());
		w32.GlobalFree(h);
	}
	w32.CloseClipboard();
}

/* --- Linux のアプリに書く (貼り付け) ---------------------------------------------------------------- */

static void writer_free(struct writer *wr)
{
	if (wr->src)
		wl_event_source_remove(wr->src);
	close(wr->fd);
	free(wr->data);
	wl_list_remove(&wr->link);
	free(wr);
}

/* 読む側が先に閉じても SIGPIPE で落ちない (Weston は SIGPIPE を無視していない。プロセスの扱いは変えない: exec する子に
 * 引き継がれるため)。書く間だけ止め、出たものは取り除く */
static ssize_t write_nosigpipe(int fd, const void *p, size_t n)
{
	sigset_t pipe_set, old;
	sigemptyset(&pipe_set);
	sigaddset(&pipe_set, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
	ssize_t r = write(fd, p, n);
	int e = errno;
	if (r < 0 && e == EPIPE) {
		struct timespec zero = {0, 0};
		sigtimedwait(&pipe_set, NULL, &zero);
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	errno = e;
	return r;
}

static int writer_ready(int fd, uint32_t mask, void *data)
{
	struct writer *wr = data;
	ssize_t n = write_nosigpipe(fd, wr->data + wr->off, wr->len - wr->off);
	if (n > 0)
		wr->off += (size_t)n;
	if (wr->off == wr->len || n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		writer_free(wr);
	return 1;
}

/* --- Windows のクリップボードを表すデータソース ------------------------------------------------------ */

static void src_accept(struct weston_data_source *base, uint32_t serial, const char *mime_type)
{
}

static void src_cancel(struct weston_data_source *base)
{
	/* 手放すのは selection_changed で (上の説明) */
}

static void src_send(struct weston_data_source *base, const char *mime_type, int32_t fd)
{
	struct win_source *s = container_of(base, struct win_source, base);
	struct w32_clip *clip = s->clip;
	size_t len = 0;
	char *text = clip && is_text_mime(mime_type) ? read_windows_text(clip, &len) : NULL;
	if (clip && is_text_mime(mime_type))
		weston_log("win32: Windows のクリップボードを貼り付けます (%zu バイト)\n", len);
	if (!text || !len) {
		free(text);
		close(fd);
		return;
	}
	struct writer *wr = zalloc(sizeof *wr);
	if (!wr) {
		free(text);
		close(fd);
		return;
	}
	wr->fd = fd;
	wr->data = text;
	wr->len = len;
	wl_list_insert(&clip->writers, &wr->link);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	wr->src = wl_event_loop_add_fd(clip->loop, fd, WL_EVENT_WRITABLE, writer_ready, wr);
	if (!wr->src)
		writer_free(wr);
}

static void src_unref(struct win_source *s)
{
	if (--s->refcount > 0)
		return;
	wl_signal_emit(&s->base.destroy_signal, &s->base);
	char **m;
	wl_array_for_each(m, &s->base.mime_types)
		free(*m);
	wl_array_release(&s->base.mime_types);
	free(s);
}

static struct win_source *src_create(struct w32_clip *clip)
{
	struct win_source *s = zalloc(sizeof *s);
	if (!s)
		return NULL;
	wl_array_init(&s->base.mime_types);
	wl_signal_init(&s->base.destroy_signal);
	s->base.resource = NULL;
	s->base.accept = src_accept;
	s->base.send = src_send;
	s->base.cancel = src_cancel;
	s->clip = clip;
	s->refcount = 1;
	/* 最初の形は印 (clipboard.c がすぐ読むもの。中身を出さない) */
	char **m = wl_array_add(&s->base.mime_types, sizeof *m);
	if (m)
		*m = strdup(MARK_MIME);
	for (size_t i = 0; i < ARRAY_LENGTH(TEXT_MIMES); i++)
		if ((m = wl_array_add(&s->base.mime_types, sizeof *m)))
			*m = strdup(TEXT_MIMES[i]);
	return s;
}

/* --- Linux のアプリの選択を読む (コピー) -------------------------------------------------------------- */

static void drain_free(struct drain *d)
{
	if (d->src)
		wl_event_source_remove(d->src);
	close(d->fd);
	wl_list_remove(&d->link);
	free(d);
}

static int drain_ready(int fd, uint32_t mask, void *data)
{
	struct drain *d = data;
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof buf)) > 0)
		;
	if (n == 0 || (errno != EAGAIN && errno != EINTR))
		drain_free(d);
	return 1;
}

/* 読むのをやめる。done (読み終えた) でなければ、パイプは閉じずに読み捨てに回す (上の struct drain) */
static void read_cancel_(struct w32_clip *clip, bool done)
{
	if (clip->in_src)
		wl_event_source_remove(clip->in_src);
	clip->in_src = NULL;
	if (clip->in_fd >= 0) {
		struct drain *d = done ? NULL : zalloc(sizeof *d);
		if (d) {
			d->fd = clip->in_fd;
			d->src = wl_event_loop_add_fd(clip->loop, d->fd, WL_EVENT_READABLE, drain_ready, d);
			wl_list_insert(&clip->drains, &d->link);
			if (!d->src)
				drain_free(d);
		} else {
			close(clip->in_fd);
		}
	}
	clip->in_fd = -1;
	clip->in_from = NULL;
	free(clip->in_buf);
	clip->in_buf = NULL;
	clip->in_len = clip->in_cap = 0;
}

static void read_cancel(struct w32_clip *clip)
{
	read_cancel_(clip, false);
}

static int read_ready(int fd, uint32_t mask, void *data)
{
	struct w32_clip *clip = data;
	ssize_t n;
	for (;;) {
		if (clip->in_cap - clip->in_len < 4096) {
			size_t cap = clip->in_cap ? clip->in_cap * 2 : 65536;
			char *nb = cap <= CLIP_MAX + 65536 ? realloc(clip->in_buf, cap) : NULL;
			if (!nb) {
				weston_log("win32: コピーした文字が大きすぎます (Windows に渡しません)\n");
				read_cancel(clip);
				return 1;
			}
			clip->in_buf = nb;
			clip->in_cap = cap;
		}
		n = read(fd, clip->in_buf + clip->in_len, clip->in_cap - clip->in_len);
		if (n > 0) {
			clip->in_len += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return 1;
		break;
	}
	if (n == 0 && clip->in_len)
		write_windows_text(clip, clip->in_buf, clip->in_len);
	read_cancel_(clip, true); /* 終わりまで読んだか、読めない (閉じてよい) */
	return 1;
}

static const char *pick_text_mime(struct weston_data_source *src)
{
	for (size_t i = 0; i < ARRAY_LENGTH(TEXT_MIMES); i++) {
		char **m;
		wl_array_for_each(m, &src->mime_types)
			if (*m && !strcmp(*m, TEXT_MIMES[i]))
				return *m;
	}
	return NULL;
}

static void read_start(struct w32_clip *clip, struct weston_data_source *src)
{
	read_cancel(clip);
	const char *mime = pick_text_mime(src);
	int p[2];
	if (!mime || pipe2(p, O_CLOEXEC) < 0)
		return;
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	clip->in_fd = p[0];
	clip->in_src = wl_event_loop_add_fd(clip->loop, p[0], WL_EVENT_READABLE, read_ready, clip);
	if (!clip->in_src) {
		read_cancel_(clip, true);
		close(p[1]);
		return;
	}
	clip->in_from = src;
	src->send(src, mime, p[1]); /* p[1] は send が持つ (閉じる) */
}

/* --- 入れ子のコンポジタとの中継 (ydk_nest_clipboard_v1) ------------------------------------------------- */

static void mimes_free(struct wl_array *a)
{
	char **m;
	wl_array_for_each(m, a)
		free(*m);
	wl_array_release(a);
	wl_array_init(a);
}

static void nest_src_accept(struct weston_data_source *base, uint32_t serial, const char *mime_type)
{
}

static void nest_src_cancel(struct weston_data_source *base)
{
	/* 手放すのは selection_changed で (頭の説明) */
}

static void nest_src_send(struct weston_data_source *base, const char *mime_type, int32_t fd)
{
	struct nest_source *s = container_of(base, struct nest_source, base);
	ydk_nest_clipboard_v1_send_send(s->nc->resource, s->serial, mime_type, fd);
	close(fd);
}

static void nest_source_free(struct nest_source *s)
{
	wl_signal_emit(&s->base.destroy_signal, &s->base);
	mimes_free(&s->base.mime_types);
	free(s);
}

/* 今の選択を、まだ知らせていなければ ydk-nest に知らせる */
static void nest_announce(struct nest_clip *nc)
{
	struct w32_clip *clip = nc->clip;
	struct weston_data_source *src = clip->seat->selection_data_source;
	if (src && nc->source && src == &nc->source->base) {
		nc->sent = clip->gen; /* 子のコンポジタのもの */
		return;
	}
	/* 選択が空になっただけなら子のものは変えない (GTK はコピーのたびに一度空にする) */
	if (!src || !nc->owner || clip->focus != nc->owner || nc->sent == clip->gen)
		return;
	char **m;
	int n = 0;
	wl_array_for_each(m, &src->mime_types)
		if (*m && strlen(*m) <= NEST_MIME_MAX && n < NEST_MIMES) {
			ydk_nest_clipboard_v1_send_offer(nc->resource, *m);
			n++;
		}
	if (!n)
		return;
	nc->sent = clip->gen;
	ydk_nest_clipboard_v1_send_selection(nc->resource, nc->sent);
}

static void nest_clip_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void nest_clip_offer(struct wl_client *client, struct wl_resource *resource, const char *mime_type)
{
	struct nest_clip *nc = wl_resource_get_user_data(resource);
	if (strlen(mime_type) > NEST_MIME_MAX || nc->pending.size / sizeof(char *) >= NEST_MIMES)
		return;
	char *d = strdup(mime_type);
	char **m = d ? wl_array_add(&nc->pending, sizeof *m) : NULL;
	if (m)
		*m = d;
	else
		free(d);
}

static void nest_clip_set_selection(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
	struct nest_clip *nc = wl_resource_get_user_data(resource);
	struct w32_clip *clip = nc->clip;
	if (!clip || !nc->pending.size)
		return;
	struct nest_source *s = zalloc(sizeof *s);
	if (!s) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_signal_init(&s->base.destroy_signal);
	s->base.resource = NULL; /* data-device.c は wl_data_source とみる */
	s->base.accept = nest_src_accept;
	s->base.send = nest_src_send;
	s->base.cancel = nest_src_cancel;
	s->base.mime_types = nc->pending;
	wl_array_init(&nc->pending);
	s->nc = nc;
	s->serial = serial;
	struct nest_source *old = nc->source;
	nc->source = s;
	weston_seat_set_selection(clip->seat, &s->base, wl_display_next_serial(clip->display));
	if (clip->seat->selection_data_source != &s->base) {
		/* 断られた (seat は s を持っていない) */
		nc->source = old;
		nest_source_free(s);
		return;
	}
	if (old)
		nest_source_free(old);
}

static void nest_clip_receive(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
			      const char *mime_type, int32_t fd)
{
	struct nest_clip *nc = wl_resource_get_user_data(resource);
	struct w32_clip *clip = nc->clip;
	struct weston_data_source *src = clip ? clip->seat->selection_data_source : NULL;
	if (src && serial == nc->sent && serial == clip->gen && !(nc->source && src == &nc->source->base))
		src->send(src, mime_type, fd); /* fd は send が持つ (閉じる) */
	else
		close(fd);
}

static const struct ydk_nest_clipboard_v1_interface nest_clip_impl = {
	.destroy = nest_clip_destroy,
	.offer = nest_clip_offer,
	.set_selection = nest_clip_set_selection,
	.receive = nest_clip_receive,
};

static void nest_owner_destroyed(struct wl_listener *l, void *data)
{
	struct nest_clip *nc = container_of(l, struct nest_clip, owner_destroy);
	wl_list_remove(&nc->owner_destroy.link);
	wl_list_init(&nc->owner_destroy.link);
	nc->owner = NULL;
}

static void nest_clip_resource_destroyed(struct wl_resource *resource)
{
	struct nest_clip *nc = wl_resource_get_user_data(resource);
	wl_list_remove(&nc->link);
	wl_list_remove(&nc->owner_destroy.link);
	if (nc->source)
		nest_source_free(nc->source); /* 選択なら空になり、clipboard.c が控えを選択にする */
	mimes_free(&nc->pending);
	free(nc);
}

void w32_clip_nest_create(struct w32_clip *clip, struct wl_client *caller, struct wl_client *rel, uint32_t version, uint32_t id)
{
	struct nest_clip *nc = zalloc(sizeof *nc);
	if (nc)
		nc->resource = wl_resource_create(caller, &ydk_nest_clipboard_v1_interface, version, id);
	if (!nc || !nc->resource) {
		free(nc);
		wl_client_post_no_memory(caller);
		return;
	}
	wl_resource_set_implementation(nc->resource, &nest_clip_impl, nc, nest_clip_resource_destroyed);
	wl_array_init(&nc->pending);
	wl_list_init(&nc->link);
	nc->owner = rel;
	nc->owner_destroy.notify = nest_owner_destroyed;
	wl_client_add_destroy_listener(rel, &nc->owner_destroy);
	if (!clip)
		return;
	nc->clip = clip;
	nc->sent = clip->gen - 1;
	wl_list_insert(&clip->nests, &nc->link);
	weston_log("win32: 入れ子のコンポジタとクリップボードをつなぎました (ydk_nest_clipboard_v1)\n");
	nest_announce(nc);
}

void w32_clip_focus(struct w32_clip *clip, struct wl_client *client)
{
	struct nest_clip *nc;
	if (!clip)
		return;
	clip->focus = client;
	wl_list_for_each(nc, &clip->nests, link)
		nest_announce(nc);
}

static void nests_selection_changed(struct w32_clip *clip, struct weston_data_source *src)
{
	struct nest_clip *nc;
	clip->gen++;
	wl_list_for_each(nc, &clip->nests, link) {
		if (nc->source && src != &nc->source->base) {
			struct nest_source *old = nc->source;
			nc->source = NULL;
			nest_source_free(old);
		}
		nest_announce(nc);
	}
}

static void selection_changed(struct wl_listener *l, void *data)
{
	struct w32_clip *clip = container_of(l, struct w32_clip, selection_listener);
	struct weston_data_source *src = clip->seat->selection_data_source;
	if (clip->source && src != &clip->source->base) {
		/* Windows のクリップボードの選択が置き換えられた。seat はもう listener を外している */
		struct win_source *old = clip->source;
		clip->source = NULL;
		src_unref(old);
	}
	nests_selection_changed(clip, src);
	if (!src || src->accept == src_accept)
		return;
	/* 同じ相手をもう読んでいる: Linux のアプリが前の選択を捨ててから新しいものを選ぶと (GTK の Wayland)、選択が一度
	 * 空になり、clipboard.c が控えを選択にし直す。その知らせの中 (入れ子) とその後の 2 度、同じ控えでここに来る */
	if (clip->in_src && clip->in_from == src)
		return;
	read_start(clip, src);
}

/* --- 外への口 ---------------------------------------------------------------------------------------- */

void w32_clip_windows_changed(struct w32_clip *clip)
{
	if (w32.GetClipboardOwner() == clip->hwnd)
		return; /* 自分で書いたもの */
	weston_log("win32: Windows のクリップボードが変わりました\n");
	struct win_source *s = src_create(clip);
	if (!s)
		return;
	struct win_source *old = clip->source;
	clip->source = s;
	weston_seat_set_selection(clip->seat, &s->base, wl_display_next_serial(clip->display));
	if (clip->seat->selection_data_source != &s->base) {
		/* 断られた (seat は s を持っていない) */
		clip->source = old;
		src_unref(s);
		return;
	}
	if (old)
		src_unref(old);
}

struct w32_clip *w32_clip_create(struct weston_seat *seat, w32_handle hwnd)
{
	struct w32_clip *clip = zalloc(sizeof *clip);
	if (!clip)
		return NULL;
	clip->seat = seat;
	clip->display = seat->compositor->wl_display;
	clip->loop = wl_display_get_event_loop(clip->display);
	clip->hwnd = hwnd;
	clip->in_fd = -1;
	wl_list_init(&clip->writers);
	wl_list_init(&clip->drains);
	wl_list_init(&clip->nests);
	clip->listening = w32.AddClipboardFormatListener(hwnd) != 0;
	weston_log("win32: Windows のクリップボードの変化を%s\n", clip->listening ? "受けます" : "受けられません");
	if (!clip->listening)
		weston_log("win32: AddClipboardFormatListener (err %u)\n", w32.GetLastError());
	clip->selection_listener.notify = selection_changed;
	wl_signal_add(&seat->selection_signal, &clip->selection_listener);
	/* 起動したときに Windows のクリップボードにあるものも貼り付けられるようにする */
	w32_clip_windows_changed(clip);
	return clip;
}

void w32_clip_destroy(struct w32_clip *clip)
{
	if (!clip)
		return;
	wl_list_remove(&clip->selection_listener.link);
	/* 残っている resource は後で壊れる (クライアントが切れるとき)。clip を指さないようにする */
	struct nest_clip *nc, *ncn;
	wl_list_for_each_safe(nc, ncn, &clip->nests, link) {
		struct nest_source *s = nc->source;
		nc->source = NULL;
		nc->clip = NULL;
		wl_list_remove(&nc->link);
		wl_list_init(&nc->link);
		if (s)
			nest_source_free(s);
	}
	if (clip->listening)
		w32.RemoveClipboardFormatListener(clip->hwnd);
	read_cancel_(clip, true);
	struct writer *wr, *next;
	wl_list_for_each_safe(wr, next, &clip->writers, link)
		writer_free(wr);
	struct drain *d, *dn;
	wl_list_for_each_safe(d, dn, &clip->drains, link)
		drain_free(d);
	if (clip->source) {
		struct win_source *s = clip->source;
		clip->source = NULL;
		s->clip = NULL;
		if (clip->seat->selection_data_source == &s->base)
			weston_seat_set_selection(clip->seat, NULL, wl_display_next_serial(clip->display));
		if (clip->seat->selection_data_source != &s->base)
			src_unref(s);
	}
	free(clip);
}
