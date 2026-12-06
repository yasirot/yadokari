/*
 * win32-gpu-rail の試し: Wayland の EGL (GLES2) の窓に、決めた大きさで描いて FPS を測る。読み戻す Mesa と、
 * ydk_gpu_v1 で渡す Mesa (tools/build/mesa-ydk.sh) を比べる。internal/gui.md
 * 絵は向きと色の並びが分かる形: 左上の 4 分の 1 が赤、右上が緑、左下が青、右下は時間で変わる灰色。
 * 使っている libgallium と、Weston に渡した wl_buffer の種類 (wl_shm か ydk_gpu_v1) は WAYLAND_DEBUG で見る。
 *   X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
 *   wayland-scanner client-header $X xdg-shell-client-protocol.h; wayland-scanner private-code $X xdg-shell-protocol.c
 *   gcc -O2 -I. -o eglbench eglbench.c xdg-shell-protocol.c -lwayland-client -lwayland-egl -lEGL -lGLESv2
 *   eglbench [幅 高さ [秒 [swap interval]]]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include "xdg-shell-client-protocol.h"

static struct wl_compositor *comp;
static struct xdg_wm_base *wm;
static int configured, closed;

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t serial)
{
	xdg_wm_base_pong(w, serial);
}
static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, wl_compositor_interface.name))
		comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm, &wm_listener, NULL);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
	xdg_surface_ack_configure(xs, serial);
	configured = 1;
}
static const struct xdg_surface_listener xs_listener = {xs_configure};
static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s)
{
}
static void tl_close(void *d, struct xdg_toplevel *t)
{
	closed = 1;
}
static const struct xdg_toplevel_listener tl_listener = {tl_configure, tl_close};

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* EGLBENCH_DRAW=1: glClear でなくシェーダーで描く (アプリのふつうの描き方) */
static int draw_mode;
static GLuint prog;
static GLint loc_color;

static void draw_init(void)
{
	static const char *vs = "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
	static const char *fs = "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }";
	GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(v, 1, &vs, NULL);
	glCompileShader(v);
	glShaderSource(f, 1, &fs, NULL);
	glCompileShader(f);
	prog = glCreateProgram();
	glAttachShader(prog, v);
	glAttachShader(prog, f);
	glBindAttribLocation(prog, 0, "p");
	glLinkProgram(prog);
	glUseProgram(prog);
	loc_color = glGetUniformLocation(prog, "c");
	glEnableVertexAttribArray(0);
}

static void quad(int x, int y, int w, int h, float r, float g, float b)
{
	glScissor(x, y, w, h);
	if (!draw_mode) {
		glClearColor(r, g, b, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		return;
	}
	/* 窓全体の四角を描く (scissor で切る) */
	static const GLfloat full[] = {-1, -1, 1, -1, -1, 1, 1, 1};
	glUniform4f(loc_color, r, g, b, 1.0f);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, full);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

int main(int argc, char **argv)
{
	int W = argc > 2 ? atoi(argv[1]) : 1280, H = argc > 2 ? atoi(argv[2]) : 720;
	double sec = argc > 3 ? atof(argv[3]) : 8;
	int interval = argc > 4 ? atoi(argv[4]) : 0;
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		printf("FAIL Wayland につなげない\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	struct wl_surface *s = wl_compositor_create_surface(comp);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, s);
	xdg_surface_add_listener(xs, &xs_listener, NULL);
	struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(tl, &tl_listener, NULL);
	xdg_toplevel_set_title(tl, "eglbench");
	/* EGLBENCH_SCALE=2: wl_surface の buffer_scale を 2 にする (サーフェスは絵の半分の大きさ) */
	const char *sc = getenv("EGLBENCH_SCALE");
	if (sc && atoi(sc) > 1)
		wl_surface_set_buffer_scale(s, atoi(sc));
	wl_surface_commit(s);
	while (!configured && wl_display_dispatch(dpy) >= 0)
		;

	EGLDisplay ed = eglGetDisplay((EGLNativeDisplayType)dpy);
	if (!eglInitialize(ed, NULL, NULL)) {
		printf("FAIL eglInitialize\n");
		return 1;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	/* EGLBENCH_ALPHA=1: アルファのある形 (ARGB8888。Firefox などと同じ) */
	const char *al = getenv("EGLBENCH_ALPHA");
	EGLint ca[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		       EGL_ALPHA_SIZE, al && *al == '1' ? 8 : 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
	EGLConfig cfg;
	EGLint n = 0;
	if (!eglChooseConfig(ed, ca, &cfg, 1, &n) || n < 1) {
		printf("FAIL eglChooseConfig\n");
		return 1;
	}
	EGLint cta[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext ctx = eglCreateContext(ed, cfg, EGL_NO_CONTEXT, cta);
	struct wl_egl_window *ew = wl_egl_window_create(s, W, H);
	EGLSurface es = eglCreateWindowSurface(ed, cfg, (EGLNativeWindowType)ew, NULL);
	if (!ctx || es == EGL_NO_SURFACE || !eglMakeCurrent(ed, es, es, ctx)) {
		printf("FAIL EGL の文脈か窓\n");
		return 1;
	}
	eglSwapInterval(ed, interval);
	printf("ok   %s / %dx%d / swap interval %d\n", (const char *)glGetString(GL_RENDERER), W, H, interval);
	fflush(stdout);
	const char *dm = getenv("EGLBENCH_DRAW");
	draw_mode = dm && *dm == '1';
	if (draw_mode)
		draw_init();
	glEnable(GL_SCISSOR_TEST);
	glViewport(0, 0, W, H);
	double t0 = now_s(), tl0 = t0, end = t0 + sec;
	int frames = 0, fl = 0;
	/* EGLBENCH_RESIZE=1: 30 枚ごとに大きさを 3/4 と元とで替える (絵の入れ物の作り直しを試す) */
	const char *rs = getenv("EGLBENCH_RESIZE");
	int resize = rs && *rs == '1', W0 = W, H0 = H, resizes = 0;
	while (now_s() < end && !closed) {
		if (resize && frames && frames % 30 == 0) {
			W = W == W0 ? W0 * 3 / 4 : W0;
			H = H == H0 ? H0 * 3 / 4 : H0;
			wl_egl_window_resize(ew, W, H, 0, 0);
			glViewport(0, 0, W, H);
			resizes++;
		}
		float v = (frames % 120) / 120.0f;
		/* GL は下が y = 0: 左上 (赤) は y = H/2 から */
		quad(0, H / 2, W / 2, H - H / 2, 1, 0, 0);
		quad(W / 2, H / 2, W - W / 2, H - H / 2, 0, 1, 0);
		quad(0, 0, W / 2, H / 2, 0, 0, 1);
		quad(W / 2, 0, W - W / 2, H / 2, v, v, v);
		eglSwapBuffers(ed, es);
		wl_display_dispatch_pending(dpy);
		frames++, fl++;
		double t = now_s();
		if (t - tl0 >= 2.0) {
			printf("     %.1f FPS\n", fl / (t - tl0));
			fflush(stdout);
			tl0 = t, fl = 0;
		}
	}
	printf("ok   %d 枚 %.1f FPS%s\n", frames, frames / (now_s() - t0), resize ? " (大きさを替えながら)" : "");
	if (resize)
		printf("     大きさを %d 回替えた\n", resizes);
	return 0;
}
