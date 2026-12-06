/*
 * Android の linker (bionic の ElfReader) と同じ形でライブラリを写してから fork し、子の ydkproc が Windows の
 * コミットをどれだけ使うかを測る (src/runtime/sys.c の seg_view)。
 *   segfork 子の数 秒 ライブラリ...
 * 1. ライブラリごとに、PT_LOAD の全体の長さに 256KB の詰め物を足して PROT_NONE で予約し、256KB 境界の先頭を選んで
 *    前後を munmap する (ReserveWithAlignmentPadding)
 * 2. PT_LOAD ごとに MAP_FIXED | MAP_PRIVATE でファイルを写し、bss を匿名の MAP_FIXED で置く (LoadSegments)
 * 3. 読むだけ / 実行のセグメントの全ページを読む
 * 4. 子を fork し、子は秒数だけ眠る。親は子を待つ (この間に ydk --ps で ydkproc の pid を見て、Windows の側で
 *    Get-Process の PrivateMemorySize64 を見る)
 * 最後に、写した範囲の中身がファイルと同じか (書き換えた syscall の命令の分だけ違う) を確かめる。
 * gcc -O2 -o segfork segfork.c
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096ul
#define ALIGN (256ul << 10)

struct lib {
	const char *path;
	uint8_t *base;
	size_t size;
	size_t ro, rw;
};

static int load(struct lib *L)
{
	int fd = open(L->path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(L->path);
		return -1;
	}
	Elf64_Ehdr eh;
	if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG)) {
		fprintf(stderr, "%s: ELF でない\n", L->path);
		return -1;
	}
	Elf64_Phdr ph[64];
	if (eh.e_phnum > 64 || pread(fd, ph, eh.e_phnum * sizeof ph[0], eh.e_phoff) != (ssize_t)(eh.e_phnum * sizeof ph[0]))
		return -1;
	uint64_t lo = ~0ull, hi = 0;
	for (int i = 0; i < eh.e_phnum; i++)
		if (ph[i].p_type == PT_LOAD) {
			if (ph[i].p_vaddr < lo)
				lo = ph[i].p_vaddr;
			if (ph[i].p_vaddr + ph[i].p_memsz > hi)
				hi = ph[i].p_vaddr + ph[i].p_memsz;
		}
	lo &= ~(PG - 1);
	hi = (hi + PG - 1) & ~(PG - 1);
	size_t size = hi - lo;
	/* 詰め物を足して予約し、ALIGN 境界の先頭 (乱数の代わりに 1 つ目) を選んで前後を外す */
	size_t msize = ((size + ALIGN - 1) & ~(ALIGN - 1)) + ALIGN - PG;
	uint8_t *m = mmap(NULL, msize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) {
		perror("mmap 予約");
		return -1;
	}
	uint8_t *start = (uint8_t *)(((uintptr_t)m + ALIGN - 1) & ~(ALIGN - 1));
	if (start > m)
		munmap(m, start - m);
	if (m + msize > start + size)
		munmap(start + size, m + msize - (start + size));
	uint64_t bias = (uint64_t)start - lo;
	for (int i = 0; i < eh.e_phnum; i++) {
		Elf64_Phdr *p = &ph[i];
		if (p->p_type != PT_LOAD)
			continue;
		uint64_t seg_start = p->p_vaddr + bias, seg_end = seg_start + p->p_memsz;
		uint64_t seg_page_start = seg_start & ~(PG - 1), seg_page_end = (seg_end + PG - 1) & ~(PG - 1);
		uint64_t seg_file_end = seg_start + p->p_filesz;
		uint64_t file_page_start = p->p_offset & ~(PG - 1);
		uint64_t file_length = p->p_offset + p->p_filesz - file_page_start;
		int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) |
			   (p->p_flags & PF_X ? PROT_EXEC : 0);
		if (file_length) {
			void *a = mmap((void *)seg_page_start, file_length, prot, MAP_FIXED | MAP_PRIVATE, fd, file_page_start);
			if (a == MAP_FAILED) {
				fprintf(stderr, "%s: セグメント %d を写せない: %s\n", L->path, i, strerror(errno));
				return -1;
			}
			if (prot & PROT_WRITE)
				L->rw += (file_length + PG - 1) & ~(PG - 1);
			else
				L->ro += (file_length + PG - 1) & ~(PG - 1);
		}
		if ((p->p_flags & PF_W) && (seg_file_end & (PG - 1)))
			memset((void *)seg_file_end, 0, PG - (seg_file_end & (PG - 1)));
		seg_file_end = (seg_file_end + PG - 1) & ~(PG - 1);
		if (seg_page_end > seg_file_end) {
			void *z = mmap((void *)seg_file_end, seg_page_end - seg_file_end, prot, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE,
				       -1, 0);
			if (z == MAP_FAILED) {
				fprintf(stderr, "%s: bss を置けない: %s\n", L->path, strerror(errno));
				return -1;
			}
		}
	}
	/* 読むだけのセグメントを全部読む */
	volatile uint8_t sum = 0;
	for (int i = 0; i < eh.e_phnum; i++)
		if (ph[i].p_type == PT_LOAD && !(ph[i].p_flags & PF_W) && (ph[i].p_flags & PF_R))
			for (uint64_t a = (ph[i].p_vaddr + bias) & ~(PG - 1); a < ph[i].p_vaddr + bias + ph[i].p_filesz; a += PG)
				sum += *(uint8_t *)a;
	L->base = start;
	L->size = size;
	close(fd);
	return 0;
}

/* 読むだけのセグメントの中身をファイルと比べる。違うバイト数 (syscall の書き換えで少しは違う)。読めなければ -1 */
static long verify(struct lib *L)
{
	int fd = open(L->path, O_RDONLY | O_CLOEXEC);
	Elf64_Ehdr eh;
	Elf64_Phdr ph[64];
	if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || eh.e_phnum > 64 ||
	    pread(fd, ph, eh.e_phnum * sizeof ph[0], eh.e_phoff) != (ssize_t)(eh.e_phnum * sizeof ph[0])) {
		close(fd);
		return -1;
	}
	uint64_t lo = ~0ull;
	for (int i = 0; i < eh.e_phnum; i++)
		if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < lo)
			lo = ph[i].p_vaddr;
	uint64_t bias = (uint64_t)L->base - (lo & ~(PG - 1));
	long diff = 0;
	static uint8_t buf[1 << 20];
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || (ph[i].p_flags & PF_W))
			continue;
		for (uint64_t o = 0; o < ph[i].p_filesz; o += sizeof buf) {
			size_t n = ph[i].p_filesz - o < sizeof buf ? ph[i].p_filesz - o : sizeof buf;
			if (pread(fd, buf, n, ph[i].p_offset + o) != (ssize_t)n) {
				close(fd);
				return -1;
			}
			const uint8_t *mem = (const uint8_t *)(ph[i].p_vaddr + bias + o);
			for (size_t k = 0; k < n; k++)
				diff += mem[k] != buf[k];
		}
	}
	close(fd);
	return diff;
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "segfork 子の数 秒 ライブラリ...\n");
		return 2;
	}
	int n = atoi(argv[1]), secs = atoi(argv[2]);
	int nl = argc - 3;
	struct lib *L = calloc(nl, sizeof *L);
	size_t ro = 0, rw = 0;
	for (int i = 0; i < nl; i++) {
		L[i].path = argv[3 + i];
		if (load(&L[i]) < 0)
			return 1;
		ro += L[i].ro;
		rw += L[i].rw;
	}
	printf("写した: 読むだけ/実行 %zu MB、書ける %zu MB (%d 個)\n", ro >> 20, rw >> 20, nl);
	fflush(stdout);
	pid_t *kids = calloc(n, sizeof *kids);
	for (int i = 0; i < n; i++) {
		kids[i] = fork();
		if (kids[i] == 0) {
			/* 子: 中身を 1 回読んで眠る */
			volatile uint8_t s = 0;
			for (int j = 0; j < nl; j++)
				s += L[j].base[0];
			sleep(secs);
			_exit(0);
		}
		if (kids[i] < 0) {
			perror("fork");
			break;
		}
	}
	printf("親 %d、子", getpid());
	for (int i = 0; i < n; i++)
		printf(" %d", kids[i]);
	printf("\n");
	fflush(stdout);
	for (int i = 0; i < n; i++)
		if (kids[i] > 0)
			waitpid(kids[i], NULL, 0);
	for (int i = 0; i < nl; i++)
		printf("%s: 0x%lx+%zu、ファイルと違うバイト %ld\n", L[i].path, (unsigned long)L[i].base, L[i].size, verify(&L[i]));
	/* 外して終わる (munmap の道も通す) */
	for (int i = 0; i < nl; i++)
		if (munmap(L[i].base, L[i].size))
			perror("munmap");
	return 0;
}
