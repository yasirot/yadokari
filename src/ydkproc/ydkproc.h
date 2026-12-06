/*
 * ydkproc: Linux のプロセス1つを動かす Windows プロセス。LKL は持たず、syscall は
 * 受け渡し領域 (src/lkp.h) を通して ydkd に送る。Linux のスレッドごとにスロットが1つ。
 */
#pragma once
#include "../lkp.h"
#include "../runtime/runtime.h"

/* rpc.c */
/* いまのスレッドのスロット (lk_thread_attach で切り替わる) */
extern __thread struct lkp_slot *rpc_slot;
/* 調査用 (main.c): 環境変数 YDK_DBG のデバッガを自分に付ける */
void dbg_attach_self(int forked);
/* ydkd が閉じ込めて起動したか (main.c が YDK_SANDBOX_GPU を見て決める。fork の子は受け継ぐ) */
extern int rpc_sandboxed;
/* 最初のスレッドの通信路を作り、呼んだスレッドのものにする。戻り値は linux_start に渡す */
void *rpc_init(struct lkp_slot *slot, HANDLE section, HANDLE req, HANDLE resp, HANDLE sig, HANDLE srv);
/* 詰め替え済みの引数で ydkd に1往復する */
i64 rpc_call(long nr, const i64 *args);

/* marshal.c: 引数をスロットのデータ部に詰め替えて rpc_call し、結果を書き戻す */
i64 marshal_call(long nr, i64 *args);
