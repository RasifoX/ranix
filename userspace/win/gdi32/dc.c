/* SPDX-License-Identifier: EUPL-1.2 */
/* dc.c: device contexts, their attributes, coordinates and clipping */
#include "gdi.h"

/* the desktop's screen, told by user32; a plausible one until then */
static struct { RECT virt, first; int dpi, mmw, mmh, hz; int (RX_SYSV *capture)(const rx_rect *, uint32_t *, int); } screen = {
	{ 0, 0, 1024, 768 }, { 0, 0, 1024, 768 }, 96, 270, 203, 60, NULL };

static void defaults(struct dcstate *s)
{
	*s = (struct dcstate){ .pen = GetStockObject(BLACK_PEN), .brush = GetStockObject(WHITE_BRUSH), .font = GetStockObject(SYSTEM_FONT), .pal = GetStockObject(DEFAULT_PALETTE),
		.bitmap = GetStockObject(DEFAULT_BITMAP), .back = 0xffffff, .dcbrush = 0xffffff, .bkmode = OPAQUE, .rop2 = R2_COPYPEN, .stretch = BLACKONWHITE, .polyfill = ALTERNATE,
		.arcdir = AD_COUNTERCLOCKWISE, .gmode = GM_COMPATIBLE, .mapmode = MM_TEXT, .relabs = ABSOLUTE, .icm = ICM_OFF, .miter = 10, .wext = { 1, 1 }, .vext = { 1, 1 },
		.world = { 1, 0, 0, 1, 0, 0 } };
}

static struct dc *dc_new(int type, HGDIOBJ *h)
{
	struct dc *dc = ob_new(type, sizeof *dc, h);
	if (!dc) return NULL;
	defaults(&dc->s);
	rgn_init(&dc->eff);
	dc->tid = GetCurrentThreadId();
	dc_xform(dc);
	return dc;
}

struct dc *dc_get(HDC h)
{
	struct gobj *g = ob_get(h, 0);
	if (g && (g->type == OBJ_DC || g->type == OBJ_MEMDC || g->type == OBJ_ENHMETADC || g->type == OBJ_METADC)) return (struct dc *)g;
	SetLastError(ERROR_INVALID_HANDLE);
	return NULL;
}

struct bitmap *dc_bitmap(struct dc *dc) { return ob_get(dc->s.bitmap, OBJ_BITMAP); }

static void region_free(struct rgn **r) { if (*r) { rgn_done(*r); mem_put(*r); *r = NULL; } }
static struct rgn *region_dup(const struct rgn *r)
{
	struct rgn *n = r ? mem_get(sizeof *n) : NULL;
	if (n) rgn_copy(n, r);
	return n;
}

static void state_use(struct dcstate *s) { ob_use(s->pen); ob_use(s->brush); ob_use(s->font); ob_use(s->pal); }
static void state_drop(struct dcstate *s)
{
	ob_drop(s->pen); ob_drop(s->brush); ob_drop(s->font); ob_drop(s->pal);
	region_free(&s->clip);
	region_free(&s->meta);
}

/* ---- where it draws ------------------------------------------------------------------------------ */

EXPORT void WINAPI GdiRtxLockSurface(struct rx_wsurf *w, BOOL exclusive)
{
	/* > 0: number of threads that draw, -1: the pixels are being replaced */
	for (int spin = 0;; spin++) {
		LONG v = w->lock;
		if (exclusive ? v == 0 && InterlockedCompareExchange(&w->lock, -1, 0) == 0 : v >= 0 && InterlockedCompareExchange(&w->lock, v + 1, v) == v) return;
		if (spin > 100) Sleep(spin > 2000 ? 1 : 0); else YieldProcessor();
	}
}
EXPORT void WINAPI GdiRtxUnlockSurface(struct rx_wsurf *w, BOOL exclusive) { if (exclusive) InterlockedExchange(&w->lock, 0); else InterlockedDecrement(&w->lock); }

struct surf *dc_begin(struct dc *dc)
{
	struct rx_wsurf *w = dc->win;
	if (!w) return dc->surf;
	GdiRtxLockSurface(w, FALSE);
	if (!w->buf.bits) { GdiRtxUnlockSurface(w, FALSE); return NULL; }
	dc->wsurf.w = w->buf.width;
	dc->wsurf.h = w->buf.height;
	dc->wsurf.stride = w->buf.stride;
	dc->wsurf.bits = w->buf.bits;
	return dc->surf = &dc->wsurf;
}

void dc_end(struct dc *dc, const RECT *r)
{
	struct rx_wsurf *w = dc->win;
	RECT c, all = { 0, 0, dc->surf ? dc->surf->w : 0, dc->surf ? dc->surf->h : 0 };
	BOOL some = r && rect_and(&c, r, &all);
	if (some) { const struct rgn *g = dc_clip(dc); some = !g || (g->n && rect_and(&c, &c, &g->box)); }
	if (some && dc->s.dobounds) {
		RECT b = c;
		OffsetRect(&b, -dc->o.x, -dc->o.y);
		if (dc->s.bounds.left >= dc->s.bounds.right) dc->s.bounds = b; else UnionRect(&dc->s.bounds, &dc->s.bounds, &b);
	}
	if (!w) return;
	GdiRtxUnlockSurface(w, FALSE);
	if (some) w->damage(w, &c);
}

struct rgn *dc_clip(struct dc *dc)
{
	if (!dc->vis && !dc->s.clip && !dc->s.meta) return NULL;
	if (dc->effok) return &dc->eff;
	BOOL first = TRUE;
	struct rgn t = { .n = 0 };
	if (dc->vis) { rgn_copy(&dc->eff, dc->vis); first = FALSE; }
	for (int i = 0; i < 2; i++) {
		const struct rgn *g = i ? dc->s.meta : dc->s.clip;
		if (!g) continue;
		rgn_copy(&t, g);
		rgn_offset(&t, dc->o.x, dc->o.y);
		if (first) rgn_copy(&dc->eff, &t); else rgn_op(&dc->eff, &dc->eff, &t, RGN_AND);
		first = FALSE;
	}
	rgn_done(&t);
	dc->effok = TRUE;
	return &dc->eff;
}

/* ---- coordinates ------------------------------------------------------------------------------------- */

static void multiply(XFORM *o, const XFORM *a, const XFORM *b)
{
	XFORM r = { a->eM11 * b->eM11 + a->eM12 * b->eM21, a->eM11 * b->eM12 + a->eM12 * b->eM22, a->eM21 * b->eM11 + a->eM22 * b->eM21, a->eM21 * b->eM12 + a->eM22 * b->eM22,
		a->eDx * b->eM11 + a->eDy * b->eM21 + b->eDx, a->eDx * b->eM12 + a->eDy * b->eM22 + b->eDy };
	*o = r;
}

/* in the mapping mode MM_ISOTROPIC the longer side gives way */
static void isotropic(struct dcstate *s)
{
	double x = m_abs((double)s->vext.cx * screen.mmw / (screen.first.right - screen.first.left) / s->wext.cx), y = m_abs((double)s->vext.cy * screen.mmh / (screen.first.bottom - screen.first.top) / s->wext.cy);
	if (x > y) s->vext.cx = m_round(s->vext.cx * y / x); else if (y > x) s->vext.cy = m_round(s->vext.cy * x / y);
	if (!s->vext.cx) s->vext.cx = 1;
	if (!s->vext.cy) s->vext.cy = 1;
}

void dc_xform(struct dc *dc)
{
	const struct dcstate *s = &dc->s;
	double sx = (double)s->vext.cx / s->wext.cx, sy = (double)s->vext.cy / s->wext.cy;
	XFORM page = { sx, 0, 0, sy, s->vorg.x - s->worg.x * sx, s->vorg.y - s->worg.y * sy };
	if (s->layout & LAYOUT_RTL) { page.eM11 = -page.eM11; page.eDx = dc->size.cx - 1 - page.eDx; }
	if (s->gmode == GM_ADVANCED) multiply(&dc->l2d, &s->world, &page); else dc->l2d = page;
	const XFORM *m = &dc->l2d;
	double det = (double)m->eM11 * m->eM22 - (double)m->eM12 * m->eM21;
	if (det == 0) det = 1;
	dc->d2l = (XFORM){ m->eM22 / det, -m->eM12 / det, -m->eM21 / det, m->eM11 / det, ((double)m->eM21 * m->eDy - (double)m->eM22 * m->eDx) / det, ((double)m->eM12 * m->eDx - (double)m->eM11 * m->eDy) / det };
	dc->plain = m->eM11 == 1 && m->eM22 == 1 && m->eM12 == 0 && m->eM21 == 0 && m->eDx == (int)m->eDx && m->eDy == (int)m->eDy;
	dc->dx = (int)m->eDx;
	dc->dy = (int)m->eDy;
	if (dc->rf) { font_release(dc->rf); dc->rf = NULL; }
}

static void map(const XFORM *m, POINT *p, int n)
{
	for (int i = 0; i < n; i++) {
		double x = p[i].x, y = p[i].y;
		p[i] = (POINT){ m_round(x * m->eM11 + y * m->eM21 + m->eDx), m_round(x * m->eM12 + y * m->eM22 + m->eDy) };
	}
}
void lp2dp(const struct dc *dc, POINT *p, int n)
{
	if (dc->plain) { for (int i = 0; i < n; i++) { p[i].x += dc->dx; p[i].y += dc->dy; } }
	else map(&dc->l2d, p, n);
}
void dp2lp(const struct dc *dc, POINT *p, int n)
{
	if (dc->plain) { for (int i = 0; i < n; i++) { p[i].x -= dc->dx; p[i].y -= dc->dy; } }
	else map(&dc->d2l, p, n);
}
void lp2fix(const struct dc *dc, const POINT *in, POINT *out, int n)
{
	const XFORM *m = &dc->l2d;
	if (dc->plain) { for (int i = 0; i < n; i++) out[i] = (POINT){ (in[i].x + dc->dx) * 16, (in[i].y + dc->dy) * 16 }; }
	else for (int i = 0; i < n; i++) {
		double x = in[i].x, y = in[i].y;
		out[i] = (POINT){ m_round((x * m->eM11 + y * m->eM21 + m->eDx) * 16), m_round((x * m->eM12 + y * m->eM22 + m->eDy) * 16) };
	}
}
RECT lp_rect(const struct dc *dc, int l, int t, int r, int b)
{
	POINT p[2] = { { l, t }, { r, b } };
	lp2dp(dc, p, 2);
	return (RECT){ min(p[0].x, p[1].x), min(p[0].y, p[1].y), max(p[0].x, p[1].x), max(p[0].y, p[1].y) };
}
int dc_width_l2d(const struct dc *dc, int w) { return m_round(w * m_sqrt(m_abs((double)dc->l2d.eM11 * dc->l2d.eM22 - (double)dc->l2d.eM12 * dc->l2d.eM21))); }

EXPORT WINBOOL WINAPI LPtoDP(HDC h, LPPOINT p, int n) { struct dc *dc = dc_get(h); if (dc) lp2dp(dc, p, n); return dc != NULL; }
EXPORT WINBOOL WINAPI DPtoLP(HDC h, LPPOINT p, int n) { struct dc *dc = dc_get(h); if (dc) dp2lp(dc, p, n); return dc != NULL; }

EXPORT int WINAPI SetMapMode(HDC h, int mode)
{
	struct dc *dc = dc_get(h);
	if (!dc) return 0;
	struct dcstate *s = &dc->s;
	int old = s->mapmode, w = screen.first.right - screen.first.left, ht = screen.first.bottom - screen.first.top;
	static const int unit[] = { 0, 0, 10, 100, 254, 2540, 14400 };  /* lines per mm; for inches per 25.4 mm, times 10 */
	if (mode < MM_MIN || mode > MM_MAX) return 0;
	if (dc->emf) emf_one(dc, EMR_SETMAPMODE, mode);
	s->mapmode = mode;
	switch (mode) {
	case MM_TEXT: s->wext = s->vext = (SIZE){ 1, 1 }; break;
	case MM_LOMETRIC: case MM_HIMETRIC: s->wext = (SIZE){ screen.mmw * unit[mode], screen.mmh * unit[mode] }; s->vext = (SIZE){ w, -ht }; break;
	case MM_LOENGLISH: s->wext = (SIZE){ MulDiv(1000, screen.mmw, 254), MulDiv(1000, screen.mmh, 254) }; s->vext = (SIZE){ w, -ht }; break;
	case MM_HIENGLISH: s->wext = (SIZE){ MulDiv(10000, screen.mmw, 254), MulDiv(10000, screen.mmh, 254) }; s->vext = (SIZE){ w, -ht }; break;
	case MM_TWIPS: s->wext = (SIZE){ MulDiv(14400, screen.mmw, 254), MulDiv(14400, screen.mmh, 254) }; s->vext = (SIZE){ w, -ht }; break;
	case MM_ISOTROPIC: if (old != MM_ISOTROPIC) { s->wext = (SIZE){ screen.mmw * 10, screen.mmh * 10 }; s->vext = (SIZE){ w, -ht }; } break;
	}
	dc_xform(dc);
	return old;
}

#define GETTER(name, type, field) EXPORT WINBOOL WINAPI name(HDC h, type *o) { struct dc *dc = dc_get(h); if (dc) *o = dc->s.field; return dc != NULL; }
GETTER(GetWindowOrgEx, POINT, worg)
GETTER(GetViewportOrgEx, POINT, vorg)
GETTER(GetWindowExtEx, SIZE, wext)
GETTER(GetViewportExtEx, SIZE, vext)
GETTER(GetBrushOrgEx, POINT, org)
GETTER(GetWorldTransform, XFORM, world)
GETTER(GetMiterLimit, FLOAT, miter)

static BOOL origin(HDC h, int x, int y, POINT *old, BOOL view, BOOL add)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	POINT *p = view ? &dc->s.vorg : &dc->s.worg;
	if (old) *old = *p;
	*p = add ? (POINT){ p->x + x, p->y + y } : (POINT){ x, y };
	if (dc->emf) emf_two(dc, view ? EMR_SETVIEWPORTORGEX : EMR_SETWINDOWORGEX, p->x, p->y);
	dc_xform(dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetWindowOrgEx(HDC h, int x, int y, LPPOINT o) { return origin(h, x, y, o, FALSE, FALSE); }
EXPORT WINBOOL WINAPI SetViewportOrgEx(HDC h, int x, int y, LPPOINT o) { return origin(h, x, y, o, TRUE, FALSE); }
EXPORT WINBOOL WINAPI OffsetWindowOrgEx(HDC h, int x, int y, LPPOINT o) { return origin(h, x, y, o, FALSE, TRUE); }
EXPORT WINBOOL WINAPI OffsetViewportOrgEx(HDC h, int x, int y, LPPOINT o) { return origin(h, x, y, o, TRUE, TRUE); }

static BOOL extent(HDC h, int x, int y, SIZE *old, BOOL view)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	SIZE *p = view ? &dc->s.vext : &dc->s.wext;
	if (old) *old = *p;
	if (dc->s.mapmode != MM_ISOTROPIC && dc->s.mapmode != MM_ANISOTROPIC) return TRUE;
	if (!x || !y) return FALSE;
	*p = (SIZE){ x, y };
	if (dc->emf) emf_two(dc, view ? EMR_SETVIEWPORTEXTEX : EMR_SETWINDOWEXTEX, x, y);
	if (dc->s.mapmode == MM_ISOTROPIC && view) isotropic(&dc->s);
	dc_xform(dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetWindowExtEx(HDC h, int x, int y, LPSIZE o) { return extent(h, x, y, o, FALSE); }
EXPORT WINBOOL WINAPI SetViewportExtEx(HDC h, int x, int y, LPSIZE o) { return extent(h, x, y, o, TRUE); }

static BOOL scale(HDC h, int xn, int xd, int yn, int yd, SIZE *old, BOOL view)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	SIZE *p = view ? &dc->s.vext : &dc->s.wext;
	if (old) *old = *p;
	if (dc->s.mapmode != MM_ISOTROPIC && dc->s.mapmode != MM_ANISOTROPIC) return TRUE;
	if (!xn || !xd || !yn || !yd) return FALSE;
	if (dc->emf) emf_scale(dc, view ? EMR_SCALEVIEWPORTEXTEX : EMR_SCALEWINDOWEXTEX, xn, xd, yn, yd);
	p->cx = (int)((LONG64)p->cx * xn / xd);
	p->cy = (int)((LONG64)p->cy * yn / yd);
	if (!p->cx) p->cx = 1;
	if (!p->cy) p->cy = 1;
	if (dc->s.mapmode == MM_ISOTROPIC && view) isotropic(&dc->s);
	dc_xform(dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI ScaleWindowExtEx(HDC h, int xn, int xd, int yn, int yd, LPSIZE o) { return scale(h, xn, xd, yn, yd, o, FALSE); }
EXPORT WINBOOL WINAPI ScaleViewportExtEx(HDC h, int xn, int xd, int yn, int yd, LPSIZE o) { return scale(h, xn, xd, yn, yd, o, TRUE); }

EXPORT WINBOOL WINAPI SetWorldTransform(HDC h, const XFORM *x)
{
	struct dc *dc = dc_get(h);
	if (!dc || !x || dc->s.gmode != GM_ADVANCED || x->eM11 * x->eM22 == x->eM12 * x->eM21) return FALSE;
	if (dc->emf) emf_xform(dc, x, 0);
	dc->s.world = *x;
	dc_xform(dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI ModifyWorldTransform(HDC h, const XFORM *x, DWORD mode)
{
	struct dc *dc = dc_get(h);
	if (!dc || dc->s.gmode != GM_ADVANCED || (mode != MWT_IDENTITY && !x)) return FALSE;
	if (dc->emf) emf_xform(dc, x, mode);
	switch (mode) {
	case MWT_IDENTITY: dc->s.world = (XFORM){ 1, 0, 0, 1, 0, 0 }; break;
	case MWT_LEFTMULTIPLY: multiply(&dc->s.world, x, &dc->s.world); break;
	case MWT_RIGHTMULTIPLY: multiply(&dc->s.world, &dc->s.world, x); break;
	case 4: dc->s.world = *x; break;
	default: return FALSE;
	}
	dc_xform(dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI CombineTransform(LPXFORM o, const XFORM *a, const XFORM *b) { if (!o || !a || !b) return FALSE; multiply(o, a, b); return TRUE; }
EXPORT WINBOOL WINAPI GetTransform(HDC h, DWORD which, LPXFORM o)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	*o = which == 0x203 ? dc->s.world : which == 0x402 ? dc->d2l : dc->l2d;
	return TRUE;
}

/* ---- attributes ------------------------------------------------------------------------------------------- */

/* name, type, member, value when the handle is bad, check of the new value, record */
#define ATTR(set, get, type, field, bad, check, rec) \
	EXPORT type WINAPI set(HDC h, type v) { struct dc *dc = dc_get(h); if (!dc) return bad; if (!(check)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; } \
		type old = dc->s.field; if (dc->emf && (rec)) emf_one(dc, rec, v); dc->s.field = v; return old; } \
	EXPORT type WINAPI get(HDC h) { struct dc *dc = dc_get(h); return dc ? dc->s.field : bad; }
ATTR(SetTextColor, GetTextColor, COLORREF, text, CLR_INVALID, 1, EMR_SETTEXTCOLOR)
ATTR(SetBkColor, GetBkColor, COLORREF, back, CLR_INVALID, 1, EMR_SETBKCOLOR)
ATTR(SetDCPenColor, GetDCPenColor, COLORREF, dcpen, CLR_INVALID, 1, 0)
ATTR(SetDCBrushColor, GetDCBrushColor, COLORREF, dcbrush, CLR_INVALID, 1, 0)
ATTR(SetBkMode, GetBkMode, int, bkmode, 0, v == OPAQUE || v == TRANSPARENT, EMR_SETBKMODE)
ATTR(SetROP2, GetROP2, int, rop2, 0, v >= R2_BLACK && v <= R2_WHITE, EMR_SETROP2)
ATTR(SetPolyFillMode, GetPolyFillMode, int, polyfill, 0, v == ALTERNATE || v == WINDING, EMR_SETPOLYFILLMODE)
ATTR(SetStretchBltMode, GetStretchBltMode, int, stretch, 0, v >= BLACKONWHITE && v <= HALFTONE, EMR_SETSTRETCHBLTMODE)
ATTR(SetTextAlign, GetTextAlign, UINT, align, (UINT)GDI_ERROR, 1, EMR_SETTEXTALIGN)
ATTR(SetTextCharacterExtra, GetTextCharacterExtra, int, extra, INT_MIN, 1, 0)
ATTR(SetRelAbs, GetRelAbsRtx, int, relabs, 0, v == ABSOLUTE || v == RELATIVE, 0)

EXPORT int WINAPI GetRelAbs(HDC h, DWORD z) { UNUSED(z); return GetRelAbsRtx(h); }
EXPORT int WINAPI GetGraphicsMode(HDC h) { struct dc *dc = dc_get(h); return dc ? dc->s.gmode : 0; }
EXPORT int WINAPI SetGraphicsMode(HDC h, int m)
{
	struct dc *dc = dc_get(h);
	if (!dc || (m != GM_COMPATIBLE && m != GM_ADVANCED)) return 0;
	int old = dc->s.gmode;
	if (m == GM_COMPATIBLE && (dc->s.world.eM11 != 1 || dc->s.world.eM22 != 1 || dc->s.world.eM12 != 0 || dc->s.world.eM21 != 0 || dc->s.world.eDx != 0 || dc->s.world.eDy != 0)) return 0;
	dc->s.gmode = m;
	return old;
}
EXPORT WINBOOL WINAPI SetMiterLimit(HDC h, FLOAT v, PFLOAT old)
{
	struct dc *dc = dc_get(h);
	if (!dc || v < 1) return FALSE;
	if (old) *old = dc->s.miter;
	if (dc->emf) emf_one(dc, EMR_SETMITERLIMIT, *(DWORD *)&v);
	dc->s.miter = v;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetBrushOrgEx(HDC h, int x, int y, LPPOINT old)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	if (old) *old = dc->s.org;
	if (dc->emf) emf_two(dc, EMR_SETBRUSHORGEX, x, y);
	dc->s.org = (POINT){ x, y };
	return TRUE;
}
EXPORT WINBOOL WINAPI FixBrushOrgEx(HDC h, int x, int y, LPPOINT old) { return SetBrushOrgEx(h, x, y, old); }
EXPORT WINBOOL WINAPI SetTextJustification(HDC h, int extra, int count)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	if (dc->emf) emf_two(dc, EMR_SETTEXTJUSTIFICATION, extra, count);
	dc->s.brk = extra;
	dc->s.nbrk = count;
	dc->s.brkerr = 0;
	return TRUE;
}
EXPORT DWORD WINAPI SetMapperFlags(HDC h, DWORD f)
{
	struct dc *dc = dc_get(h);
	if (!dc) return GDI_ERROR;
	DWORD old = dc->s.mapperflags;
	dc->s.mapperflags = f;
	return old;
}
EXPORT DWORD WINAPI SetLayout(HDC h, DWORD l)
{
	struct dc *dc = dc_get(h);
	if (!dc) return GDI_ERROR;
	DWORD old = dc->s.layout;
	if (dc->emf) emf_one(dc, EMR_SETLAYOUT, l);
	dc->s.layout = l;
	dc_xform(dc);
	return old;
}
EXPORT DWORD WINAPI GetLayout(HDC h) { struct dc *dc = dc_get(h); return dc ? dc->s.layout : GDI_ERROR; }

EXPORT UINT WINAPI SetBoundsRect(HDC h, const RECT *r, UINT f)
{
	struct dc *dc = dc_get(h);
	if (!dc) return 0;
	struct dcstate *s = &dc->s;
	UINT old = (s->dobounds ? DCB_ENABLE : DCB_DISABLE) | (s->bounds.left < s->bounds.right ? DCB_SET : DCB_RESET);
	if (f & DCB_RESET) SetRectEmpty(&s->bounds);
	if ((f & DCB_ACCUMULATE) && r) {
		RECT q = lp_rect(dc, r->left, r->top, r->right, r->bottom);
		if (s->bounds.left >= s->bounds.right) s->bounds = q; else UnionRect(&s->bounds, &s->bounds, &q);
	}
	if (f & DCB_ENABLE) s->dobounds = TRUE;
	if (f & DCB_DISABLE) s->dobounds = FALSE;
	return old;
}
EXPORT UINT WINAPI GetBoundsRect(HDC h, LPRECT r, UINT f)
{
	struct dc *dc = dc_get(h);
	if (!dc) return 0;
	BOOL set = dc->s.bounds.left < dc->s.bounds.right;
	if (r) { *r = dc->s.bounds; dp2lp(dc, (POINT *)r, 2); }
	if (f & DCB_RESET) SetRectEmpty(&dc->s.bounds);
	return set ? DCB_SET : DCB_RESET;
}

/* ---- objects ----------------------------------------------------------------------------------------------------- */

static void swap_object(HGDIOBJ *at, HGDIOBJ h) { HGDIOBJ old = *at; if (old == h) return; ob_use(h); *at = h; ob_drop(old); }

static HGDIOBJ select_bitmap(struct dc *dc, HGDIOBJ h, struct bitmap *b)
{
	HGDIOBJ old = dc->s.bitmap;
	if (dc->g.type != OBJ_MEMDC) return NULL;
	if (h == old) return old;
	if (b->dc && b->dc != (HDC)HOF(dc)) return NULL;                /* in another one */
	struct bitmap *o = ob_get(old, OBJ_BITMAP);
	if (o && !o->g.stock) { o->dc = NULL; ob_drop(old); }
	if (!b->g.stock) { b->dc = (HDC)HOF(dc); ob_use(h); }
	dc->s.bitmap = h;
	dc->surf = &b->s;
	dc->size = (SIZE){ b->s.w, b->s.h };
	dc->effok = FALSE;
	if (dc->rf && dc->rf->mono != (b->s.bpp == 1)) { font_release(dc->rf); dc->rf = NULL; }
	if (dc->s.layout & LAYOUT_RTL) dc_xform(dc);
	return old;
}

EXPORT HGDIOBJ WINAPI SelectObject(HDC hdc, HGDIOBJ h)
{
	struct dc *dc = dc_get(hdc);
	struct gobj *g = ob_get(h, 0);
	HGDIOBJ old;
	if (!dc || !g) { if (!g) SetLastError(ERROR_INVALID_HANDLE); return NULL; }
	switch (g->type) {
	case OBJ_PEN: case OBJ_EXTPEN: old = dc->s.pen; swap_object(&dc->s.pen, h); break;
	case OBJ_BRUSH: old = dc->s.brush; swap_object(&dc->s.brush, h); break;
	case OBJ_FONT:
		old = dc->s.font;
		if (old == h) return old;
		swap_object(&dc->s.font, h);
		if (dc->rf) { font_release(dc->rf); dc->rf = NULL; }
		break;
	case OBJ_BITMAP: return select_bitmap(dc, h, (struct bitmap *)g);
	case OBJ_REGION: return (HGDIOBJ)(ULONG_PTR)SelectClipRgn(hdc, h);
	default: SetLastError(ERROR_INVALID_FUNCTION); return NULL;
	}
	if (dc->emf) emf_select(dc, h);
	return old;
}

EXPORT HGDIOBJ WINAPI GetCurrentObject(HDC hdc, UINT type)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return NULL;
	switch (type) {
	case OBJ_PEN: case OBJ_EXTPEN: return dc->s.pen;
	case OBJ_BRUSH: return dc->s.brush;
	case OBJ_FONT: return dc->s.font;
	case OBJ_BITMAP: return dc->s.bitmap;
	case OBJ_PAL: return dc->s.pal;
	}
	SetLastError(ERROR_INVALID_PARAMETER);
	return NULL;
}

/* ---- save and restore --------------------------------------------------------------------------------------------------- */

EXPORT int WINAPI SaveDC(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	struct dcsave *v = dc ? mem_get(sizeof *v) : NULL;
	if (!v) return 0;
	v->s = dc->s;
	v->s.clip = region_dup(dc->s.clip);
	v->s.meta = region_dup(dc->s.meta);
	state_use(&v->s);
	v->up = dc->saved;
	dc->saved = v;
	if (dc->emf) emf_none(dc, EMR_SAVEDC);
	return ++dc->nsaved;
}
EXPORT WINBOOL WINAPI RestoreDC(HDC hdc, int n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	int to = n < 0 ? dc->nsaved + n + 1 : n;
	if (to < 1 || to > dc->nsaved) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	if (dc->emf) emf_one(dc, EMR_RESTOREDC, to - dc->nsaved - 1);
	while (dc->nsaved >= to) {
		struct dcsave *v = dc->saved;
		dc->saved = v->up;
		dc->nsaved--;
		if (dc->nsaved >= to) state_drop(&v->s);
		else {
			HGDIOBJ bm = v->s.bitmap;
			if (dc->g.type == OBJ_MEMDC && bm != dc->s.bitmap) { struct bitmap *b = ob_get(bm, OBJ_BITMAP); if (b) select_bitmap(dc, bm, b); }
			bm = dc->s.bitmap;
			state_drop(&dc->s);
			dc->s = v->s;
			dc->s.bitmap = bm;
		}
		mem_put(v);
	}
	dc->effok = FALSE;
	dc_xform(dc);
	return TRUE;
}

/* ---- clipping --------------------------------------------------------------------------------------------------------------- */

/* the kind of the clip region the caller sees after a change */
static int clip_kind(struct dc *dc)
{
	dc->effok = FALSE;
	const struct rgn *g = dc_clip(dc);
	return g ? rgn_kind(g) : SIMPLEREGION;
}

EXPORT int WINAPI ExtSelectClipRgn(HDC hdc, HRGN hr, int mode)
{
	struct dc *dc = dc_get(hdc);
	struct rgn *g = hr ? ob_get(hr, OBJ_REGION) : NULL;
	if (!dc || (hr && !g) || (!hr && mode != RGN_COPY)) return ERROR;
	if (dc->emf) { emf_region(dc, EMR_EXTSELECTCLIPRGN, hr, mode, NULL, 0, 0); return hr ? rgn_kind(g) : SIMPLEREGION; }
	if (!hr) region_free(&dc->s.clip);
	else {
		if (!dc->s.clip) {
			dc->s.clip = mem_get(sizeof *dc->s.clip);
			if (!dc->s.clip) return ERROR;
			if (mode != RGN_COPY) rgn_rect(dc->s.clip, 0, 0, dc->size.cx, dc->size.cy);
		}
		if (mode == RGN_COPY) rgn_copy(dc->s.clip, g); else rgn_op(dc->s.clip, dc->s.clip, g, mode);
	}
	return clip_kind(dc);
}
EXPORT int WINAPI SelectClipRgn(HDC hdc, HRGN hr) { return ExtSelectClipRgn(hdc, hr, RGN_COPY); }

static int clip_box(HDC hdc, int l, int t, int r, int b, int mode)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return ERROR;
	if (dc->emf) { emf_rect(dc, mode == RGN_AND ? EMR_INTERSECTCLIPRECT : EMR_EXCLUDECLIPRECT, l, t, r, b); return SIMPLEREGION; }
	RECT q = lp_rect(dc, l, t, r, b);
	struct rgn one = { .n = 0 };
	if (!dc->s.clip) {
		dc->s.clip = mem_get(sizeof *dc->s.clip);
		if (!dc->s.clip) return ERROR;
		rgn_rect(dc->s.clip, 0, 0, dc->size.cx, dc->size.cy);
	}
	rgn_rect(&one, q.left, q.top, q.right, q.bottom);
	rgn_op(dc->s.clip, dc->s.clip, &one, mode);
	return clip_kind(dc);
}
EXPORT int WINAPI IntersectClipRect(HDC h, int l, int t, int r, int b) { return clip_box(h, l, t, r, b, RGN_AND); }
EXPORT int WINAPI ExcludeClipRect(HDC h, int l, int t, int r, int b) { return clip_box(h, l, t, r, b, RGN_DIFF); }

EXPORT int WINAPI OffsetClipRgn(HDC h, int x, int y)
{
	struct dc *dc = dc_get(h);
	if (!dc) return ERROR;
	if (dc->emf) { emf_two(dc, EMR_OFFSETCLIPRGN, x, y); return SIMPLEREGION; }
	POINT p[2] = { { 0, 0 }, { x, y } };
	lp2dp(dc, p, 2);
	if (dc->s.clip) rgn_offset(dc->s.clip, p[1].x - p[0].x, p[1].y - p[0].y);
	return clip_kind(dc);
}
EXPORT int WINAPI SetMetaRgn(HDC h)
{
	struct dc *dc = dc_get(h);
	if (!dc) return ERROR;
	if (dc->emf) emf_none(dc, EMR_SETMETARGN);
	if (dc->s.clip) {
		if (dc->s.meta) { rgn_op(dc->s.meta, dc->s.meta, dc->s.clip, RGN_AND); region_free(&dc->s.clip); }
		else { dc->s.meta = dc->s.clip; dc->s.clip = NULL; }
	}
	return clip_kind(dc);
}
EXPORT int WINAPI GetClipRgn(HDC h, HRGN hr)
{
	struct dc *dc = dc_get(h);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g) return -1;
	if (!dc->s.clip) return 0;
	return rgn_copy(g, dc->s.clip) ? 1 : -1;
}
EXPORT int WINAPI GetMetaRgn(HDC h, HRGN hr)
{
	struct dc *dc = dc_get(h);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g || !dc->s.meta) return 0;
	return rgn_copy(g, dc->s.meta);
}
EXPORT int WINAPI GetRandomRgn(HDC h, HRGN hr, INT which)
{
	struct dc *dc = dc_get(h);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g) return -1;
	switch (which) {
	case 1: if (!dc->s.clip) return 0; rgn_copy(g, dc->s.clip); return 1;
	case 2: if (!dc->s.meta) return 0; rgn_copy(g, dc->s.meta); return 1;
	case 3: if (!dc->s.clip && !dc->s.meta) return 0; if (dc->s.clip) rgn_copy(g, dc->s.clip); if (dc->s.meta) { if (dc->s.clip) rgn_op(g, g, dc->s.meta, RGN_AND); else rgn_copy(g, dc->s.meta); } return 1;
	case SYSRGN: {
		/* the visible part, in screen coordinates for a window */
		if (dc->vis) { rgn_copy(g, dc->vis); rgn_offset(g, -dc->o.x, -dc->o.y); }
		else rgn_rect(g, 0, 0, dc->size.cx, dc->size.cy);
		POINT p = { 0, 0 };
		if (dc->hwnd && GdiRtxDCOrigin(h, &p)) rgn_offset(g, p.x, p.y);
		return 1;
	}
	}
	return -1;
}
EXPORT int WINAPI GetClipBox(HDC h, LPRECT r)
{
	struct dc *dc = dc_get(h);
	if (!dc || !r) return ERROR;
	RECT all = { 0, 0, dc->size.cx, dc->size.cy };
	const struct rgn *g = dc_clip(dc);
	int kind = SIMPLEREGION;
	if (g) {
		RECT b = g->box;
		kind = rgn_kind(g);
		OffsetRect(&b, -dc->o.x, -dc->o.y);
		if (!rect_and(&all, &all, &b)) { SetRectEmpty(&all); kind = NULLREGION; }
	}
	dp2lp(dc, (POINT *)&all, 2);
	if (all.left > all.right) { int t = all.left; all.left = all.right; all.right = t; }
	if (all.top > all.bottom) { int t = all.top; all.top = all.bottom; all.bottom = t; }
	*r = all;
	return kind;
}
EXPORT WINBOOL WINAPI PtVisible(HDC h, int x, int y)
{
	struct dc *dc = dc_get(h);
	POINT p = { x, y };
	if (!dc) return -1;
	lp2dp(dc, &p, 1);
	if (p.x < 0 || p.y < 0 || p.x >= dc->size.cx || p.y >= dc->size.cy) return FALSE;
	const struct rgn *g = dc_clip(dc);
	return !g || rgn_has(g, p.x + dc->o.x, p.y + dc->o.y);
}
EXPORT WINBOOL WINAPI RectVisible(HDC h, const RECT *r)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	RECT q = lp_rect(dc, r->left, r->top, r->right, r->bottom), all = { 0, 0, dc->size.cx, dc->size.cy };
	if (!rect_and(&q, &q, &all)) return FALSE;
	const struct rgn *g = dc_clip(dc);
	if (!g) return TRUE;
	OffsetRect(&q, dc->o.x, dc->o.y);
	const RECT *p = rgn_rects(g);
	RECT x;
	for (int i = rgn_first(g, q.top); i < g->n && p[i].top < q.bottom; i++) if (rect_and(&x, &q, &p[i])) return TRUE;
	return FALSE;
}

/* ---- making and ending -------------------------------------------------------------------------------------------------------------- */

static void as_screen(struct dc *dc)
{
	dc->screen = dc->display = TRUE;
	dc->size = (SIZE){ screen.virt.right - screen.virt.left, screen.virt.bottom - screen.virt.top };
	/* device (0,0) is the corner of the first monitor */
	dc->o = (POINT){ 0, 0 };
}

EXPORT HDC WINAPI CreateCompatibleDC(HDC hdc)
{
	HGDIOBJ h;
	struct dc *from = hdc ? dc_get(hdc) : NULL;
	if (hdc && !from) return NULL;
	struct dc *dc = dc_new(OBJ_MEMDC, &h);
	if (!dc) return NULL;
	dc->display = TRUE;
	struct bitmap *b = dc_bitmap(dc);
	dc->surf = &b->s;
	dc->size = (SIZE){ 1, 1 };
	if (from) dc->s.layout = from->s.layout;
	return h;
}

static BOOL display_name(const WCHAR *s) { return s && (!_wcsicmp(s, L"DISPLAY") || !_wcsnicmp(s, L"\\\\.\\DISPLAY", 11)); }

static HDC create(const WCHAR *driver, const WCHAR *device, BOOL info)
{
	HGDIOBJ h;
	if (!display_name(driver) && !display_name(device)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	struct dc *dc = dc_new(OBJ_DC, &h);
	if (!dc) return NULL;
	dc->info = info;
	as_screen(dc);
	return h;
}
EXPORT HDC WINAPI CreateDCW(LPCWSTR drv, LPCWSTR dev, LPCWSTR port, const DEVMODEW *m) { UNUSED(port); UNUSED(m); return create(drv, dev, FALSE); }
EXPORT HDC WINAPI CreateICW(LPCWSTR drv, LPCWSTR dev, LPCWSTR port, const DEVMODEW *m) { UNUSED(port); UNUSED(m); return create(drv, dev, TRUE); }
static HDC create_a(const char *drv, const char *dev, BOOL info)
{
	AUTOFREE WCHAR *a = drv ? wide_of(CP_ACP, drv, -1) : NULL, *b = dev ? wide_of(CP_ACP, dev, -1) : NULL;
	return create(a, b, info);
}
EXPORT HDC WINAPI CreateDCA(LPCSTR drv, LPCSTR dev, LPCSTR port, const DEVMODEA *m) { UNUSED(port); UNUSED(m); return create_a(drv, dev, FALSE); }
EXPORT HDC WINAPI CreateICA(LPCSTR drv, LPCSTR dev, LPCSTR port, const DEVMODEA *m) { UNUSED(port); UNUSED(m); return create_a(drv, dev, TRUE); }
EXPORT HDC WINAPI ResetDCW(HDC h, const DEVMODEW *m) { UNUSED(m); return dc_get(h) ? h : NULL; }
EXPORT HDC WINAPI ResetDCA(HDC h, const DEVMODEA *m) { UNUSED(m); return dc_get(h) ? h : NULL; }

static void clear(struct dc *dc)
{
	while (dc->saved) { struct dcsave *v = dc->saved; dc->saved = v->up; state_drop(&v->s); mem_put(v); }
	dc->nsaved = 0;
	if (dc->g.type == OBJ_MEMDC) { struct bitmap *b = dc_bitmap(dc); if (b && !b->g.stock) { b->dc = NULL; ob_drop(dc->s.bitmap); } }
	state_drop(&dc->s);
	path_clear(&dc->path);
	if (dc->rf) { font_release(dc->rf); dc->rf = NULL; }
}

static void dc_free(struct dc *dc)
{
	clear(dc);
	region_free(&dc->vis);
	rgn_done(&dc->eff);
	surf_done(&dc->wsurf);
	ob_free(&dc->g);
}

EXPORT WINBOOL WINAPI DeleteDC(HDC h)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	if (dc->owner) return TRUE;                                     /* user32's: ReleaseDC is what the program should have called */
	if (dc->emf) { DeleteEnhMetaFile(CloseEnhMetaFile(h)); return TRUE; }
	dc_free(dc);
	return TRUE;
}

EXPORT HDC WINAPI GdiRtxWindowDC(HWND w)
{
	HGDIOBJ h;
	struct dc *dc = dc_new(OBJ_DC, &h);
	if (!dc) return NULL;
	dc->hwnd = w;
	dc->owner = dc;
	dc->display = TRUE;
	surf_format(&dc->wsurf, 32);
	return h;
}
EXPORT void WINAPI GdiRtxAimDC(HDC h, HWND w, struct rx_wsurf *s, int ox, int oy, int cw, int ch, HRGN vis)
{
	struct dc *dc = dc_get(h);
	if (!dc) return;
	struct rx_wsurf *was = dc->win;
	if (was) GdiRtxLockSurface(was, TRUE);
	dc->hwnd = w;
	dc->win = s;
	dc->screen = !w;
	if (!w) as_screen(dc);
	else { dc->o = (POINT){ ox, oy }; dc->size = (SIZE){ cw, ch }; }
	if (!s) dc->surf = NULL;
	struct rgn *g = vis ? ob_get(vis, OBJ_REGION) : NULL;
	if (g) { if (!dc->vis) dc->vis = mem_get(sizeof *dc->vis); if (dc->vis) rgn_copy(dc->vis, g); } else region_free(&dc->vis);
	dc->effok = FALSE;
	if (was) GdiRtxUnlockSurface(was, TRUE);
	if (dc->s.layout & LAYOUT_RTL) dc_xform(dc);
}
EXPORT void WINAPI GdiRtxResetDC(HDC h)
{
	struct dc *dc = dc_get(h);
	if (!dc) return;
	clear(dc);
	defaults(&dc->s);
	dc->effok = FALSE;
	dc_xform(dc);
}
EXPORT HWND WINAPI GdiRtxDCWindow(HDC h) { struct dc *dc = dc_get(h); return dc ? dc->hwnd : NULL; }
EXPORT void WINAPI GdiRtxFreeDC(HDC h) { struct dc *dc = dc_get(h); if (dc) dc_free(dc); }
EXPORT HRGN WINAPI GdiRtxDCVisible(HDC h)
{
	struct dc *dc = dc_get(h);
	HRGN r = dc && dc->vis ? CreateRectRgn(0, 0, 0, 0) : NULL;
	if (r) rgn_copy(ob_get(r, OBJ_REGION), dc->vis);
	return r;
}

static POINT (*window_origin)(HWND, HDC);
/* user32 knows where a window is on the screen */
EXPORT void WINAPI GdiRtxSetOriginProc(POINT (*fn)(HWND, HDC)) { window_origin = fn; }
EXPORT BOOL WINAPI GdiRtxDCOrigin(HDC h, POINT *p)
{
	struct dc *dc = dc_get(h);
	if (!dc) return FALSE;
	*p = dc->hwnd && window_origin ? window_origin(dc->hwnd, h) : (POINT){ 0, 0 };
	return TRUE;
}
EXPORT WINBOOL WINAPI GetDCOrgEx(HDC h, LPPOINT p) { return GdiRtxDCOrigin(h, p); }

/* ---- the device ------------------------------------------------------------------------------------------------------------------------------ */

EXPORT void WINAPI GdiRtxScreen(const RECT *virt, const RECT *first, int dpi, int mmw, int mmh, int hz, int (RX_SYSV *capture)(const rx_rect *, uint32_t *, int))
{
	screen.virt = *virt;
	screen.first = *first;
	screen.dpi = dpi;
	/* millimetres that agree with the dpi: programs divide one by the other */
	UNUSED(mmw); UNUSED(mmh);
	screen.mmw = MulDiv(first->right - first->left, 254, dpi * 10);
	screen.mmh = MulDiv(first->bottom - first->top, 254, dpi * 10);
	screen.hz = hz;
	screen.capture = capture;
}
EXPORT void WINAPI GdiRtxCapture(const RECT *r, uint32_t *px, int stride)
{
	rx_rect q = { r->left, r->top, r->right, r->bottom };
	if (screen.capture) screen.capture(&q, px, stride);
}

EXPORT int WINAPI GetDeviceCaps(HDC h, int what)
{
	struct dc *dc = dc_get(h);
	if (!dc) return 0;
	switch (what) {
	case DRIVERVERSION: return 0x4000;
	case TECHNOLOGY: return DT_RASDISPLAY;
	case HORZSIZE: return screen.mmw;
	case VERTSIZE: return screen.mmh;
	case HORZRES: return screen.first.right - screen.first.left;
	case VERTRES: return screen.first.bottom - screen.first.top;
	case DESKTOPHORZRES: return screen.first.right - screen.first.left;
	case DESKTOPVERTRES: return screen.first.bottom - screen.first.top;
	case BITSPIXEL: { struct bitmap *b = dc->g.type == OBJ_MEMDC ? dc_bitmap(dc) : NULL; UNUSED(b); return 32; }
	case PLANES: return 1;
	case NUMBRUSHES: case NUMPENS: case NUMCOLORS: return -1;
	case NUMFONTS: case NUMMARKERS: case PDEVICESIZE: return 0;
	case CURVECAPS: return CC_CIRCLES | CC_PIE | CC_CHORD | CC_ELLIPSES | CC_WIDE | CC_STYLED | CC_WIDESTYLED | CC_INTERIORS | CC_ROUNDRECT;
	case LINECAPS: return LC_POLYLINE | LC_MARKER | LC_POLYMARKER | LC_WIDE | LC_STYLED | LC_WIDESTYLED | LC_INTERIORS;
	case POLYGONALCAPS: return PC_POLYGON | PC_RECTANGLE | PC_WINDPOLYGON | PC_SCANLINE | PC_WIDE | PC_STYLED | PC_WIDESTYLED | PC_INTERIORS;
	case TEXTCAPS: return TC_OP_CHARACTER | TC_OP_STROKE | TC_CP_STROKE | TC_UA_ABLE | TC_SO_ABLE | TC_RA_ABLE | TC_VA_ABLE;
	case CLIPCAPS: return CP_RECTANGLE;
	case RASTERCAPS: return RC_BITBLT | RC_BITMAP64 | RC_GDI20_OUTPUT | RC_DI_BITMAP | RC_DIBTODEV | RC_BIGFONT | RC_STRETCHBLT | RC_FLOODFILL | RC_STRETCHDIB | RC_OP_DX_OUTPUT;
	case ASPECTX: case ASPECTY: return 36;
	case ASPECTXY: return 51;
	case LOGPIXELSX: case LOGPIXELSY: return screen.dpi;
	case SIZEPALETTE: case NUMRESERVED: case COLORRES: return 0;
	case VREFRESH: return screen.hz;
	case SHADEBLENDCAPS: return SB_CONST_ALPHA | SB_PIXEL_ALPHA | SB_PREMULT_ALPHA | SB_GRAD_RECT | SB_GRAD_TRI;
	case COLORMGMTCAPS: return CM_GAMMA_RAMP;
	}
	return 0;
}

EXPORT WINBOOL WINAPI GdiFlush(void)
{
	extern void (*flush_hook)(void);
	if (flush_hook) flush_hook();
	return TRUE;
}
void (*flush_hook)(void);
EXPORT void WINAPI GdiRtxSetFlushProc(void (*fn)(void)) { flush_hook = fn; }
EXPORT WINBOOL WINAPI CancelDC(HDC h) { return dc_get(h) != NULL; }
EXPORT int WINAPI ExtEscape(HDC h, int esc, int n, LPCSTR in, int m, LPSTR out)
{
	UNUSED(h); UNUSED(m); UNUSED(out);
	if (esc == QUERYESCSUPPORT && n >= 4 && in) return *(const int *)in == QUERYESCSUPPORT;
	return 0;
}
EXPORT int WINAPI Escape(HDC h, int esc, int n, LPCSTR in, LPVOID out) { return ExtEscape(h, esc, n, in, 0, out); }
EXPORT int WINAPI DrawEscape(HDC h, int esc, int n, LPCSTR in) { UNUSED(h); UNUSED(esc); UNUSED(n); UNUSED(in); return 0; }
