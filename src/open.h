/*
 * ydkopen (Linux から URL とファイルを Windows の既定のアプリで開く) の受け渡しの形。Linux 側の道具 (src/lx/ydkopen.c)
 * と ydkd (src/ydkd/open.c) が使う。
 *
 * 道具は OPEN_SOCK (ydkd が LKL の中で待つ unix ソケット) につなぎ、struct open_req と文字列 (NUL で終わる) を送る。
 * ydkd は int を 1 つ返す: 0 なら開いた。-4095 から -1 は Linux のエラー (-EPERM は決まりで断った)、ほかは Windows の
 * エラー (GetLastError)
 */
#pragma once

#define OPEN_SOCK "/usr/lib/ydk/open.sock"
#define OPEN_MAGIC 0x6f786479u /* "ydxo" */
/* 文字列の長さの上限 (NUL を除く) */
#define OPEN_MAX 8192

enum {
	OPEN_URL = 1,  /* URL ("scheme:...")。file: は送らない (道具がパスにする) */
	OPEN_FILE = 2, /* ファイルかフォルダーの Windows のパス (X:\...) */
};

struct open_req {
	unsigned magic, len; /* len は open_req を含む全体 */
	unsigned kind;
	unsigned pad;
};
