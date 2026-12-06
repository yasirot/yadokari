/*
 * win32-gpu-rail の Weston が、アプリの D3D12 のテクスチャを読み戻さずに受け取る (gpubuf.c。Wayland の ydk_gpu_v1)。
 * internal/gui.md
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_GPUBUF_H
#define YDK_W32_GPUBUF_H

#include <stdbool.h>
#include <stdint.h>
#include <libweston/libweston.h>
#include "w32api.h"

/* ydkproc.exe の口 (src/ydkproc/present.cpp)。open_* は NT ハンドルを受け取って閉じる */
struct w32_gpu_ops {
	void *(W32 *open_texture)(void *nt, int *width, int *height);
	void *(W32 *open_fence)(void *nt);
	void (W32 *close)(void *obj);
	long (W32 *signal)(void *fence, uint64_t value);
	long (W32 *adapter)(uint32_t *luid_high, uint32_t *luid_low);
};

/* サーフェスの今の絵が ydk_gpu_v1 のテクスチャなら、その中身 */
struct w32_gpu_frame {
	void *tex;              /* ID3D11Texture2D (present.cpp が開いたもの) */
	int width, height;
	bool opaque;
	void *acquire, *release; /* ID3D11Fence か NULL (ydk_gpu_surface_v1.set_fences の前) */
	uint64_t point;
};

struct w32_gpu;

/* ydk_gpu_v1 を出し、レンダラーの attach を包む (pixman_renderer_init の後に呼ぶ) */
struct w32_gpu *w32_gpu_create(struct weston_compositor *c, const struct w32_gpu_ops *ops);
void w32_gpu_destroy(struct w32_gpu *g);
/* s の今の絵がテクスチャなら true で f に書く */
bool w32_gpu_frame(struct w32_gpu *g, struct weston_surface *s, struct w32_gpu_frame *f);
/* s の今の絵を写した (release を point で鳴らした) */
void w32_gpu_copied(struct w32_gpu *g, struct weston_surface *s, uint64_t point);

#endif
