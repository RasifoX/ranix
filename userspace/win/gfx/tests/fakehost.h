/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * fakehost.h: a stand-in for user32 and gdi32, so that the ELF modules can be
 * tested on their own, natively, with gdb and the address sanitizer. A window
 * is a real X11 window (or nothing at all without a display server); an HDC is
 * a small number that remembers its window or bitmap.
 */
#ifndef RANIX_WIN_FAKEHOST_H
#define RANIX_WIN_FAKEHOST_H

#include "wincompat.h"
#include "rxgfx.h"

const RXG_HOST *fake_host();
HWND fake_window(int width, int height);
void fake_resize(HWND, int width, int height);
void fake_destroy(HWND);
void fake_renew(HWND);                  /* the native window is made anew, as after a change of parent */
HDC fake_dc(HWND);
HDC fake_bitmap_dc(void *bits, int width, int height, int bpp, bool topdown);
DWORD fake_error();                     /* what SetLastError got last, and forget it */
/* the picture the X server has of a window, 0x00RRGGBB, top row first; false without a display server */
bool fake_screen(HWND, unsigned *pixels);

/* checks */
extern int fake_failed;
#define CHECK(x) do { if (!(x)) { fake_failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

#endif
