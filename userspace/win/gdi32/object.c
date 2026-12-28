/* SPDX-License-Identifier: EUPL-1.2 */
/* object.c: the table of GDI objects, stock objects, and the calls that take any kind of object */
#include "gdi.h"

/* handle: bits 0-15 place in the table, 16-22 type, 23 stock object, 24-30 count of reuses */
#define MAXOB 65536

static struct gobj *table[MAXOB];
static uint8_t reuse[MAXOB];
static int hint = 1, count;
CRITICAL_SECTION g_lock;

#define NSTOCK (DEFAULT_BITMAP + 1)
static HGDIOBJ stock[NSTOCK];

void *ob_new(int type, SIZE_T size, HGDIOBJ *h)
{
	struct gobj *g = mem_get(size);
	if (h) *h = NULL;
	if (!g) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	EnterCriticalSection(&g_lock);
	int i = hint, n = 0;
	while (table[i]) {
		if (++i == MAXOB) i = 1;
		if (++n == MAXOB) { LeaveCriticalSection(&g_lock); mem_put(g); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	}
	hint = i + 1 == MAXOB ? 1 : i + 1;      /* a handle just freed is not given out again soon */
	reuse[i] = (reuse[i] + 1) & 0x7f;
	g->type = type;
	g->handle = i | (uint32_t)type << 16 | (uint32_t)reuse[i] << 24;
	table[i] = g;
	count++;
	LeaveCriticalSection(&g_lock);
	if (h) *h = (HGDIOBJ)(ULONG_PTR)g->handle;
	return g;
}

void *ob_get(HGDIOBJ h, int type)
{
	uint32_t v = (uint32_t)(ULONG_PTR)h;
	struct gobj *g = table[v & 0xffff];
	return g && g->handle == v && (!type || g->type == type) && !g->dead ? g : NULL;
}

/* also one that was deleted while selected */
static struct gobj *ob_any(HGDIOBJ h)
{
	uint32_t v = (uint32_t)(ULONG_PTR)h;
	struct gobj *g = table[v & 0xffff];
	return g && g->handle == v ? g : NULL;
}

void ob_free(struct gobj *g)
{
	EnterCriticalSection(&g_lock);
	table[g->handle & 0xffff] = NULL;
	count--;
	LeaveCriticalSection(&g_lock);
	g->handle = 0;
	mem_put(g);
}

void ob_stock(HGDIOBJ h)
{
	struct gobj *g = ob_get(h, 0);
	int i = g->handle & 0xffff;
	g->stock = 1;
	g->handle |= 1u << 23;
	table[i] = g;
}

/* what the kind of object holds besides its own memory */
static void ob_end(struct gobj *g)
{
	switch (g->type) {
	case OBJ_BITMAP: bitmap_released((struct bitmap *)g); break;
	case OBJ_REGION: rgn_done((struct rgn *)g); break;
	case OBJ_PEN: case OBJ_EXTPEN: mem_put(((struct pen *)g)->x); mem_put(((struct pen *)g)->dash); break;
	case OBJ_BRUSH: { struct brush *b = (struct brush *)g; surf_done(&b->pat); mem_put(b->pat.bits); mem_put(b->dib); break; }
	case OBJ_PAL: mem_put(((struct pal *)g)->e); break;
	}
	ob_free(g);
}

void ob_use(HGDIOBJ h)
{
	struct gobj *g = ob_any(h);
	if (g && !g->stock) InterlockedIncrement(&g->users);
}

void ob_drop(HGDIOBJ h)
{
	struct gobj *g = ob_any(h);
	if (g && !g->stock && InterlockedDecrement(&g->users) == 0 && g->dead) ob_end(g);
}

EXPORT WINBOOL WINAPI DeleteObject(HGDIOBJ h)
{
	struct gobj *g = ob_get(h, 0);
	if (!g) return FALSE;
	if (g->stock) return TRUE;
	switch (g->type) {
	case OBJ_DC: case OBJ_MEMDC: case OBJ_METADC: case OBJ_ENHMETADC: return DeleteDC((HDC)h);
	case OBJ_ENHMETAFILE: return DeleteEnhMetaFile((HENHMETAFILE)h);
	case OBJ_METAFILE: return DeleteMetaFile((HMETAFILE)h);
	case OBJ_BITMAP: if (g->users) return FALSE; break;
	default: if (g->users) { g->dead = 1; return TRUE; }
	}
	ob_end(g);
	return TRUE;
}

EXPORT HGDIOBJ WINAPI GetStockObject(int i) { return i >= 0 && i < NSTOCK ? stock[i] : NULL; }

EXPORT DWORD WINAPI GetObjectType(HGDIOBJ h)
{
	struct gobj *g = ob_get(h, 0);
	if (!g) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
	return g->type;
}

static int out(void *buf, int max, const void *data, int size)
{
	if (!buf) return size;
	if (max < size) return 0;
	memcpy(buf, data, size);
	return size;
}

static int get_bitmap(const struct bitmap *b, int max, void *buf)
{
	DIBSECTION d = { 0 };
	d.dsBm = (BITMAP){ 0, b->s.w, b->s.h, abs(b->s.stride), 1, b->s.bpp, b->dib ? b->app : NULL };
	if (!b->dib || max < (int)sizeof d) {
		/* a buffer smaller than a BITMAP gets nothing, a NULL one asks for the size */
		return out(buf, max, &d.dsBm, sizeof(BITMAP));
	}
	d.dsBmih = b->bih;
	memcpy(d.dsBitfields, b->fields, sizeof d.dsBitfields);
	d.dshSection = b->section;
	d.dsOffset = b->offset;
	return out(buf, max, &d, sizeof d);
}

static int get_object(HGDIOBJ h, int max, void *buf, BOOL wide)
{
	struct gobj *g = ob_get(h, 0);
	if (!g) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
	switch (g->type) {
	case OBJ_BITMAP: return get_bitmap((struct bitmap *)g, max, buf);
	case OBJ_PEN: return out(buf, max, &((struct pen *)g)->lp, sizeof(LOGPEN));
	case OBJ_EXTPEN: {
		const struct pen *p = (struct pen *)g;
		EXTLOGPEN *e;
		int n = offsetof(EXTLOGPEN, elpStyleEntry) + max((int)p->x->elpNumEntries, 1) * 4;
		if (!buf) return n;
		if (max < n) return 0;
		e = buf;
		*e = (EXTLOGPEN){ .elpPenStyle = p->x->elpPenStyle, .elpWidth = p->x->elpWidth, .elpBrushStyle = p->x->elpBrushStyle, .elpColor = p->x->elpColor,
			.elpHatch = p->x->elpHatch, .elpNumEntries = p->x->elpNumEntries };
		memcpy(e->elpStyleEntry, p->x->elpStyleEntry, p->x->elpNumEntries * 4);
		return n;
	}
	case OBJ_BRUSH: return out(buf, max, &((struct brush *)g)->lb, sizeof(LOGBRUSH));
	case OBJ_PAL: { WORD n = ((struct pal *)g)->n; return out(buf, max, &n, sizeof n); }
	case OBJ_FONT: {
		const struct font *f = (struct font *)g;
		if (wide) {
			int n = min(max, f->size);
			if (!buf) return sizeof(LOGFONTW);
			memcpy(buf, &f->lf, n);
			return n;
		}
		ENUMLOGFONTEXDVA a = { 0 };
		const ENUMLOGFONTEXW *w = &f->lf.elfEnumLogfontEx;
		if (!buf) return sizeof(LOGFONTA);
		memcpy(&a, w, offsetof(LOGFONTA, lfFaceName));
		WideCharToMultiByte(CP_ACP, 0, w->elfLogFont.lfFaceName, -1, a.elfEnumLogfontEx.elfLogFont.lfFaceName, LF_FACESIZE, NULL, NULL);
		a.elfEnumLogfontEx.elfLogFont.lfFaceName[LF_FACESIZE - 1] = 0;
		WideCharToMultiByte(CP_ACP, 0, w->elfFullName, -1, (char *)a.elfEnumLogfontEx.elfFullName, LF_FULLFACESIZE, NULL, NULL);
		WideCharToMultiByte(CP_ACP, 0, w->elfStyle, -1, (char *)a.elfEnumLogfontEx.elfStyle, LF_FACESIZE, NULL, NULL);
		int size = f->size == sizeof(LOGFONTW) ? sizeof(LOGFONTA) : f->size == sizeof(ENUMLOGFONTEXW) ? sizeof(ENUMLOGFONTEXA) : sizeof a;
		int n = min(max, size);
		memcpy(buf, &a, n);
		return n;
	}
	}
	SetLastError(ERROR_INVALID_HANDLE);
	return 0;
}
EXPORT int WINAPI GetObjectW(HANDLE h, int max, LPVOID buf) { return get_object(h, max, buf, TRUE); }
EXPORT int WINAPI GetObjectA(HANDLE h, int max, LPVOID buf) { return get_object(h, max, buf, FALSE); }

EXPORT WINBOOL WINAPI UnrealizeObject(HGDIOBJ h) { return ob_get(h, 0) != NULL; }

EXPORT int WINAPI EnumObjects(HDC hdc, int type, GOBJENUMPROC fn, LPARAM lp)
{
	static const COLORREF colors[] = { 0x000000, 0xffffff, 0x0000ff, 0x00ff00, 0xff0000, 0x00ffff, 0xffff00, 0xff00ff, 0x808080, 0x7f7f7f, 0xc0c0c0, 0x000080, 0x008000,
		0x800000, 0x008080, 0x808000, 0x800080, 0xc0dcc0, 0xf0caa6, 0xa4a0a0 };
	int r = 1;
	if (!dc_get(hdc)) return -1;
	if (type == OBJ_PEN) {
		for (int i = 0; i < COUNT(colors) * 5 && r; i++) {
			LOGPEN p = { i % 5, { 1, 0 }, colors[i / 5] };
			r = fn(&p, lp);
		}
	} else if (type == OBJ_BRUSH) {
		for (int i = 0; i < COUNT(colors) && r; i++) { LOGBRUSH b = { BS_SOLID, colors[i], 0 }; r = fn(&b, lp); }
		for (int i = 0; i < COUNT(colors) * 6 && r; i++) { LOGBRUSH b = { BS_HATCHED, colors[i / 6], i % 6 }; r = fn(&b, lp); }
	} else return -1;
	return r;
}

/* ---- the start ------------------------------------------------------------------------ */

static HFONT stock_font(int height, int weight, BYTE charset, BYTE pitch, const WCHAR *face)
{
	return CreateFontW(height, 0, 0, 0, weight, 0, 0, 0, charset, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, pitch, face);
}

static void stock_init(void)
{
	static const BYTE greys[] = { 255, 192, 128, 64, 0 };
	for (int i = 0; i < 5; i++) stock[WHITE_BRUSH + i] = CreateSolidBrush(RGB(greys[i], greys[i], greys[i]));
	LOGBRUSH none = { BS_NULL, 0, 0 };
	stock[NULL_BRUSH] = CreateBrushIndirect(&none);
	stock[WHITE_PEN] = CreatePen(PS_SOLID, 0, RGB(255, 255, 255));
	stock[BLACK_PEN] = CreatePen(PS_SOLID, 0, 0);
	stock[NULL_PEN] = CreatePen(PS_NULL, 0, 0);
	stock[DC_BRUSH] = CreateSolidBrush(RGB(255, 255, 255));
	stock[DC_PEN] = CreatePen(PS_SOLID, 0, 0);
	stock[OEM_FIXED_FONT] = stock_font(12, 400, OEM_CHARSET, FIXED_PITCH | FF_MODERN, L"Terminal");
	stock[ANSI_FIXED_FONT] = stock_font(12, 400, ANSI_CHARSET, FIXED_PITCH | FF_MODERN, L"Courier");
	stock[ANSI_VAR_FONT] = stock_font(12, 400, ANSI_CHARSET, VARIABLE_PITCH | FF_SWISS, L"MS Sans Serif");
	stock[SYSTEM_FONT] = stock_font(16, 700, ANSI_CHARSET, VARIABLE_PITCH | FF_SWISS, L"System");
	stock[DEVICE_DEFAULT_FONT] = stock_font(16, 700, ANSI_CHARSET, VARIABLE_PITCH | FF_SWISS, L"System");
	stock[SYSTEM_FIXED_FONT] = stock_font(16, 400, ANSI_CHARSET, FIXED_PITCH | FF_MODERN, L"Fixedsys");
	stock[DEFAULT_GUI_FONT] = stock_font(-11, 400, DEFAULT_CHARSET, VARIABLE_PITCH | FF_SWISS, L"MS Shell Dlg");
	struct { WORD ver, n; PALETTEENTRY e[20]; } p = { 0x300, 20, { { 0, 0, 0, 0 }, { 128, 0, 0, 0 }, { 0, 128, 0, 0 }, { 128, 128, 0, 0 }, { 0, 0, 128, 0 }, { 128, 0, 128, 0 },
		{ 0, 128, 128, 0 }, { 192, 192, 192, 0 }, { 192, 220, 192, 0 }, { 166, 202, 240, 0 }, { 255, 251, 240, 0 }, { 160, 160, 164, 0 }, { 128, 128, 128, 0 },
		{ 255, 0, 0, 0 }, { 0, 255, 0, 0 }, { 255, 255, 0, 0 }, { 0, 0, 255, 0 }, { 255, 0, 255, 0 }, { 0, 255, 255, 0 }, { 255, 255, 255, 0 } } };
	stock[DEFAULT_PALETTE] = CreatePalette((LOGPALETTE *)&p);
	/* the 1x1 black and white bitmap every new memory DC has */
	stock[DEFAULT_BITMAP] = CreateBitmap(1, 1, 1, 1, NULL);
	for (int i = 0; i < NSTOCK; i++) if (stock[i]) {
		ob_stock(stock[i]);
		stock[i] = HOF((struct bitmap *)table[(ULONG_PTR)stock[i] & 0xffff]);
	}
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void *reserved)
{
	UNUSED(reserved);
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(self);
		InitializeCriticalSection(&g_lock);
		fonts_init();
		stock_init();
	}
	return TRUE;
}

EXPORT DWORD WINAPI GdiSetBatchLimit(DWORD n) { UNUSED(n); return 20; }
EXPORT DWORD WINAPI GdiGetBatchLimit(void) { return 20; }
EXPORT int WINAPI GdiRtxObjectCount(void) { return count; }
EXPORT WINBOOL WINAPI SetObjectOwner(HGDIOBJ h, DWORD who) { UNUSED(h); UNUSED(who); return TRUE; }
EXPORT DWORD WINAPI GetFontLanguageInfo(HDC hdc) { UNUSED(hdc); return GCP_USEKERNING; }
