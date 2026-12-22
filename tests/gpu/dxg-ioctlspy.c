/* 試験: LD_PRELOAD で ioctl を包み、'G' の ioctl (/dev/dxg) の番号、戻り値と、構造体の前後の中身を標準エラーに書く。
 * WSL の libdxcore.so が出す ioctl を外から見る (yadokari の libdxcore と比べる)
 *   gcc -O2 -shared -fPIC -o ioctlspy.so ioctlspy.c -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

static void dump(const char *tag, unsigned nr, const unsigned char *p, int n)
{
	fprintf(stderr, "spy %s %02x:", tag, nr);
	for (int i = 0; i < n; i++)
		fprintf(stderr, "%s%02x", i % 8 ? "" : " ", p[i]);
	fprintf(stderr, "\n");
}

int ioctl(int fd, unsigned long req, ...)
{
	static int (*real)(int, unsigned long, void *);
	if (!real)
		real = (int (*)(int, unsigned long, void *))dlsym(RTLD_NEXT, "ioctl");
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	unsigned type = (req >> 8) & 0xff, nr = req & 0xff;
	/* 中身を書く ioctl: 環境変数 SPY_ALL があれば全部、無ければ資源の確保と共有 */
	int want = type == 'G' && arg &&
		   (getenv("SPY_ALL") || nr == 0x06 || nr == 0x3f || nr == 0x40 || nr == 0x41 || nr == 0x42 || nr == 0x13);
	if (want)
		dump("in ", nr, arg, 96);
	/* QueryAdapterInfo の QUERYREGISTRY (48): Windows の形 (UTF-16) の名前と、ValueType 以降の欄 */
	unsigned char *qr = NULL;
	unsigned qrsz = 0;
	if (type == 'G' && nr == 0x09 && arg && ((uint32_t *)arg)[1] == 48) {
		qr = *(unsigned char **)((char *)arg + 8);
		qrsz = ((uint32_t *)arg)[4];
	}
	int r = real(fd, req, arg);
	if (qr && qrsz >= 560) {
		fprintf(stderr, "spy qr size %u name '", qrsz);
		for (int i = 0; i < 260 && qr[8 + 2 * i]; i++)
			fputc(qr[8 + 2 * i], stderr);
		fprintf(stderr, "' type %u flags 0x%x\n", ((uint32_t *)qr)[0], ((uint32_t *)qr)[1]);
		dump("qr tail", 48, qr + 528, 48);
	}
	if (type == 'G')
		fprintf(stderr, "spy ioctl %02x size %lu = %d\n", nr, (req >> 16) & 0x3fff, r);
	if (want)
		dump("out", nr, arg, 96);
	return r;
}
