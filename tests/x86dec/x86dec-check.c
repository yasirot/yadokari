/*
 * x86dec の検証用 (Linux 上でビルドして使う)。ELF の実行可能セクションを ydkrun と同じ
 * x86_sweep でたどり、各命令の先頭アドレスを1行ずつ出す。syscall なら末尾に " S"、
 * デコードできなければ " BAD"。使い方は tests/x86dec/x86dec-check.py を参照。
 */
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "../../src/runtime/x86dec.h"

static void cb(uint64_t addr, int len, int sc, void *ctx)
{
	(void)ctx;
	printf("%lx%s\n", (unsigned long)addr, len < 0 ? " BAD" : (sc & X86_F_SYSCALL) ? " S" : "");
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	int fd = open(argv[1], O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0)
		return 1;
	const u8 *f = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (f[EI_CLASS] == ELFCLASS32) {
		/* i386: 32 ビットのモードで読む */
		const Elf32_Ehdr *eh = (const void *)f;
		const Elf32_Shdr *sh = (const void *)(f + eh->e_shoff);
		for (int s = 0; s < eh->e_shnum; s++) {
			if (sh[s].sh_type != SHT_PROGBITS || !(sh[s].sh_flags & SHF_EXECINSTR))
				continue;
			x86_sweep_mode(f + sh[s].sh_offset, sh[s].sh_size, sh[s].sh_addr, cb, NULL, 1);
		}
		return 0;
	}
	const Elf64_Ehdr *eh = (const void *)f;
	const Elf64_Shdr *sh = (const void *)(f + eh->e_shoff);
	for (int s = 0; s < eh->e_shnum; s++) {
		if (sh[s].sh_type != SHT_PROGBITS || !(sh[s].sh_flags & SHF_EXECINSTR))
			continue;
		x86_sweep(f + sh[s].sh_offset, sh[s].sh_size, sh[s].sh_addr, cb, NULL);
	}
	return 0;
}
