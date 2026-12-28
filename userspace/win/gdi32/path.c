/* SPDX-License-Identifier: EUPL-1.2 */
/* path.c: paths, and every call that draws lines, curves and closed shapes */
#include "gdi.h"

#define PI 3.14159265358979323846

/* ---- building --------------------------------------------------------------------------- */

void path_add(struct path *p, int type, POINT q)
{
	if (p->n == p->cap) {
		int cap = p->cap ? p->cap * 2 : 64;
		POINT *a = mem_grow(p->pt, cap * sizeof *a);
		if (a) p->pt = a;
		BYTE *b = mem_grow(p->type, cap);
		if (b) p->type = b;
		if (!a || !b) return;
		p->cap = cap;
	}
	p->pt[p->n] = q;
	p->type[p->n++] = type;
}

void path_clear(struct path *p) { mem_put(p->pt); mem_put(p->type); memset(p, 0, sizeof *p); }

static inline void path_close(struct path *p) { if (p->n) p->type[p->n - 1] |= PT_CLOSEFIGURE; }

/* a curve as lines, the first point is already there */
void bezier(struct path *o, POINT a, POINT b, POINT c, POINT d)
{
	/* the second differences bound the distance from the straight line: n^2 = 6 * |dd| / (8 * tolerance), tolerance 1/8 pixel */
	double x1 = m_abs(a.x - 2.0 * b.x + c.x), y1 = m_abs(a.y - 2.0 * b.y + c.y), x2 = m_abs(b.x - 2.0 * c.x + d.x), y2 = m_abs(b.y - 2.0 * c.y + d.y);
	double dd = max(max(x1, x2), max(y1, y2));
	int n = m_ceil(m_sqrt(dd * 6 / 16));
	n = max(1, min(n, 500));
	for (int i = 1; i < n; i++) {
		double t = (double)i / n, u = 1 - t, k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
		path_add(o, PT_LINETO, (POINT){ m_round(k0 * a.x + k1 * b.x + k2 * c.x + k3 * d.x), m_round(k0 * a.y + k1 * b.y + k2 * c.y + k3 * d.y) });
	}
	path_add(o, PT_LINETO, d);
}

void flatten(const struct path *p, struct path *o)
{
	POINT cur = { 0, 0 };
	for (int i = 0; i < p->n; i++) {
		int t = p->type[i] & ~PT_CLOSEFIGURE;
		if (t == PT_BEZIERTO && i + 2 < p->n) {
			bezier(o, cur, p->pt[i], p->pt[i + 1], p->pt[i + 2]);
			i += 2;
			if (p->type[i] & PT_CLOSEFIGURE) path_close(o);
		} else path_add(o, p->type[i], p->pt[i]);
		cur = p->pt[i];
	}
}

void path_poly(const struct path *f, struct poly *o)
{
	for (int i = 0; i < f->n; i++) {
		if (i && (f->type[i] & ~PT_CLOSEFIGURE) == PT_MOVETO) poly_end(o);
		poly_add(o, f->pt[i].x, f->pt[i].y);
	}
	poly_end(o);
}

void path_paint(struct dc *dc, const struct path *p, BOOL fill, BOOL line)
{
	struct path f = { 0 };
	flatten(p, &f);
	if (fill) {
		struct surf *s = dc_begin(dc);
		if (s) {
			struct poly o = { 0 };
			struct ink k;
			RECT box = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
			dc_ink(dc, &k);
			if (!k.none) { path_poly(&f, &o); poly_fill(s, dc->o, &o, dc->s.polyfill, &k, rop2_to_3(dc->s.rop2), dc_clip(dc), &box); poly_done(&o); }
			ink_done(&k);
			dc_end(dc, box.left < box.right ? &box : NULL);
		}
	}
	if (line) stroke(dc, f.pt, f.type, f.n);
	path_clear(&f);
}

/* where a new part of the open path begins: the current position when the last call moved it */
static void path_start(struct dc *dc)
{
	struct path *p = &dc->path;
	if (p->n && !p->newfig && !(p->type[p->n - 1] & PT_CLOSEFIGURE)) return;
	POINT q;
	lp2fix(dc, &dc->s.cur, &q, 1);
	path_add(p, PT_MOVETO, q);
	p->newfig = FALSE;
}

/* either into the open path or drawn at once */
static BOOL finish(struct dc *dc, struct path *p, BOOL fill, BOOL line)
{
	if (p == &dc->path) return TRUE;
	path_paint(dc, p, fill, line);
	path_clear(p);
	return TRUE;
}
#define TARGET(dc, tmp) (in_path(dc) ? &(dc)->path : &(tmp))

/* ---- arcs ------------------------------------------------------------------------------------ */

/* an ellipse on the device: middle and the two half axes, 28.4 */
struct oval { double cx, cy, ux, uy, vx, vy; BOOL logical; double lcx, lcy, lrx, lry; };

static void oval_of(const struct dc *dc, int l, int t, int r, int b, struct oval *o)
{
	const XFORM *m = &dc->l2d;
	o->logical = m->eM12 != 0 || m->eM21 != 0;
	if (o->logical) {
		o->lcx = (l + r) / 2.0; o->lcy = (t + b) / 2.0; o->lrx = m_abs(r - l) / 2; o->lry = m_abs(b - t) / 2;
		o->cx = (o->lcx * m->eM11 + o->lcy * m->eM21 + m->eDx) * 16; o->cy = (o->lcx * m->eM12 + o->lcy * m->eM22 + m->eDy) * 16;
		o->ux = o->lrx * m->eM11 * 16; o->uy = o->lrx * m->eM12 * 16; o->vx = o->lry * m->eM21 * 16; o->vy = o->lry * m->eM22 * 16;
		return;
	}
	RECT q = lp_rect(dc, l, t, r, b);
	/* the right and lower border do not belong to the box */
	if (dc->s.gmode != GM_ADVANCED) { q.right--; q.bottom--; }
	const struct pen *p = ob_get(dc->s.pen, 0);
	if (p && (p->style & PS_STYLE_MASK) == PS_INSIDEFRAME) { int w = (int)pen_width(dc, p) / 2; InflateRect(&q, -w, -w); }
	o->cx = (q.left + q.right) * 8.0; o->cy = (q.top + q.bottom) * 8.0;
	o->ux = (q.right - q.left) * 8.0; o->uy = 0; o->vx = 0; o->vy = (q.bottom - q.top) * 8.0;
}

static POINT oval_at(const struct oval *o, double a) { double c = m_cos(a), s = m_sin(a); return (POINT){ m_round(o->cx + o->ux * c + o->vx * s), m_round(o->cy + o->uy * c + o->vy * s) }; }

/* from angle a over `sweep`, at most a quarter turn per curve; the starting point is already in the path */
static void oval_arc(struct path *p, const struct oval *o, double a, double sweep)
{
	int n = max(1, m_ceil(m_abs(sweep) / (PI / 2) - 1e-9));
	double st = sweep / n, k = 4.0 / 3 * m_sin(st / 4) / m_cos(st / 4);
	for (int i = 0; i < n; i++, a += st) {
		double c0 = m_cos(a), s0 = m_sin(a), c1 = m_cos(a + st), s1 = m_sin(a + st);
		double x = c0 - k * s0, y = s0 + k * c0;
		path_add(p, PT_BEZIERTO, (POINT){ m_round(o->cx + o->ux * x + o->vx * y), m_round(o->cy + o->uy * x + o->vy * y) });
		x = c1 + k * s1; y = s1 - k * c1;
		path_add(p, PT_BEZIERTO, (POINT){ m_round(o->cx + o->ux * x + o->vx * y), m_round(o->cy + o->uy * x + o->vy * y) });
		path_add(p, PT_BEZIERTO, oval_at(o, a + st));
	}
}

void path_ellipse(struct dc *dc, struct path *p, int l, int t, int r, int b)
{
	struct oval o;
	oval_of(dc, l, t, r, b, &o);
	path_add(p, PT_MOVETO, oval_at(&o, 0));
	oval_arc(p, &o, 0, dc->s.arcdir == AD_CLOCKWISE ? 2 * PI : -2 * PI);
	path_close(p);
}

static double angle_at(const struct dc *dc, const struct oval *o, int x, int y)
{
	if (o->logical) return m_atan2((y - o->lcy) * o->lrx, (x - o->lcx) * o->lry);
	POINT q = { x, y };
	lp2fix(dc, &q, &q, 1);
	return m_atan2((q.y - o->cy) * o->ux, (q.x - o->cx) * o->vy);
}

enum { ARC, ARCTO, CHORD, PIE };

BOOL path_arc(struct dc *dc, struct path *p, int l, int t, int r, int b, int xs, int ys, int xe, int ye, int kind, BOOL clockwise)
{
	struct oval o;
	oval_of(dc, l, t, r, b, &o);
	if ((o.ux == 0 && o.uy == 0) || (o.vx == 0 && o.vy == 0)) return FALSE;
	double a = angle_at(dc, &o, xs, ys), e = angle_at(dc, &o, xe, ye), sweep = e - a;
	/* y grows downwards: a growing angle turns clockwise */
	if (clockwise) { if (sweep <= 1e-9) sweep += 2 * PI; } else if (sweep >= -1e-9) sweep -= 2 * PI;
	POINT q = oval_at(&o, a);
	path_add(p, kind == ARCTO ? PT_LINETO : PT_MOVETO, q);
	oval_arc(p, &o, a, sweep);
	if (kind == PIE) path_add(p, PT_LINETO, (POINT){ m_round(o.cx), m_round(o.cy) });
	if (kind == PIE || kind == CHORD) path_close(p);
	if (kind == ARCTO) { POINT f = p->pt[p->n - 1]; f.x = FXROUND(f.x); f.y = FXROUND(f.y); dp2lp(dc, &f, 1); dc->s.cur = f; }
	return TRUE;
}

static BOOL arc(HDC hdc, DWORD rec, int kind, int l, int t, int r, int b, int xs, int ys, int xe, int ye)
{
	struct dc *dc = dc_get(hdc);
	struct path tmp = { 0 }, *p;
	if (!dc) return FALSE;
	REC(dc, emf_arc(dc, rec, l, t, r, b, xs, ys, xe, ye));
	p = TARGET(dc, tmp);
	if (kind == ARCTO) { if (p == &tmp) { POINT q; lp2fix(dc, &dc->s.cur, &q, 1); path_add(p, PT_MOVETO, q); } else path_start(dc); }
	path_arc(dc, p, l, t, r, b, xs, ys, xe, ye, kind, dc->s.arcdir == AD_CLOCKWISE);
	return finish(dc, p, kind >= CHORD, TRUE);
}
EXPORT WINBOOL WINAPI Arc(HDC h, int l, int t, int r, int b, int xs, int ys, int xe, int ye) { return arc(h, EMR_ARC, ARC, l, t, r, b, xs, ys, xe, ye); }
EXPORT WINBOOL WINAPI ArcTo(HDC h, int l, int t, int r, int b, int xs, int ys, int xe, int ye) { return arc(h, EMR_ARCTO, ARCTO, l, t, r, b, xs, ys, xe, ye); }
EXPORT WINBOOL WINAPI Chord(HDC h, int l, int t, int r, int b, int xs, int ys, int xe, int ye) { return arc(h, EMR_CHORD, CHORD, l, t, r, b, xs, ys, xe, ye); }
EXPORT WINBOOL WINAPI Pie(HDC h, int l, int t, int r, int b, int xs, int ys, int xe, int ye) { return arc(h, EMR_PIE, PIE, l, t, r, b, xs, ys, xe, ye); }

EXPORT WINBOOL WINAPI AngleArc(HDC hdc, int x, int y, DWORD radius, FLOAT start, FLOAT sweep)
{
	struct dc *dc = dc_get(hdc);
	struct path tmp = { 0 }, *p;
	struct oval o;
	if (!dc) return FALSE;
	const XFORM *m = &dc->l2d;
	double a = start * PI / 180, s = sweep * PI / 180, e = a + s;
	POINT end = { m_round(x + (double)radius * m_cos(e)), m_round(y - (double)radius * m_sin(e)) };
	if (dc->emf) {
		/* as a line and an arc */
		int d = s < 0 ? AD_CLOCKWISE : AD_COUNTERCLOCKWISE, old = SetArcDirection(hdc, d), R = (int)radius;
		if (sweep) ArcTo(hdc, x - R, y - R, x + R, y + R, m_round(x + R * m_cos(a)), m_round(y - R * m_sin(a)), end.x, end.y);
		SetArcDirection(hdc, old);
		return TRUE;
	}
	o.cx = (x * m->eM11 + y * m->eM21 + m->eDx) * 16; o.cy = (x * m->eM12 + y * m->eM22 + m->eDy) * 16;
	o.ux = radius * (double)m->eM11 * 16; o.uy = radius * (double)m->eM12 * 16; o.vx = radius * (double)m->eM21 * 16; o.vy = radius * (double)m->eM22 * 16;
	p = TARGET(dc, tmp);
	if (p == &tmp) { POINT q; lp2fix(dc, &dc->s.cur, &q, 1); path_add(p, PT_MOVETO, q); } else path_start(dc);
	path_add(p, PT_LINETO, oval_at(&o, -a));
	if (s != 0) oval_arc(p, &o, -a, -s);
	dc->s.cur = end;
	return finish(dc, p, FALSE, TRUE);
}

EXPORT int WINAPI SetArcDirection(HDC hdc, int d)
{
	struct dc *dc = dc_get(hdc);
	if (!dc || (d != AD_CLOCKWISE && d != AD_COUNTERCLOCKWISE)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	int old = dc->s.arcdir;
	if (dc->emf) emf_one(dc, EMR_SETARCDIRECTION, d);
	dc->s.arcdir = d;
	return old;
}
EXPORT int WINAPI GetArcDirection(HDC hdc) { struct dc *dc = dc_get(hdc); return dc ? dc->s.arcdir : 0; }

/* ---- boxes and ellipses --------------------------------------------------------------------------------- */

static BOOL thin_solid(const struct pen *p, double w)
{
	int s = p->style & PS_STYLE_MASK;
	return s == PS_NULL || ((s == PS_SOLID || s == PS_INSIDEFRAME) && (w < 1.5 || !p->ext));
}

/* the rows of the outer shape without those of the inner one with the pen, the inner one with the brush: no pixel is drawn twice */
static void framed(struct dc *dc, const struct pen *p, RECT r, int ew, int eh)
{
	struct surf *s = dc_begin(dc);
	if (!s) return;
	double w = pen_width(dc, p);
	int style = p->style & PS_STYLE_MASK, pw = style == PS_NULL ? 0 : max(1, m_round(w)), rop = rop2_to_3(dc->s.rop2);
	RECT in, out = r;
	if (style == PS_NULL) { out.right--; out.bottom--; }
	else if (style != PS_INSIDEFRAME && pw > 1) { out.left -= pw / 2; out.top -= pw / 2; out.right += (pw - 1) / 2; out.bottom += (pw - 1) / 2; if (ew > 1) { ew += pw - 1; eh += pw - 1; } }
	OffsetRect(&out, dc->o.x, dc->o.y);
	in = out;
	InflateRect(&in, -pw, -pw);
	const struct rgn *clip = dc_clip(dc);
	struct ink k, l;
	COLORREF c = p->g.stock && dc->s.pen == GetStockObject(DC_PEN) ? dc->s.dcpen : p->lp.lopnColor;
	int ow = out.right - out.left, oh = out.bottom - out.top, iw = in.right - in.left, ih = in.bottom - in.top;
	dc_ink(dc, &k);
	ink_solid(&l, s, c);
	if (ow <= 0 || oh <= 0) { ink_done(&k); dc_end(dc, NULL); return; }
	if (ew < 2 || eh < 2) {
		if (pw && (iw <= 0 || ih <= 0)) surf_fill(s, &out, &l, rop, clip);
		else if (pw) {
			RECT e[4] = { { out.left, out.top, out.right, in.top }, { out.left, in.bottom, out.right, out.bottom }, { out.left, in.top, in.left, in.bottom }, { in.right, in.top, out.right, in.bottom } };
			for (int i = 0; i < 4; i++) surf_fill(s, &e[i], &l, rop, clip);
		}
		if (!k.none && iw > 0 && ih > 0) surf_fill(s, &in, &k, rop, clip);
	} else {
		int (*o)[2] = mem_raw((SIZE_T)oh * sizeof *o * 2), (*q)[2] = o + oh;
		if (o) {
			BOOL full = ew >= ow && eh >= oh;
			round_rows(ow, oh, ew, eh, o);
			/* a pen one pixel wide: the border of the shape itself, so that it has no gaps */
			if (pw == 1) for (int y = 0; y < oh; y++) {
				int row = y < oh / 2 ? y - 1 : y + 1, a = row < 0 || row >= oh ? o[y][1] : o[row][0], b = row < 0 || row >= oh ? o[y][0] : o[row][1];
				q[y][0] = min(max(o[y][0] + 1, a), o[y][1]);
				q[y][1] = max(min(o[y][1] - 1, b), q[y][0]);
			} else if (pw) {
				for (int y = 0; y < oh; y++) q[y][0] = q[y][1] = o[y][1];
				if (iw > 0 && ih > 0) {
					round_rows(iw, ih, full ? iw : max(ew - 2 * pw, 0), full ? ih : max(eh - 2 * pw, 0), q + pw);
					for (int y = 0; y < ih; y++) { q[pw + y][0] += pw; q[pw + y][1] += pw; }
				}
			} else memcpy(q, o, (SIZE_T)oh * sizeof *o);
			for (int y = 0; y < oh; y++) {
				if (pw) {
					surf_span(s, out.top + y, out.left + o[y][0], out.left + q[y][0], &l, rop, clip);
					surf_span(s, out.top + y, out.left + max(q[y][1], q[y][0]), out.left + o[y][1], &l, rop, clip);
				}
				if (!k.none && q[y][0] < q[y][1]) surf_span(s, out.top + y, out.left + q[y][0], out.left + q[y][1], &k, rop, clip);
			}
			mem_put(o);
		}
	}
	ink_done(&k);
	dc_end(dc, &out);
}

static BOOL turned(const struct dc *dc) { return dc->l2d.eM12 != 0 || dc->l2d.eM21 != 0; }

EXPORT WINBOOL WINAPI Rectangle(HDC hdc, int l, int t, int r, int b)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	REC(dc, emf_rect(dc, EMR_RECTANGLE, l, t, r, b));
	const struct pen *p = ob_get(dc->s.pen, 0);
	RECT q = lp_rect(dc, l, t, r, b);
	if (q.left == q.right || q.top == q.bottom) return TRUE;
	if (dc->s.gmode == GM_ADVANCED) { q.right++; q.bottom++; }
	if (!in_path(dc) && !turned(dc) && p && thin_solid(p, pen_width(dc, p))) { framed(dc, p, q, 0, 0); return TRUE; }
	struct path tmp = { 0 }, *o = TARGET(dc, tmp);
	POINT c[4] = { { r, t }, { l, t }, { l, b }, { r, b } };
	if (turned(dc)) lp2fix(dc, c, c, 4);
	else {
		q.right--; q.bottom--;
		c[0] = (POINT){ fx(q.right), fx(q.top) }; c[1] = (POINT){ fx(q.left), fx(q.top) }; c[2] = (POINT){ fx(q.left), fx(q.bottom) }; c[3] = (POINT){ fx(q.right), fx(q.bottom) };
	}
	if (dc->s.arcdir == AD_CLOCKWISE) { POINT x = c[1]; c[1] = c[3]; c[3] = x; }
	for (int i = 0; i < 4; i++) path_add(o, i ? PT_LINETO : PT_MOVETO, c[i]);
	path_close(o);
	return finish(dc, o, TRUE, TRUE);
}

EXPORT WINBOOL WINAPI RoundRect(HDC hdc, int l, int t, int r, int b, int ew, int eh)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (!ew || !eh) return Rectangle(hdc, l, t, r, b);
	REC(dc, emf_roundrect(dc, l, t, r, b, ew, eh));
	const struct pen *p = ob_get(dc->s.pen, 0);
	RECT q = lp_rect(dc, l, t, r, b);
	if (q.left == q.right || q.top == q.bottom) return TRUE;
	if (!in_path(dc) && !turned(dc) && p && thin_solid(p, pen_width(dc, p))) {
		int w = m_round(m_abs(ew * dc->l2d.eM11)), h = m_round(m_abs(eh * dc->l2d.eM22));
		framed(dc, p, q, min(w, q.right - q.left), min(h, q.bottom - q.top));
		return TRUE;
	}
	struct path tmp = { 0 }, *o = TARGET(dc, tmp);
	if (l > r) { int x = l; l = r; r = x; }
	if (t > b) { int x = t; t = b; b = x; }
	ew = min(abs(ew), r - l);
	eh = min(abs(eh), b - t);
	/* four quarters, counterclockwise from the upper right one */
	struct oval v[4];
	oval_of(dc, r - ew, t, r, t + eh, &v[0]);
	oval_of(dc, l, t, l + ew, t + eh, &v[1]);
	oval_of(dc, l, b - eh, l + ew, b, &v[2]);
	oval_of(dc, r - ew, b - eh, r, b, &v[3]);
	for (int i = 0; i < 4; i++) { path_add(o, i ? PT_LINETO : PT_MOVETO, oval_at(&v[i], -i * PI / 2)); oval_arc(o, &v[i], -i * PI / 2, -PI / 2); }
	path_close(o);
	return finish(dc, o, TRUE, TRUE);
}

EXPORT WINBOOL WINAPI Ellipse(HDC hdc, int l, int t, int r, int b)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	REC(dc, emf_rect(dc, EMR_ELLIPSE, l, t, r, b));
	const struct pen *p = ob_get(dc->s.pen, 0);
	RECT q = lp_rect(dc, l, t, r, b);
	if (q.left == q.right || q.top == q.bottom) return TRUE;
	if (!in_path(dc) && !turned(dc) && p && thin_solid(p, pen_width(dc, p))) { framed(dc, p, q, q.right - q.left, q.bottom - q.top); return TRUE; }
	struct path tmp = { 0 }, *o = TARGET(dc, tmp);
	path_ellipse(dc, o, l, t, r, b);
	return finish(dc, o, TRUE, TRUE);
}

/* ---- lines -------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI MoveToEx(HDC hdc, int x, int y, LPPOINT old)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (old) *old = dc->s.cur;
	if (dc->emf) emf_two(dc, EMR_MOVETOEX, x, y);
	dc->s.cur = (POINT){ x, y };
	dc->path.newfig = TRUE;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetCurrentPositionEx(HDC hdc, LPPOINT p) { struct dc *dc = dc_get(hdc); if (dc) *p = dc->s.cur; return dc != NULL; }

/* n points as one open or closed figure, `from`: the current position comes first */
static BOOL lines(struct dc *dc, const POINT *pt, int n, BOOL from, BOOL close, BOOL fill)
{
	struct path tmp = { 0 }, *p = TARGET(dc, tmp);
	POINT q;
	if (from) { if (p == &tmp) { lp2fix(dc, &dc->s.cur, &q, 1); path_add(p, PT_MOVETO, q); } else path_start(dc); }
	for (int i = 0; i < n; i++) { lp2fix(dc, &pt[i], &q, 1); path_add(p, i || from ? PT_LINETO : PT_MOVETO, q); }
	if (close) path_close(p);
	return finish(dc, p, fill, TRUE);
}
static BOOL curves(struct dc *dc, const POINT *pt, int n, BOOL from)
{
	struct path tmp = { 0 }, *p = TARGET(dc, tmp);
	POINT q;
	if (from) { if (p == &tmp) { lp2fix(dc, &dc->s.cur, &q, 1); path_add(p, PT_MOVETO, q); } else path_start(dc); }
	for (int i = 0; i < n; i++) { lp2fix(dc, &pt[i], &q, 1); path_add(p, i || from ? PT_BEZIERTO : PT_MOVETO, q); }
	return finish(dc, p, FALSE, TRUE);
}

EXPORT WINBOOL WINAPI LineTo(HDC hdc, int x, int y)
{
	struct dc *dc = dc_get(hdc);
	POINT q = { x, y };
	if (!dc) return FALSE;
	if (dc->emf) emf_two(dc, EMR_LINETO, x, y);
	else lines(dc, &q, 1, TRUE, FALSE, FALSE);
	dc->s.cur = q;
	return TRUE;
}
EXPORT WINBOOL WINAPI Polyline(HDC hdc, const POINT *pt, int n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (n < 2) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_poly(dc, EMR_POLYLINE, pt, n));
	return lines(dc, pt, n, FALSE, FALSE, FALSE);
}
EXPORT WINBOOL WINAPI PolylineTo(HDC hdc, const POINT *pt, DWORD n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc || !n) return dc != NULL;
	if (dc->emf) emf_poly(dc, EMR_POLYLINETO, pt, n); else lines(dc, pt, n, TRUE, FALSE, FALSE);
	dc->s.cur = pt[n - 1];
	return TRUE;
}
EXPORT WINBOOL WINAPI PolyPolyline(HDC hdc, const POINT *pt, const DWORD *cnt, DWORD n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	for (DWORD i = 0; i < n; i++) if (cnt[i] < 2) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_polypoly(dc, EMR_POLYPOLYLINE, pt, (const INT *)cnt, n));
	for (DWORD i = 0; i < n; pt += cnt[i++]) lines(dc, pt, cnt[i], FALSE, FALSE, FALSE);
	return TRUE;
}
EXPORT WINBOOL WINAPI PolyBezier(HDC hdc, const POINT *pt, DWORD n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (n < 4 || n % 3 != 1) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_poly(dc, EMR_POLYBEZIER, pt, n));
	return curves(dc, pt, n, FALSE);
}
EXPORT WINBOOL WINAPI PolyBezierTo(HDC hdc, const POINT *pt, DWORD n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (!n || n % 3) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	if (dc->emf) emf_poly(dc, EMR_POLYBEZIERTO, pt, n); else curves(dc, pt, n, TRUE);
	dc->s.cur = pt[n - 1];
	return TRUE;
}
EXPORT WINBOOL WINAPI PolyDraw(HDC hdc, const POINT *pt, const BYTE *t, int n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	for (int i = 0; i < n; i++) {
		int k = t[i] & ~PT_CLOSEFIGURE;
		if (k == PT_BEZIERTO) { if (i + 2 >= n || t[i + 1] != PT_BEZIERTO || (t[i + 2] & ~PT_CLOSEFIGURE) != PT_BEZIERTO) return FALSE; i += 2; }
		else if (k != PT_MOVETO && k != PT_LINETO) return FALSE;
	}
	REC(dc, emf_polydraw(dc, pt, t, n));
	struct path tmp = { 0 }, *p = TARGET(dc, tmp);
	POINT q;
	if (n && t[0] != PT_MOVETO) { if (p == &tmp) { lp2fix(dc, &dc->s.cur, &q, 1); path_add(p, PT_MOVETO, q); } else path_start(dc); }
	for (int i = 0; i < n; i++) { lp2fix(dc, &pt[i], &q, 1); path_add(p, t[i], q); }
	if (n) dc->s.cur = pt[n - 1];
	return finish(dc, p, FALSE, TRUE);
}

EXPORT WINBOOL WINAPI Polygon(HDC hdc, const POINT *pt, int n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (n < 2) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_poly(dc, EMR_POLYGON, pt, n));
	return lines(dc, pt, n, FALSE, TRUE, TRUE);
}
EXPORT WINBOOL WINAPI PolyPolygon(HDC hdc, const POINT *pt, const INT *cnt, int n)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	for (int i = 0; i < n; i++) if (cnt[i] < 2) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_polypoly(dc, EMR_POLYPOLYGON, pt, cnt, n));
	struct path tmp = { 0 }, *p = TARGET(dc, tmp);
	for (int i = 0; i < n; i++) {
		for (int k = 0; k < cnt[i]; k++, pt++) { POINT q; lp2fix(dc, pt, &q, 1); path_add(p, k ? PT_LINETO : PT_MOVETO, q); }
		path_close(p);
	}
	return finish(dc, p, TRUE, TRUE);
}

EXPORT WINBOOL WINAPI LineDDA(int x0, int y0, int x1, int y1, LINEDDAPROC fn, LPARAM lp)
{
	int dx = abs(x1 - x0), dy = abs(y1 - y0), sx = x1 < x0 ? -1 : 1, sy = y1 < y0 ? -1 : 1;
	if (dx >= dy) { int e = 2 * dy - dx; for (int i = 0; i < dx; i++, x0 += sx) { fn(x0, y0, lp); if (e >= 0) { y0 += sy; e -= 2 * dx; } e += 2 * dy; } }
	else { int e = 2 * dx - dy; for (int i = 0; i < dy; i++, y0 += sy) { fn(x0, y0, lp); if (e >= 0) { x0 += sx; e -= 2 * dy; } e += 2 * dx; } }
	return TRUE;
}

/* ---- regions as shapes --------------------------------------------------------------------------------------------- */

static BOOL region_paint(struct dc *dc, const struct rgn *g, HBRUSH b, int rop)
{
	struct surf *s = dc_begin(dc);
	if (!s) return TRUE;
	struct ink k;
	RECT box = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
	const struct rgn *clip = dc_clip(dc);
	if (b) brush_ink(dc, b, &k); else k = (struct ink){ .solid = TRUE };
	const RECT *r = rgn_rects(g);
	for (int i = 0; i < g->n; i++) {
		RECT q = lp_rect(dc, r[i].left, r[i].top, r[i].right, r[i].bottom);
		OffsetRect(&q, dc->o.x, dc->o.y);
		surf_fill(s, &q, &k, rop, clip);
		box.left = min(box.left, q.left); box.right = max(box.right, q.right); box.top = min(box.top, q.top); box.bottom = max(box.bottom, q.bottom);
	}
	ink_done(&k);
	dc_end(dc, g->n ? &box : NULL);
	return TRUE;
}

EXPORT WINBOOL WINAPI FillRgn(HDC hdc, HRGN hr, HBRUSH hb)
{
	struct dc *dc = dc_get(hdc);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g || !ob_get(hb, OBJ_BRUSH)) return FALSE;
	REC(dc, emf_region(dc, EMR_FILLRGN, hr, 0, hb, 0, 0));
	return region_paint(dc, g, hb, rop2_to_3(dc->s.rop2));
}
EXPORT WINBOOL WINAPI PaintRgn(HDC hdc, HRGN hr)
{
	struct dc *dc = dc_get(hdc);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g) return FALSE;
	REC(dc, emf_region(dc, EMR_PAINTRGN, hr, 0, NULL, 0, 0));
	return region_paint(dc, g, dc->s.brush, rop2_to_3(dc->s.rop2));
}
EXPORT WINBOOL WINAPI InvertRgn(HDC hdc, HRGN hr)
{
	struct dc *dc = dc_get(hdc);
	struct rgn *g = ob_get(hr, OBJ_REGION);
	if (!dc || !g) return FALSE;
	REC(dc, emf_region(dc, EMR_INVERTRGN, hr, 0, NULL, 0, 0));
	return region_paint(dc, g, NULL, 0x55);
}
EXPORT WINBOOL WINAPI FrameRgn(HDC hdc, HRGN hr, HBRUSH hb, int w, int h)
{
	struct dc *dc = dc_get(hdc);
	struct rgn *g = ob_get(hr, OBJ_REGION), in, t;
	if (!dc || !g || !ob_get(hb, OBJ_BRUSH)) return FALSE;
	REC(dc, emf_region(dc, EMR_FRAMERGN, hr, 0, hb, w, h));
	/* the inside: pixels whose neighbours at the given distance are all in the region */
	rgn_init(&in);
	rgn_init(&t);
	rgn_copy(&in, g);
	const int d[4][2] = { { w, 0 }, { -w, 0 }, { 0, h }, { 0, -h } };
	for (int i = 0; i < 4; i++) { rgn_copy(&t, g); rgn_offset(&t, d[i][0], d[i][1]); rgn_op(&in, &in, &t, RGN_AND); }
	rgn_op(&t, g, &in, RGN_DIFF);
	region_paint(dc, &t, hb, rop2_to_3(dc->s.rop2));
	rgn_done(&in);
	rgn_done(&t);
	return TRUE;
}

/* ---- flood fill ----------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI ExtFloodFill(HDC hdc, int x, int y, COLORREF c, UINT mode)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	REC(dc, emf_flood(dc, x, y, c, mode));
	POINT p = { x, y };
	lp2dp(dc, &p, 1);
	struct surf *s = dc_begin(dc);
	if (!s) return FALSE;
	p.x += dc->o.x;
	p.y += dc->o.y;
	const struct rgn *clip = dc_clip(dc);
	RECT in = { 0, 0, s->w, s->h };
	if (clip) { if (!clip->n || !rect_and(&in, &in, &clip->box)) { dc_end(dc, NULL); return FALSE; } }
	int w = in.right - in.left, h = in.bottom - in.top;
	uint32_t key = px_raw(s, c), msk = s->bpp == 32 ? 0xffffff : ~0u;
	BOOL ok = FALSE;
	RECT box = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
	/* per pixel: 1 = may be filled, 2 = done */
	uint8_t *m = w > 0 && h > 0 ? mem_get((SIZE_T)w * h) : NULL;
	uint32_t *row = mem_raw((SIZE_T)max(w, 1) * 4);
	POINT *st = mem_raw(((SIZE_T)h * 4 + 1024) * sizeof *st);
	SIZE_T n = 0, cap = (SIZE_T)h * 4 + 1024;
	if (m && row && st && p.x >= in.left && p.y >= in.top && p.x < in.right && p.y < in.bottom) {
		for (int r = 0; r < h; r++) {
			row_get(s, in.left, in.top + r, w, row);
			for (int i = 0; i < w; i++) m[(SIZE_T)r * w + i] = ((row[i] & msk) == (key & msk)) == (mode == FLOODFILLSURFACE);
			if (clip && clip->n > 1) for (int i = 0; i < w; i++) if (!rgn_has(clip, in.left + i, in.top + r)) m[(SIZE_T)r * w + i] = 0;
		}
		struct ink k;
		dc_ink(dc, &k);
		if (m[(SIZE_T)(p.y - in.top) * w + p.x - in.left]) st[n++] = (POINT){ p.x - in.left, p.y - in.top };
		while (n) {
			POINT q = st[--n];
			uint8_t *r = m + (SIZE_T)q.y * w;
			if (r[q.x] != 1) continue;
			int l = q.x, e = q.x + 1;
			while (l > 0 && r[l - 1] == 1) l--;
			while (e < w && r[e] == 1) e++;
			memset(r + l, 2, e - l);
			ok = TRUE;
			surf_span(s, in.top + q.y, in.left + l, in.left + e, &k, rop2_to_3(dc->s.rop2), NULL);
			box.left = min(box.left, in.left + l); box.right = max(box.right, in.left + e); box.top = min(box.top, in.top + q.y); box.bottom = max(box.bottom, in.top + q.y + 1);
			for (int d = -1; d <= 1; d += 2) {
				if (q.y + d < 0 || q.y + d >= h) continue;
				const uint8_t *o = m + (SIZE_T)(q.y + d) * w;
				for (int i = l; i < e; i++) if (o[i] == 1 && (i == l || o[i - 1] != 1)) {
					if (n == cap) { POINT *g = mem_grow(st, cap * 2 * sizeof *g); if (!g) break; st = g; cap *= 2; }
					st[n++] = (POINT){ i, q.y + d };
				}
			}
		}
		ink_done(&k);
	}
	mem_put(m);
	mem_put(row);
	mem_put(st);
	dc_end(dc, ok ? &box : NULL);
	return ok;
}
EXPORT WINBOOL WINAPI FloodFill(HDC hdc, int x, int y, COLORREF c) { return ExtFloodFill(hdc, x, y, c, FLOODFILLBORDER); }

/* ---- path calls -------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI BeginPath(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (dc->emf) emf_none(dc, EMR_BEGINPATH);
	path_clear(&dc->path);
	dc->path.open = dc->path.newfig = TRUE;
	return TRUE;
}
EXPORT WINBOOL WINAPI EndPath(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (!dc->path.open) { SetLastError(ERROR_CAN_NOT_COMPLETE); return FALSE; }
	if (dc->emf) emf_none(dc, EMR_ENDPATH);
	dc->path.open = FALSE;
	dc->path.closed = TRUE;
	return TRUE;
}
EXPORT WINBOOL WINAPI AbortPath(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (dc->emf) emf_none(dc, EMR_ABORTPATH);
	path_clear(&dc->path);
	return TRUE;
}
EXPORT WINBOOL WINAPI CloseFigure(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return FALSE;
	if (!dc->path.open) { SetLastError(ERROR_CAN_NOT_COMPLETE); return FALSE; }
	if (dc->emf) emf_none(dc, EMR_CLOSEFIGURE);
	path_close(&dc->path);
	return TRUE;
}

static struct dc *with_path(HDC hdc)
{
	struct dc *dc = dc_get(hdc);
	if (dc && !dc->path.closed) { SetLastError(ERROR_CAN_NOT_COMPLETE); return NULL; }
	return dc;
}
static BOOL paint_path(HDC hdc, DWORD rec, BOOL fill, BOOL line)
{
	struct dc *dc = with_path(hdc);
	if (!dc) return FALSE;
	if (dc->emf) emf_none(dc, rec);
	else {
		if (fill && !line) for (int i = 0; i < dc->path.n; i++) if (i + 1 == dc->path.n || (dc->path.type[i + 1] & ~PT_CLOSEFIGURE) == PT_MOVETO) dc->path.type[i] |= PT_CLOSEFIGURE;
		path_paint(dc, &dc->path, fill, line);
	}
	path_clear(&dc->path);
	return TRUE;
}
EXPORT WINBOOL WINAPI StrokePath(HDC hdc) { return paint_path(hdc, EMR_STROKEPATH, FALSE, TRUE); }
EXPORT WINBOOL WINAPI FillPath(HDC hdc) { return paint_path(hdc, EMR_FILLPATH, TRUE, FALSE); }
EXPORT WINBOOL WINAPI StrokeAndFillPath(HDC hdc) { return paint_path(hdc, EMR_STROKEANDFILLPATH, TRUE, TRUE); }

EXPORT WINBOOL WINAPI FlattenPath(HDC hdc)
{
	struct dc *dc = with_path(hdc);
	struct path f = { 0 };
	if (!dc) return FALSE;
	if (dc->emf) emf_none(dc, EMR_FLATTENPATH);
	flatten(&dc->path, &f);
	path_clear(&dc->path);
	dc->path = f;
	dc->path.closed = TRUE;
	return TRUE;
}
EXPORT WINBOOL WINAPI WidenPath(HDC hdc)
{
	struct dc *dc = with_path(hdc);
	struct path f = { 0 }, w = { 0 };
	struct poly o = { 0 };
	if (!dc) return FALSE;
	const struct pen *p = ob_get(dc->s.pen, 0);
	if (!p || ((p->style & PS_TYPE_MASK) != PS_GEOMETRIC && p->width <= 1)) { SetLastError(ERROR_CAN_NOT_COMPLETE); return FALSE; }
	if (dc->emf) emf_none(dc, EMR_WIDENPATH);
	flatten(&dc->path, &f);
	path_widen(dc, &f, &o);
	const POINT *q = o.pt;
	for (int i = 0; i < o.ncnt; i++) { for (int k = 0; k < o.cnt[i]; k++) path_add(&w, k ? PT_LINETO : PT_MOVETO, *q++); path_close(&w); }
	poly_done(&o);
	path_clear(&f);
	path_clear(&dc->path);
	dc->path = w;
	dc->path.closed = TRUE;
	return TRUE;
}

static BOOL path_region(struct dc *dc, struct rgn *g)
{
	struct path f = { 0 };
	struct poly o = { 0 };
	flatten(&dc->path, &f);
	path_poly(&f, &o);
	BOOL ok = poly_region(g, &o, dc->s.polyfill);
	poly_done(&o);
	path_clear(&f);
	path_clear(&dc->path);
	return ok;
}
EXPORT HRGN WINAPI PathToRegion(HDC hdc)
{
	struct dc *dc = with_path(hdc);
	if (!dc) return NULL;
	HRGN h = CreateRectRgn(0, 0, 0, 0);
	if (h) path_region(dc, ob_get(h, OBJ_REGION));
	return h;
}
EXPORT WINBOOL WINAPI SelectClipPath(HDC hdc, int mode)
{
	struct dc *dc = with_path(hdc);
	if (!dc) return FALSE;
	if (dc->emf) { emf_one(dc, EMR_SELECTCLIPPATH, mode); path_clear(&dc->path); return TRUE; }
	HRGN h = PathToRegion(hdc);
	BOOL ok = ExtSelectClipRgn(hdc, h, mode) != ERROR;
	DeleteObject(h);
	return ok;
}
EXPORT int WINAPI GetPath(HDC hdc, LPPOINT pt, LPBYTE t, int n)
{
	struct dc *dc = with_path(hdc);
	if (!dc) return -1;
	if (!n) return dc->path.n;
	if (n < dc->path.n) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
	for (int i = 0; i < dc->path.n; i++) {
		double x = dc->path.pt[i].x / 16.0, y = dc->path.pt[i].y / 16.0;
		pt[i] = (POINT){ m_round(x * dc->d2l.eM11 + y * dc->d2l.eM21 + dc->d2l.eDx), m_round(x * dc->d2l.eM12 + y * dc->d2l.eM22 + dc->d2l.eDy) };
		t[i] = dc->path.type[i];
	}
	return dc->path.n;
}
