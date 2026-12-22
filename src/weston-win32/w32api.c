/*
 * Windows の関数を引く (w32api.h)。
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include <stddef.h>
#include <string.h>
#include "w32api.h"

struct w32_api w32;

static uint64_t gs_read(uint64_t off)
{
	uint64_t v;
	__asm__ volatile("mov %%gs:(%1), %0" : "=r"(v) : "r"(off));
	return v;
}

static int name_is(const uint16_t *w, int len, const char *a)
{
	if (len != (int)strlen(a))
		return 0;
	for (int i = 0; i < len; i++) {
		int c = w[i] >= 'a' && w[i] <= 'z' ? w[i] - 32 : w[i];
		if (c != a[i])
			return 0;
	}
	return 1;
}

/* 読み込み済みの DLL (TEB → PEB → Ldr の InLoadOrderModuleList) */
static uint8_t *module(const char *upper)
{
	uint8_t *ldr = *(uint8_t **)(gs_read(0x60) + 0x18);
	uint8_t *head = ldr + 0x10;
	for (uint8_t *e = *(uint8_t **)head; e != head; e = *(uint8_t **)e)
		if (name_is(*(uint16_t **)(e + 0x60), *(uint16_t *)(e + 0x58) / 2, upper))
			return *(uint8_t **)(e + 0x30);
	return NULL;
}

/* PE のエクスポートを名前で引く (転送でないものだけ。GetProcAddress を引くのに使う) */
static void *export(uint8_t *base, const char *fn)
{
	if (!base)
		return NULL;
	uint32_t nt = *(uint32_t *)(base + 0x3c);
	uint8_t *e = base + *(uint32_t *)(base + nt + 0x88);
	uint32_t n = *(uint32_t *)(e + 0x18);
	uint32_t *funcs = (uint32_t *)(base + *(uint32_t *)(e + 0x1c));
	uint32_t *names = (uint32_t *)(base + *(uint32_t *)(e + 0x20));
	uint16_t *ords = (uint16_t *)(base + *(uint32_t *)(e + 0x24));
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp((char *)base + names[i], fn))
			return base + funcs[ords[i]];
	return NULL;
}

/* yadokari の ydkproc の中でだけ呼ぶ (%gs のベースが Windows の TEB)。ふつうの Linux の上では %gs が 0 なので落ちる */
int w32_load(const char **missing)
{
	*missing = "kernel32.dll";
	uint8_t *k32 = module("KERNEL32.DLL");
	if (!k32)
		return -1;
	w32.GetProcAddress = export(k32, "GetProcAddress");
	w32.LoadLibraryA = export(k32, "LoadLibraryA");
	if (!w32.GetProcAddress || !w32.LoadLibraryA)
		return -1;
	/* 閉じ込めた ydkproc は後から DLL を読めない (起動の間に ydkd が先に読ませておく)。読み込み済みなら
	 * LoadLibraryA は数を増やすだけ */
	w32_handle u = w32.LoadLibraryA("user32.dll"), g = w32.LoadLibraryA("gdi32.dll"),
		   im = w32.LoadLibraryA("imm32.dll");
	*missing = !u ? "user32.dll" : !g ? "gdi32.dll" : !im ? "imm32.dll" : NULL;
	if (*missing)
		return -1;
#define K(n) if (!(w32.n = w32.GetProcAddress(k32, #n))) { *missing = #n; return -1; }
#define U(n) if (!(w32.n = w32.GetProcAddress(u, #n))) { *missing = #n; return -1; }
#define G(n) if (!(w32.n = w32.GetProcAddress(g, #n))) { *missing = #n; return -1; }
	K(GetModuleHandleW) K(GetLastError) K(LoadLibraryExA) K(FreeLibrary) K(GlobalAlloc) K(GlobalLock) K(GlobalUnlock) K(GlobalFree) K(GlobalSize)
	U(RegisterClassExW) U(CreateWindowExW) U(DestroyWindow) U(DefWindowProcW) U(PeekMessageW) U(DispatchMessageW)
	U(PostMessageW) U(SendMessageW) U(WaitMessage) U(MsgWaitForMultipleObjectsEx) U(ShowWindow) U(IsIconic) U(IsZoomed) U(IsWindowVisible) U(SetWindowPos)
	U(UpdateLayeredWindow) U(SetCapture) U(ReleaseCapture) U(GetCapture) U(SetCursor) U(LoadCursorW)
	U(CreateIconIndirect) U(DestroyIcon) U(GetSystemMetrics) U(SystemParametersInfoW) U(SetWindowTextW)
	U(SetProcessDpiAwarenessContext) U(GetKeyboardType) U(SetForegroundWindow) U(GetForegroundWindow) U(GetCursorPos)
	U(GetWindowThreadProcessId) U(GetKeyState) U(TrackMouseEvent)
	U(SetWindowLongPtrW) U(AdjustWindowRectExForDpi) U(GetDpiForWindow) U(ClientToScreen) U(GetClientRect)
	U(GetDC) U(ReleaseDC) U(BeginPaint) U(EndPaint)
	U(SetWindowsHookExW) U(UnhookWindowsHookEx) U(CallNextHookEx)
	U(SetTimer) U(KillTimer) U(MonitorFromWindow) U(GetMonitorInfoW) U(GetWindowRect) U(GetSystemMenu) U(AppendMenuW)
	U(OpenClipboard) U(CloseClipboard) U(EmptyClipboard) U(GetClipboardData) U(SetClipboardData) U(GetClipboardOwner)
	U(AddClipboardFormatListener) U(RemoveClipboardFormatListener) U(TranslateMessage) U(SetWindowRgn)
	G(CreateDIBSection) G(CreateCompatibleDC) G(SelectObject) G(DeleteObject) G(DeleteDC) G(CreateBitmap) G(BitBlt)
	G(CreateRectRgn) G(CombineRgn)
#undef K
#undef U
#undef G
#define I(n) if (!(w32.n = w32.GetProcAddress(im, #n))) { *missing = #n; return -1; }
	I(ImmAssociateContext) I(ImmAssociateContextEx) I(ImmGetContext) I(ImmReleaseContext) I(ImmGetCompositionStringW)
	I(ImmSetCandidateWindow) I(ImmSetCompositionWindow) I(ImmNotifyIME)
#undef I
	*missing = NULL;
	return 0;
}

void w32_utf8_to_utf16(const char *in, w32_wchar *out, int max)
{
	const unsigned char *s = (const unsigned char *)in;
	int n = 0;
	while (*s && n < max - 1) {
		uint32_t c = *s++;
		int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
		c &= more == 3 ? 0x07 : more == 2 ? 0x0f : more == 1 ? 0x1f : 0x7f;
		while (more-- > 0 && (*s & 0xc0) == 0x80)
			c = c << 6 | (*s++ & 0x3f);
		if (c >= 0x10000) {
			if (n + 2 >= max)
				break;
			c -= 0x10000;
			out[n++] = 0xd800 | (c >> 10);
			out[n++] = 0xdc00 | (c & 0x3ff);
		} else {
			out[n++] = (w32_wchar)c;
		}
	}
	out[n] = 0;
}
