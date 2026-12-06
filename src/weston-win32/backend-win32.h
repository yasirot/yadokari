/*
 * yadokari の win32-rail: Weston (weston-mirror) の Win32 のバックエンド (win32-backend.so) の設定。
 * tools/build/ydkg-rail.sh が weston-mirror の include/libweston/ に写す。internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT (weston-mirror と同じ)
 */
#ifndef WESTON_COMPOSITOR_WIN32_H
#define WESTON_COMPOSITOR_WIN32_H

#ifdef __cplusplus
extern "C" {
#endif

#include <libweston/libweston.h>
#include <libweston/plugin-registry.h>

#define WESTON_WIN32_BACKEND_CONFIG_VERSION 1

struct weston_win32_backend_config {
	struct weston_backend_config base;
};

/*
 * 待ちの回し方を差し替える口。Win32 の窓のメッセージは、窓を作ったスレッドが受け取るので、Weston のスレッドが
 * epoll で眠ったままでは入力が届かない。main.c は wl_display_run の代わりにこれを呼ぶ
 */
#define WESTON_WIN32_RUN_API_NAME "weston_win32_run_api_v1"

struct weston_win32_run_api {
	void (*run)(struct weston_compositor *compositor);
	/* main.c の SIGTERM などの処理が wl_display_terminate の後に呼ぶ (run を終わらせる) */
	void (*terminate)(struct weston_compositor *compositor);
	/* 出力の wl_output の倍率 (出力のモニターの表示倍率を切り上げた整数。パッチ 0012 の main.c が出力の設定で使う) */
	int (*output_scale)(struct weston_output *output);
};

static inline const struct weston_win32_run_api *
weston_win32_get_run_api(struct weston_compositor *compositor)
{
	return (const struct weston_win32_run_api *)weston_plugin_api_get(
		compositor, WESTON_WIN32_RUN_API_NAME, sizeof(struct weston_win32_run_api));
}

#ifdef __cplusplus
}
#endif

#endif
