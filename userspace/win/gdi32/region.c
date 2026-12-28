/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * region.c: regions as rectangles in bands. A band is a run of rectangles with
 * the same top and bottom, sorted by left and not touching each other; bands
 * are sorted by top, and two bands that touch and are equal are one band.
 */
#include "gdi.h"

void rgn_init(struct rgn *r) { SetRectEmpty(&r->box); r->n = r->cap = 0; r->r = NULL; }

void rgn_done(struct rgn *r) { mem_put(r->r); r->r = NULL; r->n = r->cap = 0; SetRectEmpty(&r->box); }

void rgn_rect(struct rgn *g, int l, int t, int r, int b)
{
	mem_put(g->r);
	g->r = NULL;
	g->cap = 0;
	if (l > r) { int x = l; l = r; r = x; }
	if (t > b) { int x = t; t = b; b = x; }
	if (l == r || t == b) { g->n = 0; SetRectEmpty(&g->box); return; }
	g->n = 1;
	g->box = (RECT){ l, t, r, b };
}

BOOL rgn_copy(struct rgn *d, const struct rgn *s)
{
	if (d == s) return TRUE;
	RECT *r = NULL;
	if (s->n > 1) {
		r = mem_raw(s->n * sizeof *r);
		if (!r) return FALSE;
		memcpy(r, s->r, s->n * sizeof *r);
	}
	mem_put(d->r);
	d->r = r;
	d->n = s->n;
	d->cap = r ? s->n : 0;
	d->box = s->box;
	return TRUE;
}

void rgn_offset(struct rgn *g, int dx, int dy)
{
	if (!g->n) return;
	OffsetRect(&g->box, dx, dy);
	if (g->r) for (int i = 0; i < g->n; i++) OffsetRect(&g->r[i], dx, dy);
}

int rgn_kind(const struct rgn *g) { return g->n == 0 ? NULLREGION : g->n == 1 ? SIMPLEREGION : COMPLEXREGION; }

int rgn_first(const struct rgn *g, int y)
{
	const RECT *r = rgn_rects(g);
	int lo = 0, hi = g->n;
	while (lo < hi) {
		int m = (lo + hi) / 2;
		if (r[m].bottom > y) hi = m; else lo = m + 1;
	}
	return lo;
}

BOOL rgn_has(const struct rgn *g, int x, int y)
{
	if (!g->n || x < g->box.left || x >= g->box.right || y < g->box.top || y >= g->box.bottom) return FALSE;
	if (g->n == 1) return TRUE;
	for (int i = rgn_first(g, y); i < g->n && g->r[i].top <= y; i++) if (x >= g->r[i].left && x < g->r[i].right) return TRUE;
	return FALSE;
}

/* ---- building the result of an operation ------------------------------------------------ */

struct out {
	RECT *r;
	int n, cap;
	int prev, cur;                  /* start of the last finished band, of the one being made */
	BOOL bad;
};

static void out_rect(struct out *o, int l, int t, int r, int b)
{
	if (o->n == o->cap) {
		int cap = o->cap ? o->cap * 2 : 16;
		RECT *p = o->r ? HeapReAlloc(GetProcessHeap(), 0, o->r, cap * sizeof *p) : mem_raw(cap * sizeof *p);
		if (!p) { o->bad = TRUE; return; }
		o->r = p;
		o->cap = cap;
	}
	o->r[o->n++] = (RECT){ l, t, r, b };
}

/* a span of the band being made: one that touches the span before it makes that one longer */
static void out_span(struct out *o, int l, int t, int r, int b)
{
	if (o->n > o->cur && o->r[o->n - 1].right >= l) { if (r > o->r[o->n - 1].right) o->r[o->n - 1].right = r; }
	else out_rect(o, l, t, r, b);
}

/* the band is complete: join it with the one above when they are alike */
static void out_band(struct out *o)
{
	int n = o->n - o->cur;
	if (!n || o->bad) return;
	if (n == o->cur - o->prev && o->r[o->prev].bottom == o->r[o->cur].top) {
		int i = 0;
		while (i < n && o->r[o->prev + i].left == o->r[o->cur + i].left && o->r[o->prev + i].right == o->r[o->cur + i].right) i++;
		if (i == n) {
			int b = o->r[o->cur].bottom;
			for (i = 0; i < n; i++) o->r[o->prev + i].bottom = b;
			o->n = o->cur;
			return;
		}
	}
	o->prev = o->cur;
	o->cur = o->n;
}

static BOOL out_finish(struct out *o, struct rgn *d)
{
	if (o->bad) { mem_put(o->r); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
	mem_put(d->r);
	d->r = NULL;
	d->cap = 0;
	d->n = o->n;
	if (!o->n) { SetRectEmpty(&d->box); mem_put(o->r); return TRUE; }
	d->box = o->r[0];
	for (int i = 1; i < o->n; i++) {
		d->box.left = min(d->box.left, o->r[i].left);
		d->box.right = max(d->box.right, o->r[i].right);
	}
	d->box.bottom = o->r[o->n - 1].bottom;
	if (o->n == 1) { mem_put(o->r); return TRUE; }
	d->r = o->r;
	d->cap = o->cap;
	return TRUE;
}

/* one row of rectangles of a and of b (either may be empty) between t and b: sweep over the borders of both */
static void sweep(struct out *o, const RECT *a, const RECT *ae, const RECT *b, const RECT *be, int top, int bottom, int mode)
{
	BOOL ina = FALSE, inb = FALSE, on = FALSE;
	int start = 0;
	while (a < ae || b < be) {
		int xa = a < ae ? ina ? a->right : a->left : INT_MAX, xb = b < be ? inb ? b->right : b->left : INT_MAX, x = min(xa, xb);
		if (xa == x) { if (ina) a++; ina = !ina; }
		if (xb == x) { if (inb) b++; inb = !inb; }
		BOOL now = mode == RGN_AND ? ina && inb : mode == RGN_OR ? ina || inb : mode == RGN_XOR ? ina != inb : ina && !inb;
		if (now == on) continue;
		if (now) start = x; else if (x > start) out_span(o, start, top, x, bottom);
		on = now;
	}
	out_band(o);
}

static const RECT *band_end(const RECT *r, const RECT *e) { const RECT *p = r; while (p < e && p->top == r->top) p++; return p; }

BOOL rgn_op(struct rgn *d, const struct rgn *a, const struct rgn *b, int mode)
{
	RECT x;
	/* the cases without work */
	if (mode == RGN_COPY) return rgn_copy(d, a);
	if (mode == RGN_AND) {
		if (!a->n || !b->n || !rect_and(&x, &a->box, &b->box)) { rgn_rect(d, 0, 0, 0, 0); return TRUE; }
		if (a->n == 1 && b->n == 1) { rgn_rect(d, x.left, x.top, x.right, x.bottom); return TRUE; }
		if (a->n == 1 && EqualRect(&x, &b->box)) return rgn_copy(d, b);
		if (b->n == 1 && EqualRect(&x, &a->box)) return rgn_copy(d, a);
	} else {
		if (!b->n) return rgn_copy(d, a);
		if (!a->n) { if (mode == RGN_DIFF) { rgn_rect(d, 0, 0, 0, 0); return TRUE; } return rgn_copy(d, b); }
		if (mode == RGN_DIFF && !rect_and(&x, &a->box, &b->box)) return rgn_copy(d, a);
		if (mode == RGN_OR) {
			UnionRect(&x, &a->box, &b->box);
			if (a->n == 1 && EqualRect(&x, &a->box)) return rgn_copy(d, a);
			if (b->n == 1 && EqualRect(&x, &b->box)) return rgn_copy(d, b);
		}
	}
	const RECT *pa = rgn_rects(a), *ea = pa + a->n, *pb = rgn_rects(b), *eb = pb + b->n;
	const RECT *ba = band_end(pa, ea), *bb = band_end(pb, eb);
	struct out o = { .cap = 0 };
	int y = min(pa->top, pb->top);
	while (pa < ea || pb < eb) {
		/* the next line where something begins or ends */
		int ta = pa < ea ? pa->top : INT_MAX, tb = pb < eb ? pb->top : INT_MAX, next;
		y = max(y, min(ta, tb));
		BOOL ina = pa < ea && ta <= y, inb = pb < eb && tb <= y;
		next = min(ina ? pa->bottom : ta, inb ? pb->bottom : tb);
		if (mode == RGN_AND ? ina && inb : mode == RGN_DIFF ? ina : TRUE)
			sweep(&o, ina ? pa : NULL, ina ? ba : NULL, inb ? pb : NULL, inb ? bb : NULL, y, next, mode);
		y = next;
		if (ina && pa->bottom == y) { pa = ba; ba = band_end(pa, ea); }
		if (inb && pb->bottom == y) { pb = bb; bb = band_end(pb, eb); }
		if (mode == RGN_AND && (pa == ea || pb == eb)) break;
		if (mode == RGN_DIFF && pa == ea) break;
	}
	return out_finish(&o, d);
}

BOOL rgn_from_spans(struct rgn *g, int top, int rows, const int (*lr)[2])
{
	struct out o = { .cap = 0 };
	for (int i = 0; i < rows; i++) if (lr[i][0] < lr[i][1]) { out_rect(&o, lr[i][0], top + i, lr[i][1], top + i + 1); out_band(&o); }
	return out_finish(&o, g);
}

/* ---- the calls ----------------------------------------------------------------------------- */

static struct rgn *get(HRGN h)
{
	struct rgn *g = ob_get(h, OBJ_REGION);
	if (!g) SetLastError(ERROR_INVALID_HANDLE);
	return g;
}

EXPORT HRGN WINAPI CreateRectRgn(int l, int t, int r, int b)
{
	HGDIOBJ h;
	struct rgn *g = ob_new(OBJ_REGION, sizeof *g, &h);
	if (g) rgn_rect(g, l, t, r, b);
	return h;
}
EXPORT HRGN WINAPI CreateRectRgnIndirect(const RECT *r) { return CreateRectRgn(r->left, r->top, r->right, r->bottom); }

EXPORT WINBOOL WINAPI SetRectRgn(HRGN h, int l, int t, int r, int b)
{
	struct rgn *g = get(h);
	if (g) rgn_rect(g, l, t, r, b);
	return g != NULL;
}

EXPORT int WINAPI CombineRgn(HRGN hd, HRGN ha, HRGN hb, int mode)
{
	struct rgn *d = get(hd), *a = get(ha), *b = mode == RGN_COPY ? a : get(hb);
	if (!d || !a || !b) return ERROR;
	if (mode < RGN_MIN || mode > RGN_MAX) { SetLastError(ERROR_INVALID_PARAMETER); return ERROR; }
	return rgn_op(d, a, b, mode) ? rgn_kind(d) : ERROR;
}

EXPORT WINBOOL WINAPI EqualRgn(HRGN ha, HRGN hb)
{
	const struct rgn *a = get(ha), *b = get(hb);
	if (!a || !b) return ERROR;
	return a->n == b->n && (!a->n || (EqualRect(&a->box, &b->box) && (a->n == 1 || !memcmp(a->r, b->r, a->n * sizeof(RECT)))));
}

EXPORT int WINAPI OffsetRgn(HRGN h, int dx, int dy)
{
	struct rgn *g = get(h);
	if (!g) return ERROR;
	rgn_offset(g, dx, dy);
	return rgn_kind(g);
}

EXPORT int WINAPI GetRgnBox(HRGN h, LPRECT r)
{
	struct rgn *g = get(h);
	if (!g || !r) return ERROR;
	*r = g->box;
	return rgn_kind(g);
}

EXPORT WINBOOL WINAPI PtInRegion(HRGN h, int x, int y) { struct rgn *g = get(h); return g && rgn_has(g, x, y); }

EXPORT WINBOOL WINAPI RectInRegion(HRGN h, const RECT *rc)
{
	struct rgn *g = get(h);
	RECT r = *rc, x;
	if (r.left > r.right) { r.left = rc->right; r.right = rc->left; }
	if (r.top > r.bottom) { r.top = rc->bottom; r.bottom = rc->top; }
	if (!g || !g->n || !rect_and(&x, &r, &g->box)) return FALSE;
	const RECT *p = rgn_rects(g);
	for (int i = rgn_first(g, r.top); i < g->n && p[i].top < r.bottom; i++) if (rect_and(&x, &r, &p[i])) return TRUE;
	return FALSE;
}

EXPORT DWORD WINAPI GetRegionData(HRGN h, DWORD max, LPRGNDATA d)
{
	struct rgn *g = get(h);
	if (!g) return 0;
	DWORD n = sizeof(RGNDATAHEADER) + g->n * sizeof(RECT);
	if (!d) return n;
	if (max < n) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
	d->rdh = (RGNDATAHEADER){ sizeof(RGNDATAHEADER), RDH_RECTANGLES, g->n, g->n * sizeof(RECT), g->box };
	memcpy(d->Buffer, rgn_rects(g), g->n * sizeof(RECT));
	return n;
}

EXPORT HRGN WINAPI ExtCreateRegion(const XFORM *x, DWORD n, const RGNDATA *d)
{
	if (!d || n < sizeof(RGNDATAHEADER) || d->rdh.dwSize < sizeof(RGNDATAHEADER) || d->rdh.iType != RDH_RECTANGLES
		|| d->rdh.nCount > (n - sizeof(RGNDATAHEADER)) / sizeof(RECT)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	HGDIOBJ h;
	struct rgn *g = ob_new(OBJ_REGION, sizeof *g, &h), one = { .n = 0 };
	const RECT *r = (const RECT *)d->Buffer;
	if (!g) return NULL;
	BOOL turned = x && (x->eM12 != 0 || x->eM21 != 0);
	for (DWORD i = 0; i < d->rdh.nCount; i++) {
		if (turned) {
			struct poly p = { 0 };
			const LONG c[4][2] = { { r[i].left, r[i].top }, { r[i].right, r[i].top }, { r[i].right, r[i].bottom }, { r[i].left, r[i].bottom } };
			for (int k = 0; k < 4; k++) poly_add(&p, m_round((c[k][0] * x->eM11 + c[k][1] * x->eM21 + x->eDx) * 16), m_round((c[k][0] * x->eM12 + c[k][1] * x->eM22 + x->eDy) * 16));
			poly_end(&p);
			poly_region(&one, &p, ALTERNATE);
			poly_done(&p);
		} else if (x) rgn_rect(&one, m_round(r[i].left * x->eM11 + x->eDx), m_round(r[i].top * x->eM22 + x->eDy), m_round(r[i].right * x->eM11 + x->eDx), m_round(r[i].bottom * x->eM22 + x->eDy));
		else rgn_rect(&one, r[i].left, r[i].top, r[i].right, r[i].bottom);
		rgn_op(g, g, &one, RGN_OR);
	}
	rgn_done(&one);
	return h;
}

/*
 * The rows of an ellipse in a box w x h: row y has the pixels lr[y][0] to
 * lr[y][1] - 1. A pixel belongs to it when its middle lies inside.
 */
static void ellipse_rows(int w, int h, int (*lr)[2])
{
	double w2 = (double)w * w, h2 = (double)h * h, all = w2 * h2;
	int l = w / 2;
	for (int y = 0; y < (h + 1) / 2; y++) {
		double dy = 2 * y + 1 - h, room = all - dy * dy * w2;
		/* ((2x + 1 - w) / w)^2 + (dy / h)^2 <= 1 */
		while (l > 0) {
			double dx = 2 * (l - 1) + 1 - w;
			if (dx * dx * h2 > room) break;
			l--;
		}
		lr[y][0] = lr[h - 1 - y][0] = l;
		lr[y][1] = lr[h - 1 - y][1] = max(w - l, l + (w & 1));
	}
}

void round_rows(int w, int h, int ew, int eh, int (*lr)[2])
{
	ew = min(ew, w);
	eh = min(eh, h);
	if (ew < 2 || eh < 2) { for (int y = 0; y < h; y++) { lr[y][0] = 0; lr[y][1] = w; } return; }
	ellipse_rows(ew, eh, lr);
	/* the lower half of the corners moves down, straight sides between, both halves of a row apart */
	for (int y = eh / 2 - 1; y >= 0; y--) { lr[y][1] += w - ew; lr[h - 1 - y][0] = lr[y][0]; lr[h - 1 - y][1] = lr[y][1]; }
	for (int y = eh / 2; y < h - eh / 2; y++) { lr[y][0] = 0; lr[y][1] = w; }
}

EXPORT HRGN WINAPI CreateRoundRectRgn(int l, int t, int r, int b, int ew, int eh)
{
	HGDIOBJ h;
	if (l > r) { int x = l; l = r; r = x; }
	if (t > b) { int x = t; t = b; b = x; }
	/* Windows leaves out the last column and row of these regions */
	int w = r - l - 1, ht = b - t - 1;
	if (w <= 0 || ht <= 0) return CreateRectRgn(0, 0, 0, 0);
	int (*lr)[2] = mem_raw(ht * sizeof *lr);
	struct rgn *g = ob_new(OBJ_REGION, sizeof *g, &h);
	if (!lr || !g) { mem_put(lr); return NULL; }
	round_rows(w, ht, abs(ew), abs(eh), lr);
	for (int y = 0; y < ht; y++) { lr[y][0] += l; lr[y][1] += l; }
	rgn_from_spans(g, t, ht, (const int (*)[2])lr);
	mem_put(lr);
	return h;
}
EXPORT HRGN WINAPI CreateEllipticRgn(int l, int t, int r, int b) { return CreateRoundRectRgn(l, t, r, b, abs(r - l), abs(b - t)); }
EXPORT HRGN WINAPI CreateEllipticRgnIndirect(const RECT *r) { return CreateEllipticRgn(r->left, r->top, r->right, r->bottom); }

EXPORT HRGN WINAPI CreatePolyPolygonRgn(const POINT *pt, const INT *cnt, int n, int mode)
{
	HGDIOBJ h;
	struct poly p = { 0 };
	if (n < 1 || (mode != ALTERNATE && mode != WINDING)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	for (int i = 0; i < n; i++) {
		for (int k = 0; k < cnt[i]; k++, pt++) poly_add(&p, fx(pt->x), fx(pt->y));
		poly_end(&p);
	}
	struct rgn *g = ob_new(OBJ_REGION, sizeof *g, &h);
	if (g) poly_region(g, &p, mode);
	poly_done(&p);
	return h;
}
EXPORT HRGN WINAPI CreatePolygonRgn(const POINT *pt, int n, int mode) { return CreatePolyPolygonRgn(pt, &n, 1, mode); }

/* small ones that belong to user32 by documentation, but are needed here too */
WINBOOL WINAPI SetRectEmpty(LPRECT r) { r->left = r->top = r->right = r->bottom = 0; return TRUE; }
WINBOOL WINAPI OffsetRect(LPRECT r, int dx, int dy) { r->left += dx; r->right += dx; r->top += dy; r->bottom += dy; return TRUE; }
WINBOOL WINAPI EqualRect(const RECT *a, const RECT *b) { return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom; }
WINBOOL WINAPI InflateRect(LPRECT r, int dx, int dy) { r->left -= dx; r->right += dx; r->top -= dy; r->bottom += dy; return TRUE; }
WINBOOL WINAPI UnionRect(LPRECT d, const RECT *a, const RECT *b)
{
	*d = (RECT){ min(a->left, b->left), min(a->top, b->top), max(a->right, b->right), max(a->bottom, b->bottom) };
	return TRUE;
}
