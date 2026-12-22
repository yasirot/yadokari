/* 試験: 呼び出し側と WSL の libdxcore の間に挟まり、QueryAdapterInfo の QUERYREGISTRY (48) の結果を、呼び出し側に
 * 返す形 (Linux の 4 バイトの WCHAR) で書き出す。WSL の libdxcore が文字列をどう返すか (幅を広げるだけか、パスを
 * Linux の形に直すか) を見る。CUDA と NVML が引く 3 つの関数だけを取り次ぐ
 *   gcc -O2 -shared -fPIC -o /tmp/shim/libdxcore.so dxcore-shim.c -ldl
 *   LD_LIBRARY_PATH=/tmp/shim nvidia-smi -L   (WSL の libdxcore は /usr/lib/wsl/lib/libdxcore.so) */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

static void *real(const char *name)
{
	static void *h;
	if (!h)
		h = dlopen("/usr/lib/wsl/lib/libdxcore.so", RTLD_NOW | RTLD_LOCAL);
	return h ? dlsym(h, name) : NULL;
}

int32_t D3DKMTEnumAdapters2(void *a)
{
	return ((int32_t(*)(void *))real("D3DKMTEnumAdapters2"))(a);
}

int32_t D3DKMTEnumAdapters3(void *a)
{
	return ((int32_t(*)(void *))real("D3DKMTEnumAdapters3"))(a);
}

int32_t D3DKMTQueryAdapterInfo(void *a)
{
	uint32_t *q = a;
	int32_t st = ((int32_t(*)(void *))real("D3DKMTQueryAdapterInfo"))(a);
	if (q[1] == 48) {
		uint8_t *p = *(uint8_t **)((char *)a + 8);
		uint32_t size = q[4], *u = (uint32_t *)p;
		fprintf(stderr, "shim qr size %u st 0x%x type %u valuetype %u outsize %u status %u value '", size, (unsigned)st, u[0],
			u[262], u[264], u[265]);
		uint32_t *s = (uint32_t *)(p + 1064);
		for (uint32_t i = 0; i < 300 && (1064 + 4 * i) < size && s[i]; i++)
			fputc(s[i] < 0x80 ? (int)s[i] : '?', stderr);
		fprintf(stderr, "'\n");
	}
	return st;
}
