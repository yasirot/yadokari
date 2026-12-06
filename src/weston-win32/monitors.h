/*
 * win32-rail の Weston のモニター: Windows のモニターごとの表示倍率と、Weston の論理の画素での並び (internal/gui.md
 * の「HiDPI」)。ここは計算だけで、Weston にも Windows にも頼らない (モニターを調べるのは win32.c)
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32_MONITORS_H
#define YDK_W32_MONITORS_H

#include <stdbool.h>
#include <stdint.h>

#define W32_MAX_MONS 16

struct w32_mon {
	/* 調べたもの (画面の画素) */
	int px, py, pw, ph; /* モニターの四角 (rcMonitor) */
	int wx, wy, ww, wh; /* 作業領域 (rcWork) */
	int dpi;            /* 96 が 100%。96 より小さければ w32_mon_layout が 96 にする */
	bool primary;
	/* w32_mon_layout が決めるもの */
	uint32_t scale120; /* 表示倍率の 120 倍 (wp_fractional_scale_v1 の preferred_scale) */
	double scale;      /* scale120 / 120 */
	int out_scale;     /* wl_output の整数の倍率 (表示倍率の切り上げ) */
	int lx, ly, lw, lh; /* Weston の出力の四角 (論理の画素) */
};

enum w32_mon_how {
	W32_MON_JOINED,   /* 辺で接するモニターを、接した所で論理の画素の座標が続くように並べた */
	W32_MON_SPREAD,   /* 続けて並べると重なるので、左上を 画面の画素 / いちばん小さい倍率 に置いた (すきまができる) */
};

/*
 * 倍率と論理の画素の並びを決める。主モニター (無ければ最初のもの) を置き、辺で接するモニターを順に、接する辺の端で
 * 両方の直し方が合うように置く (倍率がみな同じなら、画面の画素を倍率で割った並びと同じ)。重なってしまったら置き直す。
 * 最後に、座標が負にならないように全体をずらす (Xwayland のため)
 */
enum w32_mon_how w32_mon_layout(struct w32_mon *m, int n);

/* モニター m の直し方 (m の外の点にも同じ式を使う。窓は 1 つのモニターの直し方で出す) */
static inline double w32_mon_lg_x(const struct w32_mon *m, double px)
{
	return m->lx + (px - m->px) / m->scale;
}

static inline double w32_mon_lg_y(const struct w32_mon *m, double py)
{
	return m->ly + (py - m->py) / m->scale;
}

static inline double w32_mon_px_x(const struct w32_mon *m, double lx)
{
	return m->px + (lx - m->lx) * m->scale;
}

static inline double w32_mon_px_y(const struct w32_mon *m, double ly)
{
	return m->py + (ly - m->ly) * m->scale;
}

#endif
