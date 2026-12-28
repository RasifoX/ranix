/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gdi32.c, user32.c: just enough of the two DLLs for t_gl.c, so that our
 * opengl32.dll can be tested as programs see it without a window system. A
 * memory DC is what it has selected; there is one window, and it has no
 * picture on any screen.
 */
#define _GDI32_
#include <windows.h>

struct dc { HGDIOBJ bitmap; HWND window; };

HDC WINAPI CreateCompatibleDC(HDC from)
{
	(void)from;
	return (HDC)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(struct dc));
}

HDC WINAPI TestWindowDC(HWND w)
{
	struct dc *d = (struct dc *)CreateCompatibleDC(NULL);
	d->window = w;
	return (HDC)d;
}

HWND WINAPI TestDCWindow(HDC dc) { return dc ? ((struct dc *)dc)->window : NULL; }
BOOL WINAPI DeleteDC(HDC dc) { return HeapFree(GetProcessHeap(), 0, dc); }

HBITMAP WINAPI CreateDIBSection(HDC dc, const BITMAPINFO *i, UINT usage, void **bits, HANDLE section, DWORD offset)
{
	DIBSECTION *d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *d);
	(void)dc; (void)usage; (void)section; (void)offset;
	d->dsBmih = i->bmiHeader;
	d->dsBm.bmWidth = i->bmiHeader.biWidth;
	d->dsBm.bmHeight = i->bmiHeader.biHeight < 0 ? -i->bmiHeader.biHeight : i->bmiHeader.biHeight;
	d->dsBm.bmWidthBytes = (i->bmiHeader.biWidth * i->bmiHeader.biBitCount / 8 + 3) & ~3;
	d->dsBm.bmPlanes = 1;
	d->dsBm.bmBitsPixel = i->bmiHeader.biBitCount;
	d->dsBm.bmBits = *bits = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)d->dsBm.bmWidthBytes * d->dsBm.bmHeight);
	return (HBITMAP)d;
}

BOOL WINAPI DeleteObject(HGDIOBJ o)
{
	HeapFree(GetProcessHeap(), 0, ((DIBSECTION *)o)->dsBm.bmBits);
	return HeapFree(GetProcessHeap(), 0, o);
}

HGDIOBJ WINAPI SelectObject(HDC dc, HGDIOBJ o)
{
	HGDIOBJ old = ((struct dc *)dc)->bitmap;
	((struct dc *)dc)->bitmap = o;
	return old;
}

HGDIOBJ WINAPI GetCurrentObject(HDC dc, UINT kind) { return kind == OBJ_BITMAP ? ((struct dc *)dc)->bitmap : NULL; }

int WINAPI GetObjectW(HANDLE o, int size, void *out)
{
	if (size != sizeof(DIBSECTION)) return 0;
	*(DIBSECTION *)out = *(DIBSECTION *)o;
	return size;
}
