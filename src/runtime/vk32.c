/*
 * 32 ビットの Vulkan のブリッジの 64 ビットの側 (internal/vk32.md)。
 *
 * i386 のプログラムが読み込む ICD (tools/vk32/icd.c) は、コマンドごとに yadokari だけの syscall (VK32_NR) で
 * コマンドの番号と引数の並び (cdecl のスタック) の番地を渡してくる。ここで引数を 64 ビットの形に直し、
 * 64 ビットの Vulkan のドライバー (Windows の DLL。Mesa の dzn) を呼び、書き戻す。
 *
 * - 変換: 構造体の 32 ビットと 64 ビットの並びは tools/vk32/gen.py が vk.xml から作る表 (vk32_gen.h)。
 *   ポインタと size_t を広げ、64 ビットの値のアライメントを直し、pNext のチェーンをたどる。並びの同じ構造体の配列は
 *   ポインタを広げて渡すだけ。書き出す引数 (const でないポインタ) は、呼んだ後に 32 ビットの形に戻す
 * - ディスパッチできるハンドル (VkInstance、VkDevice、VkQueue、VkCommandBuffer など): ICD が初めに渡す領域
 *   (4GB より下) の 16 バイトの枠。先頭の 4 バイトはローダーのもの、+8 に 64 ビットの値。同じ 64 ビットの値には
 *   同じ枠を返す
 * - 呼ぶのは専用の Windows のスレッド (呼んだスレッドごとに 1 つ、スタックは 16MB)。ydkproc のスレッドの
 *   処理用のスタック (256KB) はドライバーのシェーダーのコンパイルには小さく、TEB のスタックの範囲も Linux の
 *   ものになっている
 * - vkMapMemory: ドライバーの写像は 4GB より上にあるので、4GB より下にコピーを作って渡す。コピーと
 *   ドライバーの写像は、キューに出すとき (vkQueueSubmit など) と vkFlushMappedMemoryRanges、vkUnmapMemory で
 *   コピーからドライバーへ、待ち (vkWaitForFences など) と vkInvalidateMappedMemoryRanges の後でドライバーから
 *   コピーへコピーする
 *   (試作。GPU とプログラムが同じメモリーを同時に書く使い方は合わない)
 * - 割り当てのコールバック (pAllocator) は渡さない (32 ビットの関数を呼べない)
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "runtime.h"

#ifdef YDK_NO_VK32
/* vk.xml が無くて表を作れなかったビルド (tools/build/build-progs.sh) */
i64 vk32_syscall(u32 id, u32 args, u32 retp)
{
	return -38;
}
#else

enum {
	VK32_K_SKIP = -1, VK32_K_COPY, VK32_K_DHANDLE, VK32_K_SIZE, VK32_K_PNEXT, VK32_K_PTR_RAW, VK32_K_PTR_STRUCT,
	VK32_K_PTR_STRS, VK32_K_PTR_DHANDLES, VK32_K_INLINE, VK32_K_UNSUP, VK32_K_PTR_SIZE,
};

struct vk32_member {
	int kind;
	u32 off32, off64, size32, size64;
	int a; /* 構造体の番号 (INLINE、PTR_STRUCT) */
	int b; /* INLINE は配列の数。ポインタは数を持つメンバーの添字 (-1 は 1 個、-2 は NUL で終わる、-3 は分からない) */
	int isconst;
};

struct vk32_struct {
	u32 size32, size64, first, n;
	int stype; /* -1 は sType の無いもの */
	int is_union;
	const char *name;
};

#define VK32_OUTS 16

struct vk32_out {
	int kind, sid;
	u32 p32, n, cntp;
	u8 *p64;
};

struct vk32_chunk {
	struct vk32_chunk *next;
};

struct vk32_call {
	void *fn;
	u8 *arena;
	size_t used, cap;
	struct vk32_chunk *extra; /* arena に入らなかったもの (呼んだ後に解放) */
	struct vk32_out outs[VK32_OUTS];
	int nout;
	void *map64; /* vkMapMemory がドライバーから受け取った番地 */
	u32 low, lowsize; /* vkAllocateMemory: 取り込ませる 4GB より下のメモリー (呼んだスレッドが確保したもの) */
	int low_used;     /* 取り込ませて確保できた */
	u64 nt;           /* vkCreateImage: VkNativeBufferANDROID のバッファの NT ハンドル (呼んだスレッドが取り出したもの) */
};

static u64 vk32_h64(u32 h);
static u32 vk32_u32_at(u32 p);
static u64 vk32_arg(struct vk32_call *k, int kind, int sid, int out, u32 p32, i64 cnt, u32 cntp);
static u64 vk32_hand_vkMapMemory(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkUnmapMemory(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkCreateDevice(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkAllocateMemory(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkCreateImage(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkDestroyImage(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkEnumerateDeviceExtensionProperties(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkGetSwapchainGrallocUsageANDROID(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkGetSwapchainGrallocUsage2ANDROID(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkAcquireImageANDROID(struct vk32_call *k, const u8 *a);
static u64 vk32_hand_vkQueueSignalReleaseImageANDROID(struct vk32_call *k, const u8 *a);
#include "vk32_gen.h"

#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_WHOLE_SIZE (~0ull)
#define ICD_LOADER_MAGIC 0x01CDC0DE

static SRWLOCK vk32_lock = SRWLOCK_INIT;

/* --- ドライバー ------------------------------------------------------------------------------ */
typedef void *(*gipa_fn)(u64 instance, const char *name);
static gipa_fn vk32_gipa;
static u64 vk32_instance; /* 最後に作った VkInstance (64 ビット)。コマンドの関数を引くのに使う */
static void *vk32_fns[VK32_NCMD];

static int vk32_load(void)
{
	if (vk32_gipa)
		return 1;
	/* YDK_VK32_ICD (Windows のパス) か、ydkproc と同じフォルダの waydroid\vk32\vulkan_dzn.dll。依存する DLL も同じフォルダから */
	char path[MAX_PATH * 2];
	DWORD n = GetEnvironmentVariableA("YDK_VK32_ICD", path, sizeof path);
	if (!n || n >= sizeof path) {
		n = GetModuleFileNameA(NULL, path, MAX_PATH);
		char *s = strrchr(path, '\\');
		if (!n || !s)
			return 0;
		strcpy(s + 1, "waydroid\\vk32\\vulkan_dzn.dll");
	}
	HMODULE m = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!m) {
		lkr_log("vk32: %s を読めません (%lu)", path, GetLastError());
		return 0;
	}
	typedef int (*neg_fn)(u32 *);
	neg_fn neg = (neg_fn)(void *)GetProcAddress(m, "vk_icdNegotiateLoaderICDInterfaceVersion");
	u32 ver = 5;
	if (neg)
		neg(&ver);
	vk32_gipa = (gipa_fn)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr");
	if (!vk32_gipa)
		lkr_log("vk32: %s に vk_icdGetInstanceProcAddr がありません", path);
	else if (lkr_verbose)
		lkr_log("vk32: %s (ICD の版 %u)", path, ver);
	return vk32_gipa != NULL;
}

static void *vk32_fn(unsigned id)
{
	void *f = vk32_fns[id];
	if (f)
		return f;
	u64 inst = __atomic_load_n(&vk32_instance, __ATOMIC_ACQUIRE);
	f = inst ? vk32_gipa(inst, vk32_cmd_names[id]) : NULL;
	if (!f)
		f = vk32_gipa(0, vk32_cmd_names[id]);
	if (f && inst)
		vk32_fns[id] = f;
	return f;
}

/* --- ディスパッチできるハンドル ---------------------------------------------------------------- */
static u32 pool32, pool_size, pool_used;
#define HMAP (1u << 16)
static u64 hkey[HMAP];
static u32 hval[HMAP];

static u64 vk32_h64(u32 h)
{
	return h ? *(volatile u64 *)(uintptr_t)(h + 8) : 0;
}

static u32 vk32_h32(u64 h)
{
	if (!h)
		return 0;
	u32 r = 0;
	AcquireSRWLockExclusive(&vk32_lock);
	u32 i = (u32)((h >> 4) * 0x9e3779b97f4a7c15ull >> 48) & (HMAP - 1);
	for (u32 tries = 0; tries < HMAP; tries++, i = (i + 1) & (HMAP - 1)) {
		if (hkey[i] == h) {
			r = hval[i];
			break;
		}
		if (!hkey[i]) {
			if (pool_used + 16 > pool_size)
				break;
			r = pool32 + pool_used;
			pool_used += 16;
			*(u32 *)(uintptr_t)r = ICD_LOADER_MAGIC;
			*(u64 *)(uintptr_t)(r + 8) = h;
			hkey[i] = h;
			hval[i] = r;
			break;
		}
	}
	ReleaseSRWLockExclusive(&vk32_lock);
	if (!r)
		lkr_log("vk32: ハンドル用の領域が足りません");
	return r;
}

/* --- 変換 ------------------------------------------------------------------------------------ */
static void *vk32_alloc(struct vk32_call *k, size_t n)
{
	n = (n + 15) & ~(size_t)15;
	if (k->used + n <= k->cap) {
		void *p = k->arena + k->used;
		k->used += n;
		memset(p, 0, n);
		return p;
	}
	struct vk32_chunk *c = calloc(1, sizeof *c + n + 16);
	if (!c)
		return NULL;
	c->next = k->extra;
	k->extra = c;
	return (void *)(((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15);
}

static u32 vk32_u32_at(u32 p)
{
	return p ? *(volatile u32 *)(uintptr_t)p : 0;
}

static int stype_n;
static struct {
	int stype, sid;
} *stype_tab;

static int stype_cmp(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;
	return x < y ? -1 : x > y;
}

static int vk32_sid_of(int stype)
{
	int lo = 0, hi = stype_n - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (stype_tab[m].stype == stype)
			return stype_tab[m].sid;
		if (stype_tab[m].stype < stype)
			lo = m + 1;
		else
			hi = m - 1;
	}
	return -1;
}

static void warn_once(const char *what, const char *name)
{
	static char seen[64][192];
	static int nseen;
	char key[192];
	snprintf(key, sizeof key, "%s %s", what, name);
	AcquireSRWLockExclusive(&vk32_lock);
	for (int i = 0; i < nseen; i++)
		if (!strcmp(seen[i], key)) {
			ReleaseSRWLockExclusive(&vk32_lock);
			return;
		}
	if (nseen < 64)
		strcpy(seen[nseen++], key);
	ReleaseSRWLockExclusive(&vk32_lock);
	lkr_log("vk32: %s", key);
}

static void conv_in(struct vk32_call *k, int sid, const u8 *s32, u8 *s64, int out);
static int sid_wds = -1; /* VkWriteDescriptorSet */

static u64 chain_in(struct vk32_call *k, u32 p32, int out)
{
	while (p32) {
		int sid = vk32_sid_of(*(const int *)(uintptr_t)p32);
		if (sid >= 0) {
			u8 *n64 = vk32_alloc(k, vk32_structs[sid].size64);
			if (!n64)
				return 0;
			conv_in(k, sid, (const u8 *)(uintptr_t)p32, n64, out);
			return (u64)(uintptr_t)n64;
		}
		char st[32];
		snprintf(st, sizeof st, "%d", *(const int *)(uintptr_t)p32);
		warn_once("知らない sType を pNext から外します:", st);
		p32 = *(const u32 *)(uintptr_t)(p32 + 4);
	}
	return 0;
}

/* 構造体の中のポインタの指す数 (b は数を持つメンバーの添字) */
static u32 member_count(int sid, const u8 *s, int b, int abi64)
{
	if (b == -1)
		return 1;
	if (b < 0) {
		warn_once("数の分からないポインタ:", vk32_structs[sid].name);
		return 1;
	}
	const struct vk32_member *c = &vk32_members[vk32_structs[sid].first + b];
	return *(const u32 *)(s + (abi64 ? c->off64 : c->off32));
}

/* 32 ビットの配列 p32 (n 個) を 64 ビットにした番地。kind はポインタの種類 */
static u64 ptr_in(struct vk32_call *k, int kind, int sid, u32 p32, u32 n, int out)
{
	if (!p32)
		return 0;
	switch (kind) {
	case VK32_K_PTR_RAW:
		return p32;
	case VK32_K_PTR_STRUCT: {
		const struct vk32_struct *st = &vk32_structs[sid];
		u8 *p = vk32_alloc(k, (size_t)st->size64 * (n ? n : 1));
		if (!p)
			return 0;
		for (u32 i = 0; i < n; i++)
			conv_in(k, sid, (const u8 *)(uintptr_t)p32 + (size_t)i * st->size32, p + (size_t)i * st->size64, out);
		return (u64)(uintptr_t)p;
	}
	case VK32_K_PTR_STRS:
	case VK32_K_PTR_SIZE:
	case VK32_K_PTR_DHANDLES: {
		u64 *p = vk32_alloc(k, 8 * (size_t)(n ? n : 1));
		if (!p)
			return 0;
		const u32 *s = (const u32 *)(uintptr_t)p32;
		if (kind == VK32_K_PTR_DHANDLES) {
			if (!out)
				for (u32 i = 0; i < n; i++)
					p[i] = vk32_h64(s[i]);
		} else {
			for (u32 i = 0; i < n; i++)
				p[i] = s[i];
		}
		return (u64)(uintptr_t)p;
	}
	}
	return p32;
}

static void conv_in(struct vk32_call *k, int sid, const u8 *s32, u8 *s64, int out)
{
	const struct vk32_struct *st = &vk32_structs[sid];
	if (st->is_union) {
		/* 共用体: 中身は並びの同じもの (VkClearValue など) としてコピーする */
		memcpy(s64, s32, st->size32 < st->size64 ? st->size32 : st->size64);
		return;
	}
	/* VkWriteDescriptorSet: pImageInfo、pBufferInfo、pTexelBufferView のうち descriptorType で使わないものは無視される
	 * (ゴミのままのプログラムがある) ので読まない。メンバーの並びは vk.xml の順 (6 が descriptorType、7〜9 がポインタ) */
	unsigned skip = 0;
	if (sid == sid_wds) {
		u32 t = *(const u32 *)(s32 + vk32_members[st->first + 6].off32);
		skip = t <= 3 || t == 10 ? 3u << 8 : t <= 5 ? 3u << 7 : t <= 9 ? 5u << 7 : 7u << 7;
	}
	for (u32 i = 0; i < st->n; i++) {
		const struct vk32_member *m = &vk32_members[st->first + i];
		const u8 *f32 = s32 + m->off32;
		u8 *f64 = s64 + m->off64;
		if (skip & (1u << i))
			continue; /* s64 は 0 で埋めてある */
		switch (m->kind) {
		case VK32_K_COPY:
			memcpy(f64, f32, m->size32);
			break;
		case VK32_K_DHANDLE:
			for (u32 j = 0; j < m->size32 / 4; j++)
				((u64 *)f64)[j] = vk32_h64(((const u32 *)f32)[j]);
			break;
		case VK32_K_SIZE:
			for (u32 j = 0; j < m->size32 / 4; j++)
				((u64 *)f64)[j] = ((const u32 *)f32)[j];
			break;
		case VK32_K_PNEXT:
			*(u64 *)f64 = chain_in(k, *(const u32 *)f32, out);
			break;
		case VK32_K_PTR_RAW:
			*(u64 *)f64 = *(const u32 *)f32;
			break;
		case VK32_K_PTR_STRUCT:
		case VK32_K_PTR_STRS:
		case VK32_K_PTR_DHANDLES:
		case VK32_K_PTR_SIZE: {
			u32 p = *(const u32 *)f32;
			*(u64 *)f64 = p ? ptr_in(k, m->kind, m->a, p, member_count(sid, s32, m->b, 0), out && !m->isconst) : 0;
			break;
		}
		case VK32_K_INLINE: {
			const struct vk32_struct *e = &vk32_structs[m->a];
			for (int j = 0; j < m->b; j++)
				conv_in(k, m->a, f32 + (size_t)j * e->size32, f64 + (size_t)j * e->size64, out);
			break;
		}
		case VK32_K_UNSUP:
			for (u32 j = 0; j < m->size32; j++)
				if (f32[j]) {
					warn_once("扱えないメンバーを 0 にします:", st->name);
					break;
				}
			break;
		}
	}
}

static void conv_out(struct vk32_call *k, int sid, u8 *s32, const u8 *s64);

static void chain_out(struct vk32_call *k, u32 p32, const u8 *p64)
{
	while (p32 && p64) {
		int sid = vk32_sid_of(*(const int *)(uintptr_t)p32);
		if (sid < 0) {
			p32 = *(const u32 *)(uintptr_t)(p32 + 4);
			continue;
		}
		conv_out(k, sid, (u8 *)(uintptr_t)p32, p64); /* 中の pNext は conv_out がたどる */
		return;
	}
}

static void ptr_out(struct vk32_call *k, int kind, int sid, u32 p32, const u8 *p64, u32 n)
{
	if (!p32 || !p64)
		return;
	if (kind == VK32_K_PTR_STRUCT) {
		const struct vk32_struct *st = &vk32_structs[sid];
		for (u32 i = 0; i < n; i++)
			conv_out(k, sid, (u8 *)(uintptr_t)p32 + (size_t)i * st->size32, p64 + (size_t)i * st->size64);
	} else if (kind == VK32_K_PTR_DHANDLES) {
		for (u32 i = 0; i < n; i++)
			((u32 *)(uintptr_t)p32)[i] = vk32_h32(((const u64 *)p64)[i]);
	} else if (kind == VK32_K_PTR_SIZE) {
		for (u32 i = 0; i < n; i++)
			((u32 *)(uintptr_t)p32)[i] = (u32)((const u64 *)p64)[i];
	}
}

static void conv_out(struct vk32_call *k, int sid, u8 *s32, const u8 *s64)
{
	const struct vk32_struct *st = &vk32_structs[sid];
	if (st->is_union) {
		memcpy(s32, s64, st->size32 < st->size64 ? st->size32 : st->size64);
		return;
	}
	/* 先に、書き出す先のポインタ (数は呼ぶ前の 32 ビットの値と、ドライバーが書いた値の小さい方) */
	for (u32 i = 0; i < st->n; i++) {
		const struct vk32_member *m = &vk32_members[st->first + i];
		if (m->isconst || (m->kind != VK32_K_PTR_STRUCT && m->kind != VK32_K_PTR_DHANDLES && m->kind != VK32_K_PTR_SIZE))
			continue;
		u32 n32 = member_count(sid, s32, m->b, 0), n64 = member_count(sid, s64, m->b, 1);
		ptr_out(k, m->kind, m->a, *(const u32 *)(s32 + m->off32), (const u8 *)(uintptr_t) * (const u64 *)(s64 + m->off64),
			n32 < n64 ? n32 : n64);
	}
	for (u32 i = 0; i < st->n; i++) {
		const struct vk32_member *m = &vk32_members[st->first + i];
		u8 *f32 = s32 + m->off32;
		const u8 *f64 = s64 + m->off64;
		switch (m->kind) {
		case VK32_K_COPY:
			memcpy(f32, f64, m->size32);
			break;
		case VK32_K_DHANDLE:
			for (u32 j = 0; j < m->size32 / 4; j++)
				((u32 *)f32)[j] = vk32_h32(((const u64 *)f64)[j]);
			break;
		case VK32_K_SIZE:
			for (u32 j = 0; j < m->size32 / 4; j++)
				((u32 *)f32)[j] = (u32)((const u64 *)f64)[j];
			break;
		case VK32_K_PNEXT:
			chain_out(k, *(const u32 *)f32, (const u8 *)(uintptr_t) * (const u64 *)f64);
			break;
		case VK32_K_INLINE: {
			const struct vk32_struct *e = &vk32_structs[m->a];
			for (int j = 0; j < m->b; j++)
				conv_out(k, m->a, f32 + (size_t)j * e->size32, f64 + (size_t)j * e->size64);
			break;
		}
		}
	}
}

/* コマンドの引数のポインタ (gen.py の作る呼び出しから)。cntp は数の入った 32 ビットの番地 (書き出す配列の数) */
static u64 vk32_arg(struct vk32_call *k, int kind, int sid, int out, u32 p32, i64 cnt, u32 cntp)
{
	if (!p32)
		return 0;
	u32 n;
	if (cntp)
		n = vk32_u32_at(cntp);
	else if (cnt >= 0)
		n = (u32)cnt;
	else {
		if (cnt == -3 && kind != VK32_K_PTR_RAW)
			warn_once("数の分からない引数:", sid >= 0 ? vk32_structs[sid].name : "?");
		n = 1;
	}
	if (kind == VK32_K_PTR_RAW || kind == VK32_K_UNSUP || kind == VK32_K_PTR_STRS)
		return kind == VK32_K_PTR_STRS ? ptr_in(k, kind, sid, p32, n, 0) : p32;
	u64 p64 = ptr_in(k, kind, sid, p32, n, out);
	if (out && p64 && k->nout < VK32_OUTS)
		k->outs[k->nout++] = (struct vk32_out){kind, sid, p32, n, cntp, (u8 *)(uintptr_t)p64};
	return p64;
}

static void vk32_write_back(struct vk32_call *k)
{
	for (int i = 0; i < k->nout; i++) {
		struct vk32_out *o = &k->outs[i];
		u32 n = o->n;
		if (o->cntp) {
			u32 c = vk32_u32_at(o->cntp);
			if (c < n)
				n = c;
		}
		ptr_out(k, o->kind, o->sid, o->p32, o->p64, n);
	}
}

/* --- ホストから見えるメモリー ------------------------------------------------------------------ */
/*
 * ドライバーが VK_EXT_external_memory_host を持つときは、ホストから見える (HOST_VISIBLE) メモリーを 4GB より下に確保して
 * 取り込ませる (dzn は ID3D12Device13::OpenExistingHeapFromAddress1。exp/vk32/hostptr.c)。vkMapMemory はその番地を
 * そのまま返すので、コピーも写し合いも要らない。取り込めないとき (拡張が無い、pNext に専用の割り当てなどがある、
 * ドライバーが断った) は、ドライバーのメモリーを 4GB より下のコピーで見せる (下の shadow)
 */
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT 0x2
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT 0x80
#define VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT 1000178000
#define VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT 1000178001
#define HOST_IMPORT_ALIGN 0x10000 /* minImportedHostPointerAlignment (dzn は 64KB。下で確かめる) */

struct vk32_dev {
	struct vk32_dev *next;
	u64 dev;
	u32 ntypes, flags[32]; /* メモリーの型の propertyFlags */
	void *hpp;              /* vkGetMemoryHostPointerPropertiesEXT (無ければ NULL) */
};
static struct vk32_dev *devs;

static struct vk32_dev *dev_find(u64 dev)
{
	for (struct vk32_dev *d = devs; d; d = d->next)
		if (d->dev == dev)
			return d;
	return NULL;
}

struct vk32_mem {
	struct vk32_mem *next;
	u64 mem, size; /* VkDeviceMemory と allocationSize */
	u8 *p64;       /* ドライバーの写像 (コピーを作っていなければ NULL) */
	u32 shadow, len;
	u32 low, lowsize; /* 取り込ませた 4GB より下のメモリー (0 ならドライバーのメモリー) */
};
static struct vk32_mem *mems;

static struct vk32_mem *mem_find(u64 mem)
{
	for (struct vk32_mem *m = mems; m; m = m->next)
		if (m->mem == mem)
			return m;
	return NULL;
}

/* to64: コピーからドライバーの写像へ。でなければドライバーの写像からコピーへ */
static void mem_sync_all(int to64)
{
	AcquireSRWLockShared(&vk32_lock);
	for (struct vk32_mem *m = mems; m; m = m->next)
		if (m->p64 && m->shadow) {
			if (to64)
				memcpy(m->p64, (void *)(uintptr_t)m->shadow, m->len);
			else
				memcpy((void *)(uintptr_t)m->shadow, m->p64, m->len);
		}
	ReleaseSRWLockShared(&vk32_lock);
}

/* (device u32, memory u64, offset u64, size u64, flags u32, ppData u32) */
static u64 vk32_hand_vkMapMemory(struct vk32_call *k, const u8 *a)
{
	void *p = NULL;
	u64 r = (u32)((u64 (*)(u64, u64, u64, u64, u64, u64))k->fn)(vk32_h64(*(const u32 *)a), *(const u64 *)(a + 4),
								   *(const u64 *)(a + 12), *(const u64 *)(a + 20),
								   *(const u32 *)(a + 28), (u64)(uintptr_t)&p);
	k->map64 = p;
	return r;
}

/* (device u32, memory u64) */
static u64 vk32_hand_vkUnmapMemory(struct vk32_call *k, const u8 *a)
{
	((u64 (*)(u64, u64))k->fn)(vk32_h64(*(const u32 *)a), *(const u64 *)(a + 4));
	return 0;
}

/*
 * (physicalDevice u32, const VkDeviceCreateInfo *pCreateInfo, pAllocator, VkDevice *pDevice)。物理デバイスが
 * VK_EXT_external_memory_host を持てば、プログラムが頼んでいなくても有効にする (上の「ホストから見えるメモリー」)。
 * 64 ビットの VkDeviceCreateInfo: enabledExtensionCount は +48、ppEnabledExtensionNames は +56
 */
static u64 vk32_hand_vkCreateDevice(struct vk32_call *k, const u8 *a)
{
	u64 pdev = vk32_h64(*(const u32 *)a);
	u8 *ci = (u8 *)(uintptr_t)vk32_arg(k, VK32_K_PTR_STRUCT, VK32_SID_VkDeviceCreateInfo, 0, *(const u32 *)(a + 4), 1, 0);
	u64 pdev_out = vk32_arg(k, VK32_K_PTR_DHANDLES, 0, 1, *(const u32 *)(a + 12), 1, 0);
	static const char ext[] = "VK_EXT_external_memory_host";
	int have = 0, add = 0;
	typedef u64 (*enum_fn)(u64, u64, u64, u64);
	enum_fn en = (enum_fn)vk32_fn(VK32_ID_vkEnumerateDeviceExtensionProperties);
	u32 n = 0;
	if (ci && en && (u32)en(pdev, 0, (u64)(uintptr_t)&n, 0) == VK_SUCCESS && n) {
		u8 *props = vk32_alloc(k, (size_t)n * 260); /* VkExtensionProperties: char[256] と specVersion */
		if (props && (u32)en(pdev, 0, (u64)(uintptr_t)&n, (u64)(uintptr_t)props) == VK_SUCCESS)
			for (u32 i = 0; i < n; i++)
				if (!strcmp((const char *)props + (size_t)i * 260, ext))
					have = 1;
	}
	/* dzn の一覧に無い名前を外す: Android のローダーが VK_KHR_swapchain を替えた VK_ANDROID_native_buffer (ブリッジが扱う。
	 * 下の「Android の窓のバッファ」) と、ブリッジが一覧に足した中核の拡張の名前 (機能は Vulkan 1.2 の中核として dzn が持つ) */
	u32 dn = 0;
	u8 *dprops = NULL;
	if (ci && en && (u32)en(pdev, 0, (u64)(uintptr_t)&dn, 0) == VK_SUCCESS && dn &&
	    (dprops = vk32_alloc(k, (size_t)dn * 260)) && (u32)en(pdev, 0, (u64)(uintptr_t)&dn, (u64)(uintptr_t)dprops) != VK_SUCCESS)
		dprops = NULL;
	if (ci && dprops) {
		u32 cnt = *(u32 *)(ci + 48), m = 0;
		const u64 *names = (const u64 *)(uintptr_t) * (u64 *)(ci + 56);
		u64 *nn = cnt ? vk32_alloc(k, 8 * (size_t)cnt) : NULL;
		for (u32 i = 0; nn && i < cnt; i++) {
			int found = 0;
			for (u32 j = 0; j < dn && !found; j++)
				found = !strcmp((const char *)(uintptr_t)names[i], (const char *)dprops + (size_t)j * 260);
			if (found)
				nn[m++] = names[i];
		}
		if (nn && m != cnt) {
			*(u32 *)(ci + 48) = m;
			*(u64 *)(ci + 56) = (u64)(uintptr_t)nn;
		}
	}
	if (have) {
		u32 cnt = *(u32 *)(ci + 48);
		const u64 *names = (const u64 *)(uintptr_t) * (u64 *)(ci + 56);
		add = 1;
		for (u32 i = 0; i < cnt; i++)
			if (!strcmp((const char *)(uintptr_t)names[i], ext))
				add = 0;
		if (add) {
			u64 *nn = vk32_alloc(k, 8 * ((size_t)cnt + 1));
			if (!nn)
				return (u32)VK_ERROR_OUT_OF_HOST_MEMORY;
			for (u32 i = 0; i < cnt; i++)
				nn[i] = names[i];
			nn[cnt] = (u64)(uintptr_t)ext;
			*(u32 *)(ci + 48) = cnt + 1;
			*(u64 *)(ci + 56) = (u64)(uintptr_t)nn;
		}
	}
	u64 r = (u32)((u64 (*)(u64, u64, u64, u64))k->fn)(pdev, (u64)(uintptr_t)ci, 0, pdev_out);
	if ((u32)r != VK_SUCCESS) {
		u32 cnt = ci ? *(u32 *)(ci + 48) : 0;
		const u64 *names = ci ? (const u64 *)(uintptr_t) * (u64 *)(ci + 56) : NULL;
		lkr_log("vk32: vkCreateDevice が %d を返しました (拡張 %u 個)", (int)(u32)r, cnt);
		for (u32 i = 0; i < cnt; i++)
			lkr_log("vk32:   %s", (const char *)(uintptr_t)names[i]);
		return r;
	}
	struct vk32_dev *d = calloc(1, sizeof *d);
	if (!d)
		return r;
	d->dev = *(const u64 *)(uintptr_t)pdev_out;
	/* VkPhysicalDeviceMemoryProperties: memoryTypeCount、memoryTypes[32] ({propertyFlags, heapIndex})、ヒープ */
	u8 mp[600];
	memset(mp, 0, sizeof mp);
	void *gmp = vk32_fn(VK32_ID_vkGetPhysicalDeviceMemoryProperties);
	if (gmp)
		((u64 (*)(u64, u64))gmp)(pdev, (u64)(uintptr_t)mp);
	d->ntypes = *(u32 *)mp > 32 ? 32 : *(u32 *)mp;
	for (u32 i = 0; i < d->ntypes; i++)
		d->flags[i] = *(u32 *)(mp + 4 + 8 * i);
	if (have)
		d->hpp = vk32_gipa(__atomic_load_n(&vk32_instance, __ATOMIC_ACQUIRE), "vkGetMemoryHostPointerPropertiesEXT");
	lkr_log("vk32: デバイス %llx。ホストのメモリーの取り込み %s", (unsigned long long)d->dev,
			d->hpp ? (add ? "あり (有効にした)" : "あり") : "なし");
	AcquireSRWLockExclusive(&vk32_lock);
	d->next = devs;
	devs = d;
	ReleaseSRWLockExclusive(&vk32_lock);
	return r;
}

/*
 * (device u32, const VkMemoryAllocateInfo *pAllocateInfo, pAllocator, VkDeviceMemory *pMemory)。k->low があれば
 * (呼んだスレッドが確保した 4GB より下のメモリー) それを取り込ませる。型は、そのメモリーで使える型のうち、頼まれた型の
 * 性質を全部持つもの。64 ビットの VkMemoryAllocateInfo: pNext は +8、allocationSize は +16、memoryTypeIndex は +24
 */
static u64 vk32_hand_vkAllocateMemory(struct vk32_call *k, const u8 *a)
{
	u64 dev = vk32_h64(*(const u32 *)a);
	u8 *ai = (u8 *)(uintptr_t)vk32_arg(k, VK32_K_PTR_STRUCT, VK32_SID_VkMemoryAllocateInfo, 0, *(const u32 *)(a + 4), 1, 0);
	u64 out = *(const u32 *)(a + 12); /* VkDeviceMemory * (64 ビットの値なので 32 ビットの側にそのまま書かせる) */
	typedef u64 (*alloc_fn)(u64, u64, u64, u64);
	k->low_used = 0;
	if (k->low && ai) {
		AcquireSRWLockShared(&vk32_lock);
		struct vk32_dev *d = dev_find(dev);
		ReleaseSRWLockShared(&vk32_lock);
		u32 want = *(u32 *)(ai + 24);
		/* VkMemoryHostPointerPropertiesEXT: sType、pNext、memoryTypeBits (+16) */
		u8 hp[24];
		memset(hp, 0, sizeof hp);
		*(int *)hp = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
		if (d && d->hpp && want < d->ntypes &&
		    (u32)((u64 (*)(u64, u64, u64, u64))d->hpp)(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, k->low,
							      (u64)(uintptr_t)hp) == VK_SUCCESS) {
			u32 bits = *(u32 *)(hp + 16), type = 32;
			if (bits & (1u << want))
				type = want;
			for (u32 i = 0; type == 32 && i < d->ntypes; i++)
				if ((bits & (1u << i)) && (d->flags[i] & d->flags[want]) == d->flags[want])
					type = i;
			if (type < 32) {
				/* VkImportMemoryHostPointerInfoEXT: sType、pNext、handleType (+16)、pHostPointer (+24) */
				u8 imp[32];
				memset(imp, 0, sizeof imp);
				*(int *)imp = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
				*(u64 *)(imp + 8) = *(u64 *)(ai + 8);
				*(u32 *)(imp + 16) = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
				*(u64 *)(imp + 24) = k->low;
				u8 ai2[32];
				memcpy(ai2, ai, 32);
				*(u64 *)(ai2 + 8) = (u64)(uintptr_t)imp;
				*(u64 *)(ai2 + 16) = k->lowsize;
				*(u32 *)(ai2 + 24) = type;
				u64 r = (u32)((alloc_fn)k->fn)(dev, (u64)(uintptr_t)ai2, 0, out);
				if ((u32)r == VK_SUCCESS) {
					k->low_used = 1;
					return r;
				}
				warn_once("ホストのメモリーを取り込めないので、コピーで見せます:", "vkAllocateMemory");
			} else {
				warn_once("ホストのメモリーに合うメモリーの型が無いので、コピーで見せます:", "vkAllocateMemory");
			}
		} else if (d && d->hpp) {
			warn_once("ホストのメモリーを調べられない (vkGetMemoryHostPointerPropertiesEXT) ので、コピーで見せます:",
				  "vkAllocateMemory");
		}
	}
	return (u32)((alloc_fn)k->fn)(dev, (u64)(uintptr_t)ai, 0, out);
}

/*
 * vkAllocateMemory の前 (呼んだスレッドで): 取り込ませるなら 4GB より下のメモリーを確保して k->low に置く。取り込むのは、
 * 型がホストから見えて、pNext が無いとき (専用の割り当てや書き出しの指定があると、取り込みと組み合わせられない)
 */
static void alloc_low_prepare(struct vk32_call *k, const u8 *a)
{
	k->low = k->lowsize = 0;
	const u8 *ai = (const u8 *)(uintptr_t) * (const u32 *)(a + 4);
	if (!ai || *(const u32 *)(ai + 4) /* pNext */)
		return;
	u64 size = *(const u64 *)(ai + 8);
	u32 type = *(const u32 *)(ai + 16);
	AcquireSRWLockShared(&vk32_lock);
	struct vk32_dev *d = dev_find(vk32_h64(*(const u32 *)a));
	int ok = d && d->hpp && type < d->ntypes && (d->flags[type] & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
	ReleaseSRWLockShared(&vk32_lock);
	if (!ok || !size)
		return;
	size = (size + HOST_IMPORT_ALIGN - 1) & ~(u64)(HOST_IMPORT_ALIGN - 1);
	if (size >= 0x80000000ull)
		return;
	u32 p = ia32_mmap_anon((u32)size);
	if (p & (HOST_IMPORT_ALIGN - 1)) { /* mmap は 64KB の境界に置く (ia32_find_free) が、念のため */
		ia32_munmap_anon(p, (u32)size);
		p = 0;
	}
	k->low = p;
	k->lowsize = p ? (u32)size : 0;
}

/* --- Android の窓のバッファ (VK_ANDROID_native_buffer) ------------------------------------------- */
/*
 * Android の Vulkan のローダーは、VK_KHR_swapchain を自分で作り、ドライバーには VK_ANDROID_native_buffer で頼む
 * (frameworks/native/vulkan/libvulkan/swapchain.cpp)。dzn はこの拡張を持たないので、ここで足す:
 * - 拡張の一覧に VK_ANDROID_native_buffer を足す (vkEnumerateDeviceExtensionProperties)
 * - vkCreateImage の pNext の VkNativeBufferANDROID (gralloc のバッファ): その native_handle の fd は、64 ビットの側の
 *   Mesa の d3d12 が作った共有の D3D12 の資源 (/dev/dxg の共有の fd)。NT ハンドルにして (呼んだスレッドで)、
 *   VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT の専用の割り当てで取り込み、画像に結び付ける
 * - vkAcquireImageANDROID: 渡されたフェンスの fd を待ち (呼んだスレッドで)、セマフォとフェンスを空の提出で合図する
 * - vkQueueSignalReleaseImageANDROID: セマフォを待つ提出の後、キューが空くまで待ち、フェンスの fd は -1 (済み) を返す
 */
#define VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID 1000010000
#define VK_STRUCTURE_TYPE_SWAPCHAIN_IMAGE_CREATE_INFO_ANDROID 1000010001
#define VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO 1000072001
#define VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR 1000073000
#define VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO 1000127001
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT 0x40
#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT 0x1
#define VK_INCOMPLETE 5
#define GRALLOC_USAGE_HW_TEXTURE 0x100
#define GRALLOC_USAGE_HW_RENDER 0x200

static const struct {
	const char *name;
	u32 spec;
} vk32_extra[] = {
	{"VK_ANDROID_native_buffer", 8},
	{"VK_KHR_shader_subgroup_extended_types", 1},
	{"VK_EXT_host_query_reset", 1},
};
#define VK32_EXTRA_N ((int)(sizeof vk32_extra / sizeof vk32_extra[0]))

struct vk32_nimg {
	struct vk32_nimg *next;
	u64 image, mem;
};
static struct vk32_nimg *nimgs;
static struct {
	u64 dev, queue;
} vk32_queues[16];

static u64 queue_of(u64 dev)
{
	for (int i = 0; i < 16; i++)
		if (vk32_queues[i].dev == dev)
			return vk32_queues[i].queue;
	return 0;
}

static void queue_note(u64 dev, u64 q)
{
	AcquireSRWLockExclusive(&vk32_lock);
	int i = 0;
	while (i < 16 && vk32_queues[i].dev && vk32_queues[i].dev != dev)
		i++;
	if (i < 16 && !vk32_queues[i].dev) {
		vk32_queues[i].dev = dev;
		vk32_queues[i].queue = q;
	}
	ReleaseSRWLockExclusive(&vk32_lock);
}

/* vkCreateImage の前 (呼んだスレッドで): pNext に VkNativeBufferANDROID があれば、その fd の NT ハンドルを k->nt に */
static void native_prepare(struct vk32_call *k, const u8 *a)
{
	k->nt = 0;
	u32 p = vk32_u32_at(*(const u32 *)(a + 4) + 4); /* VkImageCreateInfo の pNext */
	for (int n = 0; p && n < 32; n++, p = vk32_u32_at(p + 4)) {
		if (*(const int *)(uintptr_t)p != VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID)
			continue;
		/* VkNativeBufferANDROID: handle は +8。native_handle_t: version、numFds、numInts、data[] (fd が先) */
		u32 h = vk32_u32_at(p + 8);
		if (!h || vk32_u32_at(h + 4) < 1) {
			warn_once("ウィンドウのバッファに fd がありません:", "VkNativeBufferANDROID");
			return;
		}
		int fd = (int)vk32_u32_at(h + 12);
		u64 nt = 0;
		i64 r = dxg_nthandle_ioctl(fd, (i64)(uintptr_t)&nt);
		if (r < 0) {
			char s[48];
			snprintf(s, sizeof s, "fd %d、%lld", fd, (long long)r);
			warn_once("ウィンドウのバッファを D3D12 の資源として開けません:", s);
			return;
		}
		k->nt = nt;
		return;
	}
}

/* (device, const VkImageCreateInfo *, pAllocator, VkImage *) */
static u64 vk32_hand_vkCreateImage(struct vk32_call *k, const u8 *a)
{
	u64 dev = vk32_h64(*(const u32 *)a);
	u8 *ci = (u8 *)(uintptr_t)vk32_arg(k, VK32_K_PTR_STRUCT, VK32_SID_VkImageCreateInfo, 0, *(const u32 *)(a + 4), 1, 0);
	u64 *pimg = (u64 *)(uintptr_t) * (const u32 *)(a + 12);
	if (!ci)
		return (u32)VK_ERROR_OUT_OF_HOST_MEMORY;
	/* Android の構造体を鎖から外す (dzn は知らない) */
	u64 *link = (u64 *)(ci + 8);
	while (*link) {
		u8 *n = (u8 *)(uintptr_t)*link;
		int st = *(int *)n;
		if (st == VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID || st == VK_STRUCTURE_TYPE_SWAPCHAIN_IMAGE_CREATE_INFO_ANDROID)
			*link = *(u64 *)(n + 8);
		else
			link = (u64 *)(n + 8);
	}
	typedef u64 (*fn4)(u64, u64, u64, u64);
	if (!k->nt)
		return (u32)((fn4)k->fn)(dev, (u64)(uintptr_t)ci, 0, (u64)(uintptr_t)pimg);
	/* VkExternalMemoryImageCreateInfo: sType、pNext、handleTypes (+16) */
	u8 ext[24];
	memset(ext, 0, sizeof ext);
	*(int *)ext = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
	*(u64 *)(ext + 8) = *(u64 *)(ci + 8);
	*(u32 *)(ext + 16) = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	*(u64 *)(ci + 8) = (u64)(uintptr_t)ext;
	u64 img = 0, mem = 0;
	u64 r = (u32)((fn4)k->fn)(dev, (u64)(uintptr_t)ci, 0, (u64)(uintptr_t)&img);
	HANDLE nt = (HANDLE)(uintptr_t)k->nt;
	k->nt = 0;
	if ((u32)r != VK_SUCCESS) {
		CloseHandle(nt);
		return r;
	}
	/* VkMemoryRequirements: size、alignment、memoryTypeBits (+16)。型はデバイスだけのもの (dzn はホストから見える型の
	 * 専用の割り当てを専用として扱わない) */
	u8 mr[24];
	memset(mr, 0, sizeof mr);
	((u64 (*)(u64, u64, u64))vk32_fn(VK32_ID_vkGetImageMemoryRequirements))(dev, img, (u64)(uintptr_t)mr);
	AcquireSRWLockShared(&vk32_lock);
	struct vk32_dev *d = dev_find(dev);
	ReleaseSRWLockShared(&vk32_lock);
	u32 bits = *(u32 *)(mr + 16), type = 32;
	for (u32 i = 0; d && i < d->ntypes && type == 32; i++)
		if ((bits & (1u << i)) && (d->flags[i] & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
		    !(d->flags[i] & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
			type = i;
	for (u32 i = 0; type == 32 && i < 32; i++)
		if (bits & (1u << i))
			type = i;
	/* VkMemoryDedicatedAllocateInfo: sType、pNext、image (+16)、buffer (+24) */
	u8 ded[32], imp[40], ai[32];
	memset(ded, 0, sizeof ded);
	*(int *)ded = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
	*(u64 *)(ded + 16) = img;
	/* VkImportMemoryWin32HandleInfoKHR: sType、pNext、handleType (+16)、handle (+24)、name (+32) */
	memset(imp, 0, sizeof imp);
	*(int *)imp = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
	*(u64 *)(imp + 8) = (u64)(uintptr_t)ded;
	*(u32 *)(imp + 16) = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	*(u64 *)(imp + 24) = (u64)(uintptr_t)nt;
	memset(ai, 0, sizeof ai);
	*(int *)ai = 5; /* VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO */
	*(u64 *)(ai + 8) = (u64)(uintptr_t)imp;
	*(u64 *)(ai + 16) = *(u64 *)mr;
	*(u32 *)(ai + 24) = type;
	r = (u32)((fn4)vk32_fn(VK32_ID_vkAllocateMemory))(dev, (u64)(uintptr_t)ai, 0, (u64)(uintptr_t)&mem);
	CloseHandle(nt); /* dzn は OpenSharedHandle で自分の参照を持つ */
	if ((u32)r == VK_SUCCESS)
		r = (u32)((u64 (*)(u64, u64, u64, u64))vk32_fn(VK32_ID_vkBindImageMemory))(dev, img, mem, 0);
	if ((u32)r != VK_SUCCESS) {
		warn_once("ウィンドウのバッファを画像に取り込めません:", "vkAllocateMemory / vkBindImageMemory");
		if (mem)
			((u64 (*)(u64, u64, u64))vk32_fn(VK32_ID_vkFreeMemory))(dev, mem, 0);
		((u64 (*)(u64, u64, u64))vk32_fn(VK32_ID_vkDestroyImage))(dev, img, 0);
		return r;
	}
	struct vk32_nimg *ni = calloc(1, sizeof *ni);
	if (ni) {
		ni->image = img;
		ni->mem = mem;
		AcquireSRWLockExclusive(&vk32_lock);
		ni->next = nimgs;
		nimgs = ni;
		ReleaseSRWLockExclusive(&vk32_lock);
	}
	*pimg = img;
	return r;
}

/* (device, VkImage image (u64), pAllocator): 窓のバッファの画像なら、取り込んだメモリーも放す */
static u64 vk32_hand_vkDestroyImage(struct vk32_call *k, const u8 *a)
{
	u64 dev = vk32_h64(*(const u32 *)a), img = *(const u64 *)(a + 4), mem = 0;
	AcquireSRWLockExclusive(&vk32_lock);
	for (struct vk32_nimg **pp = &nimgs; *pp; pp = &(*pp)->next)
		if ((*pp)->image == img) {
			struct vk32_nimg *n = *pp;
			*pp = n->next;
			mem = n->mem;
			free(n);
			break;
		}
	ReleaseSRWLockExclusive(&vk32_lock);
	((u64 (*)(u64, u64, u64))k->fn)(dev, img, 0);
	if (mem)
		((u64 (*)(u64, u64, u64))vk32_fn(VK32_ID_vkFreeMemory))(dev, mem, 0);
	return 0;
}

/* (physicalDevice, const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties)。
 * VkExtensionProperties (char[256]、u32) の並びは 32 ビットと同じなので、ドライバーに直接書かせて最後に足す */
static u64 vk32_hand_vkEnumerateDeviceExtensionProperties(struct vk32_call *k, const u8 *a)
{
	u64 pdev = vk32_h64(*(const u32 *)a);
	u32 layer = *(const u32 *)(a + 4), pcnt = *(const u32 *)(a + 8), props = *(const u32 *)(a + 12);
	typedef u64 (*fn4)(u64, u64, u64, u64);
	if (layer || !pcnt)
		return (u32)((fn4)k->fn)(pdev, layer, pcnt, props);
	u32 *cnt = (u32 *)(uintptr_t)pcnt;
	if (!props) {
		u64 r = (u32)((fn4)k->fn)(pdev, 0, pcnt, 0);
		if ((u32)r == VK_SUCCESS)
			*cnt += VK32_EXTRA_N;
		return r;
	}
	u32 cap = *cnt;
	if (!cap)
		return VK_INCOMPLETE;
	*cnt = cap > VK32_EXTRA_N ? cap - VK32_EXTRA_N : 0;
	u64 r = (u32)((fn4)k->fn)(pdev, 0, pcnt, props);
	if ((u32)r != VK_SUCCESS)
		return r;
	/* 足す名前: VK_ANDROID_native_buffer と、dzn が Vulkan 1.2 の中核として持つが名前を出していない拡張 (ANGLE は機能の
	 * ビットを見て有効にし、Android のローダーは一覧に無い名前を断る) */
	u32 have = *cnt, n = have, need = 0;
	for (int x = 0; x < VK32_EXTRA_N; x++) {
		int dup = 0;
		for (u32 i = 0; i < have && !dup; i++)
			dup = !strcmp((const char *)(uintptr_t)props + (size_t)i * 260, vk32_extra[x].name);
		if (dup)
			continue;
		need++;
		if (n >= cap)
			continue;
		u8 *e = (u8 *)(uintptr_t)props + (size_t)n * 260;
		memset(e, 0, 260);
		strcpy((char *)e, vk32_extra[x].name);
		*(u32 *)(e + 256) = vk32_extra[x].spec;
		n++;
	}
	*cnt = n;
	return n - have < need ? VK_INCOMPLETE : VK_SUCCESS;
}

/* (device, VkFormat, VkImageUsageFlags, int *grallocUsage) */
static u64 vk32_hand_vkGetSwapchainGrallocUsageANDROID(struct vk32_call *k, const u8 *a)
{
	/* 呼ぶスレッド (Linux のスレッドでない) で動くので、32 ビットの番地に直接書く (ほかの変換と同じ) */
	*(int *)(uintptr_t) * (const u32 *)(a + 12) = GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE;
	return VK_SUCCESS;
}

/* (device, VkFormat, VkImageUsageFlags, VkSwapchainImageUsageFlagsANDROID, u64 *consumer, u64 *producer) */
static u64 vk32_hand_vkGetSwapchainGrallocUsage2ANDROID(struct vk32_call *k, const u8 *a)
{
	*(u64 *)(uintptr_t) * (const u32 *)(a + 16) = 0;
	*(u64 *)(uintptr_t) * (const u32 *)(a + 20) = GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE;
	return VK_SUCCESS;
}

/* 空の提出で、セマフォ (sem) を合図するか、セマフォ (n 個) を待ち、fence を合図する */
static u64 submit_sync(u64 queue, u32 nwait, const u64 *waits, u64 signal, u64 fence)
{
	/* VkSubmitInfo: sType、pNext、waitSemaphoreCount (+16)、pWaitSemaphores (+24)、pWaitDstStageMask (+32)、
	 * commandBufferCount (+40)、pCommandBuffers (+48)、signalSemaphoreCount (+56)、pSignalSemaphores (+64) */
	u8 si[72];
	u32 stages[64];
	memset(si, 0, sizeof si);
	*(int *)si = 4; /* VK_STRUCTURE_TYPE_SUBMIT_INFO */
	if (nwait > 64)
		nwait = 64;
	for (u32 i = 0; i < nwait; i++)
		stages[i] = 0x10000; /* VK_PIPELINE_STAGE_ALL_COMMANDS_BIT */
	*(u32 *)(si + 16) = nwait;
	*(u64 *)(si + 24) = (u64)(uintptr_t)waits;
	*(u64 *)(si + 32) = (u64)(uintptr_t)stages;
	*(u32 *)(si + 56) = signal ? 1 : 0;
	*(u64 *)(si + 64) = (u64)(uintptr_t)&signal;
	return (u32)((u64 (*)(u64, u64, u64, u64))vk32_fn(VK32_ID_vkQueueSubmit))(queue, 1, (u64)(uintptr_t)si, fence);
}

/* (device, VkImage (u64), int nativeFenceFd, VkSemaphore (u64), VkFence (u64))。fd は呼んだスレッドが待って閉じた */
static u64 vk32_hand_vkAcquireImageANDROID(struct vk32_call *k, const u8 *a)
{
	u64 dev = vk32_h64(*(const u32 *)a), sem = *(const u64 *)(a + 16), fence = *(const u64 *)(a + 24);
	if (!sem && !fence)
		return VK_SUCCESS;
	u64 q = queue_of(dev);
	if (!q) {
		warn_once("キューが無いので、ウィンドウのバッファの合図を出せません:", "vkAcquireImageANDROID");
		return (u32)VK_ERROR_INITIALIZATION_FAILED;
	}
	return submit_sync(q, 0, NULL, sem, fence);
}

/* (queue, waitSemaphoreCount, const VkSemaphore *, VkImage (u64), int *pNativeFenceFd) */
static u64 vk32_hand_vkQueueSignalReleaseImageANDROID(struct vk32_call *k, const u8 *a)
{
	u64 q = vk32_h64(*(const u32 *)a);
	u32 n = *(const u32 *)(a + 4);
	const u64 *sems = (const u64 *)(uintptr_t) * (const u32 *)(a + 8); /* VkSemaphore は 64 ビットの値 */
	u64 r = n ? submit_sync(q, n, sems, 0, 0) : VK_SUCCESS;
	if ((u32)r == VK_SUCCESS)
		r = (u32)((u64 (*)(u64))vk32_fn(VK32_ID_vkQueueWaitIdle))(q);
	*(int *)(uintptr_t) * (const u32 *)(a + 20) = -1; /* 待ち終えたので、フェンスは要らない */
	return r;
}

/* vkAcquireImageANDROID の前 (呼んだスレッドで): フェンスの fd (sync_file) が合図されるまで待って閉じる */
static void acquire_wait_fd(const u8 *a)
{
	int fd = *(const int *)(a + 12);
	if (fd < 0)
		return;
	struct {
		int fd;
		short events, revents;
	} pfd = {fd, 1 /* POLLIN */, 0};
	i64 pa[6] = {(i64)(uintptr_t)&pfd, 1, -1, 0, 0, 0};
	sys_call(7 /* poll */, pa);
	i64 ca[6] = {fd, 0, 0, 0, 0, 0};
	sys_call(3 /* close */, ca);
}

/* --- 呼ぶスレッド ---------------------------------------------------------------------------- */
struct vk32_worker {
	HANDLE go, done;
	unsigned id;
	const u8 *args;
	u64 ret;
	struct vk32_call k;
};
static DWORD tls_worker = TLS_OUT_OF_INDEXES;

static void vk32_run(struct vk32_worker *w)
{
	struct vk32_call *k = &w->k;
	k->used = 0;
	k->nout = 0;
	k->map64 = NULL;
	w->ret = 0;
	vk32_call_cmd(w->id, w->args, &w->ret, k);
	vk32_write_back(k);
	while (k->extra) {
		struct vk32_chunk *c = k->extra;
		k->extra = c->next;
		free(c);
	}
}

static DWORD WINAPI vk32_worker_main(void *arg)
{
	struct vk32_worker *w = arg;
	for (;;) {
		WaitForSingleObject(w->go, INFINITE);
		vk32_run(w);
		SetEvent(w->done);
	}
	return 0;
}

static struct vk32_worker *vk32_worker(void)
{
	if (tls_worker == TLS_OUT_OF_INDEXES) {
		AcquireSRWLockExclusive(&vk32_lock);
		if (tls_worker == TLS_OUT_OF_INDEXES)
			tls_worker = TlsAlloc();
		ReleaseSRWLockExclusive(&vk32_lock);
	}
	struct vk32_worker *w = TlsGetValue(tls_worker);
	if (w)
		return w;
	w = calloc(1, sizeof *w);
	if (!w)
		return NULL;
	w->k.cap = 4u << 20;
	w->k.arena = VirtualAlloc(NULL, w->k.cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	w->go = CreateEventA(NULL, FALSE, FALSE, NULL);
	w->done = CreateEventA(NULL, FALSE, FALSE, NULL);
	HANDLE th = w->k.arena && w->go && w->done ?
		CreateThread(NULL, 16u << 20, vk32_worker_main, w, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) : NULL;
	if (!th) {
		lkr_log("vk32: 呼ぶスレッドを作れません (%lu)", GetLastError());
		return NULL;
	}
	CloseHandle(th);
	TlsSetValue(tls_worker, w);
	return w;
}

/* --- syscall --------------------------------------------------------------------------------- */
#define VK32_INIT 0xffffffffu
#define VK32_POOL (1u << 20) /* ハンドル用の領域の大きさ (icd.c と同じ) */

static i64 vk32_init(u32 pool, u32 abi)
{
	/* 32 ビットの側 (HAL / ICD) のコマンドの番号の並びが、この ydkproc の表と同じか (gen.py の VK32_ABI)。違うものを混ぜると
	 * 別のコマンドを呼んでしまう。前の形の 32 ビットの側は、ここに領域の大きさを渡していた */
	if (abi != VK32_ABI) {
		static LONG once;
		if (!InterlockedExchange(&once, 1))
			lkr_log("vk32: 32 ビットの Vulkan の側 (HAL か ICD) と ydkproc でコマンドの表が違います (%08x と %08x)。"
				"同じビルドのものを使ってください", abi, VK32_ABI);
		return -71; /* EPROTO */
	}
	u32 size = VK32_POOL;
	AcquireSRWLockExclusive(&vk32_lock);
	if (!pool32) {
		pool32 = pool;
		pool_size = size;
	}
	if (!stype_tab) {
		stype_tab = calloc(VK32_NSTRUCT, sizeof *stype_tab);
		for (int i = 0; stype_tab && i < VK32_NSTRUCT; i++) {
			if (!strcmp(vk32_structs[i].name, "VkWriteDescriptorSet") && vk32_structs[i].n >= 10)
				sid_wds = i;
			if (vk32_structs[i].stype >= 0) {
				stype_tab[stype_n].stype = vk32_structs[i].stype;
				stype_tab[stype_n++].sid = i;
			}
		}
		if (stype_tab)
			qsort(stype_tab, stype_n, sizeof *stype_tab, stype_cmp);
	}
	ReleaseSRWLockExclusive(&vk32_lock);
	return stype_tab && vk32_load() ? 0 : -19 /* ENODEV */;
}

/* YDK_VK32_TRACE=1: コマンドと戻り値をログに出す。2 なら呼ぶ前にも出す (調べるとき) */
static int vk32_trace = -1;

/*
 * i386 の syscall VK32_NR (ia32.c): (コマンドの番号, 引数の番地, 戻り値 (u64) を書く番地)。番号が VK32_INIT なら
 * (VK32_INIT, ハンドル用の領域 (1MB), 表の印 VK32_ABI)
 */
i64 vk32_syscall(u32 id, u32 args, u32 retp)
{
	if (id == VK32_INIT)
		return vk32_init(args, retp);
	if (id >= VK32_NCMD)
		return -22;
	if (!pool32 || !vk32_gipa)
		return -19;
	struct vk32_worker *w = vk32_worker();
	if (!w)
		return -12;
	void *fn = vk32_fn(id);
	int android = id == VK32_ID_vkGetSwapchainGrallocUsageANDROID || id == VK32_ID_vkGetSwapchainGrallocUsage2ANDROID ||
		      id == VK32_ID_vkAcquireImageANDROID || id == VK32_ID_vkQueueSignalReleaseImageANDROID;
	if (!fn && !android) {
		warn_once("ドライバーに無いコマンド:", vk32_cmd_names[id]);
		u32 r = (u32)VK_ERROR_INITIALIZATION_FAILED;
		return uc_copy((void *)(uintptr_t)retp, &r, 4) < 0 ? -14 : 0;
	}
	const u8 *a = (const u8 *)(uintptr_t)args;

	/* 呼ぶ前 (このスレッドで) */
	struct vk32_mem *unmap = NULL;
	switch (id) {
	case VK32_ID_vkQueueSubmit:
	case VK32_ID_vkQueueSubmit2:
	case VK32_ID_vkQueueBindSparse:
	case VK32_ID_vkFlushMappedMemoryRanges:
		mem_sync_all(1);
		break;
	case VK32_ID_vkUnmapMemory:
	case VK32_ID_vkFreeMemory: {
		AcquireSRWLockExclusive(&vk32_lock);
		struct vk32_mem **pp = &mems;
		u64 mem = *(const u64 *)(a + 4);
		while (*pp && (*pp)->mem != mem)
			pp = &(*pp)->next;
		struct vk32_mem *m = *pp;
		if (m && id == VK32_ID_vkFreeMemory)
			*pp = m->next; /* コピーごと外す */
		ReleaseSRWLockExclusive(&vk32_lock);
		if (m && m->p64 && m->shadow) {
			if (id == VK32_ID_vkUnmapMemory)
				memcpy(m->p64, (void *)(uintptr_t)m->shadow, m->len);
			ia32_munmap_anon(m->shadow, m->len);
			m->shadow = 0;
			m->p64 = NULL;
		}
		unmap = id == VK32_ID_vkFreeMemory ? m : NULL;
		break;
	}
	}

	if (vk32_trace < 0) {
		char v[4];
		vk32_trace = GetEnvironmentVariableA("YDK_VK32_TRACE", v, sizeof v) ? v[0] - '0' : 0;
	}
	if (vk32_trace == 2)
		lkr_log("vk32: %s ...", vk32_cmd_names[id]);
	if (id == VK32_ID_vkAllocateMemory)
		alloc_low_prepare(&w->k, a);
	else if (id == VK32_ID_vkCreateImage)
		native_prepare(&w->k, a);
	else if (id == VK32_ID_vkAcquireImageANDROID)
		acquire_wait_fd(a);

	w->k.fn = fn;
	w->id = id;
	w->args = a;
	SetEvent(w->go);
	WaitForSingleObject(w->done, INFINITE);
	if (unmap && unmap->low)
		ia32_munmap_anon(unmap->low, unmap->lowsize); /* ドライバーが放した後で */
	free(unmap);
	u64 ret = w->ret;

	/* 呼んだ後 */
	switch (id) {
	case VK32_ID_vkGetDeviceQueue: /* (device, family, index, VkQueue *) */
		queue_note(vk32_h64(*(const u32 *)a), vk32_h64(vk32_u32_at(*(const u32 *)(a + 12))));
		break;
	case VK32_ID_vkGetDeviceQueue2: /* (device, const VkDeviceQueueInfo2 *, VkQueue *) */
		queue_note(vk32_h64(*(const u32 *)a), vk32_h64(vk32_u32_at(*(const u32 *)(a + 8))));
		break;
	case VK32_ID_vkCreateInstance:
		if ((u32)ret == VK_SUCCESS) {
			u32 h = vk32_u32_at(*(const u32 *)(a + 8));
			__atomic_store_n(&vk32_instance, vk32_h64(h), __ATOMIC_RELEASE);
		}
		break;
	case VK32_ID_vkAllocateMemory:
		/* (device, const VkMemoryAllocateInfo *, pAllocator, VkDeviceMemory *): allocationSize は +8 */
		if (w->k.low && !(w->k.low_used && (u32)ret == VK_SUCCESS)) {
			ia32_munmap_anon(w->k.low, w->k.lowsize);
			w->k.low_used = 0;
		}
		if ((u32)ret == VK_SUCCESS) {
			struct vk32_mem *m = calloc(1, sizeof *m);
			if (m) {
				m->mem = *(const u64 *)(uintptr_t) * (const u32 *)(a + 12);
				m->size = *(const u64 *)(uintptr_t)(*(const u32 *)(a + 4) + 8);
				if (w->k.low_used) {
					m->low = w->k.low;
					m->lowsize = w->k.lowsize;
				}
				AcquireSRWLockExclusive(&vk32_lock);
				m->next = mems;
				mems = m;
				ReleaseSRWLockExclusive(&vk32_lock);
			}
		}
		break;
	case VK32_ID_vkMapMemory:
		if ((u32)ret == VK_SUCCESS && w->k.map64) {
			u64 off = *(const u64 *)(a + 12), size = *(const u64 *)(a + 20);
			AcquireSRWLockExclusive(&vk32_lock);
			struct vk32_mem *m = mem_find(*(const u64 *)(a + 4));
			ReleaseSRWLockExclusive(&vk32_lock);
			if (m && m->low) { /* 取り込ませたメモリー: その番地をそのまま */
				u32 v = m->low + (u32)off;
				if (uc_copy((void *)(uintptr_t) * (const u32 *)(a + 32), &v, 4) < 0)
					return -14;
				break;
			}
			if (size == VK_WHOLE_SIZE)
				size = m && m->size > off ? m->size - off : 0;
			u32 sh = m && size && size < 0xffff0000u ? ia32_mmap_anon((u32)size) : 0;
			if (!sh) {
				lkr_log("vk32: vkMapMemory のコピーを作れません (%llu バイト)", (unsigned long long)size);
				((u64 (*)(u64, u64))vk32_fn(VK32_ID_vkUnmapMemory))(vk32_h64(*(const u32 *)a), *(const u64 *)(a + 4));
				ret = (u32)VK_ERROR_OUT_OF_HOST_MEMORY;
				break;
			}
			memcpy((void *)(uintptr_t)sh, w->k.map64, (size_t)size);
			m->p64 = w->k.map64;
			m->shadow = sh;
			m->len = (u32)size;
			u32 v = sh;
			if (uc_copy((void *)(uintptr_t) * (const u32 *)(a + 32), &v, 4) < 0)
				return -14;
		}
		break;
	case VK32_ID_vkWaitForFences:
	case VK32_ID_vkQueueWaitIdle:
	case VK32_ID_vkDeviceWaitIdle:
	case VK32_ID_vkGetFenceStatus:
	case VK32_ID_vkWaitSemaphores:
	case VK32_ID_vkInvalidateMappedMemoryRanges:
		if ((u32)ret == VK_SUCCESS)
			mem_sync_all(0);
		break;
	}
	if (vk32_trace)
		lkr_log("vk32: %s = %d", vk32_cmd_names[id], (int)(u32)ret);
	return uc_copy((void *)(uintptr_t)retp, &ret, 8) < 0 ? -14 : 0;
}
#endif /* YDK_NO_VK32 */
