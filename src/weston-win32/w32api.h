/*
 * Linux の ELF から Windows の user32 / gdi32 / imm32 を直接呼ぶための宣言 (win32-rail の Weston のバックエンド)。
 * yadokari のプロセス (ydkproc) は Windows のプロセスなので、TEB → PEB → 読み込み済みの DLL をたどって kernel32 を
 * 見つけ、GetProcAddress で関数を引く (tests/probe/win32hello.c と同じ)。呼び出しの約束は MS x64 (ms_abi)。
 * Windows の構造体は LLP64 (long は 4 バイト) なので、ここでは幅の決まった型で書く。名前は w32_ で始め、FreeRDP の
 * winpr のヘッダー (backend-rdp.h が引き込む) の Windows 風の名前とぶつからないようにする
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_W32API_H
#define YDK_W32API_H

#include <stdint.h>

#define W32 __attribute__((ms_abi))

typedef uint16_t w32_wchar;
typedef void *w32_handle;

struct w32_point {
	int32_t x, y;
};

struct w32_rect {
	int32_t left, top, right, bottom;
};

struct w32_wndclassexw {
	uint32_t size, style;
	void *wndproc;
	int32_t cls_extra, wnd_extra;
	w32_handle inst, icon, cursor, brush;
	const w32_wchar *menu, *cls;
	w32_handle iconsm;
};

struct w32_msg {
	w32_handle hwnd;
	uint32_t message;
	uint64_t wparam;
	int64_t lparam;
	uint32_t time;
	struct w32_point pt;
	uint32_t priv;
};

struct w32_bitmapinfoheader {
	uint32_t size;
	int32_t width, height;
	uint16_t planes, bits;
	uint32_t compression, image_size, xppm, yppm, used, important;
};

struct w32_iconinfo {
	int32_t icon;
	uint32_t hot_x, hot_y;
	w32_handle mask, color;
};

struct w32_blendfunction {
	uint8_t op, flags, alpha, format;
};

struct w32_minmaxinfo {
	struct w32_point reserved, max_size, max_pos, min_track, max_track;
};

struct w32_trackmouseevent {
	uint32_t size, flags;
	w32_handle hwnd;
	uint32_t hover, pad;
};

struct w32_candidateform {
	uint32_t index, style;
	struct w32_point pos;
	struct w32_rect area;
};

struct w32_compositionform {
	uint32_t style;
	struct w32_point pos;
	struct w32_rect area;
};

struct w32_monitorinfo {
	uint32_t size;
	struct w32_rect mon, work;
	uint32_t flags; /* 1 は主モニター (MONITORINFOF_PRIMARY) */
};

_Static_assert(sizeof(struct w32_monitorinfo) == 40, "MONITORINFO");
_Static_assert(sizeof(struct w32_trackmouseevent) == 24, "TRACKMOUSEEVENT");
_Static_assert(sizeof(struct w32_candidateform) == 32, "CANDIDATEFORM");
_Static_assert(sizeof(struct w32_compositionform) == 28, "COMPOSITIONFORM");
_Static_assert(sizeof(struct w32_wndclassexw) == 80, "WNDCLASSEXW");
_Static_assert(sizeof(struct w32_msg) == 48, "MSG");
_Static_assert(sizeof(struct w32_bitmapinfoheader) == 40, "BITMAPINFOHEADER");
_Static_assert(sizeof(struct w32_iconinfo) == 32, "ICONINFO");

typedef int64_t (W32 *w32_wndproc)(w32_handle, uint32_t, uint64_t, int64_t);

/* 使う関数。w32_load() が埋める */
struct w32_api {
	w32_handle (W32 *LoadLibraryA)(const char *);
	void *(W32 *GetProcAddress)(w32_handle, const char *);
	w32_handle (W32 *GetModuleHandleW)(const w32_wchar *);
	uint32_t (W32 *GetLastError)(void);
	w32_handle (W32 *LoadLibraryExA)(const char *, w32_handle, uint32_t);
	int32_t (W32 *FreeLibrary)(w32_handle);

	uint16_t (W32 *RegisterClassExW)(const struct w32_wndclassexw *);
	w32_handle (W32 *CreateWindowExW)(uint32_t, const w32_wchar *, const w32_wchar *, uint32_t, int32_t, int32_t,
					  int32_t, int32_t, w32_handle, w32_handle, w32_handle, void *);
	int32_t (W32 *DestroyWindow)(w32_handle);
	int64_t (W32 *DefWindowProcW)(w32_handle, uint32_t, uint64_t, int64_t);
	int32_t (W32 *PeekMessageW)(struct w32_msg *, w32_handle, uint32_t, uint32_t, uint32_t);
	int64_t (W32 *DispatchMessageW)(const struct w32_msg *);
	int32_t (W32 *PostMessageW)(w32_handle, uint32_t, uint64_t, int64_t);
	int64_t (W32 *SendMessageW)(w32_handle, uint32_t, uint64_t, int64_t);
	int32_t (W32 *WaitMessage)(void);
	uint32_t (W32 *MsgWaitForMultipleObjectsEx)(uint32_t, const w32_handle *, uint32_t, uint32_t, uint32_t);
	int32_t (W32 *ShowWindow)(w32_handle, int32_t);
	int32_t (W32 *IsIconic)(w32_handle);
	int32_t (W32 *IsZoomed)(w32_handle);
	int32_t (W32 *IsWindowVisible)(w32_handle);
	int32_t (W32 *SetWindowPos)(w32_handle, w32_handle, int32_t, int32_t, int32_t, int32_t, uint32_t);
	int32_t (W32 *UpdateLayeredWindow)(w32_handle, w32_handle, struct w32_point *, const int32_t *, w32_handle,
					   struct w32_point *, uint32_t, const struct w32_blendfunction *, uint32_t);
	w32_handle (W32 *SetCapture)(w32_handle);
	int32_t (W32 *ReleaseCapture)(void);
	w32_handle (W32 *GetCapture)(void);
	w32_handle (W32 *SetCursor)(w32_handle);
	w32_handle (W32 *LoadCursorW)(w32_handle, const w32_wchar *);
	w32_handle (W32 *CreateIconIndirect)(const struct w32_iconinfo *);
	int32_t (W32 *DestroyIcon)(w32_handle);
	int32_t (W32 *GetSystemMetrics)(int32_t);
	int32_t (W32 *SystemParametersInfoW)(uint32_t, uint32_t, void *, uint32_t);
	int32_t (W32 *SetWindowTextW)(w32_handle, const w32_wchar *);
	void *(W32 *SetProcessDpiAwarenessContext)(void *);
	int32_t (W32 *GetKeyboardType)(int32_t);
	int32_t (W32 *SetForegroundWindow)(w32_handle);
	w32_handle (W32 *GetForegroundWindow)(void);
	int32_t (W32 *GetCursorPos)(struct w32_point *);
	uint32_t (W32 *GetWindowThreadProcessId)(w32_handle, uint32_t *);
	int16_t (W32 *GetKeyState)(int32_t);
	int32_t (W32 *TrackMouseEvent)(struct w32_trackmouseevent *);
	/* 入れ子のコンポジタの窓の枠 (ydk_nest_v1.set_frame) */
	int64_t (W32 *SetWindowLongPtrW)(w32_handle, int32_t, int64_t);
	int32_t (W32 *AdjustWindowRectExForDpi)(struct w32_rect *, uint32_t, int32_t, uint32_t, uint32_t);
	uint32_t (W32 *GetDpiForWindow)(w32_handle);
	int32_t (W32 *ClientToScreen)(w32_handle, struct w32_point *);
	int32_t (W32 *GetClientRect)(w32_handle, struct w32_rect *);
	/* 枠を付けた窓は layered window にできない (枠が描かれない) ので、win32-rail では中身を GDI で描く */
	w32_handle (W32 *GetDC)(w32_handle);
	int32_t (W32 *ReleaseDC)(w32_handle, w32_handle);
	w32_handle (W32 *BeginPaint)(w32_handle, void *);
	int32_t (W32 *EndPaint)(w32_handle, const void *);
	/* 入れ子のコンポジタの窓に Windows キーの組み合わせを渡す (低レベルのキーボードフック) */
	w32_handle (W32 *SetWindowsHookExW)(int32_t, void *, w32_handle, uint32_t);
	int32_t (W32 *UnhookWindowsHookEx)(w32_handle);
	int64_t (W32 *CallNextHookEx)(w32_handle, int32_t, uint64_t, int64_t);
	/* 移動のループの中でも Weston を回す (WM_TIMER)。入れ子のコンポジタの窓の全画面 (モニターの四角、システムメニュー) */
	uint64_t (W32 *SetTimer)(w32_handle, uint64_t, uint32_t, void *);
	int32_t (W32 *KillTimer)(w32_handle, uint64_t);
	w32_handle (W32 *MonitorFromWindow)(w32_handle, uint32_t);
	int32_t (W32 *GetMonitorInfoW)(w32_handle, struct w32_monitorinfo *);
	int32_t (W32 *GetWindowRect)(w32_handle, struct w32_rect *);
	w32_handle (W32 *GetSystemMenu)(w32_handle, int32_t);
	int32_t (W32 *AppendMenuW)(w32_handle, uint32_t, uint64_t, const w32_wchar *);

	w32_handle (W32 *CreateDIBSection)(w32_handle, const void *, uint32_t, void **, w32_handle, uint32_t);
	w32_handle (W32 *CreateCompatibleDC)(w32_handle);
	w32_handle (W32 *SelectObject)(w32_handle, w32_handle);
	int32_t (W32 *DeleteObject)(w32_handle);
	int32_t (W32 *DeleteDC)(w32_handle);
	w32_handle (W32 *CreateBitmap)(int32_t, int32_t, uint32_t, uint32_t, const void *);
	int32_t (W32 *BitBlt)(w32_handle, int32_t, int32_t, int32_t, int32_t, w32_handle, int32_t, int32_t, uint32_t);

	/* win32-gpu-rail: 窓の形を、アプリの入力の範囲にする (透明な所のクリックを下の窓に抜く) */
	w32_handle (W32 *CreateRectRgn)(int32_t, int32_t, int32_t, int32_t);
	int32_t (W32 *CombineRgn)(w32_handle, w32_handle, w32_handle, int32_t);
	int32_t (W32 *SetWindowRgn)(w32_handle, w32_handle, int32_t);

	w32_handle (W32 *ImmAssociateContext)(w32_handle, w32_handle);

	/* IME (textinput.c) */
	int32_t (W32 *TranslateMessage)(const struct w32_msg *);
	int32_t (W32 *ImmAssociateContextEx)(w32_handle, w32_handle, uint32_t);
	w32_handle (W32 *ImmGetContext)(w32_handle);
	int32_t (W32 *ImmReleaseContext)(w32_handle, w32_handle);
	int32_t (W32 *ImmGetCompositionStringW)(w32_handle, uint32_t, void *, uint32_t);
	int32_t (W32 *ImmSetCandidateWindow)(w32_handle, const struct w32_candidateform *);
	int32_t (W32 *ImmSetCompositionWindow)(w32_handle, const struct w32_compositionform *);
	int32_t (W32 *ImmNotifyIME)(w32_handle, uint32_t, uint32_t, uint32_t);

	/* クリップボード */
	int32_t (W32 *OpenClipboard)(w32_handle);
	int32_t (W32 *CloseClipboard)(void);
	int32_t (W32 *EmptyClipboard)(void);
	w32_handle (W32 *GetClipboardData)(uint32_t);
	w32_handle (W32 *SetClipboardData)(uint32_t, w32_handle);
	w32_handle (W32 *GetClipboardOwner)(void);
	int32_t (W32 *AddClipboardFormatListener)(w32_handle);
	int32_t (W32 *RemoveClipboardFormatListener)(w32_handle);
	w32_handle (W32 *GlobalAlloc)(uint32_t, uint64_t);
	void *(W32 *GlobalLock)(w32_handle);
	int32_t (W32 *GlobalUnlock)(w32_handle);
	w32_handle (W32 *GlobalFree)(w32_handle);
	uint64_t (W32 *GlobalSize)(w32_handle);
};

extern struct w32_api w32;

/* 0 なら全部見つかった。足りないものの名前を *missing に返す */
int w32_load(const char **missing);

/* UTF-8 を UTF-16 に (out は max 個まで、NUL で終わる) */
void w32_utf8_to_utf16(const char *in, w32_wchar *out, int max);

/* 定数 */
enum {
	W32_WM_DESTROY = 0x0002,
	W32_WM_MOVE = 0x0003,
	W32_WM_SIZE = 0x0005,
	W32_WM_ACTIVATE = 0x0006,
	W32_WM_SETFOCUS = 0x0007,
	W32_WM_KILLFOCUS = 0x0008,
	W32_WM_CLOSE = 0x0010,
	W32_WM_QUIT = 0x0012,
	W32_WM_PAINT = 0x000f,
	W32_WM_SETCURSOR = 0x0020,
	W32_WM_MOUSEACTIVATE = 0x0021,
	W32_WM_GETMINMAXINFO = 0x0024,
	W32_WM_DISPLAYCHANGE = 0x007e,
	W32_WM_SETICON = 0x0080,
	W32_WM_NCHITTEST = 0x0084,
	W32_WM_KEYDOWN = 0x0100,
	W32_WM_KEYUP = 0x0101,
	W32_WM_CHAR = 0x0102,
	W32_WM_SYSKEYDOWN = 0x0104,
	W32_WM_SYSKEYUP = 0x0105,
	W32_WM_SYSCHAR = 0x0106,
	W32_WM_SYSCOMMAND = 0x0112,
	W32_WM_MOUSEMOVE = 0x0200,
	W32_WM_LBUTTONDOWN = 0x0201,
	W32_WM_LBUTTONUP = 0x0202,
	W32_WM_LBUTTONDBLCLK = 0x0203,
	W32_WM_RBUTTONDOWN = 0x0204,
	W32_WM_RBUTTONUP = 0x0205,
	W32_WM_MBUTTONDOWN = 0x0207,
	W32_WM_MBUTTONUP = 0x0208,
	W32_WM_MOUSEWHEEL = 0x020a,
	W32_WM_XBUTTONDOWN = 0x020b,
	W32_WM_XBUTTONUP = 0x020c,
	W32_WM_MOUSEHWHEEL = 0x020e,
	W32_WM_CAPTURECHANGED = 0x0215,
	W32_WM_MOUSELEAVE = 0x02a3,
	W32_WM_DPICHANGED = 0x02e0,
	W32_WM_ENTERSIZEMOVE = 0x0231,
	W32_WM_EXITSIZEMOVE = 0x0232,
	W32_WM_TIMER = 0x0113,
	W32_VK_RETURN = 0x0d,
	W32_MONITOR_DEFAULTTONEAREST = 2,
	W32_MF_STRING = 0x0000,
	W32_MF_SEPARATOR = 0x0800,
	W32_MF_CHECKED = 0x0008,
	W32_MF_BYCOMMAND = 0x0000,
	W32_SRCCOPY = 0x00cc0020,
	W32_TME_LEAVE = 0x2,
	W32_WM_CLIPBOARDUPDATE = 0x031d,
	W32_WM_IME_STARTCOMPOSITION = 0x010d,
	W32_WM_IME_ENDCOMPOSITION = 0x010e,
	W32_WM_IME_COMPOSITION = 0x010f,
	W32_WM_IME_SETCONTEXT = 0x0281,
	W32_WM_IME_CHAR = 0x0286,
	W32_VK_PROCESSKEY = 0xe5,
	W32_GCS_COMPSTR = 0x0008,
	W32_GCS_COMPATTR = 0x0010,
	W32_GCS_CURSORPOS = 0x0080,
	W32_GCS_RESULTSTR = 0x0800,
	W32_ISC_SHOWUICOMPOSITIONWINDOW = (int32_t)0x80000000,
	W32_NI_COMPOSITIONSTR = 0x15,
	W32_CPS_CANCEL = 0x4,
	W32_IACE_DEFAULT = 0x10,
	W32_CFS_POINT = 0x2,
	W32_CFS_EXCLUDE = 0x80,
	W32_CF_UNICODETEXT = 13,
	W32_GMEM_MOVEABLE = 2,
	W32_WM_SETTINGCHANGE = 0x001a,
	W32_WM_APP = 0x8000,

	W32_WS_POPUP = (int32_t)0x80000000,
	W32_WS_CAPTION = 0x00C00000,
	W32_GWL_STYLE = -16,
	W32_GWL_EXSTYLE = -20,
	W32_WS_THICKFRAME = 0x00040000,
	W32_WS_MINIMIZEBOX = 0x00020000,
	W32_WS_MAXIMIZEBOX = 0x00010000,
	W32_WS_SYSMENU = 0x00080000,
	W32_WS_EX_TOPMOST = 0x00000008,
	W32_WS_EX_TOOLWINDOW = 0x00000080,
	W32_WS_EX_APPWINDOW = 0x00040000,
	W32_WS_EX_LAYERED = 0x00080000,
	W32_WS_EX_NOREDIRECTIONBITMAP = 0x00200000,
	W32_WS_EX_NOACTIVATE = 0x08000000,
	W32_RGN_OR = 2,

	W32_SW_HIDE = 0,
	W32_SW_SHOWNORMAL = 1,
	W32_SW_SHOWMINIMIZED = 2,
	W32_SW_SHOWNOACTIVATE = 4,
	W32_SW_SHOW = 5,
	W32_SW_MINIMIZE = 6,
	W32_SW_SHOWNA = 8,
	W32_SW_RESTORE = 9,

	W32_SWP_NOSIZE = 0x0001,
	W32_SWP_NOMOVE = 0x0002,
	W32_SWP_NOZORDER = 0x0004,
	W32_SWP_NOACTIVATE = 0x0010,
	W32_SWP_NOOWNERZORDER = 0x0200,
	W32_SWP_SHOWWINDOW = 0x0040,
	W32_SWP_FRAMECHANGED = 0x0020,

	W32_SC_SIZE = 0xf000,
	W32_SC_MOVE = 0xf010,
	W32_SC_MINIMIZE = 0xf020,
	W32_SC_MAXIMIZE = 0xf030,
	W32_SC_CLOSE = 0xf060,
	W32_SC_RESTORE = 0xf120,

	W32_SIZE_MINIMIZED = 1,
	W32_SIZE_MAXIMIZED = 2,
	W32_ICON_SMALL = 0,
	W32_ICON_BIG = 1,

	W32_PM_REMOVE = 1,
	W32_INFINITE = -1,
	W32_QS_ALLINPUT = 0x04ff,
	W32_MWMO_INPUTAVAILABLE = 0x0004,
	W32_ULW_ALPHA = 2,
	W32_MA_NOACTIVATE = 3,
	W32_HTCLIENT = 1,
	W32_SM_XVIRTUALSCREEN = 76,
	W32_SM_YVIRTUALSCREEN = 77,
	W32_SM_CXVIRTUALSCREEN = 78,
	W32_SM_CYVIRTUALSCREEN = 79,
	W32_SPI_GETWORKAREA = 0x0030,
	W32_VK_PAUSE = 0x13,
	W32_VK_NUMLOCK = 0x90,
	W32_VK_F4 = 0x73,
	W32_VK_SHIFT = 0x10,
	W32_VK_CONTROL = 0x11,
	W32_VK_MENU = 0x12,
};

#endif
