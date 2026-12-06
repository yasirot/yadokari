/*
 * win32-gpu-rail の Weston が、アプリの D3D12 のテクスチャを読み戻さずに受け取る (Wayland の ydk_gpu_v1。
 * ydk-gpu-v1.xml、internal/gui.md)。
 *
 * - アプリ (Mesa の d3d12) は、共有のヒープのテクスチャを ID3D12Device::CreateSharedHandle で fd にして
 *   create_buffer で渡す。fd は ydkd が預かる NT ハンドルを表す (src/ydkd/dxgshare.c)。ここでは fd に
 *   YDK_DXG_IOC_NTHANDLE の ioctl を掛けて、この Weston のプロセスの NT ハンドルにし、ydkproc.exe の
 *   ydk_present_open_texture (src/ydkproc/present.cpp) で D3D11 のテクスチャとして開く
 * - その wl_buffer をレンダラー (pixman) には渡さない。レンダラーの attach を包み、テクスチャの wl_buffer なら
 *   大きさだけを weston_buffer に入れる。窓に出すとき (win32.c の window_present_gpu) に、w32_gpu_frame で
 *   テクスチャを引き、ydk_present_layer_gpu が GPU の上でスワップチェーンに写す
 * - 同期: ydk_gpu_surface_v1 のフェンス (acquire はアプリが、release は Weston が鳴らす)。コミットごとの値
 *   (set_point) まで acquire が進んでから写し、写したら release をその値にする。写さずに次のコミットで替わった
 *   絵、サーフェスが無くなったときも release を鳴らす (アプリはそれを待ってから、その絵を描き直す)
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <libweston/libweston.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "libweston-internal.h"
#include "ydk-gpu-v1-server-protocol.h"
#include "w32-linux-dmabuf-unstable-v1-server-protocol.h"
#include "gpubuf.h"

/* 共有の fd の NT ハンドルを返す (src/runtime/runtime.h) */
#define YDK_DXG_IOC_NTHANDLE 0x80084770ul

struct w32_gpu {
	struct weston_compositor *c;
	struct w32_gpu_ops ops;
	struct wl_global *global;
	struct wl_global *dmabuf_global; /* linux-dmabuf v4 (無ければ NULL) */
	int dmabuf_table;                /* 形式の表 (memfd) */
	size_t dmabuf_table_size;
	void (*attach)(struct weston_surface *es, struct weston_buffer *buffer); /* pixman の */
	uint32_t luid_high, luid_low;
	bool fail_logged;
	bool dead; /* w32_gpu_destroy の後 (D3D11 を呼ばない) */
};

/* レンダラーの attach の包みから引く (1 プロセスに 1 つ) */
static struct w32_gpu *the_gpu;

struct gbuf {
	struct w32_gpu *g;
	struct wl_resource *resource;
	void *tex;
	int width, height;
	bool opaque;
};

/* weston_surface ごと (テクスチャを付けたか、ydk_gpu_surface_v1 を作ったもの) */
struct gsurf {
	struct w32_gpu *g;
	struct weston_surface *surface;
	struct wl_listener destroy, commit;
	struct wl_resource *resource; /* ydk_gpu_surface_v1 (無ければ NULL) */
	void *acquire, *release;
	uint64_t pending;
	bool has_pending;
	uint64_t point;    /* 今の絵のコミットの値 */
	uint64_t released; /* release を鳴らした値 */
	struct weston_buffer_reference ref; /* 今のテクスチャの絵 */
};

/* fd を、この Weston のプロセスの NT ハンドルにする (失敗なら NULL)。fd は閉じない */
static void *nt_handle(int fd)
{
	uint64_t v = 0;
	if (ioctl(fd, YDK_DXG_IOC_NTHANDLE, &v) < 0 || !v)
		return NULL;
	return (void *)(uintptr_t)v;
}

static void gsurf_release_to(struct gsurf *gs, uint64_t v)
{
	if (gs->release && v > gs->released && !gs->g->dead) {
		gs->g->ops.signal(gs->release, v);
		gs->released = v;
	}
}

static void gsurf_fences_close(struct gsurf *gs)
{
	if (!gs->g->dead) {
		if (gs->acquire)
			gs->g->ops.close(gs->acquire);
		if (gs->release)
			gs->g->ops.close(gs->release);
	}
	gs->acquire = gs->release = NULL;
}

static void gsurf_destroyed(struct wl_listener *l, void *data)
{
	struct gsurf *gs = container_of(l, struct gsurf, destroy);
	gsurf_release_to(gs, gs->point);
	weston_buffer_reference(&gs->ref, NULL);
	gsurf_fences_close(gs);
	if (gs->resource)
		wl_resource_set_user_data(gs->resource, NULL);
	wl_list_remove(&gs->destroy.link);
	wl_list_remove(&gs->commit.link);
	free(gs);
}

static void gsurf_committed(struct wl_listener *l, void *data)
{
	struct gsurf *gs = container_of(l, struct gsurf, commit);
	if (gs->has_pending) {
		gs->point = gs->pending;
		gs->has_pending = false;
	}
}

static struct gsurf *gsurf_get(struct w32_gpu *g, struct weston_surface *s, bool create)
{
	struct wl_listener *l = wl_signal_get(&s->destroy_signal, gsurf_destroyed);
	if (l)
		return container_of(l, struct gsurf, destroy);
	if (!create)
		return NULL;
	struct gsurf *gs = zalloc(sizeof *gs);
	if (!gs)
		return NULL;
	gs->g = g;
	gs->surface = s;
	gs->destroy.notify = gsurf_destroyed;
	wl_signal_add(&s->destroy_signal, &gs->destroy);
	gs->commit.notify = gsurf_committed;
	wl_signal_add(&s->commit_signal, &gs->commit);
	return gs;
}

/* --- wl_buffer ---------------------------------------------------------------------------------- */

static void gbuf_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface gbuf_impl = {
	.destroy = gbuf_destroy_request,
};

static void gbuf_destroyed(struct wl_resource *resource)
{
	struct gbuf *gb = wl_resource_get_user_data(resource);
	if (gb->tex && !gb->g->dead)
		gb->g->ops.close(gb->tex);
	free(gb);
}

static struct gbuf *gbuf_from(struct wl_resource *resource)
{
	if (!resource || !wl_resource_instance_of(resource, &wl_buffer_interface, &gbuf_impl))
		return NULL;
	return wl_resource_get_user_data(resource);
}

/* レンダラーの attach の包み: テクスチャの wl_buffer は pixman に渡さず、大きさだけ入れる */
static void gpu_attach(struct weston_surface *es, struct weston_buffer *buffer)
{
	struct w32_gpu *g = the_gpu;
	struct gbuf *gb = buffer ? gbuf_from(buffer->resource) : NULL;
	struct gsurf *gs = gsurf_get(g, es, gb != NULL);
	if (gs) {
		/* 前の絵はもう読まない (写していなければ、ここで release を鳴らす) */
		gsurf_release_to(gs, gs->point);
		weston_buffer_reference(&gs->ref, gb ? buffer : NULL);
	}
	if (!gb) {
		g->attach(es, buffer);
		return;
	}
	g->attach(es, NULL);
	buffer->width = gb->width;
	buffer->height = gb->height;
	buffer->y_inverted = 1;
	es->is_opaque = gb->opaque;
}

/* --- ydk_gpu_surface_v1 ------------------------------------------------------------------------- */

static void gsurf_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void gsurf_set_fences(struct wl_client *client, struct wl_resource *resource, int32_t acquire, int32_t release)
{
	struct gsurf *gs = wl_resource_get_user_data(resource);
	if (gs) {
		void *na = nt_handle(acquire), *nr = nt_handle(release);
		void *fa = na ? gs->g->ops.open_fence(na) : NULL;
		void *fr = nr ? gs->g->ops.open_fence(nr) : NULL;
		if (!fa || !fr) {
			if (fa)
				gs->g->ops.close(fa);
			if (fr)
				gs->g->ops.close(fr);
			weston_log("win32: ydk_gpu_surface_v1 のフェンスを開けません\n");
			wl_resource_post_error(resource, YDK_GPU_V1_ERROR_BAD_FENCE, "cannot open the fences");
		} else {
			gsurf_release_to(gs, gs->point);
			gsurf_fences_close(gs);
			gs->acquire = fa, gs->release = fr;
			gs->released = 0;
		}
	}
	close(acquire);
	close(release);
}

static void gsurf_set_point(struct wl_client *client, struct wl_resource *resource, uint32_t hi, uint32_t lo)
{
	struct gsurf *gs = wl_resource_get_user_data(resource);
	if (!gs)
		return;
	gs->pending = (uint64_t)hi << 32 | lo;
	gs->has_pending = true;
}

static const struct ydk_gpu_surface_v1_interface gsurf_impl = {
	.destroy = gsurf_destroy_request,
	.set_fences = gsurf_set_fences,
	.set_point = gsurf_set_point,
};

static void gsurf_resource_destroyed(struct wl_resource *resource)
{
	struct gsurf *gs = wl_resource_get_user_data(resource);
	if (!gs)
		return;
	/* 同期をやめる: 今の絵の値で release を鳴らし、フェンスを閉じる (テクスチャの絵はそのまま) */
	gsurf_release_to(gs, gs->point);
	gsurf_fences_close(gs);
	gs->has_pending = false;
	gs->resource = NULL;
}

/* --- ydk_gpu_v1 --------------------------------------------------------------------------------- */

static void gpu_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void gpu_create_buffer(struct wl_client *client, struct wl_resource *resource, uint32_t id, int32_t fd,
			      int32_t width, int32_t height, uint32_t format)
{
	struct w32_gpu *g = wl_resource_get_user_data(resource);
	if (width <= 0 || height <= 0) {
		close(fd);
		wl_resource_post_error(resource, YDK_GPU_V1_ERROR_BAD_SIZE, "bad size %dx%d", width, height);
		return;
	}
	struct gbuf *gb = zalloc(sizeof *gb);
	if (!gb) {
		close(fd);
		wl_client_post_no_memory(client);
		return;
	}
	gb->g = g;
	gb->width = width, gb->height = height;
	gb->opaque = format == WL_SHM_FORMAT_XRGB8888;
	void *nt = nt_handle(fd);
	close(fd);
	int tw = 0, th = 0;
	gb->tex = nt ? g->ops.open_texture(nt, &tw, &th) : NULL;
	bool ok = gb->tex && tw == width && th == height &&
		  (format == WL_SHM_FORMAT_XRGB8888 || format == WL_SHM_FORMAT_ARGB8888);
	if (!ok && gb->tex) {
		g->ops.close(gb->tex);
		gb->tex = NULL;
	}
	gb->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
	if (!gb->resource) {
		if (gb->tex)
			g->ops.close(gb->tex);
		free(gb);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(gb->resource, &gbuf_impl, gb, gbuf_destroyed);
	if (!ok) {
		if (!g->fail_logged) {
			weston_log("win32: アプリのテクスチャを開けません (NT ハンドル %s、%dx%d、開いた大きさ %dx%d、形式 0x%x)\n",
				   nt ? "あり" : "なし", width, height, tw, th, format);
			g->fail_logged = true;
		}
		ydk_gpu_v1_send_failed(resource, gb->resource);
	}
}

static void gpu_get_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id,
			    struct wl_resource *surface_resource)
{
	struct w32_gpu *g = wl_resource_get_user_data(resource);
	struct weston_surface *s = wl_resource_get_user_data(surface_resource);
	struct gsurf *gs = gsurf_get(g, s, true);
	if (!gs) {
		wl_client_post_no_memory(client);
		return;
	}
	if (gs->resource) {
		wl_resource_post_error(resource, YDK_GPU_V1_ERROR_SURFACE_EXISTS, "the surface already has ydk_gpu_surface_v1");
		return;
	}
	gs->resource = wl_resource_create(client, &ydk_gpu_surface_v1_interface, 1, id);
	if (!gs->resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(gs->resource, &gsurf_impl, gs, gsurf_resource_destroyed);
}

static const struct ydk_gpu_v1_interface gpu_impl = {
	.destroy = gpu_destroy_request,
	.create_buffer = gpu_create_buffer,
	.get_surface = gpu_get_surface,
};

/*
 * --- linux-dmabuf v4 ------------------------------------------------------------------------------
 * yadokari の dmabuf は共有の D3D12 テクスチャの fd (Mesa の d3d12。patches/mesa-ydk/0004)。ydk_gpu_v1 の
 * create_buffer と同じく D3D11 で開き、同じテクスチャの wl_buffer (gbuf) にする。フェンスは無い (書いた側の
 * Mesa が、flush で GPU の書き込みを待ってからコミットする)。DRM のデバイスは LKL の 226:128
 * (/dev/dri/renderD128。中身は名前だけ)。形式の modifier は DRM_FORMAT_MOD_INVALID (暗黙) だけ。
 */
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define MOD_INVALID 0x00ffffffffffffffull
static const uint32_t dmabuf_formats[] = {
	FOURCC('A', 'R', '2', '4'), FOURCC('X', 'R', '2', '4'), FOURCC('A', 'B', '2', '4'), FOURCC('X', 'B', '2', '4'),
};

static bool dmabuf_opaque(uint32_t f)
{
	return f == FOURCC('X', 'R', '2', '4') || f == FOURCC('X', 'B', '2', '4');
}

static bool dmabuf_format_ok(uint32_t f)
{
	for (size_t i = 0; i < ARRAY_LENGTH(dmabuf_formats); i++)
		if (dmabuf_formats[i] == f)
			return true;
	return false;
}

struct dparams {
	struct w32_gpu *g;
	struct wl_resource *resource;
	int fd;
	bool used;
};

static void dparams_destroyed(struct wl_resource *resource)
{
	struct dparams *p = wl_resource_get_user_data(resource);
	if (p->fd >= 0)
		close(p->fd);
	free(p);
}

static void dparams_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void dparams_add(struct wl_client *client, struct wl_resource *resource, int32_t fd, uint32_t plane_idx,
			uint32_t offset, uint32_t stride, uint32_t mod_hi, uint32_t mod_lo)
{
	struct dparams *p = wl_resource_get_user_data(resource);
	if (p->used) {
		close(fd);
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
		return;
	}
	if (plane_idx != 0) {
		close(fd);
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "only plane 0 (%u)", plane_idx);
		return;
	}
	if (p->fd >= 0) {
		close(fd);
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane 0 already set");
		return;
	}
	p->fd = fd;
}

/* buffer_id が 0 なら create (created か failed を送る)、ほかは create_immed */
static void dparams_create_common(struct wl_client *client, struct wl_resource *resource, uint32_t buffer_id,
				  int32_t width, int32_t height, uint32_t format)
{
	struct dparams *p = wl_resource_get_user_data(resource);
	struct w32_gpu *g = p->g;
	if (p->used) {
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
		return;
	}
	p->used = true;
	if (p->fd < 0) {
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "no plane 0");
		return;
	}
	if (width <= 0 || height <= 0) {
		wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS, "bad size %dx%d",
				       width, height);
		return;
	}
	void *nt = dmabuf_format_ok(format) ? nt_handle(p->fd) : NULL;
	close(p->fd);
	p->fd = -1;
	int tw = 0, th = 0;
	void *tex = nt ? g->ops.open_texture(nt, &tw, &th) : NULL;
	if (tex && (tw != width || th != height)) {
		g->ops.close(tex);
		tex = NULL;
	}
	if (!tex) {
		if (!g->fail_logged) {
			weston_log("win32: dmabuf のテクスチャを開けません (NT ハンドル %s、%dx%d、開いた大きさ %dx%d、形式 0x%x)\n",
				   nt ? "あり" : "なし", width, height, tw, th, format);
			g->fail_logged = true;
		}
		if (buffer_id)
			wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
					       "cannot open the dma-buf");
		else
			zwp_linux_buffer_params_v1_send_failed(resource);
		return;
	}
	struct gbuf *gb = zalloc(sizeof *gb);
	if (gb)
		gb->resource = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
	if (!gb || !gb->resource) {
		g->ops.close(tex);
		free(gb);
		wl_client_post_no_memory(client);
		return;
	}
	gb->g = g;
	gb->tex = tex;
	gb->width = width, gb->height = height;
	gb->opaque = dmabuf_opaque(format);
	wl_resource_set_implementation(gb->resource, &gbuf_impl, gb, gbuf_destroyed);
	if (!buffer_id)
		zwp_linux_buffer_params_v1_send_created(resource, gb->resource);
}

static void dparams_create(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height,
			   uint32_t format, uint32_t flags)
{
	dparams_create_common(client, resource, 0, width, height, format);
}

static void dparams_create_immed(struct wl_client *client, struct wl_resource *resource, uint32_t buffer_id,
				 int32_t width, int32_t height, uint32_t format, uint32_t flags)
{
	dparams_create_common(client, resource, buffer_id, width, height, format);
}

static const struct zwp_linux_buffer_params_v1_interface dparams_impl = {
	.destroy = dparams_destroy_request,
	.add = dparams_add,
	.create = dparams_create,
	.create_immed = dparams_create_immed,
};

static void dmabuf_create_params(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct dparams *p = zalloc(sizeof *p);
	if (p)
		p->resource = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
						 wl_resource_get_version(resource), id);
	if (!p || !p->resource) {
		free(p);
		wl_client_post_no_memory(client);
		return;
	}
	p->g = wl_resource_get_user_data(resource);
	p->fd = -1;
	wl_resource_set_implementation(p->resource, &dparams_impl, p, dparams_destroyed);
}

static void feedback_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
	.destroy = feedback_destroy_request,
};

/* 既定とサーフェスごとのフィードバックは同じ: 表、デバイス、トランシュ 1 つ (全部の形式) */
static void dmabuf_feedback(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct w32_gpu *g = wl_resource_get_user_data(resource);
	struct wl_resource *fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
						    wl_resource_get_version(resource), id);
	if (!fb) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(fb, &feedback_impl, g, NULL);
	dev_t dev = makedev(226, 128);
	struct wl_array devarr, idx;
	wl_array_init(&devarr);
	wl_array_init(&idx);
	dev_t *d = wl_array_add(&devarr, sizeof dev);
	if (d)
		*d = dev;
	for (uint16_t i = 0; i < ARRAY_LENGTH(dmabuf_formats); i++) {
		uint16_t *x = wl_array_add(&idx, sizeof *x);
		if (x)
			*x = i;
	}
	zwp_linux_dmabuf_feedback_v1_send_format_table(fb, g->dmabuf_table, (uint32_t)g->dmabuf_table_size);
	zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &devarr);
	zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb, &devarr);
	zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb, 0);
	zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb, &idx);
	zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
	zwp_linux_dmabuf_feedback_v1_send_done(fb);
	wl_array_release(&devarr);
	wl_array_release(&idx);
}

static void dmabuf_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *resource, uint32_t id,
					struct wl_resource *surface)
{
	dmabuf_feedback(client, resource, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
	.destroy = dmabuf_destroy_request,
	.create_params = dmabuf_create_params,
	.get_default_feedback = dmabuf_feedback,
	.get_surface_feedback = dmabuf_get_surface_feedback,
};

static void dmabuf_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *r = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, version, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &dmabuf_impl, data, NULL);
	/* v4 からはフィードバックで知らせる */
	if (version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
		return;
	for (size_t i = 0; i < ARRAY_LENGTH(dmabuf_formats); i++) {
		if (version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
			zwp_linux_dmabuf_v1_send_modifier(r, dmabuf_formats[i], (uint32_t)(MOD_INVALID >> 32),
							  (uint32_t)MOD_INVALID);
		else
			zwp_linux_dmabuf_v1_send_format(r, dmabuf_formats[i]);
	}
}

/* 形式の表 (memfd。クライアントは読むだけで写す) と linux-dmabuf の global。YDK_W32_DMABUF=0 なら出さない */
static void dmabuf_setup(struct w32_gpu *g)
{
	const char *e = getenv("YDK_W32_DMABUF");
	if (e && !strcmp(e, "0"))
		return;
	struct {
		uint32_t format, pad;
		uint64_t modifier;
	} table[ARRAY_LENGTH(dmabuf_formats)];
	for (size_t i = 0; i < ARRAY_LENGTH(dmabuf_formats); i++)
		table[i].format = dmabuf_formats[i], table[i].pad = 0, table[i].modifier = MOD_INVALID;
	int fd = memfd_create("ydk-dmabuf-formats", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0 || write(fd, table, sizeof table) != (ssize_t)sizeof table ||
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0) {
		weston_log("win32: linux-dmabuf の形式の表を作れません (%s)\n", strerror(errno));
		if (fd >= 0)
			close(fd);
		return;
	}
	g->dmabuf_table = fd;
	g->dmabuf_table_size = sizeof table;
	g->dmabuf_global = wl_global_create(g->c->wl_display, &zwp_linux_dmabuf_v1_interface,
					    MIN(zwp_linux_dmabuf_v1_interface.version, 4), g, dmabuf_bind);
	if (g->dmabuf_global)
		weston_log("win32: GPU の dmabuf を受け取ります (linux-dmabuf v4、/dev/dri/renderD128)\n");
}

static void gpu_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct w32_gpu *g = data;
	struct wl_resource *r = wl_resource_create(client, &ydk_gpu_v1_interface, 1, id);
	if (!r) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(r, &gpu_impl, g, NULL);
	ydk_gpu_v1_send_adapter(r, g->luid_high, g->luid_low);
}

/* --- バックエンドから ----------------------------------------------------------------------------- */

struct w32_gpu *w32_gpu_create(struct weston_compositor *c, const struct w32_gpu_ops *ops)
{
	if (the_gpu)
		return NULL;
	struct w32_gpu *g = zalloc(sizeof *g);
	if (!g)
		return NULL;
	g->c = c;
	g->ops = *ops;
	if (g->ops.adapter(&g->luid_high, &g->luid_low) != 0) {
		weston_log("win32: GPU のアダプターが分かりません。ydk_gpu_v1 は出しません\n");
		free(g);
		return NULL;
	}
	g->global = wl_global_create(c->wl_display, &ydk_gpu_v1_interface, 1, g, gpu_bind);
	if (!g->global) {
		free(g);
		return NULL;
	}
	g->attach = c->renderer->attach;
	c->renderer->attach = gpu_attach;
	the_gpu = g;
	g->dmabuf_table = -1;
	dmabuf_setup(g);
	weston_log("win32: アプリの GPU の絵を読み戻さずに受け取ります (ydk_gpu_v1、アダプター %08x:%08x)\n", g->luid_high,
		   g->luid_low);
	return g;
}

void w32_gpu_destroy(struct w32_gpu *g)
{
	if (!g)
		return;
	/* クライアントとサーフェスは後で (wl_display_destroy で) 無くなり、そのときに g を見るので、g は解放しない
	 * (Weston の終わりに 1 度だけ。D3D11 のものは閉じない) */
	wl_global_destroy(g->global);
	g->global = NULL;
	if (g->dmabuf_global)
		wl_global_destroy(g->dmabuf_global);
	g->dmabuf_global = NULL;
	g->dead = true;
}

bool w32_gpu_frame(struct w32_gpu *g, struct weston_surface *s, struct w32_gpu_frame *f)
{
	struct gsurf *gs = gsurf_get(g, s, false);
	if (!gs || !gs->ref.buffer)
		return false;
	struct gbuf *gb = gbuf_from(gs->ref.buffer->resource);
	if (!gb)
		return false;
	f->tex = gb->tex;
	f->width = gb->width, f->height = gb->height;
	f->opaque = gb->opaque;
	f->acquire = gs->acquire;
	f->release = gs->point > gs->released ? gs->release : NULL;
	f->point = gs->point;
	return true;
}

void w32_gpu_copied(struct w32_gpu *g, struct weston_surface *s, uint64_t point)
{
	struct gsurf *gs = gsurf_get(g, s, false);
	if (gs && gs->release && point > gs->released)
		gs->released = point;
}
