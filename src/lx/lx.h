/*
 * Linux 側の道具 (src/lx。ydkpath など) の土台。libc を使わない静的な ELF にする (どのディストリの libc でも、
 * busybox だけのイメージでも動くように)。MSYS2 の clang (--target=x86_64-linux-gnu) と ld.lld でビルドし
 * (tools/build/build-progs.sh)、ydkd に埋め込む。ydkd は起動のたびに tmpfs の /usr/lib/ydk に書き出す
 * (src/boot/boot.c の boot_lxtools)。
 */
#pragma once

typedef unsigned long size_t;
typedef long ssize_t;

#define LX_AT_FDCWD (-100)
#define LX_O_RDONLY 0
#define LX_O_DIRECTORY 0200000
#define LX_O_CLOEXEC 02000000
#define LX_O_PATH 010000000
#define LX_ENOENT 2

static inline long lx_sys(long n, long a, long b, long c, long d)
{
	long r;
	register long r10 __asm__("r10") = d;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
	return r;
}
static inline long lx_sys6(long n, long a, long b, long c, long d, long e, long f)
{
	long r;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	__asm__ volatile("syscall"
			 : "=a"(r)
			 : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
			 : "rcx", "r11", "memory");
	return r;
}
static inline ssize_t lx_read(int fd, void *b, size_t n) { return lx_sys(0, fd, (long)b, (long)n, 0); }
static inline ssize_t lx_write(int fd, const void *b, size_t n) { return lx_sys(1, fd, (long)b, (long)n, 0); }
static inline int lx_close(int fd) { return (int)lx_sys(3, fd, 0, 0, 0); }
static inline int lx_openat(int dfd, const char *p, int fl) { return (int)lx_sys(257, dfd, (long)p, fl, 0); }
static inline ssize_t lx_readlink(const char *p, char *b, size_t n)
{
	return lx_sys(267, LX_AT_FDCWD, (long)p, (long)b, (long)n);
}
static inline long lx_getcwd(char *b, size_t n) { return lx_sys(79, (long)b, (long)n, 0, 0); }
static inline long lx_ioctl(int fd, unsigned long req, void *arg) { return lx_sys(16, fd, (long)req, (long)arg, 0); }
__attribute__((noreturn)) static inline void lx_exit(int code)
{
	for (;;)
		lx_sys(231 /* exit_group */, code, 0, 0, 0);
}

/* 文字列 (コンパイラが memcpy などを呼ぶことがあるので、その名前で用意する) */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strchr(const char *s, int c);

/* 出力 (書き込みをまとめる。lx_flush で出す) */
void lx_puts(int fd, const char *s);
void lx_flush(void);

/* ファイルを読む (NUL で終える)。読んだ長さか負のエラー */
ssize_t lx_read_file(const char *path, char *buf, size_t size);

/* 環境変数 (NULL で終わる "名前=値" の並び) と、名前で引いた値 (無ければ NULL) */
extern char **lx_environ;
const char *lx_getenv(const char *name);

/* 各道具の入口 (lx.c の _start が呼ぶ) */
int main(int argc, char **argv);
