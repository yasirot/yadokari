/*
 * ydk-nest: 入れ子の Wayland のコンポジタ (Hyprland など) を、win32-rail の Weston の窓 1 枚の中で動かす。
 * internal/usage.md の「dmabuf と Hyprland」
 *
 *   ydk-nest [--no-mesa] [コマンド [引数...]]     (省くと Hyprland)
 *
 * - GPU: /opt/ydk-mesa (ydk-nest と同じ所の Mesa) を使う環境変数を付けて、コマンドを子として起動する
 *   (d3d12 の共有テクスチャを dmabuf として渡す。patches/mesa-ydk/0004)。--no-mesa なら付けない
 * - 日本語入力: 子のコンポジタは Weston の text-input-v3 を使わないので、Windows の IME が付かない。ydk-nest が
 *   子の中で input-method-v2 の IME になり、Weston の ydk_nest_v1 (yadokari だけのプロトコル) で受けた Windows の
 *   IME の変換中と確定の文字を、子の中のアプリの入力欄に渡す。Weston は ydk-nest の子のプロセスの窓だけに付ける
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
#include "input-method-unstable-v2-client-protocol.h"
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

static void setup_mesa(const char *rt)
{
	char m[PATH_MAX], lib[PATH_MAX + 32], v[PATH_MAX * 2], json[PATH_MAX];
	if (!find_mesa(m, sizeof m)) {
		LOG("ydk-mesa が見つかりません。GPU の dmabuf は使いません\n");
		return;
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
	LOG("GPU の dmabuf に %s を使います\n", m);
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
};

static struct parent P;
static struct child C;

static void parent_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, ydk_nest_v1_interface.name))
		P.nest = wl_registry_bind(r, name, &ydk_nest_v1_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name) && !P.seat)
		P.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}

static void child_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, zwp_input_method_manager_v2_interface.name))
		C.mgr = wl_registry_bind(r, name, &zwp_input_method_manager_v2_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name) && !C.seat)
		C.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
}

static void global_remove(void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener parent_reg = {parent_global, global_remove};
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

/* --- 起動と回し ------------------------------------------------------------------------------------------- */

static pid_t child_pid;

/* ユーザーが子の窓を閉じた (Windows の枠の閉じるボタン)。子のコンポジタは出力が無くなっても動き続けるので終わらせる */
static void nest_closed(void *data, struct ydk_nest_v1 *nest)
{
	LOG("ウィンドウが閉じられたので、子のコンポジタを終わらせます\n");
	if (child_pid > 0)
		kill(child_pid, SIGTERM);
}

static const struct ydk_nest_v1_listener nest_listener = {nest_closed};

static int child_status(int st)
{
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

static void forward_signal(int sig)
{
	if (child_pid > 0)
		kill(child_pid, sig);
}

static bool connect_parent(const char *name)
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
	P.input = ydk_nest_v1_get_input(P.nest, P.seat);
	ydk_ime_input_v1_add_listener(P.input, &input_listener, NULL);
	if (wl_display_roundtrip(P.d) < 0) {
		LOG("Weston が子のコンポジタを見つけられません (ydk_nest_v1)\n");
		return false;
	}
	return true;
}

static bool connect_child(const char *name)
{
	C.d = wl_display_connect(name);
	if (!C.d)
		return false;
	struct wl_registry *r = wl_display_get_registry(C.d);
	wl_registry_add_listener(r, &child_reg, NULL);
	wl_display_roundtrip(C.d);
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
	bool mesa = true;
	if (ai < argc && !strcmp(argv[ai], "--no-mesa"))
		mesa = false, ai++;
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
	if (mesa)
		setup_mesa(rt);
	list_sockets(rt, before, &nbefore);

	child_pid = fork();
	if (child_pid < 0) {
		LOG("fork できません (%s)\n", strerror(errno));
		return 1;
	}
	if (child_pid == 0) {
		execvp(cmd[0], cmd);
		LOG("%s を起動できません (%s)\n", cmd[0], strerror(errno));
		_exit(127);
	}
	signal(SIGINT, forward_signal);
	signal(SIGTERM, forward_signal);
	signal(SIGHUP, forward_signal);

	/* 子のソケットが現れるまで (30 秒まで) */
	char cname[64] = "";
	for (int i = 0; i < 300 && !cname[0]; i++) {
		int st;
		if (waitpid(child_pid, &st, WNOHANG) == child_pid)
			return child_status(st);
		if (!new_socket(rt, cname, sizeof cname))
			usleep(100000);
	}
	bool bridge = cname[0] && connect_parent(pname) && connect_child(cname);
	if (cname[0])
		LOG("%s (pid %d) の %s に%sつなぎました\n", cmd[0], (int)child_pid, cname, bridge && C.im ? "日本語入力を " : "");
	else
		LOG("%s の Wayland のソケットが見つかりません。日本語入力はつなぎません\n", cmd[0]);

	for (;;) {
		int st;
		if (waitpid(child_pid, &st, WNOHANG) == child_pid)
			return child_status(st);
		struct pollfd fds[2];
		int n = 0;
		if (bridge) {
			wl_display_flush(P.d);
			wl_display_flush(C.d);
			fds[n++] = (struct pollfd){.fd = wl_display_get_fd(P.d), .events = POLLIN};
			fds[n++] = (struct pollfd){.fd = wl_display_get_fd(C.d), .events = POLLIN};
		}
		int r = poll(fds, (nfds_t)n, 500);
		if (r < 0 && errno != EINTR)
			break;
		if (bridge && r > 0 && (!dispatch(P.d, fds[0].revents) || !dispatch(C.d, fds[1].revents))) {
			/* どちらかが切れた (子のコンポジタが終わるところ)。子を待つだけにする */
			bridge = false;
		}
	}
	int st;
	waitpid(child_pid, &st, 0);
	return child_status(st);
}
