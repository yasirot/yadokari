/*
 * win32-rail の Weston: Linux の窓に Windows の標準の枠 (題の帯、最小化・最大化・閉じるのボタン、端での大きさの変更)
 * を付けるかを決める。internal/gui.md の「Windows の枠」
 *
 * ふつうの Wayland のアプリ (GTK、Firefox など) は自分で枠を描く (CSD) ので、枠を付けると 2 重になる。付けるのは
 * 自分で枠を描かないトップレベルの窓だけ。決め方は YDK_W32_FRAME (ydkd が ydk.conf の gui-frame から付ける) の
 * 語の並び (, か空白で区切る):
 * - app_id: その app_id の窓 (末尾の * は前方一致)。書かなければ Waydroid の窓 (Waydroid、waydroid.*)。Waydroid の
 *   hwcomposer は xdg-decoration を使わず、枠を描かない
 * - ssd: zxdg_decoration_manager_v1 を出し、サーバー側の枠を求めたアプリ (mpv、foot、Qt など) の窓に付ける。出すと
 *   foot や Qt も自分の枠を描かなくなるので、既定では出さない
 * - +app_id: その app_id の窓を入れ子のコンポジタの窓とみる (末尾の * は前方一致)。Hyprland (Aquamarine) なら
 *   +aquamarine。枠を付けるほか、ydk_nest_v1.set_frame の窓と同じく画素で描かせ、Windows キーを渡す (win32.c)。
 *   app_id はアプリが自分で名乗るものなので、書いたときだけ効く (既定には入れない)
 * - none: どれにも付けない (+app_id も消す)
 *
 * xdg-decoration の飾りの物はアプリ (wl_client) ごとに数える (xdg_toplevel からサーフェスを引くには libweston-desktop の
 * 中を見る必要があるため)。サーバー側を求めた飾りの物があるアプリの、トップレベルの窓すべてに枠を付ける
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "frame.h"

#define MAX_RULES 16

struct deco {
	struct wl_resource *resource;
	struct w32_frame *f; /* f を壊した後は NULL */
	struct wl_client *client;
	bool ssd;
	struct wl_list link;
};

struct w32_frame {
	char rules[MAX_RULES][64];
	int nrules;
	char nest[MAX_RULES][64]; /* +app_id (入れ子のコンポジタ) */
	int nnest;
	struct wl_global *global; /* ssd のときだけ */
	struct wl_list decos;
	struct wl_list managers;
};

/* --- zxdg_toplevel_decoration_v1 ------------------------------------------------------------------ */

static void deco_detach(struct deco *d)
{
	if (d->f) {
		wl_list_remove(&d->link);
		d->f = NULL;
	}
}

static void deco_configure(struct deco *d, bool ssd)
{
	d->ssd = ssd;
	/* 飾りの形はアプリが次の xdg_surface.configure に応えたときに効く。ふつうは最初のコミットの前に作るので、
	 * libweston-desktop が最初のコミットに返す configure で効く */
	zxdg_toplevel_decoration_v1_send_configure(d->resource, ssd ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
								 : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void deco_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void deco_set_mode(struct wl_client *client, struct wl_resource *resource, uint32_t mode)
{
	deco_configure(wl_resource_get_user_data(resource), mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void deco_unset_mode(struct wl_client *client, struct wl_resource *resource)
{
	deco_configure(wl_resource_get_user_data(resource), true); /* 選ぶのはこちら: Windows の枠 */
}

static const struct zxdg_toplevel_decoration_v1_interface deco_impl = {
	.destroy = deco_destroy,
	.set_mode = deco_set_mode,
	.unset_mode = deco_unset_mode,
};

static void deco_resource_destroyed(struct wl_resource *resource)
{
	struct deco *d = wl_resource_get_user_data(resource);
	deco_detach(d);
	free(d);
}

/* --- zxdg_decoration_manager_v1 ------------------------------------------------------------------- */

static void mgr_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void mgr_get_toplevel_decoration(struct wl_client *client, struct wl_resource *resource, uint32_t id,
					struct wl_resource *toplevel)
{
	struct w32_frame *f = wl_resource_get_user_data(resource);
	struct deco *d = zalloc(sizeof *d);
	if (!d) {
		wl_client_post_no_memory(client);
		return;
	}
	d->resource = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, wl_resource_get_version(resource), id);
	if (!d->resource) {
		free(d);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(d->resource, &deco_impl, d, deco_resource_destroyed);
	d->client = client;
	if (f) {
		d->f = f;
		wl_list_insert(&f->decos, &d->link);
	}
	deco_configure(d, true);
	if (f) {
		pid_t pid;
		wl_client_get_credentials(client, &pid, NULL, NULL);
		weston_log("win32: アプリ (pid %d) が xdg-decoration の飾りを作りました (client_side を求めなければ Windows の枠を付けます)\n", (int)pid);
	}
}

static const struct zxdg_decoration_manager_v1_interface mgr_impl = {
	.destroy = mgr_destroy,
	.get_toplevel_decoration = mgr_get_toplevel_decoration,
};

static void mgr_resource_destroyed(struct wl_resource *resource)
{
	wl_list_remove(wl_resource_get_link(resource));
}

static void mgr_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct w32_frame *f = data;
	struct wl_resource *r = wl_resource_create(client, &zxdg_decoration_manager_v1_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &mgr_impl, f, mgr_resource_destroyed);
	wl_list_insert(&f->managers, wl_resource_get_link(r));
}

/* --- 決まり ------------------------------------------------------------------------------------- */

struct w32_frame *w32_frame_create(struct weston_compositor *c, const char *spec)
{
	struct w32_frame *f = zalloc(sizeof *f);
	if (!f)
		return NULL;
	wl_list_init(&f->decos);
	wl_list_init(&f->managers);
	if (!spec)
		spec = "Waydroid,waydroid.*";
	bool ssd = false, none = false;
	for (const char *p = spec; *p;) {
		while (*p == ',' || *p == ' ' || *p == '\t')
			p++;
		const char *w = p;
		while (*p && *p != ',' && *p != ' ' && *p != '\t')
			p++;
		size_t n = (size_t)(p - w);
		if (n == 3 && !strncmp(w, "ssd", 3))
			ssd = true;
		else if (n == 4 && !strncmp(w, "none", 4))
			none = true;
		else if (w[0] == '+') {
			if (n > 1 && n - 1 < sizeof f->nest[0] && f->nnest < MAX_RULES) {
				memcpy(f->nest[f->nnest], w + 1, n - 1);
				f->nest[f->nnest][n - 1] = '\0';
				f->nnest++;
			}
		} else if (n && n < sizeof f->rules[0] && f->nrules < MAX_RULES) {
			memcpy(f->rules[f->nrules], w, n);
			f->rules[f->nrules][n] = '\0';
			f->nrules++;
		}
	}
	if (none) {
		f->nrules = 0;
		f->nnest = 0;
		ssd = false;
	}
	if (ssd && !(f->global = wl_global_create(c->wl_display, &zxdg_decoration_manager_v1_interface, 1, f, mgr_bind)))
		weston_log("win32: xdg-decoration を出せません\n");
	char list[MAX_RULES * 66] = "";
	for (int i = 0; i < f->nrules; i++) {
		strcat(list, i ? "、" : "");
		strcat(list, f->rules[i]);
	}
	char nlist[MAX_RULES * 66] = "";
	for (int i = 0; i < f->nnest; i++) {
		strcat(nlist, i ? "、" : "");
		strcat(nlist, f->nest[i]);
	}
	weston_log("win32: Windows の枠を付けるウィンドウ: app_id [%s]%s、入れ子のコンポジタとみる app_id [%s]\n", list,
		   f->global ? "、サーバー側の枠を求めたアプリ (xdg-decoration)" : "", nlist);
	return f;
}

static bool match(const char *rule, const char *s)
{
	size_t n = strlen(rule);
	if (n && rule[n - 1] == '*')
		return !strncmp(rule, s, n - 1);
	return !strcmp(rule, s);
}

bool w32_frame_wanted(struct w32_frame *f, struct wl_client *client, const char *app_id)
{
	if (!f)
		return false;
	if (app_id && app_id[0])
		for (int i = 0; i < f->nrules; i++)
			if (match(f->rules[i], app_id))
				return true;
	struct deco *d;
	if (client)
		wl_list_for_each(d, &f->decos, link)
			if (d->client == client && d->ssd)
				return true;
	return false;
}

bool w32_frame_nest(struct w32_frame *f, const char *app_id)
{
	if (!f || !app_id || !app_id[0])
		return false;
	for (int i = 0; i < f->nnest; i++)
		if (match(f->nest[i], app_id))
			return true;
	return false;
}

void w32_frame_destroy(struct w32_frame *f)
{
	if (!f)
		return;
	if (f->global)
		wl_global_destroy(f->global);
	/* 残っている resource は後で壊れる (アプリが切れるとき)。f を指さないようにする */
	struct deco *d, *dn;
	wl_list_for_each_safe(d, dn, &f->decos, link)
		deco_detach(d);
	struct wl_resource *r, *rn;
	wl_resource_for_each_safe(r, rn, &f->managers) {
		wl_resource_set_user_data(r, NULL);
		wl_list_remove(wl_resource_get_link(r));
		wl_list_init(wl_resource_get_link(r));
	}
	free(f);
}
