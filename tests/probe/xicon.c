/*
 * win32-rail の試し: 窓を出す前に _NET_WM_ICON (32x32 の赤と青) を付けた X の窓を出す (XWM がアイコンを渡すのが
 * Windows の窓より先になる、ふつうのアプリの形)。tests/win32rail-check.ps1 が Windows の窓のアイコンを見る
 *   gcc -o xicon xicon.c -lX11 && DISPLAY=:0 ./xicon [秒]
 */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 10;
	Display *d = XOpenDisplay(NULL);
	if (!d) {
		fprintf(stderr, "xicon: DISPLAY に繋げない\n");
		return 1;
	}
	Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 200, 120, 0, 0, 0xffffff);
	XStoreName(d, w, "xicon");
	XClassHint ch = {"xicon", "xicon"};
	XSetClassHint(d, w, &ch);
	/* 32 ビットの CARDINAL は Xlib では long の並び */
	static long icon[2 + 32 * 32];
	icon[0] = icon[1] = 32;
	for (int i = 0; i < 32 * 32; i++)
		icon[2 + i] = (i % 32) < 16 ? 0xffff0000 : 0xff0000ff;
	XChangeProperty(d, w, XInternAtom(d, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)icon, 2 + 32 * 32);
	XMapWindow(d, w);
	XFlush(d);
	printf("xicon: 0x%lx\n", w);
	fflush(stdout);
	sleep(secs);
	XCloseDisplay(d);
	return 0;
}
