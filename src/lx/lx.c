/*
 * Linux 側の道具の土台 (lx.h)。入口と、文字列と出力の小さな関数。
 */
#include "lx.h"

/* 入口。カーネルは %rsp に argc、その上に argv を置いて、16 バイトに揃えて飛んでくる。C の関数は呼ばれた直後
 * (%rsp が 8 ずれた形) を前提にするので、揃え直して call する */
__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	xor %ebp, %ebp\n"
	"	mov %rsp, %rdi\n"
	"	and $-16, %rsp\n"
	"	call lx_cstart\n"
	"	hlt\n");

char **lx_environ;

__attribute__((used, noreturn)) void lx_cstart(long *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);
	lx_environ = argv + argc + 1; /* argv の NULL の次から、NULL で終わる */
	int r = main(argc, argv);
	lx_flush();
	lx_exit(r);
}

void *memcpy(void *d, const void *s, size_t n)
{
	unsigned char *dd = d;
	const unsigned char *ss = s;
	while (n--)
		*dd++ = *ss++;
	return d;
}

void *memmove(void *d, const void *s, size_t n)
{
	unsigned char *dd = d;
	const unsigned char *ss = s;
	if (dd < ss)
		while (n--)
			*dd++ = *ss++;
	else
		while (n--)
			dd[n] = ss[n];
	return d;
}

void *memset(void *d, int c, size_t n)
{
	unsigned char *dd = d;
	while (n--)
		*dd++ = (unsigned char)c;
	return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *x = a, *y = b;
	for (; n; n--, x++, y++)
		if (*x != *y)
			return *x - *y;
	return 0;
}

size_t strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		if (*a != *b)
			return (unsigned char)*a - (unsigned char)*b;
		if (!*a)
			break;
	}
	return 0;
}

char *strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c)
			return (char *)s;
		if (!*s)
			return 0;
	}
}

const char *lx_getenv(const char *name)
{
	size_t n = strlen(name);
	for (char **e = lx_environ; e && *e; e++)
		if (!strncmp(*e, name, n) && (*e)[n] == '=')
			return *e + n + 1;
	return 0;
}

static char obuf[8192];
static size_t olen;
static int ofd = -1;

void lx_flush(void)
{
	size_t o = 0;
	while (o < olen) {
		ssize_t w = lx_write(ofd, obuf + o, olen - o);
		if (w <= 0)
			break;
		o += (size_t)w;
	}
	olen = 0;
}

void lx_puts(int fd, const char *s)
{
	if (fd != ofd) {
		lx_flush();
		ofd = fd;
	}
	for (size_t n = strlen(s); n;) {
		if (olen == sizeof obuf)
			lx_flush();
		size_t k = sizeof obuf - olen < n ? sizeof obuf - olen : n;
		memcpy(obuf + olen, s, k);
		olen += k, s += k, n -= k;
	}
}

ssize_t lx_read_file(const char *path, char *buf, size_t size)
{
	int fd = lx_openat(LX_AT_FDCWD, path, LX_O_RDONLY | LX_O_CLOEXEC);
	if (fd < 0)
		return fd;
	size_t n = 0;
	for (;;) {
		ssize_t r = lx_read(fd, buf + n, size - 1 - n);
		if (r <= 0)
			break;
		n += (size_t)r;
		if (n == size - 1)
			break;
	}
	lx_close(fd);
	buf[n] = 0;
	return (ssize_t)n;
}
