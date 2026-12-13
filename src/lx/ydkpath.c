/*
 * ydkpath: Linux のパスと Windows のパスを変換する (WSL の wslpath に当たるもの。オプションも同じ)。
 *   ydkpath [-a] [-u] 'C:\Users'      → /mnt/c/Users
 *   ydkpath -w /mnt/c/Users            → C:\Users
 *   ydkpath -m /mnt/c/Users            → C:/Users
 * 変換は lxpath.c (/proc/self/mountinfo の hostfs のマウントから)。wslpath と違うところ:
 * - hostfs の外 (ext4 のイメージの中など) は Windows から見えないので、\\wsl.localhost\... でなくエラーにする
 * - -u は U+F000 + 文字 (Windows で使えない文字を hostfs が置き換えたもの) を元の文字に戻す (Linux から見た名前になる)
 * - -w はリンクを全部たどる (wslpath は最後の部分のリンクだけ)
 */
#include "lxpath.h"

static void usage(void)
{
	lx_puts(2, "使い方: ydkpath [-a] [-u | -w | -m] パス\n"
		   "    -a  絶対パスにする\n"
		   "    -u  Windows のパスを Linux のパスにする (既定)\n"
		   "    -w  Linux のパスを Windows のパスにする\n"
		   "    -m  -w と同じで、区切りを '/' にする\n"
		   "例: ydkpath 'C:\\Users'\n");
}

int main(int argc, char **argv)
{
	int abs = 0, mode = 'u', i;
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--")) {
			i++;
			break;
		}
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			usage();
			return 0;
		}
		if (a[0] != '-' || !a[1])
			break;
		for (const char *p = a + 1; *p; p++) {
			if (*p == 'a')
				abs = 1;
			else if (*p == 'u' || *p == 'w' || *p == 'm')
				mode = *p;
			else {
				char o[2] = {*p, 0};
				lx_puts(2, "ydkpath: 知らないオプションです: -");
				lx_puts(2, o);
				lx_puts(2, "\n");
				usage();
				return 1;
			}
		}
	}
	if (i != argc - 1) {
		usage();
		return 1;
	}
	static char out[LXPATH_MAX];
	const char *path = argv[i];
	int r = mode == 'u' ? lxpath_to_lin(path, abs, out, sizeof out)
			    : lxpath_to_win(path, mode == 'w' ? '\\' : '/', abs, out, sizeof out);
	if (r < 0) {
		lx_puts(2, "ydkpath: ");
		lx_puts(2, path);
		lx_puts(2, r == LXPATH_TOOLONG ? ": 長すぎます\n"
			   : mode == 'u'       ? ": Linux から見えない場所です (ドライブがマウントされていないか、UNC のパス)\n"
					       : ": Windows のパスにできません (hostfs の外。/mnt/c などの下だけ)\n");
		return 1;
	}
	lx_puts(1, out);
	lx_puts(1, "\n");
	return 0;
}
