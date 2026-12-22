/*
 * win32-rail の Weston の HiDPI (fracscale.c): wp_fractional_scale_v1 でアプリに表示倍率を知らせる。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_FRACSCALE_H
#define YDK_W32_FRACSCALE_H

#include <stdbool.h>
#include <stdint.h>
#include <libweston/libweston.h>

struct w32_frac;

/* 倍率は表示倍率の 120 倍 (150% は 180。プロトコルの preferred_scale の形)。initial は、アプリが
 * wp_fractional_scale_v1 を作ったときに最初に送る倍率を返す */
typedef uint32_t (*w32_frac_initial_fn)(void *data, struct weston_surface *s);
struct w32_frac *w32_frac_create(struct weston_compositor *c, w32_frac_initial_fn initial, void *data);
void w32_frac_destroy(struct w32_frac *fs);

/* s に wp_fractional_scale_v1 があり、送った倍率と違えば scale120 を送る (fs が NULL なら何もしない) */
void w32_frac_set(struct w32_frac *fs, struct weston_surface *s, uint32_t scale120);

/* s に wp_fractional_scale_v1 があるか (fs が NULL なら false) */
bool w32_frac_has(struct w32_frac *fs, struct weston_surface *s);

#endif
