/*
 * win32-rail の Weston の日本語入力 (textinput.c): Windows の IME の変換中の文字と確定した文字を、Wayland の
 * text-input-unstable-v3 でアプリに渡す。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_TEXTINPUT_H
#define YDK_W32_TEXTINPUT_H

#include <stdint.h>
#include <libweston/libweston.h>
#include "w32api.h"

struct w32_ti;
struct w32_clip;

/* s を出している Windows の窓と、s の原点の、その窓のクライアントの座標 (画面の画素) での位置、論理の画素から画面の
 * 画素への倍率 (HiDPI)。窓が無ければ NULL */
typedef w32_handle (*w32_ti_window_fn)(void *data, struct weston_surface *s, int32_t *ox, int32_t *oy, double *scale);

/* clip は入れ子のコンポジタとの中継 (ydk_nest_v1.get_clipboard) に使う (NULL でもよい)。ti より先に壊してよいが、その間に
 * Wayland の処理を回さないこと */
struct w32_ti *w32_ti_create(struct weston_seat *seat, struct w32_clip *clip, w32_ti_window_fn window, void *data);
void w32_ti_destroy(struct w32_ti *ti);
/* WM_IME_COMPOSITION から (回しの上で、Weston の処理の外から)。s は UTF-16 で n 単位。attr は 1 単位に 1 バイト
 * (GCS_COMPATTR。無ければ NULL)、cursor は GCS_CURSORPOS */
void w32_ti_preedit(struct w32_ti *ti, const uint16_t *s, int n, const uint8_t *attr, int cursor);
void w32_ti_commit(struct w32_ti *ti, const uint16_t *s, int n);
/* 窓を作ったとき (アプリは窓のできる前に text-input を有効にすることがあるので、IME を付け直す) */
void w32_ti_refresh(struct w32_ti *ti);
/* 窓を壊すとき (IME を付けていたら外したことにする) */
void w32_ti_window_destroyed(struct w32_ti *ti, w32_handle hwnd);
/* client の窓に Windows の枠を付けるか (入れ子のコンポジタの親か子が ydk_nest_v1.set_frame で頼んだ) */
bool w32_ti_framed(struct w32_ti *ti, struct wl_client *client);
/* client の枠を付けた窓をユーザーが閉じた (頼んだ ydk-nest に closed を送る) */
void w32_ti_frame_closed(struct w32_ti *ti, struct wl_client *client);

#endif
