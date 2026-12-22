/* 試験: libdxcore.so を dlopen して D3DKMTEnumAdapters2 で GPU を数える (yadokari の libdxcore の確かめ) */
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

struct adapter_info { /* D3DKMT_ADAPTERINFO */
	uint32_t hAdapter;
	uint32_t luid_low;
	int32_t luid_high;
	uint32_t num_sources;
	uint32_t present_move_regions_preferred;
};
struct enum2 { /* D3DKMT_ENUMADAPTERS2 */
	uint32_t num;
	uint32_t pad;
	struct adapter_info *adapters;
};

int main(int argc, char **argv)
{
	const char *lib = argc > 1 ? argv[1] : "libdxcore.so";
	void *h = dlopen(lib, RTLD_NOW);
	if (!h) {
		printf("dlopen %s: %s\n", lib, dlerror());
		return 1;
	}
	int32_t (*f)(struct enum2 *) = (int32_t (*)(struct enum2 *))dlsym(h, "D3DKMTEnumAdapters2");
	if (!f) {
		printf("dlsym: %s\n", dlerror());
		return 1;
	}
	struct enum2 e;
	memset(&e, 0, sizeof e);
	int32_t st = f(&e);
	printf("count: st=0x%x num=%u\n", (unsigned)st, e.num);
	struct adapter_info a[16];
	memset(a, 0, sizeof a);
	e.num = e.num > 16 ? 16 : e.num;
	e.adapters = a;
	st = f(&e);
	printf("list: st=0x%x num=%u\n", (unsigned)st, e.num);
	for (unsigned i = 0; i < e.num; i++)
		printf("  adapter %u: handle 0x%x luid %d:%u\n", i, a[i].hAdapter, a[i].luid_high, a[i].luid_low);
	return 0;
}
