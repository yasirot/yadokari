/*
 * win32-rail の Weston: Linux の窓に Windows の標準の枠を付けるかを決める (frame.c)。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_FRAME_H
#define YDK_W32_FRAME_H

#include <stdbool.h>

struct weston_compositor;
struct wl_client;
struct w32_frame;

/* spec は YDK_W32_FRAME (ydkd が ydk.conf の gui-frame から付ける)。NULL なら既定 (Waydroid の窓) */
struct w32_frame *w32_frame_create(struct weston_compositor *c, const char *spec);
void w32_frame_destroy(struct w32_frame *f);

/* トップレベルの窓 (client のもの、app_id は無ければ NULL) に枠を付けるか */
bool w32_frame_wanted(struct w32_frame *f, struct wl_client *client, const char *app_id);

/* app_id のトップレベルの窓を入れ子のコンポジタの窓とみるか (gui-frame の +app_id) */
bool w32_frame_nest(struct w32_frame *f, const char *app_id);

#endif
