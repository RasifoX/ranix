/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gdiuser.h: between user32.dll and gdi32.dll. user32 owns the windows and
 * their pixels; gdi32 draws into them. Exported by name, for these two only.
 */
#ifndef RANIX_WIN_GDIUSER_H
#define RANIX_WIN_GDIUSER_H

#include "rxgui.h"

/* the pixels of one top-level window */
struct rx_wsurf {
	rx_buffer buf;
	/* somebody drew into this rectangle (surface coordinates); called without locks, by any thread */
	void (*damage)(struct rx_wsurf *, const RECT *);
	void *owner;
	LONG lock;                      /* readers: threads drawing now; the buffer is only replaced when there are none */
};

#ifdef _GDI32_
#define GDIUSER EXPORT
#else
#define GDIUSER __declspec(dllimport)
#endif

/* a DC for a window; reused by GdiRtxAimDC */
GDIUSER HDC WINAPI GdiRtxWindowDC(HWND);
/* where it draws from now on: surface (NULL = nowhere), its origin in it, size, visible part in surface coordinates (NULL = none of it is hidden) */
GDIUSER void WINAPI GdiRtxAimDC(HDC, HWND, struct rx_wsurf *, int ox, int oy, int w, int h, HRGN visible);
GDIUSER void WINAPI GdiRtxResetDC(HDC);         /* attributes as in a new one */
GDIUSER HWND WINAPI GdiRtxDCWindow(HDC);
GDIUSER void WINAPI GdiRtxFreeDC(HDC);
GDIUSER BOOL WINAPI GdiRtxDCOrigin(HDC, POINT *);
/* the desktop's screen: size of the virtual screen, colour depth, dpi; and how to read pixels from it */
GDIUSER void WINAPI GdiRtxScreen(const RECT *virt, const RECT *primary, int dpi, int mmw, int mmh, int hz, int (RX_SYSV *capture)(const rx_rect *, uint32_t *, int));
GDIUSER HRGN WINAPI GdiRtxDCVisible(HDC);
GDIUSER void WINAPI GdiRtxCapture(const RECT *, uint32_t *bgrx, int stride);     /* of the screen */
GDIUSER void WINAPI GdiRtxLockSurface(struct rx_wsurf *, BOOL exclusive);
GDIUSER void WINAPI GdiRtxUnlockSurface(struct rx_wsurf *, BOOL exclusive);
GDIUSER void WINAPI GdiRtxSetOriginProc(POINT (*)(HWND, HDC));     /* screen position of what a DC of the window calls (0,0) */
GDIUSER void WINAPI GdiRtxSetFlushProc(void (*)(void));             /* GdiFlush: bring what was drawn to the screen */

/* 32-bit pixels of a bitmap, premultiplied when it has alpha; free with HeapFree */
GDIUSER uint32_t *WINAPI GdiRtxBitmapPixels(HBITMAP color, HBITMAP mask, int *w, int *h, BOOL *alpha);

#endif
