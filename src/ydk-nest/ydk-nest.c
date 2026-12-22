/*
 * ydk-nest: 入れ子の Wayland のコンポジタ (Hyprland など) を、win32-rail の Weston の窓 1 枚の中で動かす。
 * internal/usage.md の「dmabuf と Hyprland」
 *
 *   ydk-nest [--no-mesa] [コマンド [引数...]]     (省くと Hyprland)
 *   ydk-nest --x11 -- Xwayland :N ...            (rootful の Xwayland の窓に枠を付ける。ydk-start-session の X の形)
 *
 * - --x11: 子は Wayland のソケットを作らないので、子が Weston につなぐまで set_frame をやり直す。Mesa の環境変数と
 *   日本語入力は付けない。枠、画素で描かせること、Windows キー、閉じたら終わるのは Wayland の子と同じ
 *
 * - GPU: /opt/ydk-mesa (ydk-nest と同じ所の Mesa) を使う環境変数を付けて、コマンドを子として起動する
 *   (d3d12 の共有テクスチャを dmabuf として渡す。patches/mesa-ydk/0004)。--no-mesa なら付けない。native_gpu の
 *   ディストリで ydkd が yadokari の Mesa を差し込んであれば (mesa_native_injected)、環境変数は要らないので付けない。
 *   GPU は Weston が絵を出すものにそろえる (setup_gpu の YDK_D3D12_ADAPTER_LUID)
 * - 日本語入力: 子のコンポジタは Weston の text-input-v3 を使わないので、Windows の IME が付かない。ydk-nest が
 *   子の中で input-method-v2 の IME になり、Weston の ydk_nest_v1 (yadokari だけのプロトコル) で受けた Windows の
 *   IME の変換中と確定の文字を、子の中のアプリの入力欄に渡す。Weston は ydk-nest の子のプロセスの窓だけに付ける
 * - クリップボード: 子のコンポジタは自分の選択を持ち、Weston の選択 (Windows のクリップボードの文字もここに入る) とは
 *   つながらない。子の ext-data-control-v1 と Weston の ydk_nest_clipboard_v1 の間で、形の一覧と fd を渡す (中身は読まない)。
 *   --x11 ではつながない
 * - 窓の枠: ydk_nest_v1.set_frame で、子の窓に Windows の枠 (閉じる、最小化、移動) を付けてもらう
 * - 子が終われば、同じ終了コードで終わる
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "ext-data-control-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "ydk-gpu-v1-client-protocol.h"
#include "ydk-nest-v1-client-protocol.h"

#define LOG(...) fprintf(stderr, "ydk-nest: " __VA_ARGS__)

/* --- GPU (ydk-mesa) の環境変数 ----------------------------------------------------------------------------- */

static bool has_mesa(const char *dir)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/lib/x86_64-linux-gnu/libEGL_mesa.so.0", dir);
	return access(p, R_OK) == 0;
}

/* 自分の隣 (…/ydk-mesa/bin/ydk-nest なら …/ydk-mesa)、/opt/ydk-mesa、システムディストリのもの、の順に探す */
static bool find_mesa(char *out, size_t n)
{
	char exe[PATH_MAX];
	ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
	if (k > 0) {
		exe[k] = 0;
		char *s = strrchr(exe, '/');
		if (s) {
			*s = 0;
			s = strrchr(exe, '/');
			if (s) {
				*s = 0;
				if (has_mesa(exe)) {
					snprintf(out, n, "%s", exe);
					return true;
				}
			}
		}
	}
	static const char *const dirs[] = {"/opt/ydk-mesa", "/mnt/ydkg/distro/opt/ydk-mesa"};
	for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++)
		if (has_mesa(dirs[i])) {
			snprintf(out, n, "%s", dirs[i]);
			return true;
		}
	return false;
}

/* native_gpu のディストリで、ydkd が yadokari の Mesa を glvnd と GBM の置き場に差し込んであるか (src/boot/boot.c の
 * boot_mesa_native)。そのときは環境変数なしで GPU の dmabuf が使える */
static bool mesa_native_injected(void)
{
	char b[512];
	FILE *f = fopen("/etc/glvnd/egl_vendor.d/10_ydk_native.json", "r");
	if (!f)
		return false;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	b[n] = 0;
	return strstr(b, "/opt/ydk-mesa-native/") != NULL;
}

/* ydk-mesa を使う環境変数を付ける。付けたら true */
static bool setup_mesa(const char *rt)
{
	char m[PATH_MAX], lib[PATH_MAX + 32], v[PATH_MAX * 2], json[PATH_MAX];
	if (mesa_native_injected()) {
		LOG("GPU の dmabuf には、ydkd が差し込んだ yadokari の Mesa (native_gpu) を使います\n");
		return false;
	}
	if (!find_mesa(m, sizeof m)) {
		LOG("ydk-mesa が見つかりません。GPU の dmabuf は使いません\n");
		return false;
	}
	snprintf(lib, sizeof lib, "%s/lib/x86_64-linux-gnu", m);
	const char *old = getenv("LD_LIBRARY_PATH");
	snprintf(v, sizeof v, "%s%s%s", lib, old && *old ? ":" : "", old && *old ? old : "");
	setenv("LD_LIBRARY_PATH", v, 1);
	snprintf(v, sizeof v, "%s/gbm", lib);
	setenv("GBM_BACKENDS_PATH", v, 1);
	/* EGL の Wayland の道が vgem のドライバを探して読み戻す道に落ちないように */
	setenv("MESA_LOADER_DRIVER_OVERRIDE", "kms_swrast", 0);
	/* glvnd の選び先は libEGL_mesa のパスを書いた json (置き場所に合わせて作る) */
	snprintf(json, sizeof json, "%s/ydk-nest-egl.json", rt);
	FILE *f = fopen(json, "w");
	if (f) {
		fprintf(f, "{\n    \"file_format_version\" : \"1.0.0\",\n    \"ICD\" : {\n"
			   "        \"library_path\" : \"%s/libEGL_mesa.so.0\"\n    }\n}\n", lib);
		fclose(f);
		setenv("__EGL_VENDOR_LIBRARY_FILENAMES", json, 1);
	}
	/* threaded context は使わない (ydkd が ydk のセッションに付ける値と同じ。GPU の WebRender の Firefox がデバイスを
	 * 失った。src/ydkd/session.c)。su -l などで消えていても */
	setenv("GALLIUM_THREAD", "0", 0);
	LOG("GPU の dmabuf に %s を使います\n", m);
	return true;
}

/* --- 子のコンポジタのソケットを探す ------------------------------------------------------------------------ */

#define MAX_SOCK 32
static char before[MAX_SOCK][64];
static int nbefore;

static void list_sockets(const char *rt, char out[][64], int *n)
{
	*n = 0;
	DIR *d = opendir(rt);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d)) && *n < MAX_SOCK)
		if (!strncmp(e->d_name, "wayland-", 8) && !strchr(e->d_name, '.'))
			snprintf(out[(*n)++], 64, "%s", e->d_name);
	closedir(d);
}

static bool can_connect(const char *rt, const char *name)
{
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", rt, name);
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	bool ok = s >= 0 && connect(s, (struct sockaddr *)&a, sizeof a) == 0;
	if (s >= 0)
		close(s);
	return ok;
}

/* 起動の後に増えた wayland-N (つなげるもの) */
static bool new_socket(const char *rt, char *out, size_t n)
{
	char now[MAX_SOCK][64];
	int nn;
	list_sockets(rt, now, &nn);
	for (int i = 0; i < nn; i++) {
		bool old = false;
		for (int j = 0; j < nbefore; j++)
			old |= !strcmp(now[i], before[j]);
		if (!old && can_connect(rt, now[i])) {
			snprintf(out, n, "%s", now[i]);
			return true;
		}
	}
	return false;
}

/* --- 親 (Weston) と子 (コンポジタ) ------------------------------------------------------------------------ */

struct parent {
	struct wl_display *d;
	struct wl_seat *seat;
	struct ydk_nest_v1 *nest;
	struct ydk_ime_input_v1 *input;
	struct ydk_nest_clipboard_v1 *clip;
	/* Weston から: 次の done で子に渡す */
	char *preedit;
	int pb, pe;
	char *commit;
	bool sent_preedit; /* 子に空でない preedit を渡している */
};

struct child {
	struct wl_display *d;
	struct wl_seat *seat;
	struct zwp_input_method_manager_v2 *mgr;
	struct zwp_input_method_v2 *im;
	uint32_t serial; /* 受けた done の数 */
	bool active, pending_active;
	uint32_t hint, purpose;
	bool available;
	struct ext_data_control_manager_v1 *dcm;
	struct ext_data_control_device_v1 *dev;
};

static struct parent P;
static struct child C;

static void parent_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, ydk_nest_v1_interface.name))
		P.nest = wl_registry_bind(r, name, &ydk_nest_v1_interface, ver < 2 ? ver : 2);
	else if (!strcmp(iface, wl_seat_interface.name) && !P.seat)
		P.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}

static void child_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, zwp_input_method_manager_v2_interface.name))
		C.mgr = wl_registry_bind(r, name, &zwp_input_method_manager_v2_interface, 1);
	else if (!strcmp(iface, ext_data_control_manager_v1_interface.name))
		C.dcm = wl_registry_bind(r, name, &ext_data_control_manager_v1_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name) && !C.seat)
		C.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}

static void global_remove(void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener parent_reg = {parent_global, global_remove};

/*
 * Weston が絵を出す GPU (ydk_gpu_v1.adapter の LUID) を YDK_D3D12_ADAPTER_LUID にする。ydk-mesa はこれを
 * MESA_D3D12_DEFAULT_ADAPTER_NAME より先に使う (patches/mesa-ydk/0005)。名前の環境変数は su -l などで消え、消えると
 * Mesa は内蔵の GPU を選ぶ。子のコンポジタと Weston の GPU が違うと、共有のテクスチャを別の GPU で開き、両方の
 * ドライバーがタイムアウトして Windows の画面ごと止まった。ydk_gpu_v1 は win32-gpu-rail の Weston だけが出す (win32-rail
 * では、ydkd が /etc/profile.d/ydk-gpu.sh に書く名前で選ぶ)
 */
struct gpu_probe {
	struct ydk_gpu_v1 *gpu;
	bool got;
	uint32_t hi, lo;
};

static void gpu_adapter(void *data, struct ydk_gpu_v1 *g, uint32_t hi, uint32_t lo)
{
	struct gpu_probe *p = data;
	p->hi = hi, p->lo = lo, p->got = true;
}

static void gpu_failed(void *data, struct ydk_gpu_v1 *g, struct wl_buffer *b)
{
}

static const struct ydk_gpu_v1_listener gpu_listener = {gpu_adapter, gpu_failed};

static void gpu_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	struct gpu_probe *p = data;
	if (!strcmp(iface, ydk_gpu_v1_interface.name) && !p->gpu) {
		p->gpu = wl_registry_bind(r, name, &ydk_gpu_v1_interface, 1);
		ydk_gpu_v1_add_listener(p->gpu, &gpu_listener, p);
	}
}

static const struct wl_registry_listener gpu_reg = {gpu_global, global_remove};

static void setup_gpu(const char *pname)
{
	struct wl_display *d = wl_display_connect(pname);
	if (!d)
		return;
	struct gpu_probe p = {0};
	struct wl_registry *r = wl_display_get_registry(d);
	wl_registry_add_listener(r, &gpu_reg, &p);
	wl_display_roundtrip(d);
	if (p.gpu)
		wl_display_roundtrip(d);
	if (p.got) {
		char v[32];
		snprintf(v, sizeof v, "%08x:%08x", p.hi, p.lo);
		setenv("YDK_D3D12_ADAPTER_LUID", v, 1);
		/* GBM と EGL は kms_swrast から GALLIUM_DRIVER=d3d12 で d3d12 に届く (patches/mesa-ydk/0004)。ydkd が付けた
		 * 値が消えていると softpipe (CPU) になる。付いていれば変えない (llvmpipe などを選んだとき) */
		setenv("GALLIUM_DRIVER", "d3d12", 0);
		LOG("GPU は Weston が絵を出すもの (LUID %s) を使います\n", v);
	} else {
		const char *n = getenv("MESA_D3D12_DEFAULT_ADAPTER_NAME");
		LOG("Weston に ydk_gpu_v1 がありません。GPU は %s%s%s\n", n ? "MESA_D3D12_DEFAULT_ADAPTER_NAME (" : "",
		    n ? n : "Mesa の既定 (内蔵の GPU が先)", n ? ") で選びます" : " で選びます");
	}
	if (p.gpu)
		ydk_gpu_v1_destroy(p.gpu);
	wl_registry_destroy(r);
	wl_display_disconnect(d);
}
static const struct wl_registry_listener child_reg = {child_global, global_remove};

/* Weston (ydk_ime_input_v1) から --------------------------------------------------------------------------- */

static void in_enter(void *data, struct ydk_ime_input_v1 *in)
{
}

static void in_leave(void *data, struct ydk_ime_input_v1 *in)
{
}

static void in_preedit(void *data, struct ydk_ime_input_v1 *in, const char *text, int32_t b, int32_t e)
{
	free(P.preedit);
	P.preedit = text ? strdup(text) : NULL;
	P.pb = b, P.pe = e;
}

static void in_commit(void *data, struct ydk_ime_input_v1 *in, const char *text)
{
	free(P.commit);
	P.commit = text ? strdup(text) : NULL;
}

/* 変換中と確定の文字を子の入力欄に渡す */
static void in_done(void *data, struct ydk_ime_input_v1 *in, uint32_t serial)
{
	if (C.im && C.active) {
		bool pre = P.preedit && *P.preedit;
		if (pre || P.sent_preedit)
			zwp_input_method_v2_set_preedit_string(C.im, pre ? P.preedit : "", pre ? P.pb : 0, pre ? P.pe : 0);
		P.sent_preedit = pre;
		if (P.commit && *P.commit)
			zwp_input_method_v2_commit_string(C.im, P.commit);
		zwp_input_method_v2_commit(C.im, C.serial);
		wl_display_flush(C.d);
	}
	free(P.preedit);
	free(P.commit);
	P.preedit = P.commit = NULL;
}

static const struct ydk_ime_input_v1_listener input_listener = {in_enter, in_leave, in_preedit, in_commit, in_done};

/* 子 (zwp_input_method_v2) から ------------------------------------------------------------------------------- */

static void im_activate(void *data, struct zwp_input_method_v2 *im)
{
	C.pending_active = true;
	C.hint = C.purpose = 0;
}

static void im_deactivate(void *data, struct zwp_input_method_v2 *im)
{
	C.pending_active = false;
}

static void im_surrounding(void *data, struct zwp_input_method_v2 *im, const char *text, uint32_t cursor, uint32_t anchor)
{
}

static void im_cause(void *data, struct zwp_input_method_v2 *im, uint32_t cause)
{
}

static void im_content_type(void *data, struct zwp_input_method_v2 *im, uint32_t hint, uint32_t purpose)
{
	C.hint = hint, C.purpose = purpose;
}

/* 子の入力欄の有効と無効を、Weston に伝える (Weston がその窓に Windows の IME を付け外しする) */
static void im_done(void *data, struct zwp_input_method_v2 *im)
{
	C.serial++;
	bool was = C.active;
	C.active = C.pending_active;
	if (!P.input)
		return;
	if (C.active) {
		ydk_ime_input_v1_enable(P.input);
		ydk_ime_input_v1_set_content_type(P.input, C.hint, C.purpose);
	} else if (was) {
		ydk_ime_input_v1_disable(P.input);
		P.sent_preedit = false;
	}
	if (C.active || was) {
		ydk_ime_input_v1_commit(P.input);
		wl_display_flush(P.d);
	}
}

static void im_unavailable(void *data, struct zwp_input_method_v2 *im)
{
	LOG("子のコンポジタにはもう IME があります。日本語入力はつなぎません\n");
	C.available = false;
}

static const struct zwp_input_method_v2_listener im_listener = {
	im_activate, im_deactivate, im_surrounding, im_cause, im_content_type, im_done, im_unavailable,
};

/* --- クリップボードの中継 ------------------------------------------------------------------------------------
 *
 * 中身は読まず、貼り付ける側の fd をコピーした側に渡す。Weston との間では、選択を serial で区別する。
 */

/* ydk-nest が子に付けた選択の印 (子から返ってきたものを Weston に戻さないため) */
static const char NEST_MIME[] = "application/x-yadokari-nest-clipboard";
#define MAX_MIMES 64
#define MIME_MAX 256 /* これより長い名前の形は渡さない */

/* 形の一覧 */
struct mimes {
	int n;
	char *m[MAX_MIMES];
};

static void mimes_add(struct mimes *l, const char *m)
{
	if (l->n < MAX_MIMES && strlen(m) <= MIME_MAX && (l->m[l->n] = strdup(m)))
		l->n++;
}

static void mimes_clear(struct mimes *l)
{
	while (l->n)
		free(l->m[--l->n]);
}

/* 子のコンポジタの選択 */
struct child_offer {
	struct ext_data_control_offer_v1 *o;
	struct mimes mimes;
	bool ours;
	uint32_t serial; /* Weston に知らせた番号 (0 なら知らせていない) */
};
static struct child_offer *cur_offer;
static uint32_t offer_serial;

static struct mimes parent_mimes; /* Weston から、次の selection の形 */

static void child_offer_free(struct child_offer *co)
{
	if (!co)
		return;
	ext_data_control_offer_v1_destroy(co->o);
	mimes_clear(&co->mimes);
	free(co);
}

static void co_offer(void *data, struct ext_data_control_offer_v1 *o, const char *mime)
{
	struct child_offer *co = data;
	if (!strcmp(mime, NEST_MIME))
		co->ours = true;
	else
		mimes_add(&co->mimes, mime);
}

static const struct ext_data_control_offer_v1_listener co_listener = {co_offer};

static void dev_data_offer(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o)
{
	struct child_offer *co = calloc(1, sizeof *co);
	if (!co) {
		ext_data_control_offer_v1_destroy(o);
		return;
	}
	co->o = o;
	ext_data_control_offer_v1_add_listener(o, &co_listener, co);
}

/* 子の中でコピーされた。つないだときにもうあった選択 (P.clip がまだ無い) と、空になっただけのものは渡さない */
static void dev_selection(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o)
{
	child_offer_free(cur_offer);
	cur_offer = o ? ext_data_control_offer_v1_get_user_data(o) : NULL;
	if (!P.clip || !cur_offer || cur_offer->ours || !cur_offer->mimes.n)
		return;
	if (!++offer_serial)
		offer_serial = 1;
	cur_offer->serial = offer_serial;
	for (int i = 0; i < cur_offer->mimes.n; i++)
		ydk_nest_clipboard_v1_offer(P.clip, cur_offer->mimes.m[i]);
	ydk_nest_clipboard_v1_set_selection(P.clip, cur_offer->serial);
}

static void dev_finished(void *data, struct ext_data_control_device_v1 *dev)
{
	child_offer_free(cur_offer);
	cur_offer = NULL;
	ext_data_control_device_v1_destroy(dev);
	C.dev = NULL;
}

/* 選択した文字 (中クリックで貼るもの) は Windows に無いので使わない */
static void dev_primary(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o)
{
	if (o)
		child_offer_free(ext_data_control_offer_v1_get_user_data(o));
}

static const struct ext_data_control_device_v1_listener dev_listener = {dev_data_offer, dev_selection, dev_finished,
									 dev_primary};

/* 子の中で、Weston の選択 (data は番号) が貼り付けられた */
static void cs_send(void *data, struct ext_data_control_source_v1 *s, const char *mime, int32_t fd)
{
	if (P.clip && strcmp(mime, NEST_MIME))
		ydk_nest_clipboard_v1_receive(P.clip, (uint32_t)(uintptr_t)data, mime, fd);
	close(fd);
}

static void cs_cancelled(void *data, struct ext_data_control_source_v1 *s)
{
	ext_data_control_source_v1_destroy(s);
}

static const struct ext_data_control_source_v1_listener cs_listener = {cs_send, cs_cancelled};

static void pc_offer(void *data, struct ydk_nest_clipboard_v1 *c, const char *mime)
{
	mimes_add(&parent_mimes, mime);
}

/* Weston の選択が変わった (か、変わった後で子の窓にフォーカスが来た) */
static void pc_selection(void *data, struct ydk_nest_clipboard_v1 *c, uint32_t serial)
{
	if (C.dev && parent_mimes.n) {
		struct ext_data_control_source_v1 *s = ext_data_control_manager_v1_create_data_source(C.dcm);
		ext_data_control_source_v1_add_listener(s, &cs_listener, (void *)(uintptr_t)serial);
		for (int i = 0; i < parent_mimes.n; i++)
			ext_data_control_source_v1_offer(s, parent_mimes.m[i]);
		ext_data_control_source_v1_offer(s, NEST_MIME);
		ext_data_control_device_v1_set_selection(C.dev, s);
	}
	mimes_clear(&parent_mimes);
}

/* 子の中でコピーしたものが、外で貼り付けられた */
static void pc_send(void *data, struct ydk_nest_clipboard_v1 *c, uint32_t serial, const char *mime, int32_t fd)
{
	if (C.dev && cur_offer && cur_offer->serial == serial)
		ext_data_control_offer_v1_receive(cur_offer->o, mime, fd);
	close(fd);
}

static const struct ydk_nest_clipboard_v1_listener pc_listener = {pc_offer, pc_selection, pc_send};

/* 子の側と Weston の側をつなぐ (どちらかに口が無ければつながない) */
static void connect_clipboard(void)
{
	if (!C.dcm || !C.seat) {
		LOG("子のコンポジタに ext-data-control-v1 がありません。クリップボードはつなぎません\n");
		return;
	}
	if (ydk_nest_v1_get_version(P.nest) < YDK_NEST_V1_GET_CLIPBOARD_SINCE_VERSION) {
		LOG("Weston が古く、クリップボードの中継 (ydk_nest_v1 の版 2) がありません。クリップボードはつなぎません\n");
		return;
	}
	C.dev = ext_data_control_manager_v1_get_data_device(C.dcm, C.seat);
	ext_data_control_device_v1_add_listener(C.dev, &dev_listener, NULL);
	if (wl_display_roundtrip(C.d) < 0 || !C.dev)
		return;
	P.clip = ydk_nest_v1_get_clipboard(P.nest, P.seat);
	ydk_nest_clipboard_v1_add_listener(P.clip, &pc_listener, NULL);
	LOG("クリップボードをつなぎました\n");
}

/* --- 起動と回し ------------------------------------------------------------------------------------------- */

static pid_t child_pid;

/* 子は自分のプロセスグループの長にする。セッションの Exec が見張り役 (Arch の start-hyprland) のとき、コンポジタは
 * その子なので、グループごとに送る */
static void signal_child(int sig)
{
	if (child_pid > 0 && kill(-child_pid, sig) < 0)
		kill(child_pid, sig);
}

/* ユーザーが子の窓を閉じた (Windows の枠の閉じるボタン)。子のコンポジタは出力が無くなっても動き続けるので終わらせる */
static void nest_closed(void *data, struct ydk_nest_v1 *nest)
{
	LOG("ウィンドウが閉じられたので、子のコンポジタを終わらせます\n");
	signal_child(SIGTERM);
}

static const struct ydk_nest_v1_listener nest_listener = {nest_closed};

static int child_status(int st)
{
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

static void forward_signal(int sig)
{
	signal_child(sig);
}

/* Weston につなぎ、子の窓に枠を付けてもらう (ime なら日本語入力も)。quiet なら失敗をログに出さない (--x11 のやり直し) */
static bool connect_parent(const char *name, bool ime, bool quiet)
{
	P.d = wl_display_connect(name);
	if (!P.d) {
		LOG("Weston (%s) につなげません\n", name ? name : "WAYLAND_DISPLAY");
		return false;
	}
	struct wl_registry *r = wl_display_get_registry(P.d);
	wl_registry_add_listener(r, &parent_reg, NULL);
	wl_display_roundtrip(P.d);
	if (!P.nest || !P.seat) {
		LOG("Weston に ydk_nest_v1 がありません (win32-rail でないか、古い Weston)。日本語入力とウィンドウの枠はつなぎません\n");
		return false;
	}
	ydk_nest_v1_add_listener(P.nest, &nest_listener, NULL);
	ydk_nest_v1_set_frame(P.nest);
	if (ime) {
		P.input = ydk_nest_v1_get_input(P.nest, P.seat);
		ydk_ime_input_v1_add_listener(P.input, &input_listener, NULL);
	}
	if (wl_display_roundtrip(P.d) < 0) {
		if (!quiet)
			LOG("Weston が子のコンポジタを見つけられません (ydk_nest_v1)\n");
		return false;
	}
	return true;
}

/* libwayland のログ (プロトコルのエラーなど)。--x11 のやり直しの間は、子がまだつないでいないための set_frame のエラーを出さない */
static bool wl_log_quiet;

static void wl_log_handler(const char *fmt, va_list ap)
{
	if (!wl_log_quiet)
		vfprintf(stderr, fmt, ap);
}

/* 子がまだ Weston につないでいない (set_frame がエラーになった) ときのために、つなぎ直せるようにする */
static void disconnect_parent(void)
{
	if (P.d)
		wl_display_disconnect(P.d);
	memset(&P, 0, sizeof P);
}

/*
 * 子 (かその子孫) が Weston につなぐまで set_frame をやり直す (30 秒まで。つなぐ前に頼むと Weston がエラーで切る)。
 * rootful の Xwayland はソケットを作らず、Plasma は kwin_wayland_wrapper が先にソケットを作って KWin が後から
 * Weston につなぐ。1 は付いた、0 は付かない、-1 は子が先に終わった (*st に終わり方)
 */
static int frame_parent(const char *pname, bool ime, int *st)
{
	for (int i = 0; i < 300; i++) {
		if (waitpid(child_pid, st, WNOHANG) == child_pid)
			return -1;
		wl_log_quiet = true;
		bool ok = connect_parent(pname, ime, true);
		wl_log_quiet = false;
		if (ok)
			return 1;
		bool no_nest = P.d && !P.nest;
		disconnect_parent();
		if (no_nest)
			return 0; /* ydk_nest_v1 が無い Weston (ログは connect_parent が出した) */
		usleep(100000);
	}
	return 0;
}

static bool connect_child(const char *name)
{
	C.d = wl_display_connect(name);
	if (!C.d)
		return false;
	struct wl_registry *r = wl_display_get_registry(C.d);
	wl_registry_add_listener(r, &child_reg, NULL);
	wl_display_roundtrip(C.d);
	connect_clipboard();
	if (!C.mgr || !C.seat) {
		LOG("子のコンポジタに input-method-v2 がありません。日本語入力はつなぎません\n");
		return true;
	}
	C.available = true;
	C.im = zwp_input_method_manager_v2_get_input_method(C.mgr, C.seat);
	zwp_input_method_v2_add_listener(C.im, &im_listener, NULL);
	wl_display_roundtrip(C.d);
	return true;
}

static bool dispatch(struct wl_display *d, short revents)
{
	if (revents & (POLLERR | POLLHUP))
		return false;
	if ((revents & POLLIN) && wl_display_dispatch(d) < 0)
		return false;
	wl_display_dispatch_pending(d);
	wl_display_flush(d);
	return true;
}

int main(int argc, char **argv)
{
	int ai = 1;
	bool mesa = true, x11 = false;
	for (; ai < argc; ai++) {
		if (!strcmp(argv[ai], "--no-mesa"))
			mesa = false;
		else if (!strcmp(argv[ai], "--x11"))
			x11 = true, mesa = false;
		else
			break;
	}
	if (ai < argc && !strcmp(argv[ai], "--"))
		ai++;
	char *def[] = {"Hyprland", NULL};
	char **cmd = ai < argc ? argv + ai : def;
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt) {
		LOG("XDG_RUNTIME_DIR がありません\n");
		return 1;
	}
	const char *parent_name = getenv("WAYLAND_DISPLAY");
	char pname[64];
	snprintf(pname, sizeof pname, "%s", parent_name ? parent_name : "wayland-0");
	if (mesa && setup_mesa(rt))
		setup_gpu(pname);
	/* つながらないものは数えない: 前のコンポジタ (sway など) が終わるときに残したソケットで、次のコンポジタが同じ名前を使う */
	char all[MAX_SOCK][64];
	int nall;
	list_sockets(rt, all, &nall);
	for (int i = 0; i < nall; i++)
		if (can_connect(rt, all[i]))
			snprintf(before[nbefore++], sizeof before[0], "%s", all[i]);

	child_pid = fork();
	if (child_pid < 0) {
		LOG("fork できません (%s)\n", strerror(errno));
		return 1;
	}
	if (child_pid == 0) {
		setpgid(0, 0);
		execvp(cmd[0], cmd);
		LOG("%s を起動できません (%s)\n", cmd[0], strerror(errno));
		_exit(127);
	}
	setpgid(child_pid, child_pid); /* 子と同じ (どちらが先に動いても、送る前にグループができている) */
	signal(SIGINT, forward_signal);
	signal(SIGTERM, forward_signal);
	signal(SIGHUP, forward_signal);

	bool bridge = false, framed = false;
	wl_log_set_handler_client(wl_log_handler);
	int cst = 0;
	if (x11) {
		/* --x11: 子は rootful の Xwayland (ydk-start-session)。日本語入力はつながない (X のアプリには届かない) */
		int r = frame_parent(pname, false, &cst);
		if (r < 0)
			return child_status(cst);
		framed = r > 0;
		LOG("%s (pid %d) の窓に Windows の枠を%s\n", cmd[0], (int)child_pid, framed ? "付けました" : "付けられません");
	} else {
		/* 子のソケットが現れるまで (30 秒まで) */
		char cname[64] = "";
		for (int i = 0; i < 300 && !cname[0]; i++) {
			if (waitpid(child_pid, &cst, WNOHANG) == child_pid)
				return child_status(cst);
			if (!new_socket(rt, cname, sizeof cname))
				usleep(100000);
		}
		if (cname[0]) {
			int r = frame_parent(pname, true, &cst);
			if (r < 0)
				return child_status(cst);
			framed = r > 0;
			if (!framed)
				LOG("Weston が子のコンポジタを見つけられません (ydk_nest_v1)\n");
		}
		bridge = framed && connect_child(cname);
		if (cname[0])
			LOG("%s (pid %d) の %s に%sつなぎました\n", cmd[0], (int)child_pid, cname, bridge && C.im ? "日本語入力を " : "");
		else
			LOG("%s の Wayland のソケットが見つかりません。日本語入力はつなぎません\n", cmd[0]);
	}

	for (;;) {
		int st;
		if (waitpid(child_pid, &st, WNOHANG) == child_pid)
			return child_status(st);
		struct pollfd fds[2];
		int n = 0;
		if (framed) {
			wl_display_flush(P.d);
			fds[n++] = (struct pollfd){.fd = wl_display_get_fd(P.d), .events = POLLIN};
		}
		if (bridge) {
			wl_display_flush(C.d);
			fds[n++] = (struct pollfd){.fd = wl_display_get_fd(C.d), .events = POLLIN};
		}
		int r = poll(fds, (nfds_t)n, 500);
		if (r < 0 && errno != EINTR)
			break;
		if (r > 0 && ((framed && !dispatch(P.d, fds[0].revents)) || (bridge && !dispatch(C.d, fds[1].revents)))) {
			/* どちらかが切れた (子のコンポジタが終わるところ)。子を待つだけにする */
			bridge = framed = false;
		}
	}
	int st;
	waitpid(child_pid, &st, 0);
	return child_status(st);
}
