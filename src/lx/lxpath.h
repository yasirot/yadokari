/*
 * Linux のパスと Windows のパスの変換 (ydkpath と interop の中継が使う)。/proc/self/mountinfo の hostfs のマウント
 * (ソースが "C:/" や "G:/dir/root"、root の欄がその中のフォルダー) から決めるので、ydkd に聞かずに済み、マウントの
 * 名前空間ごと (コンテナの中の bind など) に正しい。
 * 名前の中の Windows で使えない文字 (制御文字と \ : * ? " < > |) は、hostfs と同じく U+F000 を足した文字にする
 * (src/boot/hostfs.c の escaped。WSL の DrvFs と同じ)。
 */
#pragma once
#include "lx.h"

#define LXPATH_MAX 4096

/* 変換できない (hostfs の外、ドライブが見えない、UNC など) */
#define LXPATH_NOTWIN (-1)
/* 長すぎる */
#define LXPATH_TOOLONG (-2)

/*
 * Linux のパスを Windows のパスにする。sep は '\\' (-w) か '/' (-m)。absolute が 0 なら、無い相対パスは相対のまま
 * 返す (wslpath と同じ。あるものと ".." で上に出るものは絶対パスにする)。リンクは、hostfs の外を通るときだけたどる。
 * 終わりの '/' は残す。成功で 0
 */
int lxpath_to_win(const char *lin, int sep, int absolute, char *out, size_t n);

/*
 * Windows のパス ("C:\Users"、"c:/x"、"\\?\C:\x") を Linux のパスにする。同じ Windows の場所が複数のマウントに
 * 見えるときは、書けるマウント、Windows の側で長く一致するもの (ドライブより、フォルダーを / にした rootfs)、の順に
 * 選ぶ (/usr/lib/wsl/drivers のような読むだけのものは選ばない)。比べるときは ASCII の大文字と小文字を区別しない。
 * 相対パスは absolute が 0 なら相対のまま ('\' を '/' にする)。成功で 0
 */
int lxpath_to_lin(const char *win, int absolute, char *out, size_t n);
