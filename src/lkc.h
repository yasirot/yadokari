/*
 * ydk.exe (クライアント) と常駐の ydkd (ydkd serve) の間の取り決め (Phase 3d)。
 *
 * 名前付きパイプ \\.\pipe\ydkd-<名前> (既定の名前は default) の上を、枠 (struct lkc_hdr + 中身) で
 * やりとりする。1つのつながりが Linux のプロセス1つ (セッション) に当たる。
 *
 * クライアント → ydkd: LKC_START を最初に1回。その後 LKC_STDIN / LKC_STDIN_EOF / LKC_RESIZE /
 *   LKC_SIGNAL。LKC_SHUTDOWN は LKC_START の代わりに送り、ydkd を止める。LKC_PS も LKC_START の代わりで、
 *   プロセスの一覧を返す (ydk --ps)。
 * ydkd → クライアント: LKC_STDOUT / LKC_STDERR、最後に LKC_EXIT (終了コード) か LKC_ERROR (文字列)。
 */
#pragma once
#include <stdint.h>

#define LKC_PIPE_FMT "\\\\.\\pipe\\ydkd-%s"
#define LKC_MAX_PAYLOAD (64u << 10)

enum {
	LKC_START = 1,     /* struct lkc_start */
	LKC_STDIN = 2,     /* 入力のデータ */
	LKC_STDIN_EOF = 3, /* 入力の終わり (パイプのとき) */
	LKC_RESIZE = 4,    /* uint16_t rows, cols */
	LKC_SIGNAL = 5,    /* uint32_t シグナル (プロセスグループに送る。端末でないときの Ctrl-C) */
	LKC_SHUTDOWN = 6,  /* ydkd を止める */
	LKC_PS = 7,        /* LKC_START の代わり: 動いている Linux のプロセスの一覧を LKC_STDOUT で返し、LKC_EXIT */
	LKC_WIN32RAIL = 8, /* LKC_START の代わり: win32-rail の Weston (internal/gui.md) を起動し (動いていればそのまま)、
	                    * Wayland と X の待ち受けができたら LKC_EXIT (0)。起動できなければ LKC_ERROR。中身が "gpu" なら
	                    * win32-gpu-rail (窓を DirectComposition で GPU に出す)。違う形が動いていれば断る */
	LKC_STDOUT = 16,
	LKC_STDERR = 17,
	LKC_EXIT = 18,     /* uint32_t 終了コード (シグナルなら 128 + 番号) */
	LKC_ERROR = 19,    /* 文字列 (始められなかった理由)。続けて LKC_EXIT */
};

struct lkc_hdr {
	uint32_t type, len;
};

#define LKC_F_TTY 1   /* 端末 (pty) にする。クライアントがコンソールのとき */
#define LKC_F_LOGIN 2 /* argv が無い: ユーザーのシェルをログインシェルとして */
/* 重ねない root で動かすつもり (ydk --no-upper)。ydkd は、上の層を重ねて動いているのにこれが付いている、または
 * ydk.conf の upper を --no-upper で外して動いているのにこれが無い、という食い違いを断る (LKC_ERROR)。
 * 気づかないうちに元の root に書いたり、上の層に書いたりしないように */
#define LKC_F_NOUPPER 8
#define LKC_F_SYSTEM 4 /* システムディストリ (/mnt/ydkg/distro) で root として動かす (ydk --system。wsl --system と同じ) */

/* strings: ユーザー名 (空なら root)、作業ディレクトリ (空ならホーム)、argv[0..argc-1]、
 * 追加の環境変数 envp[0..envc-1] を NUL 区切りで */
struct lkc_start {
	uint32_t flags;
	uint16_t rows, cols;
	uint32_t argc, envc;
	char strings[];
};
