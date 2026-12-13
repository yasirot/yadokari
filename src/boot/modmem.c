/*
 * カーネルモジュールのメモリ (lkl_host_ops.module_alloc / module_free。patches/lkl/0029)。
 *
 * モジュールは ELF で、カーネル (lkl.dll) の関数と変数を 32 ビットの PC 相対 (R_X86_64_PC32、PLT32) で指す。LKL の
 * メモリは実行できず (PAGE_READWRITE)、lkl.dll から遠いこともあるので、lkl.dll の近くに実行できる区画を 1 つ予約して、
 * そこからページ単位で切り出す。区画と lkl.dll は合わせて 2GB の中に収める (区画の中のどこからでも lkl.dll と区画の
 * どこへでも届く)。予約は最初に使うとき
 */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>
#include "boot.h"
#include "../runtime/runtime.h"

#define MM_PAGE 4096u
#define MM_SIZE (256u << 20)
#define MM_PAGES (MM_SIZE / MM_PAGE)
#define MM_SPAN (2048ull << 20)
#define MM_MARGIN (64ull << 20)

static SRWLOCK mm_lock = SRWLOCK_INIT;
static uint8_t *mm_base;
static int mm_failed;
/* used: 使っているページ。head: 確保の先頭のページ (解放で長さを決める) */
static uint32_t mm_used[MM_PAGES / 32], mm_head[MM_PAGES / 32];

#define BIT(a, i) ((a)[(i) / 32] >> ((i) % 32) & 1)
#define SETB(a, i) ((a)[(i) / 32] |= 1u << ((i) % 32))
#define CLRB(a, i) ((a)[(i) / 32] &= ~(1u << ((i) % 32)))

/* lkl.dll のイメージの範囲。関数の番地は exe の中の取り込みの飛び先になるので、lkl.dll の変数 (auto-import) で調べる */
static int dll_range(uintptr_t *lo, uintptr_t *hi)
{
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(&lkl_host_ops, &mbi, sizeof mbi) || !mbi.AllocationBase)
		return -1;
	const IMAGE_DOS_HEADER *dos = mbi.AllocationBase;
	const IMAGE_NT_HEADERS64 *nt = (const void *)((const uint8_t *)dos + dos->e_lfanew);
	*lo = (uintptr_t)dos;
	*hi = *lo + nt->OptionalHeader.SizeOfImage;
	return 0;
}

static uint8_t *mm_reserve(void)
{
	uintptr_t lo, hi;
	if (dll_range(&lo, &hi) < 0 || hi - lo + MM_SIZE + 2 * MM_MARGIN > MM_SPAN)
		return NULL;
	/* 区画の先頭は [hi + MM_MARGIN - MM_SPAN, lo + MM_SPAN - MM_SIZE - MM_MARGIN] の中 */
	uintptr_t from = hi + MM_MARGIN > MM_SPAN ? hi + MM_MARGIN - MM_SPAN : 0x10000;
	uintptr_t to = lo + MM_SPAN - MM_SIZE - MM_MARGIN;
	from = (from + 0xffff) & ~(uintptr_t)0xffff;
	/* lkl.dll に近い所から: dll の後ろを先に、次に前を探す */
	for (int pass = 0; pass < 2; pass++) {
		uintptr_t a = pass == 0 ? ((hi + 0xffff) & ~(uintptr_t)0xffff) : from;
		uintptr_t end = pass == 0 ? to : lo;
		while (a <= end && a + MM_SIZE > a) {
			MEMORY_BASIC_INFORMATION mbi;
			if (!VirtualQuery((void *)a, &mbi, sizeof mbi))
				break;
			uintptr_t rb = (uintptr_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
			if (mbi.State == MEM_FREE && re >= a + MM_SIZE) {
				void *p = VirtualAlloc((void *)a, MM_SIZE, MEM_RESERVE, PAGE_EXECUTE_READWRITE);
				if (p)
					return p;
			}
			a = (re + 0xffff) & ~(uintptr_t)0xffff;
		}
	}
	return NULL;
}

static void *mm_alloc(unsigned long long size)
{
	unsigned n = (unsigned)((size + MM_PAGE - 1) / MM_PAGE);
	void *r = NULL;
	if (!n || size > MM_SIZE)
		return NULL;
	AcquireSRWLockExclusive(&mm_lock);
	if (!mm_base && !mm_failed) {
		mm_base = mm_reserve();
		if (!mm_base) {
			mm_failed = 1;
			lkr_log("カーネルモジュールのメモリを lkl.dll の近くに予約できません");
		}
	}
	if (mm_base) {
		for (unsigned i = 0, run = 0; i < MM_PAGES; i++) {
			run = BIT(mm_used, i) ? 0 : run + 1;
			if (run < n)
				continue;
			unsigned s = i + 1 - n;
			uint8_t *p = mm_base + (size_t)s * MM_PAGE;
			if (!VirtualAlloc(p, (size_t)n * MM_PAGE, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
				lkr_log("カーネルモジュールのメモリ (%u ページ) をコミットできません (%lu)", n, GetLastError());
				break;
			}
			for (unsigned k = s; k <= i; k++)
				SETB(mm_used, k);
			SETB(mm_head, s);
			r = p;
			break;
		}
	}
	ReleaseSRWLockExclusive(&mm_lock);
	if (lkr_verbose)
		lkr_log("modmem: %llu バイト → %p", size, r);
	return r;
}

static void mm_free(void *addr)
{
	uintptr_t off = (uintptr_t)addr - (uintptr_t)mm_base;
	if (!mm_base || (uintptr_t)addr < (uintptr_t)mm_base || off >= MM_SIZE || off % MM_PAGE)
		return;
	unsigned s = (unsigned)(off / MM_PAGE), e = s;
	if (lkr_verbose)
		lkr_log("modmem: 解放 %p", addr);
	AcquireSRWLockExclusive(&mm_lock);
	if (BIT(mm_head, s)) {
		CLRB(mm_head, s);
		do {
			CLRB(mm_used, e);
			e++;
		} while (e < MM_PAGES && BIT(mm_used, e) && !BIT(mm_head, e));
		VirtualFree(addr, (size_t)(e - s) * MM_PAGE, MEM_DECOMMIT);
	}
	ReleaseSRWLockExclusive(&mm_lock);
}

void modmem_install(void)
{
	lkl_host_ops.module_alloc = mm_alloc;
	lkl_host_ops.module_free = mm_free;
}
