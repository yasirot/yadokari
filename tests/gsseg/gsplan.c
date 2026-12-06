/*
 * %gs の書き換え (src/runtime/gsseg.c) を、Linux のホストで ELF の共有ライブラリ (Firefox の libxul.so など) に当てて
 * 数える。ydkproc と同じ線形スイープで %gs の命令を探し、書き換え方ごとの数と、書き換えられない理由を出す。
 * -d なら、先頭の n 個のトランポリンを out.bin に書き、元の番地の一覧を出す (objdump で見比べる)
 *   gcc -O2 -I src/runtime -o gsplan tests/gsseg/gsplan.c src/runtime/gsseg.c src/runtime/x86dec.c
 *   ./gsplan libxul.so [-d 40 out.bin]
 */
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gsseg.h"
#include "x86dec.h"

static struct {
	long total, unsupported, lng, shortok, refused, pun3, pun4, displaced_gs;
	long refused_op[256];
} st;
static const u8 *img;
static uint64_t text_lo, text_hi;
static int dump_n;
static FILE *dump;
static uint64_t skip_until; /* 前のサイトが移した命令 */

/* 書き換えられない形の数: 前置き (66 f0 67 f2 f3 の印)、0F、オペコード、ModRM の reg ごと */
static long ukind[1 << 16];

static void count_kind(const u8 *p, int len)
{
	int i = 0, pf = 0;
	for (; i < len; i++) {
		u8 b = p[i];
		if (b == 0x66) pf |= 1;
		else if (b == 0xf0) pf |= 2;
		else if (b == 0x67) pf |= 4;
		else if (b == 0xf2) pf |= 8;
		else if (b == 0xf3) pf |= 16;
		else if (b != 0x65 && b != 0x2e && b != 0x36 && b != 0x3e && b != 0x26 && b != 0x64)
			break;
	}
	if (i < len && (p[i] & 0xf0) == 0x40)
		i++;
	if (i >= len)
		return;
	int is0f = p[i] == 0x0f, op = is0f && i + 1 < len ? p[i + 1] : p[i];
	int mi = i + 1 + is0f, reg = mi < len ? (p[mi] >> 3) & 7 : 0;
	ukind[(pf & 31) << 11 | is0f << 10 | op << 2 | (reg & 3)] += 1; /* reg は下 2 ビットだけ (表の大きさ) */
	(void)reg;
}

static void print_kinds(void)
{
	for (int n = 0; n < 30; n++) {
		long best = 0;
		int bi = -1;
		for (int i = 0; i < (1 << 16); i++)
			if (ukind[i] > best)
				best = ukind[i], bi = i;
		if (bi < 0)
			break;
		printf("    書き換えられない形 %6ld: 前置き%s%s%s%s%s %s%02x /reg%%4=%d\n", best, (bi >> 11) & 1 ? " 66" : "",
		       (bi >> 12) & 1 ? " f0" : "", (bi >> 13) & 1 ? " 67" : "", (bi >> 14) & 1 ? " f2" : "",
		       (bi >> 15) & 1 ? " f3" : "", (bi >> 10) & 1 ? "0f " : "", (bi >> 2) & 0xff, bi & 3);
		ukind[bi] = 0;
	}
}

static void site(uint64_t a, int len)
{
	const u8 *p = img + a;
	struct gs_insn g;
	int gl = gs_decode(p, (size_t)len, &g);
	st.total++;
	if (gl != len) {
		st.unsupported++;
		count_kind(p, len);
		if (st.unsupported <= 10) {
			printf("unsupported at %#lx:", (long)a);
			for (int i = 0; i < len; i++)
				printf(" %02x", p[i]);
			printf("\n");
		}
		return;
	}
	u8 buf[512];
	uint64_t tr = a + 0x17060000; /* 仮のトランポリンの番地 */
	size_t k = gs_emit(buf, &g, 0x1480);
	if (!k) {
		st.unsupported++;
		return;
	}
	if (len >= 5) {
		st.lng++;
	} else {
		int cov = len, ok = 1, b3 = 0, b4 = 0;
		while (cov < 5) {
			int fl, l = x86_insn_decode(img + a + cov, text_hi - (a + cov), &fl);
			if (cov == 3)
				b3 = 1;
			if (cov == 4)
				b4 = 1;
			struct gs_insn g2;
			if (l > 0 && gs_decode(img + a + cov, (size_t)l, &g2) == l)
				st.displaced_gs++;
			int r = l > 0 ? gs_reloc(buf + k, tr + k, img + a + cov, l, fl, a + cov, 0x1480) : -1;
			if (r < 0) {
				ok = 0;
				st.refused_op[l > 0 ? img[a + cov] : 0]++;
				break;
			}
			k += (size_t)r;
			cov += l;
		}
		if (!ok) {
			st.refused++;
			return;
		}
		st.shortok++;
		st.pun3 += b3;
		st.pun4 += b4;
		skip_until = a + (uint64_t)cov;
	}
	if (dump && dump_n > 0) {
		dump_n--;
		fwrite(buf, 1, k, dump);
		printf("site %#lx len %d -> %zu bytes\n", (long)a, len, k);
	}
}

static int oat_mode;
static long oat_rejected;

static void cb(uint64_t addr, int len, int flags, void *ctx)
{
	(void)flags;
	(void)ctx;
	if (len <= 0 || addr < skip_until)
		return;
	const u8 *p = img + addr;
	for (int i = 0; i < len && i < 14; i++) {
		u8 b = p[i];
		if (b == 0x65) {
			struct gs_insn g;
			if (oat_mode && gs_decode(p, (size_t)len, &g) == len && !gs_oat_form_ok(&g)) {
				if (++oat_rejected <= 5) {
					printf("oat: %%gs:disp32 でない形 %#lx:", (long)addr);
					for (int k = 0; k < len; k++)
						printf(" %02x", p[k]);
					printf("\n");
				}
				return;
			}
			site(addr, len);
			return;
		}
		if (!(b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
		      b == 0x26 || b == 0x64))
			return;
	}
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	int fd = open(argv[1], O_RDONLY);
	struct stat sb;
	if (fd < 0 || fstat(fd, &sb) < 0)
		return 1;
	img = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (argc >= 5 && !strcmp(argv[2], "-d")) {
		dump_n = atoi(argv[3]);
		dump = fopen(argv[4], "wb");
	}
	const Elf64_Ehdr *eh = (const void *)img;
	const Elf64_Shdr *sh = (const void *)(img + eh->e_shoff);
	/* ART の oat (.rodata が "oat\n" で始まる): メソッドの範囲ごとに走査し、%gs:disp32 の形だけを数える (gs.c と同じ) */
	const char *names = (const char *)img + sh[eh->e_shstrndx].sh_offset;
	const Elf64_Shdr *tx = NULL, *ro = NULL;
	for (int i = 0; i < eh->e_shnum; i++) {
		if (!strcmp(names + sh[i].sh_name, ".text"))
			tx = &sh[i];
		if (!strcmp(names + sh[i].sh_name, ".rodata"))
			ro = &sh[i];
	}
	if (tx && ro && !memcmp(img + ro->sh_offset, "oat\n", 4)) {
		uint64_t *r;
		size_t n = gs_oat_methods(img + tx->sh_offset, tx->sh_addr, tx->sh_size, img + ro->sh_offset, ro->sh_addr,
					  ro->sh_size, &r);
		size_t ntr = 0;
		uint64_t cov = 0;
		for (size_t i = 0; i < n; i++) {
			ntr += r[i * 2 + 1] - r[i * 2] == 8 && img[tx->sh_offset + (r[i * 2] - tx->sh_addr)] == 0x65;
			cov += r[i * 2 + 1] - r[i * 2];
		}
		printf("oat: 範囲 %zu (うちトランポリン %zu)、.text の %.1f%%\n", n, ntr, 100.0 * (double)cov / (double)tx->sh_size);
		if (n) {
			oat_mode = 1;
			text_lo = tx->sh_offset;
			text_hi = tx->sh_offset + tx->sh_size;
			for (size_t i = 0; i < n; i++) {
				uint64_t lo = r[i * 2] - tx->sh_addr + tx->sh_offset, hi = r[i * 2 + 1] - tx->sh_addr + tx->sh_offset;
				skip_until = 0;
				x86_sweep(img + lo, hi - lo, lo, cb, NULL);
			}
			free(r);
			printf("oat: %%gs:disp32 でないので捨てた %ld\n", oat_rejected);
			goto report;
		}
	}
	for (int i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_PROGBITS || !(sh[i].sh_flags & SHF_EXECINSTR))
			continue;
		/* ファイルの中の位置をそのまま番地として使う (トランポリンの距離の計算だけに使う) */
		text_lo = sh[i].sh_offset;
		text_hi = sh[i].sh_offset + sh[i].sh_size;
		x86_sweep(img + text_lo, sh[i].sh_size, text_lo, cb, NULL);
	}
report:
	printf("gs: %ld (書き換えられない形 %ld)\n", st.total, st.unsupported);
	printf("  5 バイト以上: %ld\n", st.lng);
	printf("  短い: 後ろを移せる %ld (4 バイト目に #UD %ld、5 バイト目に #UD %ld、移した %%gs %ld)、移せない %ld\n",
	       st.shortok, st.pun3, st.pun4, st.displaced_gs, st.refused);
	for (int i = 0; i < 256; i++)
		if (st.refused_op[i])
			printf("    移せない命令の先頭 %02x: %ld\n", i, st.refused_op[i]);
	print_kinds();
	if (dump)
		fclose(dump);
	return 0;
}
