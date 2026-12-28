/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * imagelist.c: many pictures of one size in one bitmap.
 *
 * The pictures stand below each other in a 32 bit DIB section, multiplied with
 * their alpha, so that a plain BitBlt of it shows black where nothing is. The
 * mask that programs may ask for stands beside it, in the same order.
 */
#include "cc.h"

#define MAGIC 0x4c494d49u
struct _IMAGELIST {
	DWORD magic;
	int cx, cy, n, room, grow;
	UINT flags;
	COLORREF bk;
	HBITMAP pic, mask;
	uint32_t *px;
	int over[16];                           /* picture + 1 of the overlays 1 to 15 */
};
BOOL il_ok(HIMAGELIST l) { return l && !((ULONG_PTR)l & 7) && l->magic == MAGIC; }
SIZE il_size(HIMAGELIST l) { return il_ok(l) ? (SIZE){ l->cx, l->cy } : (SIZE){ 0, 0 }; }

static HBITMAP dib(int w, int h, uint32_t **px)
{
	BITMAPINFO i = { .bmiHeader = { .biSize = sizeof i.bmiHeader, .biWidth = w, .biHeight = -h, .biPlanes = 1, .biBitCount = 32 } };
	return CreateDIBSection(NULL, &i, DIB_RGB_COLORS, (void **)px, NULL, 0);
}
static uint32_t *at(HIMAGELIST l, int i) { return l->px + (SIZE_T)l->cx * (SIZE_T)l->cy * (SIZE_T)i; }
static BOOL room_for(HIMAGELIST l, int n)
{
	if (n <= l->room && l->pic) return TRUE;
	int r = max(n + max(l->grow, 4), l->room);
	uint32_t *px;
	HBITMAP b = dib(l->cx, l->cy * r, &px), m = CreateBitmap(l->cx, l->cy * r, 1, 1, NULL);
	if (!b || !m) { if (b) DeleteObject(b); if (m) DeleteObject(m); return FALSE; }
	memset(px, 0, (SIZE_T)l->cx * (SIZE_T)l->cy * (SIZE_T)r * 4);
	if (l->px) memcpy(px, l->px, (SIZE_T)l->cx * (SIZE_T)l->cy * (SIZE_T)l->n * 4);
	HDC d = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(d, m);
	PatBlt(d, 0, 0, l->cx, l->cy * r, WHITENESS);
	if (l->mask) { HDC s = CreateCompatibleDC(NULL); HGDIOBJ p = SelectObject(s, l->mask); BitBlt(d, 0, 0, l->cx, l->cy * l->n, s, 0, 0, SRCCOPY); SelectObject(s, p); DeleteDC(s); }
	SelectObject(d, o);
	DeleteDC(d);
	if (l->pic) DeleteObject(l->pic);
	if (l->mask) DeleteObject(l->mask);
	l->pic = b; l->mask = m; l->px = px; l->room = r;
	return TRUE;
}
/* the mask from the alpha of the picture */
static void mask_again(HIMAGELIST l, int i)
{
	SIZE_T stride = (((SIZE_T)l->cx + 15) / 16) * 2;
	AUTOFREE BYTE *b = mem_get(stride * (SIZE_T)l->cy);
	const uint32_t *p = at(l, i);
	if (!b) return;
	for (int y = 0; y < l->cy; y++) for (int x = 0; x < l->cx; x++) if (!(p[y * l->cx + x] >> 24)) b[(SIZE_T)y * stride + (SIZE_T)x / 8] |= (BYTE)(0x80 >> (x & 7));
	HBITMAP m = CreateBitmap(l->cx, l->cy, 1, 1, b);
	HDC s = CreateCompatibleDC(NULL), d = CreateCompatibleDC(NULL);
	HGDIOBJ os = SelectObject(s, m), od = SelectObject(d, l->mask);
	BitBlt(d, 0, i * l->cy, l->cx, l->cy, s, 0, 0, SRCCOPY);
	SelectObject(s, os); SelectObject(d, od);
	DeleteDC(s); DeleteDC(d);
	DeleteObject(m);
}

EXPORT HIMAGELIST WINAPI ImageList_Create(int cx, int cy, UINT flags, int n, int grow)
{
	if (cx <= 0 || cy <= 0) return NULL;
	HIMAGELIST l = mem_get(sizeof *l);
	if (!l) return NULL;
	*l = (struct _IMAGELIST){ .magic = MAGIC, .cx = cx, .cy = cy, .flags = flags, .grow = grow, .bk = CLR_NONE };
	if (!room_for(l, max(n, 1))) { mem_put(l); return NULL; }
	return l;
}
EXPORT WINBOOL WINAPI ImageList_Destroy(HIMAGELIST l)
{
	if (!il_ok(l)) return FALSE;
	l->magic = 0;
	DeleteObject(l->pic); DeleteObject(l->mask);
	mem_put(l);
	return TRUE;
}
EXPORT int WINAPI ImageList_GetImageCount(HIMAGELIST l) { return il_ok(l) ? l->n : 0; }
EXPORT WINBOOL WINAPI ImageList_SetImageCount(HIMAGELIST l, UINT n) { if (!il_ok(l) || !room_for(l, (int)n)) return FALSE; for (int i = l->n; i < (int)n; i++) { memset(at(l, i), 0, (SIZE_T)(l->cx * l->cy) * 4); mask_again(l, i); } l->n = (int)n; return TRUE; }
EXPORT COLORREF WINAPI ImageList_SetBkColor(HIMAGELIST l, COLORREF c) { if (!il_ok(l)) return CLR_NONE; COLORREF o = l->bk; l->bk = c; return o; }
EXPORT COLORREF WINAPI ImageList_GetBkColor(HIMAGELIST l) { return il_ok(l) ? l->bk : CLR_NONE; }
EXPORT WINBOOL WINAPI ImageList_SetOverlayImage(HIMAGELIST l, int i, int o) { if (!il_ok(l) || i < 0 || i >= l->n || o < 1 || o > 15) return FALSE; l->over[o] = i + 1; return TRUE; }
EXPORT WINBOOL WINAPI ImageList_GetIconSize(HIMAGELIST l, int *cx, int *cy) { if (!il_ok(l) || !cx || !cy) return FALSE; *cx = l->cx; *cy = l->cy; return TRUE; }
EXPORT WINBOOL WINAPI ImageList_SetIconSize(HIMAGELIST l, int cx, int cy)
{
	if (!il_ok(l) || cx <= 0 || cy <= 0) return FALSE;
	if (cx == l->cx && cy == l->cy) return FALSE;
	DeleteObject(l->pic); DeleteObject(l->mask);
	l->pic = l->mask = NULL; l->px = NULL;
	l->n = l->room = 0; l->cx = cx; l->cy = cy;
	return room_for(l, 4);
}
EXPORT WINBOOL WINAPI ImageList_GetImageInfo(HIMAGELIST l, int i, IMAGEINFO *o)
{
	if (!il_ok(l) || !o || i < 0 || i >= l->n) return FALSE;
	*o = (IMAGEINFO){ .hbmImage = l->pic, .hbmMask = l->flags & ILC_MASK ? l->mask : NULL, .rcImage = { 0, i * l->cy, l->cx, (i + 1) * l->cy } };
	return TRUE;
}

/* pixels of a bitmap, top row first */
static uint32_t *pixels(HBITMAP b, int *w, int *h)
{
	BITMAP m;
	if (!b || !GetObjectW(b, sizeof m, &m)) return NULL;
	BITMAPINFO i = { .bmiHeader = { .biSize = sizeof i.bmiHeader, .biWidth = m.bmWidth, .biHeight = -abs(m.bmHeight), .biPlanes = 1, .biBitCount = 32 } };
	uint32_t *p = mem_get((SIZE_T)m.bmWidth * (SIZE_T)abs(m.bmHeight) * 4);
	if (!p) return NULL;
	HDC dc = CreateCompatibleDC(NULL);
	int n = GetDIBits(dc, b, 0, (UINT)abs(m.bmHeight), p, &i, DIB_RGB_COLORS);
	DeleteDC(dc);
	if (!n) { mem_put(p); return NULL; }
	*w = m.bmWidth; *h = abs(m.bmHeight);
	if (m.bmBitsPixel != 32) for (SIZE_T k = 0; k < (SIZE_T)*w * (SIZE_T)*h; k++) p[k] &= 0xffffff;
	return p;
}
static uint32_t times(uint32_t v, uint32_t a)
{
	uint32_t r = ((v >> 16 & 255) * a + 127) / 255, g = ((v >> 8 & 255) * a + 127) / 255, b = ((v & 255) * a + 127) / 255;
	return a << 24 | r << 16 | g << 8 | b;
}
/* pictures out of a bitmap that has them side by side; key: that colour is not drawn. where < 0: behind the last. */
static int put(HIMAGELIST l, int where, HBITMAP b, HBITMAP mask, BOOL keyed, COLORREF key)
{
	int w, h, mw = 0, mh = 0;
	AUTOFREE uint32_t *p = pixels(b, &w, &h);
	if (!p) return -1;
	AUTOFREE uint32_t *m = mask ? pixels(mask, &mw, &mh) : NULL;
	int n = where >= 0 ? 1 : max(w / l->cx, 1), first = where >= 0 ? where : l->n;
	if (where < 0 && !room_for(l, l->n + n)) return -1;
	BOOL alpha = FALSE;
	for (SIZE_T k = 0; k < (SIZE_T)w * (SIZE_T)h && !alpha; k++) alpha = p[k] >> 24;
	uint32_t kc = keyed && key == CLR_DEFAULT ? p[0] & 0xffffff : (uint32_t)(GetRValue(key) << 16 | GetGValue(key) << 8 | GetBValue(key));
	for (int i = 0; i < n; i++) {
		uint32_t *o = at(l, first + i);
		for (int y = 0; y < l->cy; y++) for (int x = 0; x < l->cx; x++) {
			int sx = i * l->cx + x;
			uint32_t v = 0;
			if (sx < w && y < h) {
				uint32_t a = 255;
				v = p[y * w + sx];
				if (keyed && (v & 0xffffff) == kc) a = 0;
				else if (m && sx < mw && y < mh && m[y * mw + sx] & 0xffffff) a = 0;
				else if (alpha) a = v >> 24;
				v = times(v, a);
			}
			o[y * l->cx + x] = v;
		}
	}
	if (where < 0) l->n += n;
	for (int i = 0; i < n; i++) mask_again(l, first + i);
	return first;
}
EXPORT int WINAPI ImageList_Add(HIMAGELIST l, HBITMAP b, HBITMAP m) { return il_ok(l) ? put(l, -1, b, m, FALSE, 0) : -1; }
EXPORT int WINAPI ImageList_AddMasked(HIMAGELIST l, HBITMAP b, COLORREF c) { return il_ok(l) ? put(l, -1, b, NULL, TRUE, c) : -1; }
EXPORT WINBOOL WINAPI ImageList_Replace(HIMAGELIST l, int i, HBITMAP b, HBITMAP m) { return il_ok(l) && i >= 0 && i < l->n && put(l, i, b, m, FALSE, 0) >= 0; }

/* what drawing on black and on white makes different is the alpha: right for every kind of icon and every size */
EXPORT int WINAPI ImageList_ReplaceIcon(HIMAGELIST l, int i, HICON icon)
{
	uint32_t *k, *w;
	if (!il_ok(l) || i >= l->n || !icon) return -1;
	if (i < 0) { if (!room_for(l, l->n + 1)) return -1; i = l->n; }
	HBITMAP a = dib(l->cx, l->cy, &k), b = dib(l->cx, l->cy, &w);
	HDC dc = CreateCompatibleDC(NULL);
	if (!a || !b || !dc) return -1;
	SIZE_T n = (SIZE_T)l->cx * (SIZE_T)l->cy;
	for (SIZE_T j = 0; j < n; j++) { k[j] = 0; w[j] = 0xffffff; }
	HGDIOBJ o = SelectObject(dc, a);
	BOOL ok = DrawIconEx(dc, 0, 0, icon, l->cx, l->cy, 0, NULL, DI_NORMAL);
	SelectObject(dc, b);
	ok = ok && DrawIconEx(dc, 0, 0, icon, l->cx, l->cy, 0, NULL, DI_NORMAL);
	SelectObject(dc, o);
	DeleteDC(dc);
	uint32_t *t = at(l, i);
	for (SIZE_T j = 0; ok && j < n; j++) {
		int d = max((int)(w[j] >> 8 & 255) - (int)(k[j] >> 8 & 255), 0);
		t[j] = (uint32_t)(255 - d) << 24 | (255 - d ? k[j] & 0xffffff : 0);
	}
	DeleteObject(a); DeleteObject(b);
	if (!ok) return -1;
	if (i == l->n) l->n++;
	mask_again(l, i);
	return i;
}
EXPORT WINBOOL WINAPI ImageList_Remove(HIMAGELIST l, int i)
{
	if (!il_ok(l)) return FALSE;
	if (i == -1) { l->n = 0; return TRUE; }
	if (i < 0 || i >= l->n) return FALSE;
	memmove(at(l, i), at(l, i + 1), (SIZE_T)l->cx * (SIZE_T)l->cy * 4 * (SIZE_T)(l->n - i - 1));
	l->n--;
	for (int k = i; k < l->n; k++) mask_again(l, k);
	return TRUE;
}
EXPORT WINBOOL WINAPI ImageList_Copy(HIMAGELIST d, int i, HIMAGELIST s, int k, UINT f)
{
	if (!il_ok(d) || d != s || i < 0 || k < 0 || i >= d->n || k >= d->n) return FALSE;
	for (int j = 0; j < d->cx * d->cy; j++) { uint32_t v = at(d, i)[j]; at(d, i)[j] = at(d, k)[j]; if (f & ILCF_SWAP) at(d, k)[j] = v; }
	mask_again(d, i); mask_again(d, k);
	return TRUE;
}
EXPORT HIMAGELIST WINAPI ImageList_Duplicate(HIMAGELIST l)
{
	if (!il_ok(l)) return NULL;
	HIMAGELIST d = ImageList_Create(l->cx, l->cy, l->flags, l->n, l->grow);
	if (!d) return NULL;
	memcpy(d->px, l->px, (SIZE_T)l->cx * (SIZE_T)l->cy * (SIZE_T)l->n * 4);
	memcpy(d->over, l->over, sizeof d->over);
	d->n = l->n;
	d->bk = l->bk;
	for (int i = 0; i < d->n; i++) mask_again(d, i);
	return d;
}
static uint32_t over(uint32_t s, uint32_t d)
{
	uint32_t k = 255 - (s >> 24), r = 0;
	for (int i = 0; i < 32; i += 8) r |= min((s >> i & 255) + ((d >> i & 255) * k + 127) / 255, 255u) << i;
	return r;
}
EXPORT HIMAGELIST WINAPI ImageList_Merge(HIMAGELIST a, int i, HIMAGELIST b, int k, int dx, int dy)
{
	if (!il_ok(a) || !il_ok(b) || i < 0 || i >= a->n || k < 0 || k >= b->n) return NULL;
	int x0 = min(0, dx), y0 = min(0, dy), x1 = max(a->cx, dx + b->cx), y1 = max(a->cy, dy + b->cy);
	HIMAGELIST d = ImageList_Create(x1 - x0, y1 - y0, a->flags | ILC_MASK, 1, 1);
	if (!d) return NULL;
	d->n = 1;
	for (int y = 0; y < a->cy; y++) for (int x = 0; x < a->cx; x++) d->px[(y - y0) * d->cx + x - x0] = at(a, i)[y * a->cx + x];
	for (int y = 0; y < b->cy; y++) for (int x = 0; x < b->cx; x++) { uint32_t *q = &d->px[(y + dy - y0) * d->cx + x + dx - x0]; *q = over(at(b, k)[y * b->cx + x], *q); }
	mask_again(d, 0);
	return d;
}

/* one picture as a bitmap of its own, with the changes a style asks for */
static HBITMAP changed(HIMAGELIST l, int i, UINT style, DWORD state, COLORREF fg, uint32_t **out)
{
	HBITMAP b = dib(l->cx, l->cy, out);
	if (!b) return NULL;
	const uint32_t *s = at(l, i);
	COLORREF c = fg == CLR_DEFAULT ? SYS(HIGHLIGHT) : fg == CLR_NONE ? CLR_NONE : fg;
	int part = style & ILD_BLEND50 ? 128 : style & ILD_BLEND25 ? 64 : 0;
	for (int k = 0; k < l->cx * l->cy; k++) {
		uint32_t v = s[k], a = v >> 24, r = v >> 16 & 255, g = v >> 8 & 255, e = v & 255;
		if (state & ILS_SATURATE) {
			/* grey, and light enough to look asleep */
			uint32_t y = (r * 77 + g * 150 + e * 29) >> 8;
			y = (y + a) / 2;
			r = g = e = y;
			a = a * 5 / 8; r = r * 5 / 8; g = g * 5 / 8; e = e * 5 / 8;
		}
		if (part && c != CLR_NONE && a) {
			r = (r * (uint32_t)(256 - part) + GetRValue(c) * a / 255 * (uint32_t)part) >> 8;
			g = (g * (uint32_t)(256 - part) + GetGValue(c) * a / 255 * (uint32_t)part) >> 8;
			e = (e * (uint32_t)(256 - part) + GetBValue(c) * a / 255 * (uint32_t)part) >> 8;
		}
		(*out)[k] = a << 24 | r << 16 | g << 8 | e;
	}
	return b;
}
EXPORT WINBOOL WINAPI ImageList_DrawIndirect(IMAGELISTDRAWPARAMS *p)
{
	if (!p || !il_ok(p->himl)) return FALSE;
	HIMAGELIST l = p->himl;
	int i = p->i;
	if (i < 0 || i >= l->n) return FALSE;
	/* only a part of the picture may be wanted, and in another size */
	int w = p->cx ? p->cx : l->cx - p->xBitmap, h = p->cy ? p->cy : l->cy - p->yBitmap, sw = min(w, l->cx - p->xBitmap), sh = min(h, l->cy - p->yBitmap);
	BOOL size = p->fStyle & ILD_SCALE;
	if (size) { sw = l->cx; sh = l->cy; } else { w = sw; h = sh; }
	if (w <= 0 || h <= 0) return TRUE;
	HDC m = CreateCompatibleDC(p->hdcDst);
	if (p->fStyle & ILD_MASK) {
		HGDIOBJ o = SelectObject(m, l->mask);
		COLORREF t = SetTextColor(p->hdcDst, 0), k = SetBkColor(p->hdcDst, 0xffffff);
		StretchBlt(p->hdcDst, p->x, p->y, w, h, m, p->xBitmap, p->yBitmap + i * l->cy, sw, sh, p->fStyle & ILD_ROP ? p->dwRop : SRCCOPY);
		SetTextColor(p->hdcDst, t); SetBkColor(p->hdcDst, k);
		SelectObject(m, o);
		DeleteDC(m);
		return TRUE;
	}
	COLORREF bk = p->rgbBk == CLR_DEFAULT ? l->bk : p->rgbBk;
	if (!(p->fStyle & ILD_TRANSPARENT) && bk != CLR_NONE) fill(p->hdcDst, &(RECT){ p->x, p->y, p->x + w, p->y + h }, bk);
	uint32_t *px;
	BOOL change = p->fStyle & (ILD_BLEND25 | ILD_BLEND50) || p->fState & ILS_SATURATE;
	HBITMAP own = change ? changed(l, i, p->fStyle, p->fState, p->rgbFg, &px) : NULL;
	HGDIOBJ o = SelectObject(m, own ? own : l->pic);
	BLENDFUNCTION f = { AC_SRC_OVER, 0, p->fState & ILS_ALPHA ? (BYTE)p->Frame : 255, AC_SRC_ALPHA };
	BOOL ok = GdiAlphaBlend(p->hdcDst, p->x, p->y, w, h, m, p->xBitmap, p->yBitmap + (own ? 0 : i * l->cy), sw, sh, f);
	int v = (p->fStyle & ILD_OVERLAYMASK) >> 8;
	if (v && l->over[v] && l->over[v] <= l->n) { SelectObject(m, l->pic); GdiAlphaBlend(p->hdcDst, p->x, p->y, w, h, m, p->xBitmap, p->yBitmap + (l->over[v] - 1) * l->cy, sw, sh, f); }
	SelectObject(m, o);
	if (own) DeleteObject(own);
	DeleteDC(m);
	return ok;
}
EXPORT WINBOOL WINAPI ImageList_DrawEx(HIMAGELIST l, int i, HDC dc, int x, int y, int cx, int cy, COLORREF bk, COLORREF fg, UINT style)
{
	IMAGELISTDRAWPARAMS p = { .cbSize = sizeof p, .himl = l, .i = i, .hdcDst = dc, .x = x, .y = y, .cx = cx, .cy = cy, .rgbBk = bk, .rgbFg = fg, .fStyle = style };
	return ImageList_DrawIndirect(&p);
}
EXPORT WINBOOL WINAPI ImageList_Draw(HIMAGELIST l, int i, HDC dc, int x, int y, UINT style) { return ImageList_DrawEx(l, i, dc, x, y, 0, 0, CLR_DEFAULT, CLR_DEFAULT, style); }
void il_draw(HIMAGELIST l, int i, HDC dc, int x, int y, UINT style, BOOL grey)
{
	IMAGELISTDRAWPARAMS p = { .cbSize = sizeof p, .himl = l, .i = i, .hdcDst = dc, .x = x, .y = y, .rgbBk = CLR_DEFAULT, .rgbFg = CLR_DEFAULT, .fStyle = style, .fState = grey ? ILS_SATURATE : 0 };
	ImageList_DrawIndirect(&p);
}
EXPORT HICON WINAPI ImageList_GetIcon(HIMAGELIST l, int i, UINT style)
{
	uint32_t *px;
	if (!il_ok(l) || i < 0 || i >= l->n) return NULL;
	HBITMAP b = changed(l, i, style & ~(UINT)ILD_OVERLAYMASK, 0, CLR_DEFAULT, &px);
	int v = (style & ILD_OVERLAYMASK) >> 8;
	if (!b) return NULL;
	if (v && l->over[v] && l->over[v] <= l->n) for (int k = 0; k < l->cx * l->cy; k++) px[k] = over(at(l, l->over[v] - 1)[k], px[k]);
	SIZE_T stride = (((SIZE_T)l->cx + 15) / 16) * 2;
	AUTOFREE BYTE *bits = mem_get(stride * (SIZE_T)l->cy);
	for (int y = 0; bits && y < l->cy; y++) for (int x = 0; x < l->cx; x++) {
		uint32_t *q = &px[y * l->cx + x], a = *q >> 24, r = 0;
		if (!a) bits[(SIZE_T)y * stride + (SIZE_T)x / 8] |= (BYTE)(0x80 >> (x & 7));
		else for (int s = 0; s < 24; s += 8) r |= min((*q >> s & 255) * 255 / a, 255u) << s;         /* an icon wants the plain colour */
		*q = a << 24 | r;
	}
	ICONINFO c = { TRUE, 0, 0, CreateBitmap(l->cx, l->cy, 1, 1, bits), b };
	HICON h = CreateIconIndirect(&c);
	DeleteObject(c.hbmMask);
	DeleteObject(b);
	return h;
}

static HIMAGELIST load(HINSTANCE inst, LPCWSTR name, int cx, int grow, COLORREF key, UINT type, UINT f)
{
	HANDLE h = LoadImageW(inst, name, type, 0, 0, f);
	HIMAGELIST l = NULL;
	if (!h) return NULL;
	if (type == IMAGE_BITMAP) {
		BITMAP b;
		GetObjectW(h, sizeof b, &b);
		if (!cx) cx = abs(b.bmHeight);
		l = ImageList_Create(cx, abs(b.bmHeight), ILC_COLOR32 | (key != CLR_NONE ? ILC_MASK : 0), b.bmWidth / cx, grow);
		if (l) put(l, -1, h, NULL, key != CLR_NONE, key);
		DeleteObject(h);
	} else {
		ICONINFO i;
		BITMAP b = { .bmWidth = 32, .bmHeight = 32 };
		if (GetIconInfo(h, &i)) { GetObjectW(i.hbmMask, sizeof b, &b); if (!i.hbmColor) b.bmHeight /= 2; if (i.hbmColor) DeleteObject(i.hbmColor); DeleteObject(i.hbmMask); }
		l = ImageList_Create(b.bmWidth, abs(b.bmHeight), ILC_COLOR32 | ILC_MASK, 1, grow);
		if (l) ImageList_ReplaceIcon(l, -1, h);
		if (type == IMAGE_ICON) DestroyIcon(h);
	}
	return l;
}
EXPORT HIMAGELIST WINAPI ImageList_LoadImageW(HINSTANCE i, LPCWSTR n, int cx, int grow, COLORREF c, UINT t, UINT f) { return load(i, n, cx, grow, c, t, f); }
EXPORT HIMAGELIST WINAPI ImageList_LoadImageA(HINSTANCE i, LPCSTR n, int cx, int grow, COLORREF c, UINT t, UINT f)
{
	if (IS_INTRESOURCE(n)) return load(i, (LPCWSTR)n, cx, grow, c, t, f);
	AUTOFREE WCHAR *w = wide_of(CP_ACP, n, -1);
	return load(i, w, cx, grow, c, t, f);
}

/* streams: not written and not read yet */
EXPORT HIMAGELIST WINAPI ImageList_Read(LPSTREAM s) { UNUSED(s); return NULL; }
EXPORT WINBOOL WINAPI ImageList_Write(HIMAGELIST l, LPSTREAM s) { UNUSED(l); UNUSED(s); return FALSE; }
EXPORT HRESULT WINAPI ImageList_ReadEx(DWORD f, LPSTREAM s, REFIID i, PVOID *o) { UNUSED(f); UNUSED(s); UNUSED(i); if (o) *o = NULL; return E_NOTIMPL; }
EXPORT HRESULT WINAPI ImageList_WriteEx(HIMAGELIST l, DWORD f, LPSTREAM s) { UNUSED(l); UNUSED(f); UNUSED(s); return E_NOTIMPL; }
EXPORT HRESULT WINAPI HIMAGELIST_QueryInterface(HIMAGELIST l, REFIID i, void **o) { UNUSED(l); UNUSED(i); if (o) *o = NULL; return E_NOINTERFACE; }

/* ---- a picture that follows the pointer ------------------------------------------------------------------------------------- */

static struct { HIMAGELIST l; int hx, hy, x, y; HWND on; BOOL shown; HBITMAP under; } drag;

static HDC drag_dc(void) { return GetDCEx(drag.on, NULL, DCX_WINDOW | DCX_CACHE | DCX_LOCKWINDOWUPDATE); }
static void drag_hide(void)
{
	if (!drag.shown || !drag.under) return;
	HDC dc = drag_dc(), m = CreateCompatibleDC(dc);
	HGDIOBJ o = SelectObject(m, drag.under);
	BitBlt(dc, drag.x - drag.hx, drag.y - drag.hy, drag.l->cx, drag.l->cy, m, 0, 0, SRCCOPY);
	SelectObject(m, o);
	DeleteDC(m);
	ReleaseDC(drag.on, dc);
	drag.shown = FALSE;
}
static void drag_show(void)
{
	if (drag.shown || !drag.l || !drag.l->n) return;
	HDC dc = drag_dc(), m = CreateCompatibleDC(dc);
	if (!drag.under) drag.under = CreateCompatibleBitmap(dc, drag.l->cx, drag.l->cy);
	HGDIOBJ o = SelectObject(m, drag.under);
	BitBlt(m, 0, 0, drag.l->cx, drag.l->cy, dc, drag.x - drag.hx, drag.y - drag.hy, SRCCOPY);
	SelectObject(m, o);
	DeleteDC(m);
	IMAGELISTDRAWPARAMS p = { .cbSize = sizeof p, .himl = drag.l, .hdcDst = dc, .x = drag.x - drag.hx, .y = drag.y - drag.hy, .rgbBk = CLR_NONE, .rgbFg = CLR_NONE, .fStyle = ILD_TRANSPARENT, .fState = ILS_ALPHA, .Frame = 170 };
	ImageList_DrawIndirect(&p);
	ReleaseDC(drag.on, dc);
	drag.shown = TRUE;
}
EXPORT void WINAPI ImageList_EndDrag(void)
{
	drag_hide();
	if (drag.under) DeleteObject(drag.under);
	ImageList_Destroy(drag.l);
	memset(&drag, 0, sizeof drag);
}
EXPORT WINBOOL WINAPI ImageList_BeginDrag(HIMAGELIST l, int i, int hx, int hy)
{
	if (!il_ok(l) || i < 0 || i >= l->n || drag.l) return FALSE;
	drag.l = ImageList_Create(l->cx, l->cy, l->flags, 1, 1);
	if (!drag.l) return FALSE;
	memcpy(drag.l->px, at(l, i), (SIZE_T)(l->cx * l->cy) * 4);
	drag.l->n = 1;
	drag.hx = hx; drag.hy = hy;
	return TRUE;
}
EXPORT WINBOOL WINAPI ImageList_DragEnter(HWND h, int x, int y) { if (!drag.l) return FALSE; drag_hide(); drag.on = h ? h : GetDesktopWindow(); drag.x = x; drag.y = y; drag_show(); return TRUE; }
EXPORT WINBOOL WINAPI ImageList_DragLeave(HWND h) { UNUSED(h); if (!drag.l) return FALSE; drag_hide(); return TRUE; }
EXPORT WINBOOL WINAPI ImageList_DragMove(int x, int y) { if (!drag.l) return FALSE; BOOL s = drag.shown; drag_hide(); drag.x = x; drag.y = y; if (s) drag_show(); return TRUE; }
EXPORT WINBOOL WINAPI ImageList_DragShowNolock(WINBOOL s) { if (!drag.l) return FALSE; if (s) drag_show(); else drag_hide(); return TRUE; }
EXPORT WINBOOL WINAPI ImageList_SetDragCursorImage(HIMAGELIST l, int i, int hx, int hy)
{
	if (!drag.l) return FALSE;
	HIMAGELIST n = ImageList_Merge(drag.l, 0, l, i, hx, hy);
	if (!n) return FALSE;
	BOOL s = drag.shown;
	drag_hide();
	if (drag.under) { DeleteObject(drag.under); drag.under = NULL; }
	ImageList_Destroy(drag.l);
	drag.l = n;
	if (s) drag_show();
	return TRUE;
}
EXPORT HIMAGELIST WINAPI ImageList_GetDragImage(POINT *p, POINT *hot) { if (p) *p = (POINT){ drag.x, drag.y }; if (hot) *hot = (POINT){ drag.hx, drag.hy }; return drag.l; }

EXPORT HBITMAP WINAPI CreateMappedBitmap(HINSTANCE i, INT_PTR id, UINT f, LPCOLORMAP map, int n)
{
	COLORMAP sys[4] = { { RGB(0, 0, 0), SYS(BTNTEXT) }, { RGB(128, 128, 128), SYS(BTNSHADOW) }, { RGB(192, 192, 192), SYS(BTNFACE) }, { RGB(255, 255, 255), SYS(BTNHIGHLIGHT) } };
	HBITMAP b = LoadImageW(i, MAKEINTRESOURCEW(id), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
	int w, h;
	UNUSED(f);
	if (!b) return NULL;
	if (!map) { map = sys; n = 4; }
	AUTOFREE uint32_t *p = pixels(b, &w, &h);
	uint32_t *px;
	HBITMAP o = p ? dib(w, h, &px) : NULL;
	DeleteObject(b);
	for (int k = 0; o && k < w * h; k++) {
		COLORREF c = RGB(p[k] >> 16 & 255, p[k] >> 8 & 255, p[k] & 255);
		for (int j = 0; j < n; j++) if (map[j].from == c) { c = map[j].to; break; }
		px[k] = (uint32_t)(GetRValue(c) << 16 | GetGValue(c) << 8 | GetBValue(c));
	}
	return o;
}
