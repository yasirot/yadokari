/*
 * 頂点バッファの終わりまで正しく読めるか (GLES 3、画面なし)。Qt の QBackingStoreDefaultCompositor と同じ、1 頂点 20 バイト
 * (位置 vec3、テクスチャの座標 vec2) を詰めたバッファを大きさを変えて作り、頂点ごとに 1 画素の点を描いて、シェーダーに
 * 届いた値を見る。glMapBufferRange で読み返した中身も比べる (中身が無いのか、描くときに読めないのかを分ける)。
 * KDE のシステム設定で、四角の右上の頂点の座標が (0, 0) になり、右上の半分が縦横の入れ替わった絵になった
 *   cc -O2 -o vbuftail vbuftail.c -lEGL -lGLESv2 && ./vbuftail
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXV 64
static const char *vs = "#version 300 es\n"
			"layout(location=0) in vec3 p; layout(location=1) in vec2 t; out vec4 c;\n"
			"void main() { c = vec4(p.x, p.z, t); gl_PointSize = 1.0;\n"
			" gl_Position = vec4((float(gl_VertexID) + 0.5) / 32.0 - 1.0, 0.0, 0.0, 1.0); }";
static const char *fs = "#version 300 es\nprecision highp float; in vec4 c; out vec4 o; void main() { o = c; }";

static GLuint shader(GLenum t, const char *s)
{
	GLuint h = glCreateShader(t);
	glShaderSource(h, 1, &s, NULL);
	glCompileShader(h);
	GLint ok;
	glGetShaderiv(h, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(h, sizeof log, NULL, log);
		fprintf(stderr, "%s\n", log);
		exit(1);
	}
	return h;
}

static int fails;

/* how: 0 glBufferData にデータを渡す、1 NULL で作って glBufferSubData、2 写像に書く */
static void one(int nv, int how, GLenum usage)
{
	static const char *names[] = {"glBufferData", "glBufferSubData", "glMapBufferRange"};
	float d[MAXV * 5];
	size_t n = (size_t)nv * 20;
	for (int i = 0; i < nv * 5; i++)
		d[i] = (float)(i % 5 + 1) / 5.0f; /* 0 は出てこない */
	GLuint b;
	glGenBuffers(1, &b);
	glBindBuffer(GL_ARRAY_BUFFER, b);
	glBufferData(GL_ARRAY_BUFFER, n, how ? NULL : d, usage);
	if (how == 1)
		glBufferSubData(GL_ARRAY_BUFFER, 0, n, d);
	if (how == 2) {
		void *m = glMapBufferRange(GL_ARRAY_BUFFER, 0, n, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
		if (m)
			memcpy(m, d, n);
		glUnmapBuffer(GL_ARRAY_BUFFER);
	}
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, (void *)0);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, (void *)12);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_POINTS, 0, nv);
	unsigned char px[MAXV * 4];
	glReadPixels(0, 0, MAXV, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	int bad = 0;
	char where[256] = "";
	for (int i = 0; i < nv; i++) {
		static const int want[4] = {51, 153, 204, 255};
		for (int c = 0; c < 4; c++)
			if (abs(px[i * 4 + c] - want[c]) > 2) {
				bad++;
				size_t l = strlen(where);
				snprintf(where + l, sizeof where - l, " 頂点%d.%c=%d", i, "xzuv"[c], px[i * 4 + c]);
			}
	}
	float *r = glMapBufferRange(GL_ARRAY_BUFFER, 0, n, GL_MAP_READ_BIT);
	int same = r && !memcmp(r, d, n);
	if (r)
		glUnmapBuffer(GL_ARRAY_BUFFER);
	if (bad || !same) {
		printf("FAIL %2d 頂点 (%4zu バイト、16 で割った余り %2zu) %s usage 0x%x: 描いた値 %s%s、読み返し %s\n", nv, n, n % 16,
		       names[how], usage, bad ? "違う" : "同じ", where, same ? "同じ" : "違う");
		fails++;
	}
	glDeleteBuffers(1, &b);
}

int main(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd ? gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
	if (!eglInitialize(dpy, NULL, NULL)) {
		fprintf(stderr, "eglInitialize: 0x%x\n", eglGetError());
		return 1;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE}, xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	EGLConfig cfg;
	EGLint nc = 0;
	eglChooseConfig(dpy, ca, &cfg, 1, &nc);
	EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "eglMakeCurrent: 0x%x\n", eglGetError());
		return 1;
	}
	printf("%s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	GLuint p = glCreateProgram(), tex, fb, va;
	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p);
	glUseProgram(p);
	glGenVertexArrays(1, &va);
	glBindVertexArray(va);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MAXV, 1);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glViewport(0, 0, MAXV, 1);
	static const GLenum us[] = {GL_STATIC_DRAW, GL_DYNAMIC_DRAW, GL_STREAM_DRAW};
	for (int u = 0; u < 3; u++)
		for (int how = 0; how < 3; how++)
			for (int nv = 1; nv <= MAXV; nv++)
				one(nv, how, us[u]);
	printf("%s (%d 件の失敗、GL のエラー 0x%x)\n", fails ? "FAIL" : "ok", fails, glGetError());
	return fails != 0;
}
