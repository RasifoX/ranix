/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * shape.c: polygons, curves and lines as pixels. Coordinates are device pixels
 * with 4 fraction bits; whole numbers are the middle of a pixel. A pixel is
 * inside a polygon when its middle is; one that lies exactly on the border
 * belongs to it on the left and upper side only.
 */
#include "gdi.h"

/* ---- maths ------------------------------------------------------------------------- */

#define PI 3.14159265358979323846

double m_sin(double x)
{
	double k = m_floor(x / (PI / 2) + 0.5);
	int q = (int)k & 3;
	x -= k * (PI / 2);
	double z = x * x;
	double s = x * (1 - z / 6 * (1 - z / 20 * (1 - z / 42 * (1 - z / 72 * (1 - z / 110 * (1 - z / 156))))));
	double c = 1 - z / 2 * (1 - z / 12 * (1 - z / 30 * (1 - z / 56 * (1 - z / 90 * (1 - z / 132 * (1 - z / 182))))));
	return q == 0 ? s : q == 1 ? c : q == 2 ? -s : -c;
}
double m_cos(double x) { return m_sin(x + PI / 2); }

double m_atan2(double y, double x)
{
	double ax = m_abs(x), ay = m_abs(y), a;
	if (ax == 0 && ay == 0) return 0;
	double t = min(ax, ay) / max(ax, ay);
	/* halve the angle twice, then the series */
	double off = 1;
	for (int i = 0; i < 3; i++) { t = t / (1 + m_sqrt(1 + t * t)); off *= 2; }
	double z = t * t;
	a = off * t * (1 - z * (1.0 / 3 - z * (1.0 / 5 - z * (1.0 / 7 - z * (1.0 / 9 - z / 11)))));
	if (ay > ax) a = PI / 2 - a;
	if (x < 0) a = PI - a;
	return y < 0 ? -a : a;
}

/* ---- polygons ---------------------------------------------------------------------------- */

void poly_add(struct poly *p, int x, int y)
{
	if (p->npt == p->cappt) {
		int cap = p->cappt ? p->cappt * 2 : 64;
		POINT *n = mem_grow(p->pt, cap * sizeof *n);
		if (!n) return;
		p->pt = n;
		p->cappt = cap;
	}
	p->pt[p->npt++] = (POINT){ x, y };
}

void poly_end(struct poly *p)
{
	if (p->npt == p->used) return;
	if (p->ncnt == p->capcnt) {
		int cap = p->capcnt ? p->capcnt * 2 : 16;
		int *n = mem_grow(p->cnt, cap * sizeof *n);
		if (!n) return;
		p->cnt = n;
		p->capcnt = cap;
	}
	p->cnt[p->ncnt++] = p->npt - p->used;
	p->used = p->npt;
}

void poly_done(struct poly *p) { mem_put(p->pt); mem_put(p->cnt); memset(p, 0, sizeof *p); }

struct edge { int x0, y0, x1, y1; short dir; struct edge *next; };
struct cross { int x; short dir; };

static inline LONG64 floordiv(LONG64 a, LONG64 b) { LONG64 q = a / b; return q - ((a % b) < 0); }      /* b > 0 */
static inline int first_row(int y) { return (y + 15) >> 4; }    /* first pixel row at or below */

static void sift(struct edge *e, int k, int n)
{
	struct edge t = e[k];
	for (int c; (c = 2 * k + 1) < n; k = c) {
		if (c + 1 < n && e[c + 1].y0 > e[c].y0) c++;
		if (e[c].y0 <= t.y0) break;
		e[k] = e[c];
	}
	e[k] = t;
}
static void sort_edges(struct edge *e, int n)                   /* by the upper end */
{
	for (int i = n / 2 - 1; i >= 0; i--) sift(e, i, n);
	for (int i = n - 1; i > 0; i--) { struct edge t = e[0]; e[0] = e[i]; e[i] = t; sift(e, 0, i); }
}

/* calls span(arg, y, left, right) for every run of pixels, top to bottom, left to right */
static BOOL scan(const struct poly *p, int mode, int top, int bottom, void (*span)(void *, int, int, int), void *arg)
{
	struct edge *e = mem_raw(p->npt * sizeof *e + 16), *act = NULL;
	struct cross *cr = mem_raw(p->npt * sizeof *cr + 16);
	int n = 0;
	if (!e || !cr) { mem_put(e); mem_put(cr); return FALSE; }
	const POINT *q = p->pt;
	int last = INT_MIN;
	for (int i = 0; i < p->ncnt; q += p->cnt[i++]) for (int k = 0; k < p->cnt[i]; k++) {
		const POINT *a = &q[k], *b = &q[k + 1 == p->cnt[i] ? 0 : k + 1];
		if (first_row(a->y) == first_row(b->y)) continue;
		e[n] = a->y < b->y ? (struct edge){ a->x, a->y, b->x, b->y, 1, NULL } : (struct edge){ b->x, b->y, a->x, a->y, -1, NULL };
		last = max(last, e[n].y1);
		n++;
	}
	if (n) {
		sort_edges(e, n);
		int i = 0, y = max(first_row(e[0].y0), top);
		bottom = min(bottom, first_row(last));
		for (; y < bottom; y++) {
			for (; i < n && first_row(e[i].y0) <= y; i++) { e[i].next = act; act = &e[i]; }
			int c = 0;
			for (struct edge **l = &act; *l;) {
				struct edge *a = *l;
				if (first_row(a->y1) <= y) { *l = a->next; continue; }
				/* first pixel at or right of the crossing */
				LONG64 dy = a->y1 - a->y0;
				int x = (int)-floordiv(-(a->x0 * dy + (LONG64)(y * 16 - a->y0) * (a->x1 - a->x0)), 16 * dy), k = c++;
				for (; k > 0 && cr[k - 1].x > x; k--) cr[k] = cr[k - 1];
				cr[k] = (struct cross){ x, a->dir };
				l = &a->next;
			}
			int wind = 0, from = 0, l0 = 0, r0 = 0;         /* l0, r0: a run not given out yet */
			for (int k = 0; k < c; k++) {
				BOOL was = mode == WINDING ? wind != 0 : wind & 1;
				wind += mode == WINDING ? cr[k].dir : 1;
				BOOL is = mode == WINDING ? wind != 0 : wind & 1;
				if (!was && is) from = cr[k].x;
				if (!was || is || cr[k].x <= from) continue;
				if (l0 < r0 && from <= r0) { r0 = max(r0, cr[k].x); continue; }
				if (l0 < r0) span(arg, y, l0, r0);
				l0 = from;
				r0 = cr[k].x;
			}
			if (l0 < r0) span(arg, y, l0, r0);
			if (!act && i < n) y = max(y, first_row(e[i].y0) - 1);
			else if (!act) break;
		}
	}
	mem_put(e);
	mem_put(cr);
	return TRUE;
}

struct filler { struct surf *s; POINT o; const struct ink *k; int rop; const struct rgn *clip; RECT box; };
static void fill_run(void *arg, int y, int l, int r)
{
	struct filler *f = arg;
	y += f->o.y; l += f->o.x; r += f->o.x;
	surf_span(f->s, y, l, r, f->k, f->rop, f->clip);
	f->box.left = min(f->box.left, l); f->box.right = max(f->box.right, r);
	f->box.top = min(f->box.top, y); f->box.bottom = max(f->box.bottom, y + 1);
}

void poly_fill(struct surf *s, POINT o, const struct poly *p, int mode, const struct ink *k, int rop, const struct rgn *clip, RECT *drawn)
{
	struct filler f = { s, o, k, rop, clip, { INT_MAX, INT_MAX, INT_MIN, INT_MIN } };
	int top = clip ? clip->box.top : 0, bottom = clip ? clip->box.bottom : s->h;
	scan(p, mode, max(top, 0) - o.y, min(bottom, s->h) - o.y, fill_run, &f);
	if (drawn && f.box.left < f.box.right) {
		drawn->left = min(drawn->left, f.box.left); drawn->right = max(drawn->right, f.box.right);
		drawn->top = min(drawn->top, f.box.top); drawn->bottom = max(drawn->bottom, f.box.bottom);
	}
}

/* regions from runs: rows are gathered as bands of one row each and joined at the end */
struct gather { RECT *r; int n, cap; };
static void gather_run(void *arg, int y, int l, int r)
{
	struct gather *g = arg;
	if (g->n == g->cap) {
		int cap = g->cap ? g->cap * 2 : 64;
		RECT *p = mem_grow(g->r, cap * sizeof *p);
		if (!p) return;
		g->r = p;
		g->cap = cap;
	}
	g->r[g->n++] = (RECT){ l, y, r, y + 1 };
}

BOOL poly_region(struct rgn *g, const struct poly *p, int mode)
{
	struct gather t = { 0 };
	scan(p, mode, INT_MIN / 32, INT_MAX / 32, gather_run, &t);
	/* equal rows that follow each other become one band */
	int prev = 0, prevn = 0, n = 0;
	for (int i = 0; i < t.n;) {
		int e = i;
		while (e < t.n && t.r[e].top == t.r[i].top) e++;
		int k = e - i;
		BOOL same = k == prevn && t.r[prev].bottom == t.r[i].top;
		for (int j = 0; same && j < k; j++) same = t.r[prev + j].left == t.r[i + j].left && t.r[prev + j].right == t.r[i + j].right;
		if (same) { int b = t.r[i].bottom; for (int j = 0; j < k; j++) t.r[prev + j].bottom = b; }
		else { memmove(&t.r[n], &t.r[i], k * sizeof(RECT)); prev = n; prevn = k; n += k; }
		i = e;
	}
	if (n < 2) { if (n) rgn_rect(g, t.r[0].left, t.r[0].top, t.r[0].right, t.r[0].bottom); else rgn_rect(g, 0, 0, 0, 0); mem_put(t.r); return TRUE; }
	RECT box = t.r[0];
	for (int i = 1; i < n; i++) { box.left = min(box.left, t.r[i].left); box.right = max(box.right, t.r[i].right); }
	box.bottom = t.r[n - 1].bottom;
	mem_put(g->r);
	g->r = t.r; g->n = n; g->cap = t.cap; g->box = box;
	return TRUE;
}

/* ---- thin lines --------------------------------------------------------------------------------- */

struct dash { const DWORD *len; int n, i; double left; BOOL on; };
static void dash_start(struct dash *d, const DWORD *len, int n)
{
	*d = (struct dash){ len, n, 0, n ? len[0] : 0, TRUE };
}
static inline void dash_next(struct dash *d)
{
	d->on = !d->on;
	if (++d->i == d->n) d->i = 0;
	d->left += max(d->len[d->i], 1u);
}

struct thin {
	struct surf *s;
	const struct rgn *clip;
	struct ink pen, gap;            /* gap: the background of dashed lines, when it is drawn */
	BOOL hasgap;
	int rop;
	struct dash dash;
	RECT box;
};

static inline void thin_dot(struct thin *t, int x, int y, BOOL inside)
{
	const struct ink *k = &t->pen;
	if (t->dash.n) {
		if (!t->dash.on) k = t->hasgap ? &t->gap : NULL;
		t->dash.left -= 1;
		if (t->dash.left <= 0) dash_next(&t->dash);
		if (!k) return;
	}
	if (!inside && (x < 0 || y < 0 || x >= t->s->w || y >= t->s->h || (t->clip && !rgn_has(t->clip, x, y)))) return;
	if (t->rop == 0xf0) {
		if (t->s->bpp == 32) { ((uint32_t *)surf_row(t->s, y))[x] = k->px; return; }
		row_put(t->s, x, y, 1, &k->px);
		return;
	}
	uint32_t v;
	row_get(t->s, x, y, 1, &v);
	rop_row(t->rop, &v, NULL, &k->px, 1);
	row_put(t->s, x, y, 1, &v);
}

/* from the first point up to, but without, the second; surface coordinates */
static void thin_line(struct thin *t, int x0, int y0, int x1, int y1)
{
	int dx = x1 - x0, dy = y1 - y0, ax = abs(dx), ay = abs(dy), sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
	if (!ax && !ay) return;
	RECT b = { min(x0, x1), min(y0, y1), max(x0, x1) + 1, max(y0, y1) + 1 }, in = { 0, 0, t->s->w, t->s->h }, c;
	t->box.left = min(t->box.left, b.left); t->box.right = max(t->box.right, b.right);
	t->box.top = min(t->box.top, b.top); t->box.bottom = max(t->box.bottom, b.bottom);
	if (!t->dash.n && (!ax || !ay)) {
		/* a box one pixel wide, without the end point */
		RECT r = { x0, y0, x0 + 1, y0 + 1 };
		if (dx > 0) r.right = x1; else if (dx < 0) r.left = x1 + 1;
		if (dy > 0) r.bottom = y1; else if (dy < 0) r.top = y1 + 1;
		surf_fill(t->s, &r, &t->pen, t->rop, t->clip);
		return;
	}
	if (t->clip) { if (!t->clip->n || !rect_and(&in, &in, &t->clip->box)) in = (RECT){ 0, 0, 0, 0 }; }
	BOOL see = rect_and(&c, &b, &in);
	if (!see && !t->dash.n) return;
	BOOL inside = see && EqualRect(&c, &b) && (!t->clip || t->clip->n == 1);
	if (ax >= ay) {
		int e = 2 * ay - ax - (dx < 0);
		for (int i = 0; i < ax; i++, x0 += sx) { thin_dot(t, x0, y0, inside); if (e >= 0) { y0 += sy; e -= 2 * ax; } e += 2 * ay; }
	} else {
		int e = 2 * ax - ay - (dy < 0);
		for (int i = 0; i < ay; i++, y0 += sy) { thin_dot(t, x0, y0, inside); if (e >= 0) { x0 += sx; e -= 2 * ay; } e += 2 * ax; }
	}
}

/* ---- wide lines ------------------------------------------------------------------------------------------ */

typedef struct { double x, y; } vec;

/* a convex piece; pieces must all turn the same way, because they are filled together by the winding rule */
static void piece(struct poly *o, const vec *v, int n)
{
	double a = 0;
	for (int i = 0; i < n; i++) { const vec *p = &v[i], *q = &v[(i + 1) % n]; a += p->x * q->y - q->x * p->y; }
	for (int i = 0; i < n; i++) { const vec *p = &v[a >= 0 ? i : n - 1 - i]; poly_add(o, m_round(p->x), m_round(p->y)); }
	poly_end(o);
}

static void disc(struct poly *o, vec c, double r)
{
	vec v[64];
	int n = (int)(m_sqrt(r) * 1.6) + 6;
	n = min(n, 64);
	for (int i = 0; i < n; i++) v[i] = (vec){ c.x + r * m_cos(2 * PI * i / n), c.y + r * m_sin(2 * PI * i / n) };
	piece(o, v, n);
}

struct wide { struct poly *o; double r; int cap, join; double miter; };        /* r: half width, 28.4 */

static void segment(const struct wide *w, vec a, vec b, vec d)
{
	double nx = -d.y * w->r, ny = d.x * w->r;
	vec q[4] = { { a.x + nx, a.y + ny }, { b.x + nx, b.y + ny }, { b.x - nx, b.y - ny }, { a.x - nx, a.y - ny } };
	piece(w->o, q, 4);
}

static void join(const struct wide *w, vec p, vec a, vec b)     /* directions before and after */
{
	double c = a.x * b.y - a.y * b.x, d = a.x * b.x + a.y * b.y;
	if (m_abs(c) < 1e-6 && d > 0) return;
	if (w->join == PS_JOIN_ROUND) { disc(w->o, p, w->r); return; }
	double s = c > 0 ? -1 : 1;
	vec q[4] = { p, { p.x - a.y * w->r * s, p.y + a.x * w->r * s }, { p.x - b.y * w->r * s, p.y + b.x * w->r * s } };
	/* length of the point over the width is 1 / sin(half the angle) */
	double half = m_sqrt((1 + d) / 2);
	if (w->join == PS_JOIN_MITER && half > 1e-6 && 1 / half <= w->miter) {
		vec m = { -(a.y + b.y), a.x + b.x };
		double len = m_sqrt(m.x * m.x + m.y * m.y), k = w->r / half / len * s;
		q[3] = q[2];
		q[2] = (vec){ p.x + m.x * k, p.y + m.y * k };
		piece(w->o, q, 4);
		return;
	}
	piece(w->o, q, 3);
}

static void cap(const struct wide *w, vec p, vec d)             /* d points out of the line */
{
	if (w->cap == PS_ENDCAP_ROUND) disc(w->o, p, w->r);
	else if (w->cap == PS_ENDCAP_SQUARE) segment(w, p, (vec){ p.x + d.x * w->r, p.y + d.y * w->r }, d);
}

/* one figure of n points, no two equal ones side by side */
static void figure(const struct wide *w, const vec *p, int n, BOOL closed)
{
	if (n < 2) {
		if (n == 1) {
			if (w->cap == PS_ENDCAP_ROUND) disc(w->o, p[0], w->r);
			else if (w->cap == PS_ENDCAP_SQUARE) { vec d = { 1, 0 }; segment(w, (vec){ p[0].x - w->r, p[0].y }, (vec){ p[0].x + w->r, p[0].y }, d); }
		}
		return;
	}
	vec first = { 0, 0 }, before = { 0, 0 };
	int segs = closed ? n : n - 1;
	for (int i = 0; i < segs; i++) {
		vec a = p[i], b = p[(i + 1) % n], d = { b.x - a.x, b.y - a.y };
		double len = m_sqrt(d.x * d.x + d.y * d.y);
		d.x /= len; d.y /= len;
		segment(w, a, b, d);
		if (i) join(w, a, before, d); else first = d;
		before = d;
	}
	if (closed) join(w, p[0], before, first);
	else { cap(w, p[0], (vec){ -first.x, -first.y }); cap(w, p[n - 1], before); }
}

/* cut a figure into dashes */
static void dashed(const struct wide *w, const vec *p, int n, BOOL closed, const double *len, int nlen)
{
	vec *q = mem_raw((n + 2) * sizeof *q);
	int k = 0, di = 0, segs = closed ? n : n - 1;
	double left = len[0];
	BOOL on = TRUE;
	if (!q || n < 2) { mem_put(q); return; }
	q[k++] = p[0];
	for (int i = 0; i < segs; i++) {
		vec a = p[i], b = p[(i + 1) % n];
		double dx = b.x - a.x, dy = b.y - a.y, l = m_sqrt(dx * dx + dy * dy), at = 0;
		while (l - at > left) {
			at += left;
			vec c = { a.x + dx * at / l, a.y + dy * at / l };
			if (on) { if (k < n + 2) q[k++] = c; figure(w, q, k, FALSE); }
			k = 0;
			q[k++] = c;
			on = !on;
			di = (di + 1) % nlen;
			left = max(len[di], 1);
		}
		left -= l - at;
		if (k < n + 2 && l - at > 1e-6) q[k++] = b;
	}
	if (on) figure(w, q, k, FALSE);
	mem_put(q);
}

double pen_width(const struct dc *dc, const struct pen *p)
{
	if (p->ext && (p->style & PS_TYPE_MASK) == PS_COSMETIC) return 1;
	if (p->width <= 0) return 1;
	double a = dc->l2d.eM11, b = dc->l2d.eM12, c = dc->l2d.eM21, d = dc->l2d.eM22, s = m_sqrt(m_abs(a * d - b * c));
	double w = p->width * s;
	return w < 1 ? 1 : w;
}

/* the dashes of a pen; TRUE = solid. Units: pixels for thin lines, line widths otherwise */
static int pen_dash(const struct pen *p, BOOL thin, const DWORD **len)
{
	static const DWORD t[5][6] = { { 18, 6 }, { 3, 3 }, { 9, 6, 3, 6 }, { 9, 3, 3, 3, 3, 3 }, { 1, 1 } };
	static const DWORD w[4][6] = { { 3, 1 }, { 1, 1 }, { 3, 1, 1, 1 }, { 3, 1, 1, 1, 1, 1 } };
	static const int n[5] = { 2, 2, 4, 6, 2 };
	int s = p->style & PS_STYLE_MASK;
	if (s == PS_USERSTYLE) { *len = p->dash; return p->ndash; }
	if (s == PS_ALTERNATE && thin) { *len = t[4]; return 2; }
	if (s < PS_DASH || s > PS_DASHDOTDOT) return 0;
	if (!thin && !p->ext) return 0;         /* wide CreatePen pens are always solid */
	*len = thin ? t[s - PS_DASH] : w[s - PS_DASH];
	return n[s - PS_DASH];
}

void path_widen(struct dc *dc, const struct path *f, struct poly *o)
{
	const struct pen *p = ob_get(dc->s.pen, 0);
	double w = pen_width(dc, p), scale = p->width > 0 ? w / p->width : 1;
	struct wide wd = { o, w * 8, PS_ENDCAP_ROUND, PS_JOIN_ROUND, dc->s.miter };
	if (p->ext) { wd.cap = p->style & PS_ENDCAP_MASK; wd.join = p->style & PS_JOIN_MASK; }
	const DWORD *dl = NULL;
	double len[16];
	int nd = pen_dash(p, FALSE, &dl);
	nd = min(nd, 16);
	for (int i = 0; i < nd; i++) len[i] = dl[i] * 16 * ((p->style & PS_STYLE_MASK) == PS_USERSTYLE ? scale : w);
	vec *v = mem_raw((f->n + 1) * sizeof *v);
	for (int i = 0; v && i < f->n;) {
		int k = 0, j = i;
		BOOL closed = FALSE;
		do {
			vec q = { f->pt[j].x, f->pt[j].y };
			if (!k || v[k - 1].x != q.x || v[k - 1].y != q.y) v[k++] = q;
			closed = f->type[j] & PT_CLOSEFIGURE;
			j++;
		} while (j < f->n && (f->type[j] & ~PT_CLOSEFIGURE) != PT_MOVETO);
		if (closed && k > 1 && v[0].x == v[k - 1].x && v[0].y == v[k - 1].y) k--;
		if (j - i > 1) { if (nd) dashed(&wd, v, k, closed, len, nd); else figure(&wd, v, k, closed); }
		i = j;
	}
	mem_put(v);
}

/* ---- the selected pen along a flat path --------------------------------------------------------------------------- */

static void pen_ink(struct dc *dc, const struct pen *p, struct ink *k)
{
	COLORREF c = p->g.stock && dc->s.pen == GetStockObject(DC_PEN) ? dc->s.dcpen : p->lp.lopnColor;
	if (p->ext && (p->brush.lbStyle == BS_HATCHED || p->brush.lbStyle == BS_PATTERN || p->brush.lbStyle == BS_DIBPATTERN || p->brush.lbStyle == BS_DIBPATTERNPT)) {
		HBRUSH b = p->brush.lbStyle == BS_PATTERN ? CreatePatternBrush((HBITMAP)p->brush.lbHatch) : p->brush.lbStyle == BS_HATCHED ? CreateHatchBrush((int)p->brush.lbHatch, p->brush.lbColor) : NULL;
		if (b) { brush_ink(dc, b, k); DeleteObject(b); return; }
	}
	ink_solid(k, dc->surf, c);
}

void stroke(struct dc *dc, const POINT *pt, const BYTE *type, int n)
{
	const struct pen *p = ob_get(dc->s.pen, 0);
	struct surf *s;
	if (!p || (p->style & PS_STYLE_MASK) == PS_NULL || !(s = dc_begin(dc))) return;
	const struct rgn *clip = dc_clip(dc);
	double w = pen_width(dc, p);
	int rop = rop2_to_3(dc->s.rop2);
	if (w < 1.5) {
		struct thin t = { .s = s, .clip = clip, .rop = rop, .box = { INT_MAX, INT_MAX, INT_MIN, INT_MIN } };
		const DWORD *len = NULL;
		int nd = pen_dash(p, TRUE, &len);
		pen_ink(dc, p, &t.pen);
		if (!t.pen.solid) t.pen.px = t.pen.pat ? t.pen.pat[0] : 0;
		dash_start(&t.dash, len, nd);
		t.hasgap = nd && dc->s.bkmode == OPAQUE && !p->ext;
		if (t.hasgap) ink_solid(&t.gap, s, dc->s.back);
		POINT a = { 0, 0 }, first = { 0, 0 };
		for (int i = 0; i < n; i++) {
			POINT q = { FXROUND(pt[i].x) + dc->o.x, FXROUND(pt[i].y) + dc->o.y };
			if ((type[i] & ~PT_CLOSEFIGURE) == PT_MOVETO) { first = q; dash_start(&t.dash, len, nd); }
			else thin_line(&t, a.x, a.y, q.x, q.y);
			a = q;
			if (type[i] & PT_CLOSEFIGURE) { thin_line(&t, a.x, a.y, first.x, first.y); a = first; }
		}
		ink_done(&t.pen);
		dc_end(dc, t.box.left < t.box.right ? &t.box : NULL);
		return;
	}
	struct path f = { .pt = (POINT *)pt, .type = (BYTE *)type, .n = n };
	struct poly o = { 0 };
	struct ink k;
	RECT box = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
	path_widen(dc, &f, &o);
	pen_ink(dc, p, &k);
	poly_fill(s, dc->o, &o, WINDING, &k, rop, clip, &box);
	ink_done(&k);
	poly_done(&o);
	dc_end(dc, box.left < box.right ? &box : NULL);
}
