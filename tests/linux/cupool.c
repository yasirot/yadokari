/*
 * CUDA のメモリプール (cudaMallocAsync。PyTorch の backend:cudaMallocAsync) を 1 段ずつ確かめる。
 * CUDA の Toolkit は要らない (libcuda.so.1 を dlopen して、ドライバ API を直接呼ぶ)。cupool [予約の GB...]
 *   cuInit → 文脈 → cuMemAlloc (ふつうの割り当て) → メモリプールの対応 → cuDeviceGetDefaultMemPool →
 *   cuMemAllocAsync (プールから) → cuMemAddressReserve (仮想アドレスの予約。既定は 1、8、32、64 GB)
 * 失敗した段で止まらず、全部の結果を出す。strace -f で、どの syscall が ENOMEM を返すかを見る:
 *   strace -f -o /tmp/cu.strace ./cupool; grep -nE 'ENOMEM|ENOSPC|E2BIG' /tmp/cu.strace | head
 * ビルド: gcc -O2 -o cupool cupool.c -ldl
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef void *CUmemoryPool;
typedef void *CUstream;
typedef unsigned long long CUdeviceptr;

static void *lib;
static CUresult (*pGetErrorName)(CUresult, const char **);

static void *sym(const char *name)
{
	void *p = dlsym(lib, name);
	if (!p)
		printf("  (%s が無い)\n", name);
	return p;
}

static const char *ename(CUresult r)
{
	const char *s = "?";
	if (pGetErrorName)
		pGetErrorName(r, &s);
	return s;
}

#define SHOW(what, r) printf("%-40s %d %s\n", what, (r), ename(r))

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	lib = dlopen("libcuda.so.1", RTLD_NOW);
	if (!lib) {
		printf("libcuda.so.1 を開けない: %s\n", dlerror());
		return 1;
	}
	pGetErrorName = sym("cuGetErrorName");
	CUresult (*cuInit)(unsigned) = sym("cuInit");
	CUresult (*cuDeviceGet)(CUdevice *, int) = sym("cuDeviceGet");
	CUresult (*cuDeviceGetName)(char *, int, CUdevice) = sym("cuDeviceGetName");
	CUresult (*cuDeviceGetAttribute)(int *, int, CUdevice) = sym("cuDeviceGetAttribute");
	CUresult (*cuDevicePrimaryCtxRetain)(CUcontext *, CUdevice) = sym("cuDevicePrimaryCtxRetain");
	CUresult (*cuCtxSetCurrent)(CUcontext) = sym("cuCtxSetCurrent");
	CUresult (*cuMemGetInfo)(size_t *, size_t *) = sym("cuMemGetInfo_v2");
	CUresult (*cuMemAlloc)(CUdeviceptr *, size_t) = sym("cuMemAlloc_v2");
	CUresult (*cuMemFree)(CUdeviceptr) = sym("cuMemFree_v2");
	CUresult (*cuDeviceGetDefaultMemPool)(CUmemoryPool *, CUdevice) = sym("cuDeviceGetDefaultMemPool");
	CUresult (*cuDeviceGetMemPool)(CUmemoryPool *, CUdevice) = sym("cuDeviceGetMemPool");
	CUresult (*cuMemAllocAsync)(CUdeviceptr *, size_t, CUstream) = sym("cuMemAllocAsync");
	CUresult (*cuMemFreeAsync)(CUdeviceptr, CUstream) = sym("cuMemFreeAsync");
	CUresult (*cuStreamSynchronize)(CUstream) = sym("cuStreamSynchronize");
	CUresult (*cuMemAddressReserve)(CUdeviceptr *, size_t, size_t, CUdeviceptr, unsigned long long) =
		sym("cuMemAddressReserve");
	CUresult (*cuMemAddressFree)(CUdeviceptr, size_t) = sym("cuMemAddressFree");
	if (!cuInit || !cuDeviceGet || !cuDevicePrimaryCtxRetain)
		return 1;

	CUresult r = cuInit(0);
	SHOW("cuInit", r);
	if (r)
		return 1;
	CUdevice dev;
	SHOW("cuDeviceGet", cuDeviceGet(&dev, 0));
	char name[128] = "";
	if (cuDeviceGetName)
		cuDeviceGetName(name, sizeof name, dev);
	printf("  デバイス: %s\n", name);
	CUcontext ctx;
	SHOW("cuDevicePrimaryCtxRetain", cuDevicePrimaryCtxRetain(&ctx, dev));
	SHOW("cuCtxSetCurrent", cuCtxSetCurrent(ctx));
	size_t freeb = 0, total = 0;
	if (cuMemGetInfo) {
		SHOW("cuMemGetInfo", cuMemGetInfo(&freeb, &total));
		printf("  空き %zu MiB / 全体 %zu MiB\n", freeb >> 20, total >> 20);
	}

	CUdeviceptr p = 0;
	r = cuMemAlloc(&p, 64 << 20);
	SHOW("cuMemAlloc 64MiB (ふつうの割り当て)", r);
	if (!r)
		cuMemFree(p);

	int v = -1;
	if (cuDeviceGetAttribute) {
		SHOW("属性 MEMORY_POOLS_SUPPORTED", cuDeviceGetAttribute(&v, 115, dev));
		printf("  メモリプールの対応: %d\n", v);
		v = -1;
		SHOW("属性 VIRTUAL_MEMORY_MANAGEMENT", cuDeviceGetAttribute(&v, 102, dev));
		printf("  VMM の対応: %d\n", v);
	}

	CUmemoryPool pool = NULL;
	if (cuDeviceGetDefaultMemPool) {
		r = cuDeviceGetDefaultMemPool(&pool, dev);
		SHOW("cuDeviceGetDefaultMemPool", r);
	}
	if (cuDeviceGetMemPool)
		SHOW("cuDeviceGetMemPool", cuDeviceGetMemPool(&pool, dev));
	if (cuMemAllocAsync) {
		p = 0;
		r = cuMemAllocAsync(&p, 64 << 20, NULL);
		SHOW("cuMemAllocAsync 64MiB (プールから)", r);
		if (!r) {
			cuMemFreeAsync(p, NULL);
			SHOW("cuStreamSynchronize", cuStreamSynchronize(NULL));
		}
	}

	/* 仮想アドレスの予約 (プールと VMM はこれを使う) */
	int ngb = argc > 1 ? argc - 1 : 4;
	static const char *defs[] = {"1", "8", "32", "64"};
	for (int i = 0; i < ngb && cuMemAddressReserve; i++) {
		unsigned long long gb = strtoull(argc > 1 ? argv[i + 1] : defs[i], NULL, 0);
		CUdeviceptr va = 0;
		char what[64];
		snprintf(what, sizeof what, "cuMemAddressReserve %llu GiB", gb);
		r = cuMemAddressReserve(&va, gb << 30, 0, 0, 0);
		SHOW(what, r);
		if (!r) {
			printf("  0x%llx\n", va);
			cuMemAddressFree(va, gb << 30);
		}
	}
	return 0;
}
