/*
 * interop (Linux から Windows の .exe を動かす) の受け渡しの形。Linux 側の中継 (src/lx/interop.c) と ydkd
 * (src/ydkd/interop.c) が使う。
 *
 * 1. 中継は IX_SOCK (ydkd が LKL の中で待つ unix ソケット) につなぎ、struct ix_req と文字列を 1 つの sendmsg で送る。
 *    SCM_RIGHTS で、標準入力、標準出力、標準エラーの通り道 (socketpair の片方) を 3 つ付ける
 * 2. ydkd は Windows のプロセスを作って struct ix_reply を返す
 * 3. その後は struct ix_msg を送り合う (中継から: IX_RESIZE、IX_SIGNAL。ydkd から: IX_EXIT)
 *
 * 文字列は ix_req の後ろに、.exe の Windows のパス、作業フォルダーの Windows のパス (Windows から見えなければ空)、
 * 引数 (argv[1] から argc 個) を NUL で区切って並べる。argv[0] は ydkd が .exe のパスにする。その後ろの終わりまでは、
 * Windows のプログラムに足す環境変数 ("名前=値"。WSLENV に挙がったもの) を NUL で区切って並べる
 */
#pragma once

#define IX_SOCK "/usr/lib/ydk/interop.sock"
#define IX_TOOL "/usr/lib/ydk/interop"
#define IX_MAGIC 0x31786479u /* "ydx1" */
/* 標準入力と標準出力が端末: 疑似コンソール (ConPTY) で動かす。標準エラーも端末に出る */
#define IX_F_PTY 1u
/* 端末がカーソルの位置の問い合わせ (ESC[6n) に答えた: 疑似コンソールにカーソルの位置を引き継がせる
 * (PSEUDOCONSOLE_INHERIT_CURSOR)。引き継がせると、疑似コンソールは起動のときに端末に問い合わせて答えを待つので、
 * 答えない端末 (script の後ろが /dev/null など) では止まる */
#define IX_F_CURSOR 2u
/* ix_req と文字列の合計の上限 (分けたときの broker の受け渡しの枠 BK_DATA に入る大きさ) */
#define IX_REQ_MAX (60u * 1024)

struct ix_req {
	unsigned magic, len; /* len は ix_req を含む全体 */
	unsigned flags;
	unsigned short cols, rows; /* IX_F_PTY のときの端末の大きさ */
	unsigned argc;
	unsigned pad;
};

/* err: 0 なら動いた。-4095 から -1 は Linux のエラー、ほかは Windows のエラー (GetLastError。0xC0070005 のように上の
 * 桁が立ち、int では負になるものもある) */
struct ix_reply {
	int err;
	unsigned pid;
};

enum {
	IX_RESIZE = 1, /* a 桁、b 行 */
	IX_SIGNAL,     /* a シグナルの番号 */
	IX_EXIT,       /* a 終了コード (Windows の 32 ビット)、b 終わらせたシグナル (シグナルで終わらせたとき。ほかは 0) */
};

struct ix_msg {
	unsigned type, a, b;
};
