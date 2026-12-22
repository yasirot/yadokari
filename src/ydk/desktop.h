/* ydk --desktop (desktop.c。internal/history/usability.md の「デスクトップ」) */
#ifndef YDK_DESKTOP_H
#define YDK_DESKTOP_H

/* xfce、weston、apps、rail、win32-rail、win32-gpu-rail */
/* main.c: ydk --no-upper (desktop.c が起動する ydk.exe にも付ける。重ねずに動く ydkd は付けないセッションを断る) */
extern int ydk_no_upper;
int desktop_mode_ok(const char *mode);
/* win32-rail か win32-gpu-rail (どちらも ydkd が Weston を起動する) */
int desktop_is_win32rail(const char *mode);
/*
 * win32-rail (ydkd が起動する Weston の win32-backend.so。internal/gui.md) を ydk --desktop <mode> で用意し、
 * 待ち受けまで待つ。ydk.conf の gui = win32-rail (win32-gpu-rail) のとき、ydk のたびに呼ぶ。0 は使える、ほかは失敗
 */
int desktop_win32rail_ensure(const char *name, const char *mode);
/*
 * ydkd につないだ後、セッションを始める前に呼ぶ。Windows 側 (VcXsrv) を用意し、LKL の中で動かすコマンド
 * (setsid -f /usr/local/bin/ydk-desktop ...) を *cmdv / *cmdc に入れる。*user が空なら desktop-user にする。
 * *system が 1 なら、そのコマンドはシステムディストリで動かす (LKC_F_SYSTEM。weston)。
 * 戻り値: 0 ならそのコマンドを動かす、1 なら動かすものが無い (Weston がもう動いている)、-1 は失敗
 */
int desktop_start(const char *name, const char *mode, const char **user, char ***cmdv, int *cmdc, int *system);
/* セッションが終わった後 (Weston なら待ち受けを待って ydkrdp.exe か mstsc を開く)。終了コードを返す */
int desktop_finish(int code);
/*
 * apps (VcXsrv の -multiwindow) を用意し (動いていなければ起動)、セッションに足す "DISPLAY=..." と
 * "XAUTHORITY=..." を書く。ydk.conf の gui = apps のとき、ydk のたびに呼ぶ。ディスプレイ番号か -1
 */
int desktop_apps_env(const char *name, char *disp, size_t dn, char *xauth, size_t xn);
/*
 * rail (RAIL の Weston と ydkrdp.exe -r) が動いていなければ、ydk --desktop rail を動かして待つ。ydk.conf の
 * gui = rail のとき、ydk のたびに呼ぶ。0 は使える、ほかは失敗
 */
int desktop_rail_ensure(const char *name);
/*
 * rail の HiDPI: Weston 9 の RDP は分数の倍率の拡大を ActiveX にさせられない (internal/history/rdp-log.md の「HiDPI」) ので、主モニターの
 * 表示倍率を GDK_DPI_SCALE (GTK の文字) と QT_SCALE_FACTOR (Qt) として env に足す。ydk -e か ydk.conf の env に
 * 同じ名前があれば足さない。100% なら何もしない。新しい envc を返す
 */
int desktop_rail_scale_env(const char *name, const char **env, int envc, int max);
/*
 * gui = win32-rail (win32-gpu-rail) のとき、動かすコマンドがデスクトップのセッション (Hyprland、sway などの
 * コンポジタや startxfce4 などの X のセッション) なら、ydk-start-session --exec を前に付けて、Weston のウィンドウ 1 枚の中で
 * 動かす (internal/gui.md の「セッションをウィンドウで」)。ydk.conf の gui-session = off ならしない。付けたら 1
 */
int desktop_session_wrap(const char *name, char ***cmdv, int *cmdc);
/*
 * gui = win32-rail (win32-gpu-rail) のとき、セッションに表示倍率 (%) を YDK_GUI_SCALE として足す。ydk.conf の gui-scale が
 * 数ならそれ、ほかは主モニターの表示倍率。ydk-start-session が X のセッションの大きさと DPI に使う。新しい envc を返す
 */
int desktop_scale_env(const char *name, const char **env, int envc, int max);

#endif
