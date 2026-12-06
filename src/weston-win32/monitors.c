/*
 * win32-rail の Weston のモニターの並べ方 (monitors.h)
 *
 * Windows の仮想スクリーンは画面の画素で並んでいて、倍率の違うモニターを 1 つの倍率で割ると、窓の大きさがモニターの
 * 倍率と合わない。Weston の出力をモニターごとに作り、それぞれを 画面の画素 / そのモニターの倍率 の大きさにして、
 * 論理の画素の座標で並べ直す。並べ方は、辺で接するモニターの接した辺の端 (上か左) で両方の直し方が同じ点になるように
 * する (Windows の配置の画面で上の辺をそろえたモニターは、論理の画素でも上の辺がそろう)
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include "monitors.h"

static int round_i(double v)
{
	return (int)floor(v + 0.5);
}

static bool overlap1(int a, int al, int b, int bl)
{
	return a < b + bl && b < a + al;
}

/* n を、置いた a に接するなら置いて true */
static bool place_from(struct w32_mon *n, const struct w32_mon *a)
{
	if (overlap1(n->py, n->ph, a->py, a->ph) && (n->px == a->px + a->pw || n->px + n->pw == a->px)) {
		/* 左右に接する: 接した辺の上の端で y を合わせる */
		n->lx = n->px == a->px + a->pw ? a->lx + a->lw : a->lx - n->lw;
		int y0 = n->py > a->py ? n->py : a->py;
		n->ly = round_i(a->ly + (y0 - a->py) / a->scale - (y0 - n->py) / n->scale);
		return true;
	}
	if (overlap1(n->px, n->pw, a->px, a->pw) && (n->py == a->py + a->ph || n->py + n->ph == a->py)) {
		/* 上下に接する: 接した辺の左の端で x を合わせる */
		n->ly = n->py == a->py + a->ph ? a->ly + a->lh : a->ly - n->lh;
		int x0 = n->px > a->px ? n->px : a->px;
		n->lx = round_i(a->lx + (x0 - a->px) / a->scale - (x0 - n->px) / n->scale);
		return true;
	}
	return false;
}

static bool any_overlap(const struct w32_mon *m, int n)
{
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++)
			if (overlap1(m[i].lx, m[i].lw, m[j].lx, m[j].lw) && overlap1(m[i].ly, m[i].lh, m[j].ly, m[j].lh))
				return true;
	return false;
}

/*
 * 論理の画素の座標が負にならないように、全体をずらす。Xwayland のルートの窓は (0, 0) から出力の右下までなので、主
 * モニターの左か上にモニターがあると、そこに置いた X のアプリの窓 (XWM は Weston の大域の座標にそのまま置く) にマウスが
 * 届かなかった (題の帯のドラッグも閉じるボタンも効かない)。主モニターの左上は (0, 0) でなくなる
 */
static void shift_nonnegative(struct w32_mon *m, int n)
{
	int minx = m[0].lx, miny = m[0].ly;
	for (int i = 1; i < n; i++) {
		if (m[i].lx < minx)
			minx = m[i].lx;
		if (m[i].ly < miny)
			miny = m[i].ly;
	}
	int dx = minx < 0 ? -minx : 0, dy = miny < 0 ? -miny : 0;
	for (int i = 0; i < n; i++)
		m[i].lx += dx, m[i].ly += dy;
}

static enum w32_mon_how layout(struct w32_mon *m, int n);

enum w32_mon_how w32_mon_layout(struct w32_mon *m, int n)
{
	enum w32_mon_how how = layout(m, n);
	if (n > 0)
		shift_nonnegative(m, n);
	return how;
}

static enum w32_mon_how layout(struct w32_mon *m, int n)
{
	if (n <= 0)
		return W32_MON_JOINED;
	int first = 0;
	for (int i = 0; i < n; i++) {
		if (m[i].dpi < 96)
			m[i].dpi = 96;
		/* wp_fractional_scale_v1 は 120 分の 1 で知らせるので、倍率もその値から作る (アプリが描く大きさと窓の中の
		 * 大きさを同じ丸めにする。ふつうの表示倍率の DPI は 24 の倍数で、どちらでも同じ) */
		m[i].scale120 = (uint32_t)((m[i].dpi * 120 + 48) / 96);
		m[i].scale = m[i].scale120 / 120.0;
		m[i].out_scale = (m[i].dpi + 95) / 96;
		if (m[i].out_scale > 5)
			m[i].out_scale = 5;
		m[i].lw = round_i(m[i].pw / m[i].scale);
		m[i].lh = round_i(m[i].ph / m[i].scale);
		if (m[i].lw < 1)
			m[i].lw = 1;
		if (m[i].lh < 1)
			m[i].lh = 1;
		if (m[i].primary && !m[first].primary)
			first = i;
	}
	bool placed[W32_MAX_MONS] = {0};
	m[first].lx = round_i(m[first].px / m[first].scale);
	m[first].ly = round_i(m[first].py / m[first].scale);
	placed[first] = true;
	int left = n - 1;
	for (bool progress = true; left && progress;) {
		progress = false;
		for (int i = 0; i < n && i < W32_MAX_MONS; i++) {
			if (placed[i])
				continue;
			for (int j = 0; j < n && j < W32_MAX_MONS; j++) {
				if (placed[j] && place_from(&m[i], &m[j])) {
					placed[i] = true;
					left--;
					progress = true;
					break;
				}
			}
		}
	}
	/* 辺で接しないもの (角だけで接するなど) は、主モニターの倍率で割った所に置き、重なれば下で置き直す */
	for (int i = 0; i < n && i < W32_MAX_MONS; i++) {
		if (!placed[i]) {
			m[i].lx = round_i(m[i].px / m[first].scale);
			m[i].ly = round_i(m[i].py / m[first].scale);
		}
	}
	if (!any_overlap(m, n))
		return W32_MON_JOINED;
	/* 重なる: どれも 画面の画素 / いちばん小さい倍率 の所に置き、大きさは切り捨てる (四角は 画面の画素の四角を
	 * いちばん小さい倍率で割ったものの中に入るので、重ならない) */
	double smin = m[0].scale;
	for (int i = 1; i < n; i++)
		if (m[i].scale < smin)
			smin = m[i].scale;
	for (int i = 0; i < n; i++) {
		m[i].lx = (int)floor(m[i].px / smin);
		m[i].ly = (int)floor(m[i].py / smin);
		m[i].lw = (int)floor(m[i].pw / m[i].scale);
		m[i].lh = (int)floor(m[i].ph / m[i].scale);
		if (m[i].lw < 1)
			m[i].lw = 1;
		if (m[i].lh < 1)
			m[i].lh = 1;
	}
	return W32_MON_SPREAD;
}
