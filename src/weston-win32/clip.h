/*
 * win32-rail の Weston のクリップボード (clip.c): Windows のクリップボードの文字と、Wayland の選択 (XWM を通して X の
 * CLIPBOARD も) をつなぐ。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_CLIP_H
#define YDK_W32_CLIP_H

#include <libweston/libweston.h>
#include "w32api.h"

struct w32_clip;

/* hwnd はクリップボードの持ち主にする窓 (メッセージ用の窓)。WM_CLIPBOARDUPDATE はそこに来る */
struct w32_clip *w32_clip_create(struct weston_seat *seat, w32_handle hwnd);
/* WM_CLIPBOARDUPDATE を受けたとき (回しの上で、Weston の処理の外から) */
void w32_clip_windows_changed(struct w32_clip *clip);
void w32_clip_destroy(struct w32_clip *clip);

#endif
