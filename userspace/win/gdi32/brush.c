/* SPDX-License-Identifier: EUPL-1.2 */
/* brush.c: pens, brushes and palettes */
#include "gdi.h"

/* ---- pens ----------------------------------------------------------------------------- */

static HPEN pen_new(int type, struct pen **out)
{
	HGDIOBJ h;
	*out = ob_new(type, sizeof **out, &h);
	return h;
}

EXPORT HPEN WINAPI CreatePenIndirect(const LOGPEN *lp)
{
	struct pen *p;
	int style = lp->lopnStyle;
	if (style > PS_INSIDEFRAME) style = PS_SOLID;
	if (style == PS_NULL) return GetStockObject(NULL_PEN) ? GetStockObject(NULL_PEN) : ({ HPEN h = pen_new(OBJ_PEN, &p); if (p) { p->style = PS_NULL; p->lp.lopnStyle = PS_NULL; } h; });
	HPEN h = pen_new(OBJ_PEN, &p);
	if (!p) return NULL;
	p->style = style;
	p->width = abs(lp->lopnWidth.x);
	p->lp = (LOGPEN){ style, { p->width, 0 }, lp->lopnColor };
	p->brush = (LOGBRUSH){ BS_SOLID, lp->lopnColor, 0 };
	return h;
}
EXPORT HPEN WINAPI CreatePen(int style, int width, COLORREF c)
{
	LOGPEN lp = { style, { width, 0 }, c };
	return CreatePenIndirect(&lp);
}

EXPORT HPEN WINAPI ExtCreatePen(DWORD style, DWORD width, const LOGBRUSH *lb, DWORD n, const DWORD *dash)
{
	struct pen *p;
	DWORD s = style & PS_STYLE_MASK, type = style & PS_TYPE_MASK;
	if (!lb || s > PS_ALTERNATE || (s == PS_USERSTYLE && (!n || n > 16 || !dash)) || (s != PS_USERSTYLE && n) || (type == PS_COSMETIC && (width != 1 || lb->lbStyle != BS_SOLID))
		|| (type == PS_GEOMETRIC && s == PS_ALTERNATE) || (type == PS_COSMETIC && s == PS_INSIDEFRAME)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	if (s == PS_USERSTYLE) {
		BOOL any = FALSE;
		for (DWORD i = 0; i < n; i++) { if ((LONG)dash[i] < 0) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; } any |= dash[i] != 0; }
		if (!any) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	}
	HPEN h = pen_new(OBJ_EXTPEN, &p);
	if (!p) return NULL;
	p->ext = TRUE;
	p->style = style;
	p->width = width;
	p->brush = *lb;
	p->lp = (LOGPEN){ s, { width, 0 }, lb->lbColor };
	p->x = mem_get(offsetof(EXTLOGPEN32, elpStyleEntry) + (n + 1) * 4);
	if (n) {
		/* an odd number of lengths: twice around makes one period */
		p->ndash = n & 1 ? n * 2 : n;
		p->dash = mem_get(p->ndash * 4);
		for (int i = 0; p->dash && i < p->ndash; i++) p->dash[i] = dash[i % n];
		if (!p->dash) p->ndash = 0;
	}
	if (!p->x) { DeleteObject(h); return NULL; }
	*p->x = (EXTLOGPEN32){ .elpPenStyle = style, .elpWidth = width, .elpBrushStyle = lb->lbStyle, .elpColor = lb->lbColor, .elpHatch = (ULONG)lb->lbHatch, .elpNumEntries = n };
	if (n) memcpy(p->x->elpStyleEntry, dash, n * 4);
	return h;
}

/* ---- brushes ------------------------------------------------------------------------------ */

static struct brush *brush_new(HGDIOBJ *h, UINT style, COLORREF c, ULONG_PTR hatch)
{
	struct brush *b = ob_new(OBJ_BRUSH, sizeof *b, h);
	if (b) b->lb = (LOGBRUSH){ style, c, hatch };
	return b;
}
EXPORT HBRUSH WINAPI CreateSolidBrush(COLORREF c) { HGDIOBJ h; brush_new(&h, BS_SOLID, c, 0); return h; }
EXPORT HBRUSH WINAPI CreateHatchBrush(int hatch, COLORREF c) { HGDIOBJ h; brush_new(&h, BS_HATCHED, c, hatch); return h; }

static BOOL pattern_copy(struct brush *b, const struct surf *s)
{
	b->pat = *s;
	b->pat.inverse = NULL;
	b->pat.stride = dib_stride(s->w, s->bpp);
	b->pat.bits = mem_get((SIZE_T)b->pat.stride * s->h);
	if (!b->pat.bits) return FALSE;
	for (int y = 0; y < s->h; y++) memcpy(surf_row(&b->pat, y), surf_row(s, y), (s->w * s->bpp + 7) / 8);
	if (s->pal) { memcpy(b->colors, s->pal, min(s->npal, 256) * sizeof *b->colors); b->pat.pal = b->colors; }
	b->mono = s->bpp == 1 && !s->pal;
	return TRUE;
}

EXPORT HBRUSH WINAPI CreatePatternBrush(HBITMAP bmp)
{
	struct bitmap *m = ob_get(bmp, OBJ_BITMAP);
	HGDIOBJ h;
	if (!m) return NULL;
	struct brush *b = brush_new(&h, BS_PATTERN, 0, (ULONG_PTR)bmp);
	if (b && !pattern_copy(b, &m->s)) { DeleteObject(h); return NULL; }
	return h;
}
EXPORT HBRUSH WINAPI CreateDIBPatternBrushPt(const void *dib, UINT usage)
{
	struct surf s;
	RGBQUAD q[256];
	HGDIOBJ h;
	if (!dib || !dib_surf(NULL, dib, usage, NULL, &s, q)) return NULL;
	struct brush *b = brush_new(&h, BS_DIBPATTERN, usage, (ULONG_PTR)dib);
	if (b && !pattern_copy(b, &s)) { DeleteObject(h); return NULL; }
	if (b) {
		BITMAPINFOHEADER bih;
		DWORD m[3];
		int n;
		SIZE_T size;
		dib_header(dib, &bih, m, &n, &size);
		size += (SIZE_T)dib_stride(s.w, s.bpp) * s.h;
		b->dib = mem_raw(size);
		if (b->dib) { memcpy(b->dib, dib, size); b->dibsize = size; }
	}
	return h;
}
EXPORT HBRUSH WINAPI CreateDIBPatternBrush(HGLOBAL g, UINT usage)
{
	void *p = GlobalLock(g);
	HBRUSH h = p ? CreateDIBPatternBrushPt(p, usage) : NULL;
	if (p) GlobalUnlock(g);
	return h;
}
EXPORT HBRUSH WINAPI CreateBrushIndirect(const LOGBRUSH *lb)
{
	HGDIOBJ h;
	switch (lb->lbStyle) {
	case BS_NULL: if (GetStockObject(NULL_BRUSH)) return GetStockObject(NULL_BRUSH); brush_new(&h, BS_NULL, 0, 0); return h;
	case BS_SOLID: return CreateSolidBrush(lb->lbColor);
	case BS_HATCHED: return CreateHatchBrush((int)lb->lbHatch, lb->lbColor);
	case BS_PATTERN: case BS_PATTERN8X8: return CreatePatternBrush((HBITMAP)lb->lbHatch);
	case BS_DIBPATTERN: return CreateDIBPatternBrush((HGLOBAL)lb->lbHatch, lb->lbColor);
	case BS_DIBPATTERNPT: return CreateDIBPatternBrushPt((void *)lb->lbHatch, lb->lbColor);
	}
	return NULL;
}

/* a colour as the program wrote it: RGB(), PALETTERGB(), PALETTEINDEX() */
static COLORREF color_of(struct dc *dc, COLORREF c)
{
	if (c >> 24 != 1 || dc->surf->bpp <= 8) return c;
	const struct pal *p = ob_get(dc->s.pal, OBJ_PAL);
	if (!p || (c & 0xffff) >= (UINT)p->n) return 0;
	const PALETTEENTRY *e = &p->e[c & 0xffff];
	return RGB(e->peRed, e->peGreen, e->peBlue);
}

void brush_ink(struct dc *dc, HGDIOBJ h, struct ink *k)
{
	static const uint8_t hatch[6][8] = { { 0, 0, 0, 0xff, 0, 0, 0, 0 }, { 8, 8, 8, 8, 8, 8, 8, 8 }, { 0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1 }, { 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80 },
		{ 8, 8, 8, 0xff, 8, 8, 8, 8 }, { 0x81, 0x42, 0x24, 0x18, 0x18, 0x24, 0x42, 0x81 } };
	const struct brush *b = ob_get(h, OBJ_BRUSH);
	const struct surf *s = dc->surf;
	memset(k, 0, offsetof(struct ink, small));
	if (!b || b->lb.lbStyle == BS_NULL) { k->none = TRUE; return; }
	k->ox = dc->s.org.x + dc->o.x;
	k->oy = dc->s.org.y + dc->o.y;
	if (b->lb.lbStyle == BS_SOLID) {
		k->solid = TRUE;
		k->px = px_raw(s, color_of(dc, b->g.stock && h == GetStockObject(DC_BRUSH) ? dc->s.dcbrush : b->lb.lbColor));
		return;
	}
	if (b->lb.lbStyle == BS_HATCHED) {
		const uint8_t *p = hatch[b->lb.lbHatch < 6 ? b->lb.lbHatch : 0];
		uint32_t fg = px_raw(s, color_of(dc, b->lb.lbColor)), bg = px_raw(s, color_of(dc, dc->s.back));
		k->w = k->h = 8;
		k->pat = k->small;
		k->mask = k->smallmask;
		k->holes = dc->s.bkmode == TRANSPARENT;
		for (int i = 0; i < 64; i++) { BOOL on = p[i / 8] >> (7 - i % 8) & 1; k->small[i] = on ? fg : bg; k->smallmask[i] = on; }
		return;
	}
	k->w = b->pat.w;
	k->h = b->pat.h;
	k->pat = k->w * k->h <= 64 ? k->small : mem_raw((SIZE_T)k->w * k->h * 4);
	if (!k->pat) { k->none = TRUE; return; }
	struct xl x;
	struct surf from = b->pat;
	if (from.pal) from.pal = (RGBQUAD *)b->colors;
	xl_make(&x, s, &from, color_of(dc, dc->s.text), color_of(dc, dc->s.back), 0xffffff);
	for (int y = 0; y < k->h; y++) { row_get(&from, 0, y, k->w, k->pat + (SIZE_T)y * k->w); xl_row(&x, k->pat + (SIZE_T)y * k->w, k->w); }
	surf_done(&from);
}
void dc_ink(struct dc *dc, struct ink *k) { brush_ink(dc, dc->s.brush, k); }

/* ---- palettes ---------------------------------------------------------------------------------- */

EXPORT HPALETTE WINAPI CreatePalette(const LOGPALETTE *lp)
{
	HGDIOBJ h;
	if (!lp || lp->palVersion != 0x300 || !lp->palNumEntries) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	struct pal *p = ob_new(OBJ_PAL, sizeof *p, &h);
	if (!p) return NULL;
	p->n = lp->palNumEntries;
	p->e = mem_raw(p->n * sizeof *p->e);
	if (!p->e) { DeleteObject(h); return NULL; }
	memcpy(p->e, lp->palPalEntry, p->n * sizeof *p->e);
	return h;
}
EXPORT HPALETTE WINAPI CreateHalftonePalette(HDC hdc)
{
	struct { WORD ver, n; PALETTEENTRY e[256]; } p = { 0x300, 256, { { 0 } } };
	UNUSED(hdc);
	PALETTEENTRY sys[20];
	GetPaletteEntries(GetStockObject(DEFAULT_PALETTE), 0, 20, sys);
	for (int i = 0; i < 10; i++) { p.e[i] = sys[i]; p.e[246 + i] = sys[10 + i]; }
	for (int i = 0; i < 216; i++) p.e[10 + i] = (PALETTEENTRY){ i % 6 * 51, i / 6 % 6 * 51, i / 36 * 51, 0 };
	for (int i = 0; i < 20; i++) { BYTE g = 8 + i * 12; p.e[226 + i] = (PALETTEENTRY){ g, g, g, 0 }; }
	return CreatePalette((LOGPALETTE *)&p);
}
EXPORT UINT WINAPI GetPaletteEntries(HPALETTE h, UINT first, UINT n, LPPALETTEENTRY e)
{
	struct pal *p = ob_get(h, OBJ_PAL);
	if (!p) return 0;
	if (!e) return p->n;
	if (first >= (UINT)p->n) return 0;
	n = min(n, p->n - first);
	memcpy(e, p->e + first, n * sizeof *e);
	return n;
}
EXPORT UINT WINAPI SetPaletteEntries(HPALETTE h, UINT first, UINT n, const PALETTEENTRY *e)
{
	struct pal *p = ob_get(h, OBJ_PAL);
	if (!p || p->g.stock || first >= (UINT)p->n) return 0;
	n = min(n, p->n - first);
	memcpy(p->e + first, e, n * sizeof *e);
	p->serial++;
	return n;
}
EXPORT WINBOOL WINAPI AnimatePalette(HPALETTE h, UINT first, UINT n, const PALETTEENTRY *e) { return SetPaletteEntries(h, first, n, e) != 0; }
EXPORT WINBOOL WINAPI ResizePalette(HPALETTE h, UINT n)
{
	struct pal *p = ob_get(h, OBJ_PAL);
	PALETTEENTRY *e = p && !p->g.stock && n ? mem_grow(p->e, n * sizeof *e) : NULL;
	if (!e) return FALSE;
	p->e = e;
	p->n = n;
	return TRUE;
}
EXPORT UINT WINAPI GetNearestPaletteIndex(HPALETTE h, COLORREF c)
{
	struct pal *p = ob_get(h, OBJ_PAL);
	int best = INT_MAX, at = 0;
	if (!p) return CLR_INVALID;
	for (int i = 0; i < p->n && best; i++) {
		int r = p->e[i].peRed - GetRValue(c), g = p->e[i].peGreen - GetGValue(c), b = p->e[i].peBlue - GetBValue(c), d = r * r + g * g + b * b;
		if (d < best) { best = d; at = i; }
	}
	return at;
}
EXPORT HPALETTE WINAPI SelectPalette(HDC hdc, HPALETTE h, WINBOOL back)
{
	struct dc *dc = dc_get(hdc);
	UNUSED(back);
	if (!dc || !ob_get(h, OBJ_PAL)) return NULL;
	HGDIOBJ old = dc->s.pal;
	if (old != h) { ob_use(h); dc->s.pal = h; ob_drop(old); }
	return old;
}
EXPORT UINT WINAPI RealizePalette(HDC hdc) { return dc_get(hdc) ? 0 : GDI_ERROR; }
EXPORT WINBOOL WINAPI UpdateColors(HDC hdc) { return dc_get(hdc) != NULL; }
EXPORT UINT WINAPI GetSystemPaletteEntries(HDC hdc, UINT first, UINT n, LPPALETTEENTRY e) { UNUSED(hdc); UNUSED(first); UNUSED(n); UNUSED(e); return 0; }
EXPORT UINT WINAPI GetSystemPaletteUse(HDC hdc) { UNUSED(hdc); return SYSPAL_STATIC; }
EXPORT UINT WINAPI SetSystemPaletteUse(HDC hdc, UINT u) { UNUSED(hdc); UNUSED(u); return SYSPAL_STATIC; }
EXPORT COLORREF WINAPI GetNearestColor(HDC hdc, COLORREF c)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return CLR_INVALID;
	if (dc->g.type != OBJ_MEMDC) return c & 0xffffff;
	return px_color(dc->surf, px_raw(dc->surf, color_of(dc, c)));
}

/* ---- colour management: everything is sRGB ------------------------------------------------------------ */

EXPORT int WINAPI SetICMMode(HDC h, int m) { struct dc *dc = dc_get(h); if (!dc) return 0; if (m == ICM_QUERY) return dc->s.icm; dc->s.icm = m; return TRUE; }
EXPORT WINBOOL WINAPI GetICMProfileW(HDC h, LPDWORD n, LPWSTR name) { UNUSED(h); UNUSED(n); UNUSED(name); SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
EXPORT WINBOOL WINAPI GetICMProfileA(HDC h, LPDWORD n, LPSTR name) { UNUSED(h); UNUSED(n); UNUSED(name); SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
EXPORT WINBOOL WINAPI SetICMProfileW(HDC h, LPWSTR name) { UNUSED(h); UNUSED(name); return TRUE; }
EXPORT WINBOOL WINAPI SetICMProfileA(HDC h, LPSTR name) { UNUSED(h); UNUSED(name); return TRUE; }
EXPORT int WINAPI EnumICMProfilesW(HDC h, ICMENUMPROCW fn, LPARAM lp) { UNUSED(h); UNUSED(fn); UNUSED(lp); return -1; }
EXPORT int WINAPI EnumICMProfilesA(HDC h, ICMENUMPROCA fn, LPARAM lp) { UNUSED(h); UNUSED(fn); UNUSED(lp); return -1; }
EXPORT HCOLORSPACE WINAPI GetColorSpace(HDC h) { UNUSED(h); return NULL; }
EXPORT HCOLORSPACE WINAPI SetColorSpace(HDC h, HCOLORSPACE c) { UNUSED(h); UNUSED(c); return NULL; }
EXPORT WINBOOL WINAPI DeleteColorSpace(HCOLORSPACE c) { UNUSED(c); return FALSE; }
EXPORT WINBOOL WINAPI ColorMatchToTarget(HDC h, HDC t, DWORD a) { UNUSED(h); UNUSED(t); UNUSED(a); return FALSE; }
EXPORT WINBOOL WINAPI SetColorAdjustment(HDC h, const COLORADJUSTMENT *c) { UNUSED(c); return dc_get(h) != NULL; }
EXPORT WINBOOL WINAPI GetColorAdjustment(HDC h, COLORADJUSTMENT *c)
{
	if (!dc_get(h)) return FALSE;
	*c = (COLORADJUSTMENT){ sizeof *c, 0, ILLUMINANT_DEVICE_DEFAULT, 10000, 10000, 10000, 0, 10000, 0, 0, 0, 0 };
	return TRUE;
}
EXPORT WINBOOL WINAPI GetDeviceGammaRamp(HDC h, LPVOID ramp)
{
	WORD *w = ramp;
	if (!dc_get(h) || !w) return FALSE;
	for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) *w++ = i << 8;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetDeviceGammaRamp(HDC h, LPVOID ramp) { return dc_get(h) && ramp; }

/* ---- OpenGL: opengl32 does it ---------------------------------------------------------------------------- */

static FARPROC wgl(const char *name)
{
	static HMODULE gl;
	if (!gl) gl = LoadLibraryW(L"opengl32.dll");
	FARPROC f = gl ? GetProcAddress(gl, name) : NULL;
	if (!f) SetLastError(ERROR_NOT_SUPPORTED);
	return f;
}
#define WGL(result, name, ...) static result (WINAPI *fn)(__VA_ARGS__); if (!fn) fn = (void *)wgl(#name); if (!fn) return 0
EXPORT int WINAPI ChoosePixelFormat(HDC h, const PIXELFORMATDESCRIPTOR *p) { WGL(int, wglChoosePixelFormat, HDC, const PIXELFORMATDESCRIPTOR *); return fn(h, p); }
EXPORT int WINAPI DescribePixelFormat(HDC h, int i, UINT n, LPPIXELFORMATDESCRIPTOR p) { WGL(int, wglDescribePixelFormat, HDC, int, UINT, LPPIXELFORMATDESCRIPTOR); return fn(h, i, n, p); }
EXPORT int WINAPI GetPixelFormat(HDC h) { WGL(int, wglGetPixelFormat, HDC); return fn(h); }
EXPORT WINBOOL WINAPI SetPixelFormat(HDC h, int i, const PIXELFORMATDESCRIPTOR *p) { WGL(WINBOOL, wglSetPixelFormat, HDC, int, const PIXELFORMATDESCRIPTOR *); return fn(h, i, p); }
EXPORT WINBOOL WINAPI SwapBuffers(HDC h) { WGL(WINBOOL, wglSwapBuffers, HDC); return fn(h); }
EXPORT UINT WINAPI GetEnhMetaFilePixelFormat(HENHMETAFILE h, UINT n, PIXELFORMATDESCRIPTOR *p) { UNUSED(h); UNUSED(n); UNUSED(p); return 0; }

/* ---- printing: there is no printer yet ------------------------------------------------------------------------ */

EXPORT int WINAPI StartDocW(HDC h, const DOCINFOW *d) { UNUSED(h); UNUSED(d); SetLastError(ERROR_NOT_SUPPORTED); return SP_ERROR; }
EXPORT int WINAPI StartDocA(HDC h, const DOCINFOA *d) { UNUSED(h); UNUSED(d); SetLastError(ERROR_NOT_SUPPORTED); return SP_ERROR; }
EXPORT int WINAPI EndDoc(HDC h) { UNUSED(h); return SP_ERROR; }
EXPORT int WINAPI StartPage(HDC h) { UNUSED(h); return SP_ERROR; }
EXPORT int WINAPI EndPage(HDC h) { UNUSED(h); return SP_ERROR; }
EXPORT int WINAPI AbortDoc(HDC h) { UNUSED(h); return SP_ERROR; }
EXPORT int WINAPI SetAbortProc(HDC h, ABORTPROC p) { struct dc *dc = dc_get(h); if (!dc) return SP_ERROR; dc->abort = p; return 1; }
EXPORT int WINAPI DeviceCapabilitiesExA(void) { return -1; }
