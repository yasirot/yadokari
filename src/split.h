/*
 * ydkd の broker とカーネル側の間の受け渡し (src/ydkd/split.c。docs/ydkd-split.md)。
 *
 * broker が作る共有メモリ (struct bk_area) に、要求の枠 (struct bk_slot) が BK_SLOTS 個ある。枠ごとにイベントが
 * 2 つ (頼んだ、答えた) あり、broker は枠ごとにスレッドを 1 つ持って待つ。
 * - 枠 0 は LKL のホスト操作 (hostfs、hostsock) だけが使う。LKL の CPU が複数なら同時にも呼ばれるので、bk_call_host が 1 つずつにする
 * - 枠 1 からはそのほか (ydkproc の起動、パイプやソケットの受け付けなど)。空いている枠を取って使う
 *
 * broker は枠の中身を自分のメモリに 1 度だけコピーしてから確かめる (カーネル側は信用しない。いつでも書き換えられる)。
 * カーネル側へ渡すハンドルは、broker がカーネル側のプロセスに複製し、その値を h[] に書く。
 */
#pragma once
#include <stdint.h>

#define BK_SLOTS 16
#define BK_DATA (64 * 1024)

/* 要求の種類 */
enum {
	BK_PING = 1,
	/* hostfs (src/boot/hostfs.c): パスの操作。a[] と data の中身は hostfs.c の hostfs_serve が決める */
	BK_HOSTFS = 0x100,
	/* hostsock (src/boot/hostsock.c): ソケットを作る (a[0] family、a[1] type、a[2] protocol) */
	BK_SOCKET = 0x200,
	/* ICMP のハンドル (a[0] は AF_INET か AF_INET6) */
	BK_ICMP,
	/* listen のソケット (a[0] はカーネル側のハンドルの値) で受け付ける */
	BK_ACCEPT,
	/* ydkproc の起動 (src/ydkd/server.c) */
	BK_SPAWN = 0x300,
	/* ydkproc を入れるジョブ (問い合わせの権限。fork の子を確かめる) */
	BK_JOB,
	/* パイプ ydkd-<名前> につないできたもの (相手を確かめたもの) を 1 つ受け取る (待つ) */
	BK_SESSION_ACCEPT = 0x400,
	/* 中継のパイプ (a[0] は番号) につないできたものを 1 つ受け取る */
	BK_RELAY_ACCEPT,
	/* Weston の RDP の待ち受けにつないできたもの (相手を確かめたもの) を 1 つ受け取る */
	BK_RDP_ACCEPT,
	/* 音: broker がパイプを作って読み手を始め、書く側をカーネル側に渡す (1 度だけ。src/ydkd/audio.c) */
	BK_AUDIO = 0x500,
	/* カーネル側に渡す Windows の値 (src/boot/boot.c の boot_winenv_collect。"名前=値" の行) */
	BK_ENV = 0x600,
	/* 走査のキャッシュのファイル (src/ydkd/scancache.c)。h[1]、h[2] は ydkproc.exe の版 */
	BK_SCANFILE = 0x700,
	/* interop (src/ydkd/interop.c): Windows のプロセスを作る (a[0] flags、a[1] 桁、a[2] 行、a[3] 引数の数、data は
	 * ix_req の後ろの文字列)。r は番号、h[] はプロセスとパイプ、data は Windows のエラーと pid */
	BK_INTEROP = 0x800,
	BK_INTEROP_RESIZE,  /* a[0] 番号、a[1] 桁、a[2] 行 */
	BK_INTEROP_SIGNAL,  /* a[0] 番号、a[1] シグナル。ジョブを終わらせたら r が 1 */
	BK_INTEROP_RELEASE, /* a[0] 番号 */
	/* ydkopen (src/ydkd/open.c): URL かファイルを開く (a[0] 種類、data は文字列)。r は 0 か Linux のエラー (負) か
	 * Windows のエラー (正) */
	BK_OPEN = 0x900,
};

struct bk_slot {
	volatile long state; /* 0 空き、1 頼んだ、2 答えた */
	/* 相手を待って眠っているか (イベントで起こすのはこのときだけ。眠る前に少し回って待つ) */
	volatile long bsleep, ksleep;
	uint32_t op;
	uint32_t len; /* data の長さ (頼むときは入力、答えるときは出力) */
	int64_t a[8]; /* 値の引数 */
	int64_t r;    /* 戻り値 (負は Linux のエラー) */
	int64_t h[4]; /* 答え: カーネル側のハンドルの値など */
	_Alignas(16) unsigned char data[BK_DATA];
};

struct bk_area {
	/* イベントのハンドルの値 (カーネル側が受け継いだもの。broker は自分の控えを使い、ここは読まない) */
	uint64_t req_ev[BK_SLOTS], resp_ev[BK_SLOTS];
	struct bk_slot s[BK_SLOTS];
};

/* カーネル側に渡す起動の情報 (broker が Windows から調べたもの。カーネル側は閉じ込めたあと調べられない) */
#define BK_ENV_MAX 4096
