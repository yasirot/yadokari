/*
 * ROCm (librocdxg) の確保と解放を繰り返す試験。yadokari は /dev/dxg を開いたプロセスの大きな PROT_NONE の予約を
 * placeholder にし (src/runtime/ph.c)、librocdxg はその中に MAP_FIXED で私有のメモリや memfd の MAP_SHARED を置く。
 * placeholder の munmap と /proc/self/maps を変えたとき (CUDA のメモリプールの直し。internal/usage.md) の確かめに使う。
 * AMD の GPU がある PC で。smoke には入れない。
 *   hipcc --offload-arch=gfx1201 -O2 -o hipstress hipstress.hip
 */
#include <cstdio>
#include <cstring>
#include <vector>
#include <hip/hip_runtime.h>

static int fails;
#define CHECK(c, ...)                                 \
	do {                                          \
		int ok_ = (c);                        \
		printf("%s ", ok_ ? "ok  " : "NG  "); \
		printf(__VA_ARGS__);                  \
		printf("\n");                         \
		if (!ok_)                             \
			fails++;                      \
	} while (0)

/* 結果を見るほどでない呼び出しの失敗を数える (最後にまとめて出す) */
static int call_fails;
static void T(hipError_t e)
{
	if (e != hipSuccess && call_fails++ < 5)
		printf("     失敗: %s\n", hipGetErrorString(e));
}

__global__ void fill(unsigned *p, size_t n, unsigned seed)
{
	size_t i = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
	for (; i < n; i += (size_t)gridDim.x * blockDim.x)
		p[i] = (unsigned)i * 2654435761u ^ seed;
}

__global__ void vadd(const float *a, const float *b, float *c, int n)
{
	int i = blockIdx.x * blockDim.x + threadIdx.x;
	if (i < n)
		c[i] = a[i] + b[i];
}

/* 先頭、真ん中、末尾の 1024 個ずつ (n が小さければ全部) を読んで確かめる */
static bool check_fill(const unsigned *d, size_t n, unsigned seed)
{
	size_t k = n < 1024 ? n : 1024;
	std::vector<unsigned> h(k);
	size_t at[3] = {0, (n - k) / 2, n - k};
	for (size_t s : at) {
		if (hipMemcpy(h.data(), d + s, k * 4, hipMemcpyDeviceToHost) != hipSuccess)
			return false;
		for (size_t i = 0; i < k; i++)
			if (h[i] != ((unsigned)(s + i) * 2654435761u ^ seed))
				return false;
	}
	return true;
}

int main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	hipDeviceProp_t p;
	if (hipGetDeviceProperties(&p, 0) != hipSuccess) {
		printf("GPU が無い\n");
		return 1;
	}
	printf("%s (%s)\n", p.name, p.gcnArchName);

	/* 1. hipMalloc / hipFree を大きさを変えて繰り返す */
	const size_t sizes[] = {4096, 1 << 20, 64 << 20, 512 << 20, 2048ull << 20};
	int bad = 0, rounds = 0;
	for (int r = 0; r < 8; r++)
		for (size_t sz : sizes) {
			unsigned *d = nullptr;
			if (hipMalloc(&d, sz) != hipSuccess) {
				bad++;
				continue;
			}
			size_t n = sz / 4;
			fill<<<256, 256>>>(d, n, r * 31 + (unsigned)sz);
			bad += !check_fill(d, n, r * 31 + (unsigned)sz);
			bad += hipFree(d) != hipSuccess;
			rounds++;
		}
	CHECK(!bad, "hipMalloc / hipFree を 4KB〜2GB で 8 回ずつ (%d 回、NG %d)", rounds, bad);

	/* 2. 確保したまま次を確保する (予約の中に並べる)、まとめて解放、もう一度 */
	for (int pass = 0; pass < 2; pass++) {
		std::vector<unsigned *> v;
		bad = 0;
		for (int i = 0; i < 24; i++) {
			unsigned *d = nullptr;
			if (hipMalloc(&d, (size_t)(i % 4 + 1) << 26) != hipSuccess) {
				bad++;
				break;
			}
			fill<<<256, 256>>>(d, ((size_t)(i % 4 + 1) << 26) / 4, i);
			v.push_back(d);
		}
		for (size_t i = 0; i < v.size(); i++)
			bad += !check_fill(v[i], ((size_t)(i % 4 + 1) << 26) / 4, i);
		for (unsigned *d : v)
			bad += hipFree(d) != hipSuccess;
		CHECK(!bad, "64〜256MB を 24 個並べて確保し、まとめて解放する (%d 回め)", pass + 1);
	}

	/* 3. ピン留めのホストのメモリ (memfd の MAP_SHARED) */
	bad = 0;
	for (int r = 0; r < 10; r++) {
		unsigned *h = nullptr, *d = nullptr;
		size_t sz = 64 << 20;
		if (hipHostMalloc(&h, sz) != hipSuccess || hipMalloc(&d, sz) != hipSuccess) {
			bad++;
			break;
		}
		for (size_t i = 0; i < sz / 4; i++)
			h[i] = (unsigned)i ^ r;
		T(hipMemcpy(d, h, sz, hipMemcpyHostToDevice));
		memset(h, 0, sz);
		T(hipMemcpy(h, d, sz, hipMemcpyDeviceToHost));
		for (size_t i = 0; i < sz / 4; i += 997)
			bad += h[i] != ((unsigned)i ^ r);
		T(hipHostFree(h));
		T(hipFree(d));
	}
	CHECK(!bad, "hipHostMalloc 64MB で往復を 10 回");

	/* 4. メモリプール (hipMallocAsync) */
	hipStream_t s;
	T(hipStreamCreate(&s));
	bad = 0;
	hipError_t e = hipSuccess;
	for (int r = 0; r < 10 && !bad; r++) {
		unsigned *d = nullptr;
		size_t sz = (size_t)(r % 3 + 1) << 28;
		e = hipMallocAsync((void **)&d, sz, s);
		if (e != hipSuccess) {
			bad++;
			break;
		}
		fill<<<256, 256, 0, s>>>(d, sz / 4, r);
		T(hipStreamSynchronize(s));
		bad += !check_fill(d, sz / 4, r);
		T(hipFreeAsync(d, s));
		T(hipStreamSynchronize(s));
	}
	CHECK(!bad, "hipMallocAsync / hipFreeAsync を 10 回 (%s)", hipGetErrorString(e));

	/* 5. 仮想アドレスの予約 (VMM)。対応していなければ飛ばす */
	int vmm = 0;
	T(hipDeviceGetAttribute(&vmm, hipDeviceAttributeVirtualMemoryManagementSupported, 0));
	if (vmm) {
		bad = 0;
		void *prev = nullptr;
		for (int r = 0; r < 3; r++) {
			void *va = nullptr;
			e = hipMemAddressReserve(&va, 1ull << 30, 0, nullptr, 0);
			if (e != hipSuccess) {
				bad++;
				break;
			}
			printf("     予約 %p\n", va);
			T(hipMemAddressFree(va, 1ull << 30));
			prev = va;
		}
		(void)prev;
		CHECK(!bad, "hipMemAddressReserve 1GB を 3 回 (%s)", hipGetErrorString(e));
	} else {
		printf("--   VMM に対応していない (hipMemAddressReserve は飛ばす)\n");
	}

	/* 6. ベクトルの足し算 */
	const int n = 1 << 20;
	std::vector<float> a(n), b(n), c(n);
	for (int i = 0; i < n; i++)
		a[i] = i, b[i] = 2 * i;
	float *da, *db, *dc;
	T(hipMalloc(&da, n * 4));
	T(hipMalloc(&db, n * 4));
	T(hipMalloc(&dc, n * 4));
	T(hipMemcpy(da, a.data(), n * 4, hipMemcpyHostToDevice));
	T(hipMemcpy(db, b.data(), n * 4, hipMemcpyHostToDevice));
	vadd<<<(n + 255) / 256, 256>>>(da, db, dc, n);
	T(hipMemcpy(c.data(), dc, n * 4, hipMemcpyDeviceToHost));
	bad = 0;
	for (int i = 0; i < n; i++)
		bad += c[i] != 3.0f * i;
	CHECK(!bad, "ベクトルの足し算");
	CHECK(!call_fails, "途中の HIP の呼び出しがどれも成功 (失敗 %d)", call_fails);

	printf("%s (NG %d)\n", fails ? "NG" : "ok", fails);
	return fails != 0;
}
