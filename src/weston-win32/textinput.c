/*
 * win32-rail の Weston の日本語入力。Windows の IME (IMM32。今の Microsoft IME は TSF だが、IMM32 の口でも
 * 変換中と確定の文字を受け取れる) を、Wayland の text-input-unstable-v3 (GTK 3 と 4、Firefox などが使う) につなぐ。
 * internal/gui.md
 *
 * - IME は、キーボードのフォーカスのあるサーフェスのアプリが text-input を有効にしている間だけ、そのサーフェスの
 *   Windows の窓に付ける (ImmAssociateContextEx)。それ以外の窓 (X のアプリ、text-input を使わないアプリ) は今までどおり
 *   IME を外し (ImmAssociateContext(NULL))、キーはスキャンコードのまま Linux の側へ渡す
 * - パスワードの欄 (content_purpose が password か pin、hint が hidden_text か sensitive_data) では IME を付けない
 * - 変換中の文字は preedit_string でアプリに描かせる (IME の変換中の窓は出さない。候補の窓は IME が出す)。変換の
 *   対象の文節を cursor_begin と cursor_end で示す。確定した文字は commit_string
 * - done の serial は、その text-input が送ってきた commit の数
 * - サーフェスには listener を付けない (キーボードのフォーカスのサーフェスが消えるときも、weston は focus_signal を
 *   出してフォーカスを NULL にするので、ti->focus は解放されたものを指さない)
 * - 入れ子のコンポジタ (Hyprland) は Weston の text-input を使わないので、その親か子のプロセス (ydk-nest) が
 *   ydk_nest_v1 で、そのコンポジタ (関係のあるクライアント) のサーフェスのための入力 (ydk_ime_input_v1) を作る。
 *   中身は text-input-v3 と同じで、サーフェスの引数が無いだけ。関係は pid の親子と uid で確かめる。クリップボードの中継
 *   (get_clipboard) の中身は clip.c
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "ydk-nest-v1-server-protocol.h"
#include "clip.h"
#include "textinput.h"

struct ti_state {
	bool enabled;
	bool rect_set;
	int32_t x, y, w, h;
	uint32_t hint, purpose;
};

struct text_input {
	struct wl_resource *resource;
	struct w32_ti *ti; /* ti を壊した後は NULL */
	struct wl_list link;
	struct weston_surface *focus; /* enter を送ったサーフェス */
	struct ti_state pending, cur;
	uint32_t commits;
	bool nest;               /* ydk_ime_input_v1 (ほかは zwp_text_input_v3) */
	struct wl_client *owner; /* このクライアントのサーフェスについていく (無くなったら NULL) */
	struct wl_listener owner_destroy;
};

/* 窓に Windows の枠を付けるクライアント (ydk_nest_v1.set_frame) */
struct framed {
	struct wl_list link;
	struct wl_client *client;
	struct wl_resource *nest; /* 頼んだ ydk_nest_v1 (closed を送る。無くなったら NULL) */
	struct wl_listener destroy;
};

struct w32_ti {
	struct weston_seat *seat;
	struct w32_clip *clip; /* ydk_nest_v1.get_clipboard (NULL もある) */
	struct wl_global *global;
	struct wl_global *nest_global; /* ydk_nest_v1 */
	struct wl_list framed;
	struct wl_list inputs;
	struct wl_list managers; /* zwp_text_input_manager_v3 の resource (壊すときに user data を外す) */
	struct wl_listener focus_listener;
	bool focus_listening;
	struct weston_surface *focus; /* キーボードのフォーカス */
	struct text_input *active;
	w32_handle ime_hwnd; /* IME を付けている窓 */
	w32_ti_window_fn window;
	void *data;
};

/* --- イベントを送る (text-input-v3 と ydk_ime_input_v1) ---------------------------------------------------- */

static void send_enter(struct text_input *t, struct weston_surface *s)
{
	if (t->nest)
		ydk_ime_input_v1_send_enter(t->resource);
	else
		zwp_text_input_v3_send_enter(t->resource, s->resource);
}

static void send_leave(struct text_input *t, struct weston_surface *s)
{
	if (t->nest)
		ydk_ime_input_v1_send_leave(t->resource);
	else if (s->resource) /* 消えかけのサーフェスでも送ってよい (クライアントの側は消した物を NULL として受ける) */
		zwp_text_input_v3_send_leave(t->resource, s->resource);
}

static void send_preedit(struct text_input *t, const char *text, int32_t b, int32_t e)
{
	if (t->nest)
		ydk_ime_input_v1_send_preedit_string(t->resource, text, b, e);
	else
		zwp_text_input_v3_send_preedit_string(t->resource, text, b, e);
}

static void send_commit(struct text_input *t, const char *text)
{
	if (t->nest)
		ydk_ime_input_v1_send_commit_string(t->resource, text);
	else
		zwp_text_input_v3_send_commit_string(t->resource, text);
}

static void send_done(struct text_input *t)
{
	if (t->nest)
		ydk_ime_input_v1_send_done(t->resource, t->commits);
	else
		zwp_text_input_v3_send_done(t->resource, t->commits);
}

static void owner_destroyed(struct wl_listener *l, void *data)
{
	struct text_input *t = container_of(l, struct text_input, owner_destroy);
	wl_list_remove(&t->owner_destroy.link);
	wl_list_init(&t->owner_destroy.link);
	t->owner = NULL;
}

static void set_owner(struct text_input *t, struct wl_client *c)
{
	t->owner = c;
	t->owner_destroy.notify = owner_destroyed;
	wl_client_add_destroy_listener(c, &t->owner_destroy);
}

/* --- IME を付け外しする -------------------------------------------------------------------------------- */

static bool ime_allowed(const struct ti_state *s)
{
	return s->enabled && s->purpose != ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD &&
	       s->purpose != ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN &&
	       !(s->hint & (ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA));
}

static int32_t scaled(int32_t v, double scale)
{
	double d = v * scale;
	return (int32_t)(d < 0 ? d - 0.5 : d + 0.5);
}

/* 候補の窓を文字の位置の下に出させる (座標は窓のクライアントの座標。アプリの渡す四角は論理の画素なので倍率を掛ける) */
static void place_candidate(struct text_input *t, w32_handle hwnd, int32_t ox, int32_t oy, double scale)
{
	int32_t x, y, w, h;
	if (t->cur.rect_set) {
		x = ox + scaled(t->cur.x, scale), y = oy + scaled(t->cur.y, scale);
		w = scaled(t->cur.w, scale), h = scaled(t->cur.h, scale);
	} else if (t->nest) {
		/* 入れ子のコンポジタは入力欄の位置を知らせない (input-method-v2 の四角はポップアップからの相対)。入力欄を
		 * クリックしたマウスの所に出す。位置を渡さないと出さない IME がある (Google 日本語入力) */
		struct w32_point o = {0, 0}, p;
		if (!w32.GetCursorPos(&p) || !w32.ClientToScreen(hwnd, &o))
			return;
		x = p.x - o.x, y = p.y - o.y, w = 1, h = scaled(16, scale);
	} else {
		return;
	}
	w32_handle himc = w32.ImmGetContext(hwnd);
	if (!himc)
		return;
	struct w32_rect r = {x, y, x + w, y + h};
	struct w32_compositionform cf = {W32_CFS_POINT, {x, y}, r};
	struct w32_candidateform cand = {0, W32_CFS_EXCLUDE, {x, y + h}, r};
	w32.ImmSetCompositionWindow(himc, &cf);
	w32.ImmSetCandidateWindow(himc, &cand);
	w32.ImmReleaseContext(hwnd, himc);
}

static void ime_detach(struct w32_ti *ti)
{
	if (!ti->ime_hwnd)
		return;
	w32_handle himc = w32.ImmGetContext(ti->ime_hwnd);
	if (himc) {
		w32.ImmNotifyIME(himc, W32_NI_COMPOSITIONSTR, W32_CPS_CANCEL, 0);
		w32.ImmReleaseContext(ti->ime_hwnd, himc);
	}
	w32.ImmAssociateContext(ti->ime_hwnd, NULL);
	ti->ime_hwnd = NULL;
}

/* フォーカスのあるサーフェスで有効な text-input を探し、その窓に IME を付ける */
static void update_active(struct w32_ti *ti)
{
	struct text_input *t, *a = NULL;
	if (ti->focus)
		wl_list_for_each(t, &ti->inputs, link)
			if (t->focus == ti->focus && ime_allowed(&t->cur)) {
				a = t;
				break;
			}
	int32_t ox = 0, oy = 0;
	double scale = 1;
	w32_handle hwnd = a && ti->window ? ti->window(ti->data, ti->focus, &ox, &oy, &scale) : NULL;
	if (hwnd != ti->ime_hwnd) {
		if (ti->ime_hwnd)
			weston_log("win32: IME を外しました\n");
		ime_detach(ti);
		if (hwnd && w32.ImmAssociateContextEx(hwnd, NULL, W32_IACE_DEFAULT)) {
			ti->ime_hwnd = hwnd;
			weston_log("win32: IME を付けました\n");
		} else if (hwnd) {
			weston_log("win32: IME を付けられません (err %u)\n", w32.GetLastError());
		}
	}
	ti->active = hwnd ? a : NULL;
	if (ti->active)
		place_candidate(a, hwnd, ox, oy, scale);
}

/* --- zwp_text_input_v3 ------------------------------------------------------------------------------ */

static void ti_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void ti_enable(struct wl_client *client, struct wl_resource *resource)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	/* enable は前の状態を全部消す */
	memset(&t->pending, 0, sizeof t->pending);
	t->pending.enabled = true;
}

static void ti_disable(struct wl_client *client, struct wl_resource *resource)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	t->pending.enabled = false;
}

static void ti_set_surrounding_text(struct wl_client *client, struct wl_resource *resource, const char *text,
				    int32_t cursor, int32_t anchor)
{
}

static void ti_set_text_change_cause(struct wl_client *client, struct wl_resource *resource, uint32_t cause)
{
}

static void ti_set_content_type(struct wl_client *client, struct wl_resource *resource, uint32_t hint, uint32_t purpose)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	t->pending.hint = hint;
	t->pending.purpose = purpose;
}

static void ti_set_cursor_rectangle(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
				    int32_t w, int32_t h)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	t->pending.rect_set = true;
	t->pending.x = x;
	t->pending.y = y;
	t->pending.w = w;
	t->pending.h = h;
}

static void ti_commit(struct wl_client *client, struct wl_resource *resource)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	t->commits++;
	if (t->cur.enabled != t->pending.enabled)
		weston_log("win32: アプリが text-input を%s\n", t->pending.enabled ? "有効にしました" : "無効にしました");
	t->cur = t->pending;
	if (t->ti)
		update_active(t->ti);
}

static const struct zwp_text_input_v3_interface ti_impl = {
	.destroy = ti_destroy,
	.enable = ti_enable,
	.disable = ti_disable,
	.set_surrounding_text = ti_set_surrounding_text,
	.set_text_change_cause = ti_set_text_change_cause,
	.set_content_type = ti_set_content_type,
	.set_cursor_rectangle = ti_set_cursor_rectangle,
	.commit = ti_commit,
};

static void ti_resource_destroyed(struct wl_resource *resource)
{
	struct text_input *t = wl_resource_get_user_data(resource);
	struct w32_ti *ti = t->ti;
	if (ti) {
		wl_list_remove(&t->link);
		if (ti->active == t)
			update_active(ti);
	}
	wl_list_remove(&t->owner_destroy.link);
	free(t);
}

/* 作った text_input を ti に入れ、もうフォーカスが owner のサーフェスにあれば、すぐ enter を送る */
static void ti_add(struct w32_ti *ti, struct text_input *t)
{
	t->ti = ti;
	wl_list_insert(&ti->inputs, &t->link);
	if (ti->focus && ti->focus->resource && t->owner && wl_resource_get_client(ti->focus->resource) == t->owner) {
		send_enter(t, ti->focus);
		t->focus = ti->focus;
	}
}

/* --- zwp_text_input_manager_v3 ---------------------------------------------------------------------- */

static void mgr_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void mgr_get_text_input(struct wl_client *client, struct wl_resource *resource, uint32_t id,
			       struct wl_resource *seat)
{
	struct w32_ti *ti = wl_resource_get_user_data(resource);
	struct text_input *t = zalloc(sizeof *t);
	if (!t) {
		wl_client_post_no_memory(client);
		return;
	}
	t->resource = wl_resource_create(client, &zwp_text_input_v3_interface, wl_resource_get_version(resource), id);
	if (!t->resource) {
		free(t);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(t->resource, &ti_impl, t, ti_resource_destroyed);
	wl_list_init(&t->link);
	set_owner(t, client);
	if (!ti)
		return;
	weston_log("win32: アプリが text-input を作りました\n");
	ti_add(ti, t);
}

static const struct zwp_text_input_manager_v3_interface mgr_impl = {
	.destroy = mgr_destroy,
	.get_text_input = mgr_get_text_input,
};

static void mgr_resource_destroyed(struct wl_resource *resource)
{
	wl_list_remove(wl_resource_get_link(resource));
}

static void mgr_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct w32_ti *ti = data;
	struct wl_resource *r = wl_resource_create(client, &zwp_text_input_manager_v3_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &mgr_impl, ti, mgr_resource_destroyed);
	wl_list_insert(&ti->managers, wl_resource_get_link(r));
}

/* --- キーボードのフォーカス -------------------------------------------------------------------------- */

static void focus_changed(struct wl_listener *l, void *data)
{
	struct w32_ti *ti = container_of(l, struct w32_ti, focus_listener);
	struct weston_keyboard *kb = data;
	struct weston_surface *s = kb ? kb->focus : NULL;
	if (s == ti->focus)
		return;
	struct text_input *t;
	wl_list_for_each(t, &ti->inputs, link) {
		if (!t->focus)
			continue;
		send_leave(t, t->focus);
		t->focus = NULL;
	}
	ti->focus = s;
	w32_clip_focus(ti->clip, s && s->resource ? wl_resource_get_client(s->resource) : NULL);
	if (s && s->resource) {
		struct wl_client *c = wl_resource_get_client(s->resource);
		wl_list_for_each(t, &ti->inputs, link)
			if (t->owner == c) {
				send_enter(t, s);
				t->focus = s;
			}
	}
	update_active(ti);
}

/* --- ydk_nest_v1 (入れ子のコンポジタのための IME と枠) ------------------------------------------------------- */

static const struct ydk_ime_input_v1_interface nest_input_impl = {
	.destroy = ti_destroy,
	.enable = ti_enable,
	.disable = ti_disable,
	.set_content_type = ti_set_content_type,
	.set_cursor_rectangle = ti_set_cursor_rectangle,
	.commit = ti_commit,
};

/* /proc/<pid>/stat の親の pid (読めなければ 0) */
static pid_t parent_pid(pid_t pid)
{
	char path[64], buf[512];
	snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	size_t n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	/* "pid (comm) S ppid ..." の comm には空白や括弧が入りうるので、最後の ')' から読む */
	char *p = strrchr(buf, ')');
	int pp = 0;
	if (!p || sscanf(p + 1, " %*c %d", &pp) != 1)
		return 0;
	return (pid_t)pp;
}

/* pid の祖先 (8 代まで) に anc がいるか。セッションの Exec が見張り役 (Arch の start-hyprland) で、コンポジタが
 * ydk-nest の孫になるため */
static bool descends_from(pid_t pid, pid_t anc)
{
	for (int i = 0; i < 8 && pid > 1; i++) {
		pid = parent_pid(pid);
		if (pid == anc)
			return true;
	}
	return false;
}

/* caller のプロセスの親か子孫のプロセスの、同じ uid のクライアント (無ければ NULL) */
static struct wl_client *related_client(struct w32_ti *ti, struct wl_client *caller)
{
	pid_t cp;
	uid_t cu;
	gid_t cg;
	wl_client_get_credentials(caller, &cp, &cu, &cg);
	pid_t cpp = parent_pid(cp);
	struct wl_client *c;
	wl_client_for_each(c, wl_display_get_client_list(ti->seat->compositor->wl_display)) {
		pid_t p;
		uid_t u;
		gid_t g;
		if (c == caller)
			continue;
		wl_client_get_credentials(c, &p, &u, &g);
		if (u == cu && p > 0 && (p == cpp || descends_from(p, cp)))
			return c;
	}
	return NULL;
}

static void nest_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void nest_get_input(struct wl_client *client, struct wl_resource *resource, uint32_t id,
			   struct wl_resource *seat)
{
	struct w32_ti *ti = wl_resource_get_user_data(resource);
	struct wl_client *rel = ti ? related_client(ti, client) : NULL;
	if (!rel) {
		wl_resource_post_error(resource, YDK_NEST_V1_ERROR_NO_RELATED_CLIENT,
				       "no client is the parent or a child of the caller");
		return;
	}
	struct text_input *t = zalloc(sizeof *t);
	if (t)
		t->resource = wl_resource_create(client, &ydk_ime_input_v1_interface, wl_resource_get_version(resource), id);
	if (!t || !t->resource) {
		free(t);
		wl_client_post_no_memory(client);
		return;
	}
	t->nest = true;
	wl_resource_set_implementation(t->resource, &nest_input_impl, t, ti_resource_destroyed);
	wl_list_init(&t->link);
	set_owner(t, rel);
	pid_t p;
	uid_t u;
	gid_t g;
	wl_client_get_credentials(rel, &p, &u, &g);
	weston_log("win32: 入れ子のコンポジタ (pid %d) のウィンドウに IME を付けられるようにしました (ydk_nest_v1)\n", (int)p);
	ti_add(ti, t);
}

static void framed_destroyed(struct wl_listener *l, void *data)
{
	struct framed *f = container_of(l, struct framed, destroy);
	wl_list_remove(&f->link);
	wl_list_remove(&f->destroy.link);
	free(f);
}

static void nest_set_frame(struct wl_client *client, struct wl_resource *resource)
{
	struct w32_ti *ti = wl_resource_get_user_data(resource);
	struct wl_client *rel = ti ? related_client(ti, client) : NULL;
	if (!rel) {
		wl_resource_post_error(resource, YDK_NEST_V1_ERROR_NO_RELATED_CLIENT,
				       "no client is the parent or a child of the caller");
		return;
	}
	struct framed *f;
	wl_list_for_each(f, &ti->framed, link)
		if (f->client == rel) {
			f->nest = resource;
			return;
		}
	f = zalloc(sizeof *f);
	if (!f) {
		wl_client_post_no_memory(client);
		return;
	}
	f->client = rel;
	f->nest = resource;
	f->destroy.notify = framed_destroyed;
	wl_client_add_destroy_listener(rel, &f->destroy);
	wl_list_insert(&ti->framed, &f->link);
}

static void nest_get_clipboard(struct wl_client *client, struct wl_resource *resource, uint32_t id,
			       struct wl_resource *seat)
{
	struct w32_ti *ti = wl_resource_get_user_data(resource);
	struct wl_client *rel = ti ? related_client(ti, client) : NULL;
	if (!rel) {
		wl_resource_post_error(resource, YDK_NEST_V1_ERROR_NO_RELATED_CLIENT,
				       "no client is the parent or a child of the caller");
		return;
	}
	w32_clip_nest_create(ti->clip, client, rel, wl_resource_get_version(resource), id);
}

static const struct ydk_nest_v1_interface nest_impl = {
	.destroy = nest_destroy,
	.get_input = nest_get_input,
	.set_frame = nest_set_frame,
	.get_clipboard = nest_get_clipboard,
};

static void nest_resource_destroyed(struct wl_resource *resource)
{
	struct w32_ti *ti = wl_resource_get_user_data(resource);
	struct framed *f;
	if (ti)
		wl_list_for_each(f, &ti->framed, link)
			if (f->nest == resource)
				f->nest = NULL;
	wl_list_remove(wl_resource_get_link(resource));
}

static void nest_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct w32_ti *ti = data;
	struct wl_resource *r = wl_resource_create(client, &ydk_nest_v1_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &nest_impl, ti, nest_resource_destroyed);
	/* 壊すときに user data を外すので、text-input の manager と同じ一覧に入れる */
	wl_list_insert(&ti->managers, wl_resource_get_link(r));
}

void w32_ti_frame_closed(struct w32_ti *ti, struct wl_client *client)
{
	struct framed *f;
	if (!ti)
		return;
	wl_list_for_each(f, &ti->framed, link)
		if (f->client == client && f->nest)
			ydk_nest_v1_send_closed(f->nest);
}

bool w32_ti_framed(struct w32_ti *ti, struct wl_client *client)
{
	struct framed *f;
	if (!ti || !client)
		return false;
	wl_list_for_each(f, &ti->framed, link)
		if (f->client == client)
			return true;
	return false;
}

/* --- IME から ------------------------------------------------------------------------------------------ */

/* UTF-16 を UTF-8 に。off[i] は i 単位目の始まりのバイトの位置 (off[n] は全体の長さ)。off は NULL でもよい */
static char *to_utf8(const uint16_t *w, int n, int *off)
{
	char *o = malloc((size_t)n * 3 + 1);
	int k = 0;
	if (!o)
		return NULL;
	for (int i = 0; i < n; i++) {
		if (off)
			off[i] = k;
		uint32_t c = w[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (w[i + 1] - 0xdc00);
			if (off)
				off[i + 1] = k;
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
	if (off)
		off[n] = k;
	o[k] = 0;
	return o;
}

void w32_ti_preedit(struct w32_ti *ti, const uint16_t *s, int n, const uint8_t *attr, int cursor)
{
	struct text_input *t = ti->active;
	if (!t || !t->focus)
		return;
	if (n <= 0) {
		send_preedit(t, NULL, 0, 0);
		send_done(t);
		return;
	}
	int *off = malloc(((size_t)n + 1) * sizeof *off);
	char *u = off ? to_utf8(s, n, off) : NULL;
	if (!u) {
		free(off);
		return;
	}
	/* 変換の対象の文節 (ATTR_TARGET_CONVERTED 1、ATTR_TARGET_NOTCONVERTED 3) を選んだ形にする。無ければカーソル */
	int b = -1, e = -1;
	for (int i = 0; attr && i < n; i++)
		if (attr[i] == 1 || attr[i] == 3) {
			if (b < 0)
				b = i;
			e = i + 1;
		}
	if (b < 0) {
		b = e = cursor < 0 ? n : cursor > n ? n : cursor;
	}
	send_preedit(t, u, off[b], off[e]);
	send_done(t);
	free(u);
	free(off);
}

void w32_ti_commit(struct w32_ti *ti, const uint16_t *s, int n)
{
	struct text_input *t = ti->active;
	if (!t || !t->focus || n <= 0)
		return;
	char *u = to_utf8(s, n, NULL);
	if (!u)
		return;
	send_preedit(t, NULL, 0, 0);
	send_commit(t, u);
	send_done(t);
	free(u);
}

void w32_ti_refresh(struct w32_ti *ti)
{
	if (ti)
		update_active(ti);
}

void w32_ti_window_destroyed(struct w32_ti *ti, w32_handle hwnd)
{
	if (ti && ti->ime_hwnd == hwnd) {
		ti->ime_hwnd = NULL;
		ti->active = NULL;
	}
}

/* --- 作る、壊す ---------------------------------------------------------------------------------------- */

struct w32_ti *w32_ti_create(struct weston_seat *seat, struct w32_clip *clip, w32_ti_window_fn window, void *data)
{
	struct w32_ti *ti = zalloc(sizeof *ti);
	if (!ti)
		return NULL;
	ti->seat = seat;
	ti->clip = clip;
	ti->window = window;
	ti->data = data;
	wl_list_init(&ti->inputs);
	wl_list_init(&ti->managers);
	wl_list_init(&ti->framed);
	ti->global = wl_global_create(seat->compositor->wl_display, &zwp_text_input_manager_v3_interface, 1, ti, mgr_bind);
	struct weston_keyboard *kb = weston_seat_get_keyboard(seat);
	if (!ti->global || !kb) {
		if (ti->global)
			wl_global_destroy(ti->global);
		free(ti);
		return NULL;
	}
	ti->nest_global = wl_global_create(seat->compositor->wl_display, &ydk_nest_v1_interface, 2, ti, nest_bind);
	ti->focus_listener.notify = focus_changed;
	wl_signal_add(&kb->focus_signal, &ti->focus_listener);
	ti->focus_listening = true;
	return ti;
}

void w32_ti_destroy(struct w32_ti *ti)
{
	if (!ti)
		return;
	ime_detach(ti);
	if (ti->focus_listening)
		wl_list_remove(&ti->focus_listener.link);
	wl_global_destroy(ti->global);
	if (ti->nest_global)
		wl_global_destroy(ti->nest_global);
	struct framed *f, *fn;
	wl_list_for_each_safe(f, fn, &ti->framed, link) {
		wl_list_remove(&f->destroy.link);
		wl_list_remove(&f->link);
		free(f);
	}
	/* 残っている resource は後で壊れる (クライアントが切れるとき)。ti を指さないようにする */
	struct text_input *t, *tn;
	wl_list_for_each_safe(t, tn, &ti->inputs, link) {
		t->ti = NULL;
		wl_list_remove(&t->link);
		wl_list_init(&t->link);
	}
	struct wl_resource *r, *rn;
	wl_resource_for_each_safe(r, rn, &ti->managers) {
		wl_resource_set_user_data(r, NULL);
		wl_list_remove(wl_resource_get_link(r));
		wl_list_init(wl_resource_get_link(r));
	}
	free(ti);
}
