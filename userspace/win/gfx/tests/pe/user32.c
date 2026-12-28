/* SPDX-License-Identifier: EUPL-1.2 */
/* user32.c: see gdi32.c. One window of 128 x 96 without a display server: OpenGL draws into a buffer of its own. */
#define _USER32_
#include <windows.h>
#include "rxgfx.h"

__declspec(dllimport) HDC WINAPI TestWindowDC(HWND);
__declspec(dllimport) HWND WINAPI TestDCWindow(HDC);
#define WINDOW ((HWND)(ULONG_PTR)0x10010)

HWND WINAPI GetDesktopWindow(void) { return WINDOW; }
BOOL WINAPI IsWindow(HWND w) { return w == WINDOW; }
HDC WINAPI GetDC(HWND w) { return TestWindowDC(w); }
HWND WINAPI WindowFromDC(HDC dc) { return TestDCWindow(dc); }

BOOL WINAPI RtxGfxQuery(HWND w, RXG_SURFACE *s)
{
	*s = (RXG_SURFACE){ .platform = RXG_NONE };
	if (!w) return TRUE;
	s->width = 128;
	s->height = 96;
	s->serial = 1;
	return w == WINDOW;
}

BOOL WINAPI RtxGfxAcquire(HWND w, UINT32 visual, RXG_SURFACE *s) { (void)visual; return RtxGfxQuery(w, s); }
void WINAPI RtxGfxRelease(HWND w) { (void)w; }
