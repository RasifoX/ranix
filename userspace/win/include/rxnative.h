/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxnative.h: what user32.dll and gdi32.dll give to the 3D DLLs (opengl32,
 * dxgi, d3d*): the desktop's own window over the client area of an HWND.
 */
#ifndef RANIX_WIN_RXNATIVE_H
#define RANIX_WIN_RXNATIVE_H

#include <stdint.h>

#define RXG_NONE    0u                  /* no display server */
#define RXG_X11     1u
#define RXG_WAYLAND 2u

typedef struct {
	uint32_t size;                  /* in: sizeof(RXG_SURFACE) */
	uint32_t platform;              /* RXG_* */
	void *display;                  /* X11: 0, open your own connection. Wayland: our struct wl_display * */
	uint64_t window;                /* X11: window id. Wayland: struct wl_surface * */
	int32_t width, height;          /* client area in device pixels */
	uint32_t visual, depth;         /* X11: of `window` */
	uint32_t serial;                /* another number whenever `window` was made anew */
	char name[128];                 /* X11: display name for XOpenDisplay */
} RXG_SURFACE;

#ifdef RXG_IMPORT
/*
 * Acquire makes a native child window without input of its own that covers the
 * client area of any HWND, of any thread; visual 0 = any TrueColor. user32
 * moves, sizes, shows, hides and destroys it with the HWND. It exists on the
 * server when Acquire returns. Query: size and serial now, no server round trip.
 */
__declspec(dllimport) BOOL WINAPI RtxGfxAcquire(HWND, uint32_t visual, RXG_SURFACE *);
__declspec(dllimport) BOOL WINAPI RtxGfxQuery(HWND, RXG_SURFACE *);
__declspec(dllimport) void WINAPI RtxGfxRelease(HWND);
#endif

#endif
