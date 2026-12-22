/*
 * win32-rail の Weston の wp_single_pixel_buffer_manager_v1 (singlepix.c)。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_SINGLEPIX_H
#define YDK_W32_SINGLEPIX_H

#include <libweston/libweston.h>

/* global を出し、レンダラーに色を教える (c->ydk_solid_buffer)。失敗なら NULL。やめるときは wl_global_destroy */
struct wl_global *w32_singlepix_create(struct weston_compositor *c);

#endif
