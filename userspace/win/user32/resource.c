/* SPDX-License-Identifier: EUPL-1.2 */
/* resource.c: strings, bitmaps, LoadImage, accelerator tables */
#include "user.h"
#include "names.h"

/* ---- strings: sixteen in a block, each with its length in front ------------------------------------------------ */

static const WCHAR *string_at(HINSTANCE m, UINT id, int *n)
{
	HRSRC r = FindResourceW(m, MAKEINTRESOURCEW((LOWORD(id) >> 4) + 1), (LPCWSTR)RT_STRING);
	const WCHAR *p = r ? LockResource(LoadResource(m, r)) : NULL, *e = p ? p + SizeofResource(m, r) / 2 : NULL;
	if (!p) return NULL;
	for (UINT i = 0; i < (id & 15) && p < e; i++) p += *p + 1;
	if (p >= e) return NULL;
	*n = *p;
	return p + 1;
}
EXPORT int WINAPI LoadStringW(HINSTANCE m, UINT id, LPWSTR o, int max)
{
	int n = 0;
	const WCHAR *s = string_at(m, id, &n);
	if (!o || max < 0) return 0;
	if (!s) { if (max) *o = 0; return 0; }
	/* no room given: where the string is */
	if (!max) { *(const WCHAR **)o = s; return n; }
	n = min(n, max - 1);
	memcpy(o, s, (SIZE_T)n * 2);
	o[n] = 0;
	return n;
}
EXPORT int WINAPI LoadStringA(HINSTANCE m, UINT id, LPSTR o, int max)
{
	int n = 0;
	const WCHAR *s = string_at(m, id, &n);
	if (!o || max <= 0) return max ? 0 : -1;
	if (!s) { *o = 0; return 0; }
	AUTOFREE char *a = ansi_of(CP_ACP, s, n);
	n = a && n ? min((int)strlen(a), max - 1) : 0;
	memcpy(o, a, (SIZE_T)n);
	o[n] = 0;
	return n;
}
int strid(HINSTANCE m, UINT id, WCHAR *o, int max) { return LoadStringW(m, id, o, max); }

/* ---- bitmaps ------------------------------------------------------------------------------------------------------ */

static HBITMAP bitmap_of(const BITMAPINFO *b, const BYTE *bits, int cx, int cy, UINT f)
{
	const BITMAPINFOHEADER *h = &b->bmiHeader;
	BOOL core = h->biSize == sizeof(BITMAPCOREHEADER);
	int w = core ? ((const BITMAPCOREHEADER *)b)->bcWidth : h->biWidth, ht = core ? ((const BITMAPCOREHEADER *)b)->bcHeight : h->biHeight, bpp = core ? ((const BITMAPCOREHEADER *)b)->bcBitCount : h->biBitCount;
	int colours = bpp > 8 ? 0 : !core && h->biClrUsed ? (int)min(h->biClrUsed, 256u) : 1 << bpp;
	const BYTE *pal = (const BYTE *)b + h->biSize;
	if (!bits) bits = pal + (core ? colours * 3 : colours * 4 + (h->biCompression == BI_BITFIELDS && h->biSize == sizeof *h ? 12 : 0) + (bpp > 8 ? (int)h->biClrUsed * 4 : 0));
	if (!cx) cx = w;
	if (!cy) cy = abs(ht);
	struct { BITMAPINFOHEADER h; RGBQUAD c[256]; } own;
	if (f & (LR_LOADMAP3DCOLORS | LR_LOADTRANSPARENT) && bpp <= 8 && !core) {
		/* greys become the colours of the surface; or the colour of the first pixel that of a window */
		memset(&own, 0, sizeof own);
		own.h = *h;
		own.h.biSize = sizeof own.h;
		memcpy(own.c, pal, (SIZE_T)colours * 4);
#define QUAD(i) ({ COLORREF c_ = GetSysColor(i); (RGBQUAD){ GetBValue(c_), GetGValue(c_), GetRValue(c_), 0 }; })
		if (f & LR_LOADMAP3DCOLORS) for (int i = 0; i < colours; i++) {
			uint32_t v = own.c[i].rgbRed << 16 | own.c[i].rgbGreen << 8 | own.c[i].rgbBlue;
			if (v == 0x808080) own.c[i] = QUAD(COLOR_BTNSHADOW); else if (v == 0xc0c0c0) own.c[i] = QUAD(COLOR_BTNFACE); else if (v == 0xdfdfdf) own.c[i] = QUAD(COLOR_3DLIGHT);
		}
		if (f & LR_LOADTRANSPARENT && h->biCompression == BI_RGB) {
			SIZE_T row = (SIZE_T)(w * bpp + 31) / 32 * 4;
			BYTE v = bits[ht > 0 ? row * (SIZE_T)(ht - 1) : 0];
			int i = v >> (8 - bpp);
			if (i < colours) own.c[i] = f & LR_LOADMAP3DCOLORS ? QUAD(COLOR_BTNFACE) : QUAD(COLOR_WINDOW);
		}
		b = (const BITMAPINFO *)&own;
	}
	HDC dc = GetDC(NULL);
	HBITMAP r;
	if (f & LR_CREATEDIBSECTION) {
		void *px = NULL;
		r = CreateDIBSection(dc, b, DIB_RGB_COLORS, &px, NULL, 0);
		if (r) SetDIBits(dc, r, 0, (UINT)abs(ht), bits, b, DIB_RGB_COLORS);
		if (r && (cx != w || cy != abs(ht))) { HBITMAP s = CopyImage(r, IMAGE_BITMAP, cx, cy, LR_CREATEDIBSECTION); DeleteObject(r); r = s; }
	} else {
		BOOL mono = bpp == 1 && !core && colours == 2;
		if (mono) { const uint32_t *q = (const uint32_t *)(b == (const BITMAPINFO *)&own ? (const BYTE *)own.c : pal); mono = (q[0] & 0xffffff) == 0 && (q[1] & 0xffffff) == 0xffffff; }
		r = f & LR_MONOCHROME || mono ? CreateBitmap(cx, cy, 1, 1, NULL) : CreateCompatibleBitmap(dc, cx, cy);
		HDC m = r ? CreateCompatibleDC(dc) : NULL;
		if (m) {
			HGDIOBJ o = SelectObject(m, r);
			SetStretchBltMode(m, COLORONCOLOR);
			StretchDIBits(m, 0, 0, cx, cy, 0, 0, w, abs(ht), bits, b, DIB_RGB_COLORS, SRCCOPY);
			SelectObject(m, o);
			DeleteDC(m);
		}
	}
	ReleaseDC(NULL, dc);
	return r;
}
static HBITMAP bitmap_load(HINSTANCE m, const WCHAR *name, int cx, int cy, UINT f)
{
	if (f & LR_LOADFROMFILE) {
		HANDLE h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE) return NULL;
		DWORD n = GetFileSize(h, NULL), k = 0;
		AUTOFREE BYTE *p = n < 1u << 30 ? mem_raw(n) : NULL;
		BOOL ok = p && ReadFile(h, p, n, &k, NULL) && k > sizeof(BITMAPFILEHEADER) + sizeof(BITMAPCOREHEADER);
		CloseHandle(h);
		const BITMAPFILEHEADER *b = (const BITMAPFILEHEADER *)p;
		if (!ok || b->bfType != 0x4d42 || b->bfOffBits >= n) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
		/* the header at an address that is a multiple of four */
		AUTOFREE BYTE *q = mem_raw(n);
		if (!q) return NULL;
		memcpy(q, p + sizeof *b, n - sizeof *b);
		return bitmap_of((const BITMAPINFO *)q, p + b->bfOffBits, cx, cy, f);
	}
	if (!m && IS_INTRESOURCE(name)) {
		/* the system's own: only the ones programs still use for menus and lists */
		int s = metric(SM_CXMENUCHECK);
		HBITMAP b = CreateBitmap(s, s, 1, 1, NULL);
		HDC d = CreateCompatibleDC(NULL);
		HGDIOBJ o = SelectObject(d, b);
		RECT r = { 0, 0, s, s };
		DrawFrameControl(d, &r, DFC_MENU, LOWORD(name) == 32760 ? DFCS_MENUCHECK : LOWORD(name) == 32739 ? DFCS_MENUARROW : DFCS_MENUBULLET);
		SelectObject(d, o);
		DeleteDC(d);
		return b;
	}
	HRSRC r = FindResourceW(m, name, (LPCWSTR)RT_BITMAP);
	const BITMAPINFO *b = r ? LockResource(LoadResource(m, r)) : NULL;
	return b ? bitmap_of(b, NULL, cx, cy, f) : NULL;
}
EXPORT HBITMAP WINAPI LoadBitmapW(HINSTANCE m, LPCWSTR n) { return bitmap_load(m, n, 0, 0, 0); }
EXPORT HBITMAP WINAPI LoadBitmapA(HINSTANCE m, LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadBitmapW(m, w ? w : (LPCWSTR)n); }

EXPORT HANDLE WINAPI LoadImageW(HINSTANCE m, LPCWSTR n, UINT type, int cx, int cy, UINT f)
{
	switch (type) {
	case IMAGE_BITMAP: return bitmap_load(m, n, cx, cy, f);
	case IMAGE_ICON: return icon_load(m, n, cx, cy, f, FALSE);
	case IMAGE_CURSOR: return icon_load(m, n, cx, cy, f, TRUE);
	}
	SetLastError(ERROR_INVALID_PARAMETER);
	return NULL;
}
EXPORT HANDLE WINAPI LoadImageA(HINSTANCE m, LPCSTR n, UINT type, int cx, int cy, UINT f) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadImageW(m, w ? w : (LPCWSTR)n, type, cx, cy, f); }

EXPORT HANDLE WINAPI CopyImage(HANDLE h, UINT type, int cx, int cy, UINT f)
{
	if (type != IMAGE_BITMAP) { HICON n = icon_copy(h, cx, cy, f); if (n && n != h && f & LR_COPYDELETEORG) DestroyIcon(h); return n; }
	DIBSECTION d;
	int k = GetObjectW(h, sizeof d, &d);
	if (!k) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
	int w = d.dsBm.bmWidth, ht = d.dsBm.bmHeight;
	if (!cx) cx = w;
	if (!cy) cy = ht;
	if (f & LR_COPYRETURNORG && cx == w && cy == ht && !(f & (LR_MONOCHROME | LR_CREATEDIBSECTION))) return h;
	HDC dc = GetDC(NULL), a = CreateCompatibleDC(dc), b = CreateCompatibleDC(dc);
	HBITMAP n;
	if (f & LR_CREATEDIBSECTION) {
		struct { BITMAPINFOHEADER h; RGBQUAD c[256]; } bi = { { sizeof bi.h, cx, cy, 1, d.dsBm.bmBitsPixel == 1 ? 1 : k == sizeof d ? d.dsBm.bmBitsPixel : 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0, 0, 0, 0 } } };
		void *px;
		HGDIOBJ o = SelectObject(a, h);
		if (bi.h.biBitCount <= 8) GetDIBColorTable(a, 0, 256, bi.c);
		SelectObject(a, o);
		if (bi.h.biBitCount == 1 && k != sizeof d) { bi.c[0] = (RGBQUAD){ 0, 0, 0, 0 }; bi.c[1] = (RGBQUAD){ 255, 255, 255, 0 }; }
		n = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &px, NULL, 0);
	} else n = f & LR_MONOCHROME || d.dsBm.bmBitsPixel == 1 ? CreateBitmap(cx, cy, 1, 1, NULL) : CreateCompatibleBitmap(dc, cx, cy);
	if (n) {
		HGDIOBJ oa = SelectObject(a, h), ob = SelectObject(b, n);
		if (cx == w && cy == ht) BitBlt(b, 0, 0, cx, cy, a, 0, 0, SRCCOPY); else { SetStretchBltMode(b, COLORONCOLOR); StretchBlt(b, 0, 0, cx, cy, a, 0, 0, w, ht, SRCCOPY); }
		SelectObject(a, oa);
		SelectObject(b, ob);
		if (f & LR_COPYDELETEORG) DeleteObject(h);
	}
	DeleteDC(a);
	DeleteDC(b);
	ReleaseDC(NULL, dc);
	return n;
}

/* ---- accelerators --------------------------------------------------------------------------------------------------------- */

struct accel { struct accel *next; int n; ACCEL a[]; };
static struct accel *accels;

static struct accel *accel_get(HACCEL h)
{
	struct accel *i;
	user_lock();
	for (i = accels; i && i != (struct accel *)h; i = i->next) ;
	user_unlock();
	return i;
}
EXPORT HACCEL WINAPI CreateAcceleratorTableW(LPACCEL a, int n)
{
	struct accel *t = a && n > 0 ? mem_get(sizeof *t + (SIZE_T)n * sizeof *a) : NULL;
	if (!t) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	t->n = n;
	memcpy(t->a, a, (SIZE_T)n * sizeof *a);
	user_lock();
	t->next = accels;
	accels = t;
	user_unlock();
	return (HACCEL)t;
}
EXPORT HACCEL WINAPI CreateAcceleratorTableA(LPACCEL a, int n)
{
	AUTOFREE ACCEL *w = a && n > 0 ? mem_raw((SIZE_T)n * sizeof *a) : NULL;
	if (!w) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	for (int i = 0; i < n; i++) { w[i] = a[i]; if (!(a[i].fVirt & FVIRTKEY)) { char c = (char)a[i].key; WCHAR k = 0; MultiByteToWideChar(CP_ACP, 0, &c, 1, &k, 1); w[i].key = k; } }
	return CreateAcceleratorTableW(w, n);
}
EXPORT WINBOOL WINAPI DestroyAcceleratorTable(HACCEL h)
{
	BOOL found = FALSE;
	user_lock();
	for (struct accel **p = &accels; *p; p = &(*p)->next) if (*p == (struct accel *)h) { struct accel *t = *p; *p = t->next; mem_put(t); found = TRUE; break; }
	user_unlock();
	return found;
}
EXPORT HACCEL WINAPI LoadAcceleratorsW(HINSTANCE m, LPCWSTR name)
{
	HRSRC r = FindResourceW(m, name, (LPCWSTR)RT_ACCELERATOR);
	const struct { WORD f, key, cmd, pad; } *p = r ? LockResource(LoadResource(m, r)) : NULL;
	if (!p) return NULL;
	int n = 0, max = (int)(SizeofResource(m, r) / 8);
	while (n < max) if (p[n++].f & 0x80) break;
	AUTOFREE ACCEL *a = mem_raw((SIZE_T)(n + 1) * sizeof *a);
	if (!a) return NULL;
	for (int i = 0; i < n; i++) a[i] = (ACCEL){ (BYTE)(p[i].f & 0x7f), p[i].key, p[i].cmd };
	return CreateAcceleratorTableW(a, n);
}
EXPORT HACCEL WINAPI LoadAcceleratorsA(HINSTANCE m, LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadAcceleratorsW(m, w ? w : (LPCWSTR)n); }
EXPORT int WINAPI CopyAcceleratorTableW(HACCEL h, LPACCEL o, int n)
{
	const struct accel *t = accel_get(h);
	if (!t) return 0;
	if (!o) return t->n;
	n = min(n, t->n);
	memcpy(o, t->a, (SIZE_T)max(n, 0) * sizeof *o);
	return n;
}
EXPORT int WINAPI CopyAcceleratorTableA(HACCEL h, LPACCEL o, int n) { return CopyAcceleratorTableW(h, o, n); }

EXPORT int WINAPI TranslateAcceleratorW(HWND h, HACCEL ht, LPMSG m)
{
	const struct accel *t;
	if (!m || (m->message != WM_KEYDOWN && m->message != WM_SYSKEYDOWN && m->message != WM_CHAR && m->message != WM_SYSCHAR)) return 0;
	struct wnd *w = wnd_get(h);
	if (!w || !(t = accel_get(ht))) return 0;
	int mods = (GetKeyState(VK_SHIFT) < 0 ? FSHIFT : 0) | (GetKeyState(VK_CONTROL) < 0 ? FCONTROL : 0) | (GetKeyState(VK_MENU) < 0 ? FALT : 0);
	BOOL ch = m->message == WM_CHAR || m->message == WM_SYSCHAR;
	for (int i = 0; i < t->n; i++) {
		const ACCEL *a = &t->a[i];
		if (a->key != (WORD)m->wParam) continue;
		if (ch ? a->fVirt & FVIRTKEY || !(a->fVirt & FALT) != (m->message == WM_CHAR) : !(a->fVirt & FVIRTKEY) || (a->fVirt & (FSHIFT | FCONTROL | FALT)) != mods) continue;
		/* a command of a menu only works while its line does */
		HMENU menu = w->style & WS_CHILD ? NULL : GetMenu(h), sys = w->style & WS_SYSMENU ? system_menu(w, FALSE) : NULL;
		UINT s = menu ? GetMenuState(menu, a->cmd, MF_BYCOMMAND) : (UINT)-1, ss = sys ? GetMenuState(sys, a->cmd, MF_BYCOMMAND) : (UINT)-1;
		if (w->style & WS_DISABLED || w->q->in->capture) return 1;
		if (ss != (UINT)-1 && a->cmd >= 0xf000) { if (!(ss & (MF_DISABLED | MF_GRAYED))) SendMessageW(h, WM_SYSCOMMAND, a->cmd, 0x10000); return 1; }
		if (s != (UINT)-1) {
			SendMessageW(h, WM_INITMENU, (WPARAM)menu, 0);
			if (!wnd_peek(h)) return 1;
			menu_tell_popups(w, menu, a->cmd);
			if (!wnd_peek(h)) return 1;
			s = GetMenuState(menu, a->cmd, MF_BYCOMMAND);
			if (s != (UINT)-1 && s & (MF_DISABLED | MF_GRAYED)) return 1;
			if (w->style & WS_MINIMIZE) return 1;
		}
		SendMessageW(h, WM_COMMAND, 0x10000 | a->cmd, 0);
		return 1;
	}
	return 0;
}
EXPORT int WINAPI TranslateAcceleratorA(HWND h, HACCEL t, LPMSG m) { return TranslateAcceleratorW(h, t, m); }
