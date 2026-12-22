/*
 * win32-rail の Weston の wp_single_pixel_buffer_manager_v1 (wayland-protocols の staging): 1 色の 1x1 の wl_buffer を作る。
 * アプリは wp_viewport で好きな大きさに伸ばして、背景などに使う。internal/gui.md
 *
 * - 入れ子の KWin 6.8 は、ホストのコンポジタにこれが無いと起動しない (wayland_display.cpp の WaylandDisplay::initialize)。
 *   主のサーフェスに黒の 1x1 を付けて窓の大きさに伸ばし、画面はサブサーフェスに出す
 * - wl_buffer は shm でないので、そのままではレンダラー (pixman) が捨てる。weston-mirror のパッチ 0017 の
 *   ydk_solid_buffer で色を返し、レンダラーが 1x1 の絵を作る。後はほかの絵と同じ (view_px と layer_scaled で伸ばす)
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
#include "single-pixel-buffer-v1-server-protocol.h"
#include "singlepix.h"

static void buffer_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface buffer_impl = {
	.destroy = buffer_destroy,
};

static void buffer_resource_destroyed(struct wl_resource *resource)
{
	free(wl_resource_get_user_data(resource));
}

/* premultiplied の ARGB (プロトコルの値も premultiplied)。この wl_buffer でなければ false */
static bool solid_color(struct wl_resource *resource, uint32_t *argb)
{
	if (!resource || !wl_resource_instance_of(resource, &wl_buffer_interface, &buffer_impl))
		return false;
	*argb = *(uint32_t *)wl_resource_get_user_data(resource);
	return true;
}

static void mgr_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void mgr_create_buffer(struct wl_client *client, struct wl_resource *resource, uint32_t id, uint32_t r, uint32_t g,
			      uint32_t b, uint32_t a)
{
	uint32_t *argb = zalloc(sizeof *argb);
	struct wl_resource *buf = argb ? wl_resource_create(client, &wl_buffer_interface, 1, id) : NULL;
	if (!buf) {
		free(argb);
		wl_client_post_no_memory(client);
		return;
	}
	/* 32 ビットの値の上の 8 ビット */
	*argb = (a >> 24) << 24 | (r >> 24) << 16 | (g >> 24) << 8 | b >> 24;
	wl_resource_set_implementation(buf, &buffer_impl, argb, buffer_resource_destroyed);
}

static const struct wp_single_pixel_buffer_manager_v1_interface mgr_impl = {
	.destroy = mgr_destroy,
	.create_u32_rgba_buffer = mgr_create_buffer,
};

static void mgr_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *r = wl_resource_create(client, &wp_single_pixel_buffer_manager_v1_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &mgr_impl, NULL, NULL);
}

struct wl_global *w32_singlepix_create(struct weston_compositor *c)
{
	struct wl_global *g = wl_global_create(c->wl_display, &wp_single_pixel_buffer_manager_v1_interface, 1, NULL, mgr_bind);
	if (g)
		c->ydk_solid_buffer = solid_color;
	return g;
}
