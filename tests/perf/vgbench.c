/*
 * 窓なし (EGL surfaceless) で GLES の描画の速さを測る。1280x720 の FBO に描き、1 フレームごとに glFinish。
 *   heavy:    全画面に重いフラグメントシェーダ (GPU が律速)
 *   tex:      全画面に 1024x1024 のテクスチャを 4 回引く
 *   draws:    小さな描画を 1 フレームに 2000 回 (命令を送る手間が律速)
 *   upload:   1280x720 のテクスチャを毎フレーム送って描く
 *   readback: 描いて 1280x720 を毎フレーム読み戻す
 * 最後に決まった絵 (heavy、t=1) の平均の色を出す (ドライバの間で描いた絵が合うかを見る)。
 * gcc -O2 -o vgbench vgbench.c -lEGL -lGLESv2
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define W 1280
#define H 720

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		fprintf(stderr, "shader: %s\n", log);
		exit(1);
	}
	return s;
}

static GLuint program(const char *vs, const char *fs)
{
	GLuint p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "p");
	glLinkProgram(p);
	GLint ok;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		fprintf(stderr, "link failed\n");
		exit(1);
	}
	return p;
}

static const char *vs_full = "attribute vec2 p; uniform vec4 xf; varying vec2 uv;\n"
			     "void main(){ uv = p*0.5+0.5; gl_Position = vec4(p*xf.zw+xf.xy,0.0,1.0); }\n";
static const char *fs_heavy = "precision highp float; varying vec2 uv; uniform float t;\n"
			      "void main(){ vec2 z = uv*3.0; float a = 0.0;\n"
			      " for (int i = 0; i < 64; i++) { z = vec2(sin(z.x*1.3+t)+cos(z.y*0.7), cos(z.x*0.9)-sin(z.y*1.1+t)); a += length(z); }\n"
			      " gl_FragColor = vec4(fract(a*0.01), fract(a*0.013), fract(a*0.017), 1.0); }\n";
static const char *fs_tex = "precision mediump float; varying vec2 uv; uniform sampler2D s;\n"
			    "void main(){ gl_FragColor = 0.25*(texture2D(s,uv)+texture2D(s,uv*1.7)+texture2D(s,uv.yx)+texture2D(s,uv*0.3+0.2)); }\n";
static const char *fs_col = "precision mediump float; uniform vec4 c; void main(){ gl_FragColor = c; }\n";

static GLuint prog_heavy, prog_tex, prog_col;
static GLuint tex_big, tex_up;
static unsigned char *pix;

static void quad(GLuint p, float x, float y, float sx, float sy)
{
	glUniform4f(glGetUniformLocation(p, "xf"), x, y, sx, sy);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void frame(const char *name, int n)
{
	if (!strcmp(name, "heavy")) {
		glUseProgram(prog_heavy);
		glUniform1f(glGetUniformLocation(prog_heavy, "t"), n * 0.01f);
		quad(prog_heavy, 0, 0, 1, 1);
	} else if (!strcmp(name, "tex")) {
		glUseProgram(prog_tex);
		glBindTexture(GL_TEXTURE_2D, tex_big);
		quad(prog_tex, 0, 0, 1, 1);
	} else if (!strcmp(name, "draws")) {
		glClear(GL_COLOR_BUFFER_BIT);
		glUseProgram(prog_col);
		GLint c = glGetUniformLocation(prog_col, "c");
		for (int i = 0; i < 2000; i++) {
			glUniform4f(c, (i % 7) / 7.0f, (i % 11) / 11.0f, (i % 13) / 13.0f, 1);
			quad(prog_col, -0.95f + (i % 50) * 0.04f, -0.95f + (i / 50) * 0.045f, 0.015f, 0.02f);
		}
	} else if (!strcmp(name, "upload")) {
		memset(pix, n & 0xff, (size_t)W * H * 4);
		glBindTexture(GL_TEXTURE_2D, tex_up);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pix);
		glUseProgram(prog_tex);
		quad(prog_tex, 0, 0, 1, 1);
	} else if (!strcmp(name, "readback")) {
		glUseProgram(prog_heavy);
		glUniform1f(glGetUniformLocation(prog_heavy, "t"), n * 0.01f);
		quad(prog_heavy, 0, 0, 0.2f, 0.2f);
		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pix);
	}
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 2.5;
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (!eglInitialize(dpy, NULL, NULL)) {
		fprintf(stderr, "eglInitialize failed\n");
		return 1;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE}, nc;
	EGLConfig cfg;
	eglChooseConfig(dpy, ca, &cfg, 1, &nc);
	EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext ctx = eglCreateContext(dpy, nc ? cfg : NULL, EGL_NO_CONTEXT, xa);
	if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "context failed\n");
		return 1;
	}
	printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));

	GLuint fb, rt;
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "fbo incomplete\n");
		return 1;
	}
	glViewport(0, 0, W, H);

	static const float v[] = {-1, -1, 1, -1, -1, 1, 1, 1};
	GLuint vb;
	glGenBuffers(1, &vb);
	glBindBuffer(GL_ARRAY_BUFFER, vb);
	glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
	glEnableVertexAttribArray(0);

	prog_heavy = program(vs_full, fs_heavy);
	prog_tex = program(vs_full, fs_tex);
	prog_col = program(vs_full, fs_col);

	pix = malloc((size_t)W * H * 4);
	unsigned char *img = malloc(1024 * 1024 * 4);
	for (int i = 0; i < 1024 * 1024 * 4; i++)
		img[i] = (unsigned char)((i * 2654435761u) >> 24);
	glGenTextures(1, &tex_big);
	glBindTexture(GL_TEXTURE_2D, tex_big);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1024, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glGenTextures(1, &tex_up);
	glBindTexture(GL_TEXTURE_2D, tex_up);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);

	const char *scenes[] = {"heavy", "tex", "draws", "upload", "readback"};
	for (int s = 0; s < 5; s++) {
		if (argc > 2 && !strstr(argv[2], scenes[s]))
			continue;
		for (int i = 0; i < 5; i++)
			frame(scenes[s], i);
		glFinish();
		int n = 0;
		double t0 = now(), t;
		do {
			frame(scenes[s], n++);
			glFinish();
			t = now() - t0;
		} while (t < secs);
		printf("%-9s %7.1f FPS %8.3f ms\n", scenes[s], n / t, t * 1000 / n);
		fflush(stdout);
	}

	glUseProgram(prog_heavy);
	glUniform1f(glGetUniformLocation(prog_heavy, "t"), 1.0f);
	quad(prog_heavy, 0, 0, 1, 1);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pix);
	double sum[3] = {0, 0, 0};
	for (int i = 0; i < W * H; i++)
		for (int c = 0; c < 3; c++)
			sum[c] += pix[i * 4 + c];
	printf("平均の色 %.2f %.2f %.2f (GL エラー 0x%x)\n", sum[0] / (W * H), sum[1] / (W * H), sum[2] / (W * H), glGetError());
	return 0;
}
