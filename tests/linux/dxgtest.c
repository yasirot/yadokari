// SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
/*
 * /dev/dxg (WSL2 の dxgkrnl の口) の試験 (Phase 4-3)。WSL2 でも yadokari (src/runtime/dxg.c) でも動く。
 * アダプターを列挙し、名前を読み、開いてデバイスと同期オブジェクトを作って消す。
 * 構造体は WSL2 のカーネルの include/uapi/misc/d3dkmthk.h から必要なものだけコピーした。
 * そのファイルは Copyright (c) 2019, Microsoft Corporation で、GPL-2.0 WITH Linux-syscall-note。
 * 写した部分があるので、このファイルも同じライセンスにする (NOTICE.md)。
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <errno.h>
#include <wchar.h>

struct luid {
	uint32_t a, b;
};
struct adapterinfo {
	uint32_t handle;
	struct luid luid;
	uint32_t num_sources, present_move_regions_preferred;
};
struct enumadapters3 {
	uint64_t filter;
	uint32_t count, reserved;
	uint64_t adapters;
};
struct queryadapterinfo {
	uint32_t adapter, type;
	uint64_t data;
	uint32_t size;
};
struct closeadapter {
	uint32_t handle;
};
struct createdevice {
	uint32_t adapter, reserved3, flags, device;
	uint64_t cmdbuf;
	uint32_t cmdbuf_size, reserved;
	uint64_t alloc_list;
	uint32_t alloc_list_size, reserved1;
	uint64_t patch_list;
	uint32_t patch_list_size, reserved2;
};
struct destroydevice {
	uint32_t device;
};
/* d3dkmt_createsynchronizationobject2 { device; reserved; struct d3dddi_synchronizationobjectinfo2 info; handle } */
struct createsync2 {
	uint32_t device, reserved;
	uint32_t type, flags;  /* D3DDDI_MONITORED_FENCE = 5 */
	uint64_t initial_value; /* monitored_fence: initial_fence_value, fence_cpu_va, fence_gpu_va, engine_affinity */
	uint64_t cpu_va, gpu_va;
	uint32_t engine_affinity, pad;
	uint64_t pad2[2];
	uint32_t shared_handle, pad3;
	uint32_t handle, pad4;
};
struct destroysync {
	uint32_t handle;
};

#define G 0x47
#define ENUMADAPTERS3 _IOWR(G, 0x3e, struct enumadapters3)
#define QUERYADAPTERINFO _IOWR(G, 0x09, struct queryadapterinfo)
#define CLOSEADAPTER _IOWR(G, 0x15, struct closeadapter)
#define CREATEDEVICE _IOWR(G, 0x02, struct createdevice)
#define DESTROYDEVICE _IOWR(G, 0x19, struct destroydevice)

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	fflush(stdout);
	if (!ok)
		fails++;
}

/* Windows の WCHAR (UTF-16) の文字列を ASCII にして表示する (名前は ASCII のはず) */
static void put_w16(const uint16_t *s, int n)
{
	for (int i = 0; i < n && s[i]; i++)
		putchar(s[i] < 128 ? (char)s[i] : '?');
}

static int run(void)
{
	int fd = open("/dev/dxg", O_RDWR | O_CLOEXEC);
	check(fd >= 0, "open(/dev/dxg)");
	if (fd < 0)
		return 1;
	struct adapterinfo ad[16];
	memset(ad, 0, sizeof ad);
	struct enumadapters3 e = {0, 16, 0, (uint64_t)(uintptr_t)ad};
	int r = ioctl(fd, ENUMADAPTERS3, &e);
	if (r != 0)
		perror("ENUMADAPTERS3");
	check(r == 0 && e.count > 0, "LX_DXENUMADAPTERS3: アダプターがある");
	for (uint32_t i = 0; r == 0 && i < e.count; i++) {
		/* KMTQAITYPE_ADAPTERREGISTRYINFO (8): AdapterString、BiosString、DacType、ChipType (各 WCHAR[260]) */
		static uint16_t reg[4 * 260];
		memset(reg, 0, sizeof reg);
		struct queryadapterinfo q = {ad[i].handle, 8, (uint64_t)(uintptr_t)reg, sizeof reg};
		int qr = ioctl(fd, QUERYADAPTERINFO, &q);
		printf("     adapter %u: handle 0x%x luid %08x:%08x sources %u name \"", i, ad[i].handle, ad[i].luid.b,
		       ad[i].luid.a, ad[i].num_sources);
		if (qr == 0)
			put_w16(reg, 260);
		printf("\" (query %d)\n", qr);
	}
	if (r == 0 && e.count > 0) {
		struct createdevice cd;
		memset(&cd, 0, sizeof cd);
		cd.adapter = ad[0].handle;
		r = ioctl(fd, CREATEDEVICE, &cd);
		check(r == 0 && cd.device, "LX_DXCREATEDEVICE");
		if (r == 0) {
			struct destroydevice dd = {cd.device};
			check(ioctl(fd, DESTROYDEVICE, &dd) == 0, "LX_DXDESTROYDEVICE");
		}
		for (uint32_t i = 0; i < e.count; i++) {
			struct closeadapter c = {ad[i].handle};
			ioctl(fd, CLOSEADAPTER, &c);
		}
	}
	close(fd);
	printf("%s: %d 件失敗\n", fails ? "FAIL" : "ok", fails);
	fflush(stdout); /* fork の子は _exit で終わる */
	return fails != 0;
}

static void *run_thread(void *arg)
{
	(void)arg;
	return (void *)(intptr_t)run();
}

/* 子を fork して (exec しない)、子で run() を 1 回、新しいスレッドで 1 回動かす。depth が 2 なら孫でも */
static int in_child(int depth)
{
	fflush(stdout);
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		fails = 0;
		printf("--- %s\n", depth == 2 ? "子" : "孫か最後の子");
		int r = run();
		pthread_t t;
		void *tr = (void *)1;
		if (pthread_create(&t, NULL, run_thread, NULL) == 0)
			pthread_join(t, &tr);
		r |= tr != NULL;
		if (depth > 1)
			r |= in_child(depth - 1);
		_exit(r);
	}
	int st = 0;
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st)) {
		printf("FAIL fork の子が終わらない (status 0x%x)\n", st);
		return 1;
	}
	return WEXITSTATUS(st);
}

/*
 * dxgtest fork: 親は /dev/dxg を使わず、fork した子と孫 (exec しない) で試す。yadokari では fork の子は起動の間の
 * なりすましを通らない
 * dxgtest fork2: 親が先に使ってから、子と孫で試し、親でもう一度試す (Windows の側の GUI のスレッドの状態が子に写る)
 */
int main(int argc, char **argv)
{
	if (argc < 2 || strncmp(argv[1], "fork", 4))
		return run();
	int used = !strcmp(argv[1], "fork2"), r = 0;
	if (used)
		r |= run();
	r |= in_child(2);
	if (used)
		r |= run();
	printf("%s: dxgtest %s\n", r ? "FAIL" : "ok", argv[1]);
	return r;
}
