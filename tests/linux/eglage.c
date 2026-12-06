/*
 * EGL_EXT_buffer_age の答えが正しいかを確かめる (Firefox の WebRender は、年齢を見て変わった所だけを描き直す)。
 * Wayland の面に毎フレーム違う色を塗って入れ替え、描く前に年齢を聞いて、後ろのバッファの中身がその年齢の前のフレームの
 * 色かを読み戻して確かめる。途中で wl_egl_window_resize で大きさを変え、新しいバッファの年齢が 0 かも見る。
 *   gcc -O2 -o eglage tests/linux/eglage.c -lwayland-client -lwayland-egl -lEGL -lGLESv2
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>
#include <wayland-egl.h>

static struct wl_compositor *comp;

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d, (void)ver;
	if (!strcmp(iface, "wl_compositor"))
		comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
	(void)d, (void)r, (void)name;
}
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

/* フレーム n の色 (読み戻して見分けられるように、成分ごとに違う値) */
static void color_of(int n, unsigned char c[3])
{
	c[0] = (unsigned char)(n * 37 + 11);
	c[1] = (unsigned char)(n * 71 + 23);
	c[2] = (unsigned char)(n * 13 + 101);
}

static int near(const unsigned char *a, const unsigned char *b)
{
	for (int i = 0; i < 3; i++)
		if (a[i] - b[i] > 2 || b[i] - a[i] > 2)
			return 0;
	return 1;
}

int main(void)
{
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy) {
		printf("Wayland につながらない\n");
		return 2;
	}
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	if (!comp) {
		printf("wl_compositor が無い\n");
		return 2;
	}
	EGLDisplay ed = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, dpy, NULL);
	eglInitialize(ed, NULL, NULL);
	if (!strstr(eglQueryString(ed, EGL_EXTENSIONS), "EGL_EXT_buffer_age")) {
		printf("EGL_EXT_buffer_age が無い\n");
		return 2;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
			     EGL_ALPHA_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
	EGLConfig cfg;
	EGLint n;
	eglChooseConfig(ed, ca, &cfg, 1, &n);
	const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext ctx = eglCreateContext(ed, cfg, EGL_NO_CONTEXT, xa);
	struct wl_surface *ws = wl_compositor_create_surface(comp);
	int w = 256, h = 256;
	struct wl_egl_window *ew = wl_egl_window_create(ws, w, h);
	EGLSurface es = eglCreatePlatformWindowSurface(ed, cfg, ew, NULL);
	eglMakeCurrent(ed, es, es, ctx);
	eglSwapInterval(ed, 0);
	printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));
	int bad = 0, checked = 0;
	for (int f = 1; f <= 40; f++) {
		int resized = 0;
		if (f == 15 || f == 28) {
			w += 64, h += 32;
			wl_egl_window_resize(ew, w, h, 0, 0);
			resized = 1;
		}
		EGLint age = -1;
		eglQuerySurface(ed, es, EGL_BUFFER_AGE_EXT, &age);
		unsigned char px[4] = {0}, want[3];
		glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		int ok = 1;
		if (age > 0 && age < f) {
			color_of(f - age, want);
			ok = near(px, want);
			checked++;
		} else if (resized && age != 0) {
			ok = 0; /* 大きさを変えた直後のバッファは新しいので 0 のはず */
		}
		if (!ok || resized || f <= 4)
			printf("frame %2d %dx%d age %d 中身 %02x%02x%02x%s%s\n", f, w, h, age, px[0], px[1], px[2],
			       resized ? " (大きさを変えた)" : "", ok ? "" : " NG");
		if (!ok)
			bad++;
		unsigned char c[3];
		color_of(f, c);
		glViewport(0, 0, w, h);
		glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		eglSwapBuffers(ed, es);
		wl_display_flush(dpy);
	}
	printf("%s (年齢を確かめた %d 回、NG %d)\n", bad ? "FAIL" : "ok", checked, bad);
	return bad != 0;
}
