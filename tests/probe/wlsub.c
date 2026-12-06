/*
 * win32-rail の試し: サブサーフェスを持つ Wayland のアプリ (Firefox は中身をサブサーフェスに描く)。主のサーフェス
 * (300x200、灰色) の (60, 40) にサブサーフェス (100x80、赤) を置き、ポインターの enter と button を、どのサーフェス
 * の、サーフェスの中のどの位置かと一緒に標準出力に出す。tests/win32rail-check.ps1 が使う。2 つ目の引数が popup なら、
 * 押した所にメニューを出す (上の popup_mode)
 *   X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
 *   wayland-scanner client-header $X xdg-shell-client-protocol.h && wayland-scanner private-code $X xdg-shell-protocol.c
 *   gcc -I. -o wlsub wlsub.c xdg-shell-protocol.c -lwayland-client && ./wlsub [秒]
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define MAIN_W 300
#define MAIN_H 200
#define SUB_X 60
#define SUB_Y 40
#define SUB_W 100
#define SUB_H 80

/* wlsub popup: 主のサーフェスを押すとメニュー (xdg_popup、160x120、緑) を出して掴み、メニューを押すと閉じる。閉じても
 * wl_surface は残し、次はその面に xdg_surface と xdg_popup を付け直して出す (GTK のメニューと同じ) */
static int popup_mode;
static struct wl_surface *pop_s;
static struct xdg_surface *pop_xs;
static struct xdg_popup *pop;
static struct wl_buffer *pop_buf;
static int pop_open, pop_count;
static uint32_t last_press_serial;

static struct wl_compositor *comp;
static struct wl_subcompositor *subcomp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_surface *main_s, *sub_s;
static int configured;
static double px, py;
static const char *where = "-";

static struct wl_buffer *make_buffer(int w, int h, uint32_t argb)
{
	int stride = w * 4, size = stride * h;
	int fd = memfd_create("wlsub", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0)
		return NULL;
	uint32_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return NULL;
	for (int i = 0; i < w * h; i++)
		p[i] = argb;
	munmap(p, size);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return b;
}

static const char *name_of(struct wl_surface *s)
{
	return s == main_s ? "main" : s == sub_s ? "sub" : s && s == pop_s ? "popup" : "?";
}

static void popup_close(void)
{
	if (!pop_open)
		return;
	xdg_popup_destroy(pop);
	xdg_surface_destroy(pop_xs);
	wl_surface_attach(pop_s, NULL, 0, 0);
	wl_surface_commit(pop_s);
	pop_open = 0;
	printf("popup closed\n");
	fflush(stdout);
}

static void pop_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h)
{
}

static void pop_done(void *d, struct xdg_popup *p)
{
	printf("popup_done\n");
	fflush(stdout);
	popup_close();
}

static const struct xdg_popup_listener pop_listener = {pop_configure, pop_done};

static void pop_xs_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
	xdg_surface_ack_configure(xs, serial);
	if (!pop_buf)
		pop_buf = make_buffer(160, 120, 0xff00c000);
	wl_surface_attach(pop_s, pop_buf, 0, 0);
	wl_surface_commit(pop_s);
}

static const struct xdg_surface_listener pop_xs_listener = {pop_xs_configure};

static struct xdg_surface *main_xs;

static void popup_open(int x, int y)
{
	if (!pop_s)
		pop_s = wl_compositor_create_surface(comp);
	struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm);
	xdg_positioner_set_size(pos, 160, 120);
	xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	pop_xs = xdg_wm_base_get_xdg_surface(wm, pop_s);
	xdg_surface_add_listener(pop_xs, &pop_xs_listener, NULL);
	pop = xdg_surface_get_popup(pop_xs, main_xs, pos);
	xdg_popup_add_listener(pop, &pop_listener, NULL);
	xdg_popup_grab(pop, seat, last_press_serial);
	xdg_positioner_destroy(pos);
	wl_surface_commit(pop_s);
	pop_open = 1;
	printf("popup open %d (%d,%d)\n", ++pop_count, x, y);
	fflush(stdout);
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
	where = name_of(s);
	px = wl_fixed_to_double(x);
	py = wl_fixed_to_double(y);
	printf("enter %s %.0f %.0f\n", where, px, py);
	fflush(stdout);
}

static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
	printf("leave %s\n", name_of(s));
	fflush(stdout);
	where = "-";
}

static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	px = wl_fixed_to_double(x);
	py = wl_fixed_to_double(y);
}

static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state)
{
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		printf("button %s %.0f %.0f\n", where, px, py);
		fflush(stdout);
		last_press_serial = serial;
		if (popup_mode) {
			if (!strcmp(where, "popup"))
				popup_close();
			else if (!pop_open)
				popup_open((int)px, (int)py);
		}
	}
}

static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{
	printf("axis %s %.0f %.0f\n", where, px, py);
	fflush(stdout);
}

static const struct wl_pointer_listener pointer_listener = {p_enter, p_leave, p_motion, p_button, p_axis};

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
	xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
	xdg_surface_ack_configure(xs, serial);
	if (configured++)
		return;
	wl_surface_attach(sub_s, make_buffer(SUB_W, SUB_H, 0xffff0000), 0, 0);
	wl_surface_commit(sub_s);
	wl_surface_attach(main_s, make_buffer(MAIN_W, MAIN_H, 0xff808080), 0, 0);
	wl_surface_commit(main_s);
}

static const struct xdg_surface_listener xs_listener = {xs_configure};

static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s)
{
}

static void tl_close(void *d, struct xdg_toplevel *t)
{
	exit(0);
}

static const struct xdg_toplevel_listener tl_listener = {tl_configure, tl_close};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, "wl_compositor"))
		comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
	else if (!strcmp(iface, "wl_subcompositor"))
		subcomp = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
	else if (!strcmp(iface, "wl_shm"))
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, "xdg_wm_base"))
		wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (!strcmp(iface, "wl_seat") && !seat)
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

int main(int argc, char **argv)
{
	popup_mode = argc > 2 && !strcmp(argv[2], "popup");
	alarm(argc > 1 ? atoi(argv[1]) : 10);
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		fprintf(stderr, "wlsub: Wayland に繋げない\n");
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(dpy), &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !subcomp || !shm || !wm || !seat) {
		fprintf(stderr, "wlsub: 要る global が無い\n");
		return 1;
	}
	xdg_wm_base_add_listener(wm, &wm_listener, NULL);
	wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
	main_s = wl_compositor_create_surface(comp);
	sub_s = wl_compositor_create_surface(comp);
	struct wl_subsurface *ss = wl_subcompositor_get_subsurface(subcomp, sub_s, main_s);
	wl_subsurface_set_position(ss, SUB_X, SUB_Y);
	wl_subsurface_set_desync(ss);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, main_s);
	main_xs = xs;
	xdg_surface_add_listener(xs, &xs_listener, NULL);
	struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(tl, &tl_listener, NULL);
	xdg_toplevel_set_title(tl, "wlsub");
	wl_surface_commit(main_s);
	printf("wlsub: 起動\n");
	fflush(stdout);
	while (wl_display_dispatch(dpy) != -1)
		;
	return 0;
}
