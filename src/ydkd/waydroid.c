/*
 * Waydroid の GPU の道の部品を、ディストリの Waydroid の overlay (/var/lib/waydroid/overlay/vendor。Waydroid はコンテナを
 * 起動するたびに vendor.img の上に重ねる) に置く。internal/android.md の「GPU の道」。
 *
 * Waydroid は render node (/dev/dri/renderD128。yadokari では名前だけの vgem) があると gralloc を gbm、EGL を mesa に決める
 * (waydroid init の make_base_props)。イメージの Mesa は Windows の GPU を使えないので、その名前の所に yadokari の Mesa
 * (Windows の d3d12.dll を直接呼ぶ。tools/build/mesa-android.sh) を置く。32 ビットのアプリの EGL は vendor の ANGLE へのリンクに
 * し、ANGLE の Vulkan を 32 ビットのブリッジの HAL (internal/vk32.md) へつなぐ。HAL の名前は ro.board.platform (waydroid) の
 * もの (ro.hardware.vulkan が無いと Android のローダーはその名前で探す)。プロパティは waydroid.cfg に書かず、/vendor/etc/init の
 * rc で init に付けさせる (waydroid init の後に native_gpu を変えても、起動ごとにそろう)。
 *
 * 部品は ydkd.exe と同じフォルダの waydroid\vendor (tools/build/build-progs.sh が置く)。Windows の d3d12.dll を呼ぶには
 * native_gpu が要るので、gpu と native_gpu のときだけ置き、そうでなければ前に置いたものを外す。置いたものは
 * /var/lib/waydroid/ydk-gpu.list に書き、そこに無いファイル (tools/waydroid/gpu.sh で手で置いたものなど) には触らない。
 * 部品が無いとき (native_gpu が無いなど) は、waydroid_base.prop の gralloc と EGL をソフトウェアの描画にする (props_sync)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "ydkd.h"
#include "../boot/boot.h"
#include "../runtime/runtime.h"

#define L(nr, a, b, c, d) boot_sys(nr, (long long)(a), (long long)(b), (long long)(c), (long long)(d))

#define WD "/var/lib/waydroid"
#define OV WD "/overlay/vendor/"
#define LIST WD "/ydk-gpu.list"
#define RC "etc/init/ydk-gpu.rc"

/* waydroid\vendor からそのまま写すもの (vendor からの相対) */
static const char *const files[] = {
	"lib64/libgallium_dri.so",   "lib64/libgbm_mesa.so",	   "lib64/dri_gbm.so",
	"lib64/libd3d12.so",	     "lib64/libdxcore.so",	   "lib64/egl/libEGL_mesa.so",
	"lib64/egl/libGLESv1_CM_mesa.so", "lib64/egl/libGLESv2_mesa.so", "lib/hw/vulkan.waydroid.so",
};
/* 32 ビットの EGL: 同じフォルダの ANGLE へのリンク (イメージの 32 ビットの Mesa は d3d12 を持たない) */
static const struct {
	const char *path, *target;
} links[] = {
	{"lib/egl/libEGL_mesa.so", "libEGL_angle.so"},
	{"lib/egl/libGLESv1_CM_mesa.so", "libGLESv1_CM_angle.so"},
	{"lib/egl/libGLESv2_mesa.so", "libGLESv2_angle.so"},
};

static int lexists(const char *path)
{
	struct lkl_stat st;
	return L(__lkl__NR_newfstatat, LKL_AT_FDCWD, path, &st, LKL_AT_SYMLINK_NOFOLLOW) == 0;
}

static long long lread_all(const char *path, char **out)
{
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	size_t cap = 1 << 16, len = 0;
	char *buf = malloc(cap);
	for (; buf;) {
		if (len + 4096 > cap) {
			char *nb = realloc(buf, cap *= 2);
			if (!nb) {
				free(buf);
				buf = NULL;
				break;
			}
			buf = nb;
		}
		long long n = L(__lkl__NR_read, fd, buf + len, cap - len - 1, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		len += n;
	}
	L(__lkl__NR_close, fd, 0, 0, 0);
	if (!buf)
		return -12;
	buf[len] = 0;
	*out = buf;
	return (long long)len;
}

/* path の親のディレクトリを作る (mkdir -p) */
static void lmkdir_parents(const char *path)
{
	char p[512];
	snprintf(p, sizeof p, "%s", path);
	for (char *s = p + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = 0;
		L(__lkl__NR_mkdirat, LKL_AT_FDCWD, p, 0755, 0);
		*s = '/';
	}
}

/* 中身が違えば (無ければ) 書く。一時的な名前に書いてから置き換える */
static int lwrite_if_changed(const char *path, const char *data, size_t len)
{
	char *old;
	long long on = lread_all(path, &old);
	if (on >= 0) {
		int same = (size_t)on == len && !memcmp(old, data, len);
		free(old);
		if (same)
			return 0;
	}
	lmkdir_parents(path);
	char tmp[512];
	snprintf(tmp, sizeof tmp, "%s.ydk-new", path);
	long long fd = L(__lkl__NR_openat, LKL_AT_FDCWD, tmp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC | LKL_O_CLOEXEC, 0644);
	if (fd < 0)
		return (int)fd;
	size_t done = 0;
	while (done < len) {
		long long n = L(__lkl__NR_write, fd, data + done, len - done, 0);
		if (boot_interrupted(n)) {
			boot_host0_drain();
			continue;
		}
		if (n <= 0)
			break;
		done += n;
	}
	L(__lkl__NR_fchmod, fd, 0644, 0, 0);
	L(__lkl__NR_close, fd, 0, 0, 0);
	if (done != len || L(__lkl__NR_renameat2, LKL_AT_FDCWD, tmp, LKL_AT_FDCWD, path) < 0 /* flags は 0 (boot_sys) */) {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, tmp, 0, 0);
		return -5;
	}
	return 1;
}

/* Windows のファイルを全部読む */
static char *host_read(const char *path, size_t *len)
{
	HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return NULL;
	LARGE_INTEGER sz;
	char *buf = NULL;
	if (GetFileSizeEx(h, &sz) && sz.QuadPart < (256 << 20) && (buf = malloc((size_t)sz.QuadPart + 1))) {
		DWORD got = 0;
		size_t done = 0;
		while (done < (size_t)sz.QuadPart && ReadFile(h, buf + done, (DWORD)((size_t)sz.QuadPart - done), &got, NULL) && got)
			done += got;
		if (done != (size_t)sz.QuadPart) {
			free(buf);
			buf = NULL;
		} else {
			*len = done;
		}
	}
	CloseHandle(h);
	return buf;
}

/* 前に置いたもの (LIST の行) か */
static int listed(const char *list, const char *rel)
{
	size_t n = strlen(rel);
	for (const char *l = list; l && *l;) {
		const char *e = strchr(l, '\n');
		size_t ll = e ? (size_t)(e - l) : strlen(l);
		if (ll == n && !memcmp(l, rel, n))
			return 1;
		l = e ? e + 1 : NULL;
	}
	return 0;
}

static void list_add(char **list, size_t *len, size_t *cap, const char *rel)
{
	size_t n = strlen(rel);
	if (*len + n + 2 > *cap) {
		char *nb = realloc(*list, *cap = (*len + n + 2) * 2);
		if (!nb)
			return;
		*list = nb;
	}
	memcpy(*list + *len, rel, n);
	*len += n;
	(*list)[(*len)++] = '\n';
	(*list)[*len] = 0;
}

/* 置くか。前に置いていない (LIST に無い) ものが既にあれば、手で置いたものなので触らない */
static int ours(const char *old, const char *rel, const char *path)
{
	if (listed(old, rel) || !lexists(path))
		return 1;
	lkr_log("Waydroid: %s は yadokari が置いたものでないので、そのままにします (tools/waydroid/gpu.sh で置いたものなら "
		"gpu.sh off で外すと、次の起動から yadokari が置きます)",
		path);
	return 0;
}

/* overlay の部品をそろえる。GPU の道の部品が置いてあれば 1 */
static int parts_sync(int on, const char *adapter)
{
	char *old = NULL;
	if (lread_all(LIST, &old) < 0)
		old = NULL;
	if (!on && !old)
		return 0;

	char dir[MAX_PATH];
	DWORD dn = GetModuleFileNameA(NULL, dir, sizeof dir);
	char *sl = dn && dn < sizeof dir ? strrchr(dir, '\\') : NULL;
	if (on && sl) {
		*sl = 0;
		/* 部品が揃っていなければ (ビルドしていない) 何も変えない */
		for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
			char hp[MAX_PATH + 128];
			snprintf(hp, sizeof hp, "%s\\waydroid\\vendor\\%s", dir, files[i]);
			for (char *c = hp + strlen(dir); *c; c++)
				if (*c == '/')
					*c = '\\';
			if (GetFileAttributesA(hp) == INVALID_FILE_ATTRIBUTES) {
				lkr_log("Waydroid: GPU の部品 %s が無いので、overlay は変えません (tools/build/build-progs.sh。"
					"build/android-mesa と build/vk32/android が要ります)",
					hp);
				free(old);
				return 0;
			}
		}
	} else if (on) {
		free(old);
		return 0;
	}

	char *now = NULL;
	size_t nlen = 0, ncap = 0;
	int wrote = 0, kept = 0;
	char path[512];
	if (on) {
		for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
			snprintf(path, sizeof path, OV "%s", files[i]);
			if (!ours(old, files[i], path)) {
				kept++;
				continue;
			}
			char hp[MAX_PATH + 128];
			snprintf(hp, sizeof hp, "%s\\waydroid\\vendor\\%s", dir, files[i]);
			for (char *c = hp + strlen(dir); *c; c++)
				if (*c == '/')
					*c = '\\';
			size_t len = 0;
			char *data = host_read(hp, &len);
			if (!data) {
				lkr_log("Waydroid: %s を読めません", hp);
				continue;
			}
			int r = lwrite_if_changed(path, data, len);
			free(data);
			if (r < 0) {
				lkr_log("Waydroid: %s を書けません (%d)", path, r);
				continue;
			}
			wrote += r;
			list_add(&now, &nlen, &ncap, files[i]);
		}
		for (size_t i = 0; i < sizeof links / sizeof links[0]; i++) {
			snprintf(path, sizeof path, OV "%s", links[i].path);
			char cur[256];
			long long n = L(__lkl__NR_readlinkat, LKL_AT_FDCWD, path, cur, sizeof cur - 1);
			if (n >= 0) {
				cur[n] = 0;
				if (!strcmp(cur, links[i].target)) {
					list_add(&now, &nlen, &ncap, links[i].path);
					continue;
				}
			}
			if (!ours(old, links[i].path, path)) {
				kept++;
				continue;
			}
			lmkdir_parents(path);
			L(__lkl__NR_unlinkat, LKL_AT_FDCWD, path, 0, 0);
			if (L(__lkl__NR_symlinkat, links[i].target, LKL_AT_FDCWD, path, 0) < 0) {
				lkr_log("Waydroid: %s のリンクを作れません", path);
				continue;
			}
			wrote++;
			list_add(&now, &nlen, &ncap, links[i].path);
		}
		/* プロパティ: zygote にグラフィックスのドライバーを先読みさせない (先読みすると zygote が Windows の dxcore.dll を
		 * 初期化し、fork の子が複製されないハンドルを受け継ぐ。tools/waydroid/gpu.sh の注釈)。Mesa の d3d12 の GPU の名前
		 * (内蔵の GPU を選ぶと、Weston の GPU と違って共有のテクスチャを開けない) */
		char rc[1024];
		int rl = snprintf(rc, sizeof rc,
				  "# yadokari (ydkd) が起動のたびに置くもの。Waydroid の GPU の道のプロパティ\n"
				  "on early-init\n"
				  "    setprop ro.zygote.disable_gl_preload true\n");
		if (adapter && *adapter && !strpbrk(adapter, "\"\\\n"))
			rl += snprintf(rc + rl, sizeof rc - rl, "    setprop mesa.d3d12.default.adapter.name \"%s\"\n", adapter);
		snprintf(path, sizeof path, OV RC);
		if (ours(old, RC, path)) {
			int r = lwrite_if_changed(path, rc, (size_t)rl);
			if (r >= 0) {
				wrote += r;
				list_add(&now, &nlen, &ncap, RC);
			}
		} else {
			kept++;
		}
	}

	/* 前に置いて、今は置かないものを外す */
	int removed = 0;
	for (const char *l = old; l && *l;) {
		const char *e = strchr(l, '\n');
		size_t ll = e ? (size_t)(e - l) : strlen(l);
		char rel[256];
		if (ll && ll < sizeof rel) {
			memcpy(rel, l, ll);
			rel[ll] = 0;
			if (!now || !listed(now, rel)) {
				snprintf(path, sizeof path, OV "%s", rel);
				if (!strstr(rel, "..") && L(__lkl__NR_unlinkat, LKL_AT_FDCWD, path, 0, 0) == 0)
					removed++;
			}
		}
		l = e ? e + 1 : NULL;
	}

	if (now) {
		lmkdir_parents(LIST);
		lwrite_if_changed(LIST, now, nlen);
	} else {
		L(__lkl__NR_unlinkat, LKL_AT_FDCWD, LIST, 0, 0);
	}
	if (wrote || removed || kept)
		lkr_log("Waydroid: GPU の部品を overlay に%s (書いた %d、外した %d、手で置いたものを残した %d)",
			on ? "置きました" : "置かない形にしました", wrote, removed, kept);
	free(now);
	free(old);
	return on;
}

/*
 * Waydroid の waydroid_base.prop (waydroid init / upgrade が作り、コンテナを起動するたびに読む) の gralloc と EGL を、
 * GPU の道の部品があるかに合わせる。あれば Waydroid が render node から選ぶ形 (gbm と mesa)、無ければソフトウェアの描画
 * (default と swiftshader。Waydroid は vendor の ANGLE と SwiftShader の Vulkan にする)。hwcomposer は ro.hardware.gralloc を
 * 読んでバッファの形を決めるので、名前のつなぎ替えでは替えられず、ro なので rc でも替えられない (internal/android.md)。
 * 暫定: いずれは GPU が無くても gbm と mesa で描けるようにする (render node の CPU のバッファ)
 */
#define BASE WD "/waydroid_base.prop"
static void props_sync(int gpu)
{
	char *cur;
	long long n = lread_all(BASE, &cur);
	if (n < 0)
		return; /* まだ waydroid init していない */
	static const char *const keys[] = {"ro.hardware.gralloc=", "ro.hardware.egl=", "gralloc.gbm.device="};
	size_t cap = (size_t)n + 256, len = 0;
	char *out = malloc(cap);
	if (!out) {
		free(cur);
		return;
	}
	for (char *l = cur; *l;) {
		char *e = strchr(l, '\n');
		size_t ll = e ? (size_t)(e - l) : strlen(l);
		int drop = 0;
		for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++)
			if (!strncmp(l, keys[k], strlen(keys[k])))
				drop = 1;
		if (!drop && ll) {
			memcpy(out + len, l, ll);
			len += ll;
			out[len++] = '\n';
		}
		l = e ? e + 1 : l + ll;
	}
	len += snprintf(out + len, cap - len, gpu ? "ro.hardware.gralloc=gbm\nro.hardware.egl=mesa\n"
						    "gralloc.gbm.device=/dev/dri/renderD128\n"
						  : "ro.hardware.gralloc=default\nro.hardware.egl=swiftshader\n");
	int r = lwrite_if_changed(BASE, out, len);
	if (r > 0)
		lkr_log("Waydroid: 描画を%sにしました (waydroid_base.prop の gralloc と EGL)", gpu ? "GPU の道 (gbm、mesa)" : "ソフトウェア (default、swiftshader)");
	else if (r < 0)
		lkr_log("Waydroid: %s を書けません (%d)", BASE, r);
	free(out);
	free(cur);
}

/*
 * 起動時のコマンド (systemd。Waydroid のコンテナのサービス) より前に呼ぶ。on は gpu と native_gpu の両方があるとき、
 * adapter は Mesa の d3d12 に使わせる GPU の名前 (boot_gpu_gl。NULL か空なら付けない)
 */
void waydroid_gpu_sync(int on, const char *adapter)
{
	/* Waydroid が入っていなければ何もしない */
	if (!lexists("/usr/bin/waydroid") && !lexists("/usr/lib/waydroid") && !lexists(WD))
		return;
	props_sync(parts_sync(on, adapter));
}