/*
 * win32-rail の Weston の HiDPI: wp_fractional_scale_v1 (wayland-protocols の staging) で、アプリに Windows の表示倍率
 * (150% なら 1.5) を知らせる。internal/gui.md
 *
 * - 知らせを使うアプリ (foot、GTK 4、Qt 6 など) は、論理の大きさに倍率を掛けて丸めた大きさの
 *   バッファを buffer_scale 1 で描き、wp_viewport で論理の大きさを付ける。バックエンドは、そのバッファを伸び縮み
 *   させずに窓にコピーする (win32.c の surface_pixels)
 * - 使わないアプリは wl_output の整数の倍率 (表示倍率の切り上げ) で描き、バックエンドが縮める
 * - 倍率は窓を出すモニターのもの。作ったときに送り (窓がまだ無ければ主モニターの倍率)、窓のモニターが変わったら
 *   送り直す (w32_frac_set)
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "fractional-scale-v1-server-protocol.h"
#include "fracscale.h"

struct frac_obj {
	struct wl_resource *resource;
	struct w32_frac *fs;            /* fs を壊した後は NULL */
	struct weston_surface *surface; /* サーフェスが消えたら NULL (resource はアプリが壊すまで残る) */
	struct wl_listener surface_destroy;
	struct wl_list link;
	uint32_t sent; /* 送った倍率 */
};

struct w32_frac {
	struct wl_global *global;
	w32_frac_initial_fn initial;
	void *data;
	struct wl_list objs;     /* struct frac_obj (同じサーフェスに 2 つ作らせない) */
	struct wl_list managers; /* wp_fractional_scale_manager_v1 の resource (壊すときに user data を外す) */
};

/* --- wp_fractional_scale_v1 --------------------------------------------------------------------- */

static void obj_detach(struct frac_obj *o)
{
	if (o->surface) {
		wl_list_remove(&o->surface_destroy.link);
		o->surface = NULL;
	}
	if (o->fs) {
		wl_list_remove(&o->link);
		o->fs = NULL;
	}
}

static void obj_surface_destroyed(struct wl_listener *l, void *data)
{
	obj_detach(container_of(l, struct frac_obj, surface_destroy));
}

static void obj_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wp_fractional_scale_v1_interface obj_impl = {
	.destroy = obj_destroy,
};

static void obj_resource_destroyed(struct wl_resource *resource)
{
	struct frac_obj *o = wl_resource_get_user_data(resource);
	obj_detach(o);
	free(o);
}

/* --- wp_fractional_scale_manager_v1 ------------------------------------------------------------- */

static void mgr_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void mgr_get_fractional_scale(struct wl_client *client, struct wl_resource *resource, uint32_t id,
				     struct wl_resource *surface_resource)
{
	struct w32_frac *fs = wl_resource_get_user_data(resource);
	struct weston_surface *s = wl_resource_get_user_data(surface_resource);
	struct frac_obj *o;
	if (fs && s)
		wl_list_for_each(o, &fs->objs, link)
			if (o->surface == s) {
				wl_resource_post_error(resource, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
						       "the surface already has a fractional scale object");
				return;
			}
	o = zalloc(sizeof *o);
	if (!o) {
		wl_client_post_no_memory(client);
		return;
	}
	o->resource = wl_resource_create(client, &wp_fractional_scale_v1_interface, wl_resource_get_version(resource), id);
	if (!o->resource) {
		free(o);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(o->resource, &obj_impl, o, obj_resource_destroyed);
	if (!fs || !s)
		return;
	o->fs = fs;
	o->surface = s;
	o->surface_destroy.notify = obj_surface_destroyed;
	wl_signal_add(&s->destroy_signal, &o->surface_destroy);
	wl_list_insert(&fs->objs, &o->link);
	o->sent = fs->initial(fs->data, s);
	wp_fractional_scale_v1_send_preferred_scale(o->resource, o->sent);
}

static const struct wp_fractional_scale_manager_v1_interface mgr_impl = {
	.destroy = mgr_destroy,
	.get_fractional_scale = mgr_get_fractional_scale,
};

static void mgr_resource_destroyed(struct wl_resource *resource)
{
	wl_list_remove(wl_resource_get_link(resource));
}

static void mgr_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct w32_frac *fs = data;
	struct wl_resource *r = wl_resource_create(client, &wp_fractional_scale_manager_v1_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &mgr_impl, fs, mgr_resource_destroyed);
	wl_list_insert(&fs->managers, wl_resource_get_link(r));
}

/* --- 作る、壊す ---------------------------------------------------------------------------------- */

struct w32_frac *w32_frac_create(struct weston_compositor *c, w32_frac_initial_fn initial, void *data)
{
	struct w32_frac *fs = zalloc(sizeof *fs);
	if (!fs)
		return NULL;
	fs->initial = initial;
	fs->data = data;
	wl_list_init(&fs->objs);
	wl_list_init(&fs->managers);
	fs->global = wl_global_create(c->wl_display, &wp_fractional_scale_manager_v1_interface, 1, fs, mgr_bind);
	if (!fs->global) {
		free(fs);
		return NULL;
	}
	return fs;
}

void w32_frac_set(struct w32_frac *fs, struct weston_surface *s, uint32_t scale120)
{
	if (!fs)
		return;
	struct frac_obj *o;
	wl_list_for_each(o, &fs->objs, link) {
		if (o->surface != s)
			continue;
		if (o->sent != scale120) {
			o->sent = scale120;
			wp_fractional_scale_v1_send_preferred_scale(o->resource, scale120);
		}
		return;
	}
}

bool w32_frac_has(struct w32_frac *fs, struct weston_surface *s)
{
	struct frac_obj *o;
	if (fs)
		wl_list_for_each(o, &fs->objs, link)
			if (o->surface == s)
				return true;
	return false;
}

void w32_frac_destroy(struct w32_frac *fs)
{
	if (!fs)
		return;
	wl_global_destroy(fs->global);
	/* 残っている resource は後で壊れる (アプリが切れるとき)。fs を指さないようにする */
	struct frac_obj *o, *on;
	wl_list_for_each_safe(o, on, &fs->objs, link)
		obj_detach(o);
	struct wl_resource *r, *rn;
	wl_resource_for_each_safe(r, rn, &fs->managers) {
		wl_resource_set_user_data(r, NULL);
		wl_list_remove(wl_resource_get_link(r));
		wl_list_init(wl_resource_get_link(r));
	}
	free(fs);
}
