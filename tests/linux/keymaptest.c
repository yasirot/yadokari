/*
 * Weston の keymap の渡し方: memfd (無ければ消した一時ファイル) に MAP_SHARED で書いて munmap し、同じプロセスと fork の
 * 子が PROT_READ / MAP_PRIVATE で写して読む (読むだけの MAP_PRIVATE は ydkd の区画のビューになる。docs/architecture.md)。
 * keymaptest [大きさ]
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int check(int fd, size_t sz, const char *who)
{
	char *p = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) {
		printf("%s: mmap に失敗\n", who);
		return 1;
	}
	size_t bad = 0;
	for (size_t i = 0; i < sz - 1; i++)
		if (p[i] != (char)('a' + i % 26))
			bad++;
	printf("%s: %s (違うバイト %zu、先頭 '%.8s')\n", who, bad ? "NG" : "OK", bad, p);
	munmap(p, sz);
	return bad != 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	size_t sz = argc > 1 ? strtoul(argv[1], 0, 0) : 65536;
	int fd = memfd_create("weston-shared", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	printf("memfd_create: %s\n", fd >= 0 ? "使える" : "使えない (一時ファイル)");
	if (fd < 0) {
		char path[] = "/tmp/weston-shared-XXXXXX";
		fd = mkostemp(path, O_CLOEXEC);
		unlink(path);
	}
	if (ftruncate(fd, sz) < 0)
		return 2;
	char *w = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	for (size_t i = 0; i < sz - 1; i++)
		w[i] = 'a' + i % 26;
	w[sz - 1] = 0;
	munmap(w, sz);
	int r = check(fd, sz, "同じプロセス");
	pid_t p = fork();
	if (p == 0)
		_exit(check(fd, sz, "fork の子"));
	int st;
	waitpid(p, &st, 0);
	return r | WEXITSTATUS(st);
}
