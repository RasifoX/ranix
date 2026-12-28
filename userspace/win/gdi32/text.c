/* SPDX-License-Identifier: EUPL-1.2 */
/* text.c: measuring and drawing text, outlines of glyphs */
#include "gdi.h"

/* ---- places of the glyphs ------------------------------------------------------------------ */

static BOOL high(WCHAR c) { return (c & 0xfc00) == 0xd800; }
static BOOL low(WCHAR c) { return (c & 0xfc00) == 0xdc00; }

/* the glyph of character i; *used = how many units it takes */
static uint32_t gid_at(struct rfont *r, UINT opt, const WCHAR *s, UINT n, UINT i, UINT *used)
{
	*used = 1;
	if (opt & ETO_GLYPH_INDEX) return s[i];
	if (high(s[i]) && i + 1 < n && low(s[i + 1])) { *used = 2; return font_gid(r, 0x10000 + ((uint32_t)(s[i] & 0x3ff) << 10 | (s[i + 1] & 0x3ff)), TRUE); }
	return font_gid(r, s[i], TRUE);
}

/* how far a glyph moves the pen along the line, in 1/64 device pixels */
static int along(const struct rfont *r, const struct glyph *g)
{
	if (!r->turned) return g->adv * 64;
	return m_round(m_sqrt((double)g->advx * g->advx + (double)g->advy * g->advy));
}

/*
 * at[i]: where unit i begins on the line, 1/64 pixels; at[n] = the end. gl[i] (if wanted) its glyph,
 * NULL for the second half of a pair. SetTextJustification and SetTextCharacterExtra are counted in.
 */
static void place(struct dc *dc, struct rfont *r, UINT opt, const WCHAR *s, UINT n, const INT *dx, struct glyph **gl, int *at)
{
	int64_t sum = 0;
	int pos = 0, step = opt & ETO_PDY ? 2 : 1, extra = dx ? 0 : m_round(dc->s.extra * r->xs * 64);
	WCHAR brk = r->lf.lfCharSet == SYMBOL_CHARSET ? 0xffff : ' ';
	UINT used;
	for (UINT i = 0; i < n; i += used) {
		used = 1;
		at[i] = pos;
		if (!gl && !r->turned && !(opt & ETO_GLYPH_INDEX) && !high(s[i])) { if (!dx) pos += font_adv(r, s[i]) * 64; }
		else {
			struct glyph *g = font_glyph(r, gid_at(r, opt, s, n, i, &used), gl != NULL);
			if (gl) { gl[i] = g; if (used == 2) gl[i + 1] = NULL; }
			if (!dx && g) pos += along(r, g);
			if (used == 2) at[i + 1] = pos;
		}
		if (dx) {
			sum += dx[i * step];
			if (used == 2) sum += dx[(i + 1) * step];
			pos = m_round(sum * r->xs * 64);
		} else {
			pos += extra;
			if (dc->s.nbrk && s[i] == brk && !(opt & ETO_GLYPH_INDEX)) pos += m_round((double)dc->s.brk / dc->s.nbrk * r->xs * 64);
		}
	}
	at[n] = pos;
}

static int logical(double px64, double scale) { return m_round(px64 / 64 / scale); }

/* room for short texts on the stack */
#define SCRATCH(type, name, n) type name##_s[256]; __typeof__(&name##_s[0]) name##_h = (n) > 256 ? mem_raw((SIZE_T)(n) * sizeof(type)) : NULL, name = (n) > 256 ? name##_h : name##_s

/* ---- one glyph onto the pixels --------------------------------------------------------------------- */

struct paint { COLORREF color; uint32_t raw; int b, g, r; BOOL bgr; uint32_t flags; };

static inline int mix(int d, int s, int a) { int t = d * (255 - a) + s * a + 128; return (t + (t >> 8)) >> 8; }
static inline uint32_t mix3(uint32_t d, const struct paint *p, int ar, int ag, int ab)
{
	return (uint32_t)mix(d & 255, p->b, ab) | (uint32_t)mix(d >> 8 & 255, p->g, ag) << 8 | (uint32_t)mix(d >> 16 & 255, p->r, ar) << 16;
}

static void blend_row(uint32_t *d, const uint8_t *a, int n, const struct paint *p)
{
	uint32_t full = p->b | p->g << 8 | (uint32_t)p->r << 16;
	if (p->flags & RXF_LCD) {
		for (int i = 0; i < n; i++, a += 3) {
			if (!(a[0] | a[1] | a[2])) continue;
			d[i] = p->bgr ? mix3(d[i], p, a[2], a[1], a[0]) : mix3(d[i], p, a[0], a[1], a[2]);
		}
	} else for (int i = 0; i < n; i++) {
		if (!a[i]) continue;
		d[i] = a[i] == 255 ? full : mix3(d[i], p, a[i], a[i], a[i]);
	}
}

static void put(struct surf *s, const struct glyph *g, int x, int y, const RECT *clip, const struct paint *p)
{
	int l = max(x, clip->left), t = max(y, clip->top), r = min(x + g->w, clip->right), b = min(y + g->h, clip->bottom), n = r - l;
	if (n <= 0 || t >= b) return;
	for (int v = t; v < b; v++) {
		const uint8_t *a = g->bits + (SIZE_T)(v - y) * g->pitch;
		if (p->flags & RXF_MONO) {
			for (int u = l; u < r; u++) if (a[(u - x) >> 3] >> (7 - ((u - x) & 7)) & 1) {
				if (s->bpp == 32) ((uint32_t *)surf_row(s, v))[u] = p->raw; else row_put(s, u, v, 1, &p->raw);
			}
			continue;
		}
		a += (SIZE_T)(l - x) * (p->flags & RXF_LCD ? 3 : 1);
		if (s->fmt == PF_BGRX) { blend_row((uint32_t *)surf_row(s, v) + l, a, n, p); continue; }
		uint32_t px[512];
		for (int k = 0; k < n; k += COUNT(px)) {
			int m = min(n - k, COUNT(px));
			row_get(s, l + k, v, m, px);
			raw_to_rgb(s, px, m);
			blend_row(px, a + (SIZE_T)k * (p->flags & RXF_LCD ? 3 : 1), m, p);
			rgb_to_raw(s, px, m);
			row_put(s, l + k, v, m, px);
		}
	}
}

/* ---- outlines ------------------------------------------------------------------------------------------ */

struct contour { rx_pt26 *pt; uint8_t *tag; int32_t *end; int n, ends; };

static BOOL outline_get(const rx_fonts *ff, void *sz, uint32_t gid, struct contour *c)
{
	*c = (struct contour){ 0 };
	int n = ff->outline(sz, gid, NULL, NULL, NULL, 0, 0, &c->ends);
	if (n < 0) return FALSE;
	c->pt = mem_raw((SIZE_T)(n + 1) * sizeof *c->pt);
	c->tag = mem_raw((SIZE_T)n + 1);
	c->end = mem_raw((SIZE_T)(c->ends + 1) * sizeof *c->end);
	if (!c->pt || !c->tag || !c->end) return FALSE;
	c->n = ff->outline(sz, gid, c->pt, c->tag, c->end, n, c->ends, &c->ends);
	return c->n >= 0;
}
static void outline_put(struct contour *c) { mem_put(c->pt); mem_put(c->tag); mem_put(c->end); }

static rx_pt26 mid(rx_pt26 a, rx_pt26 b) { return (rx_pt26){ (a.x + b.x) / 2, (a.y + b.y) / 2 }; }

/* the figures as moves (0), lines (1), quadratic (2) and cubic (3) curves; p holds the points after the current one */
static void outline_walk(const struct contour *c, void (*fn)(void *, int kind, const rx_pt26 *p), void *arg)
{
	int from = 0;
	for (int k = 0; k < c->ends; k++) {
		int n = c->end[k] - from + 1, i = 0;
		const rx_pt26 *p = c->pt + from;
		const uint8_t *t = c->tag + from;
		from = c->end[k] + 1;
		if (n < 2) continue;
		rx_pt26 start, q[3];
		int left;                               /* points still to do after the start */
		if (!t[0]) { start = p[0]; i = 1; left = n - 1; }
		else if (!t[n - 1]) { start = p[n - 1]; i = 0; left = n - 1; }
		else { start = mid(p[n - 1], p[0]); i = 0; left = n; }
		fn(arg, 0, &start);
		while (left > 0) {
			if (!t[i]) { fn(arg, 1, &p[i]); i++; left--; }
			else if (t[i] == 2) {
				q[0] = p[i];
				q[1] = left > 1 ? p[i + 1] : start;
				q[2] = left > 2 ? p[i + 2] : start;
				fn(arg, 3, q);
				i += 3; left -= 3;
			} else {
				q[0] = p[i];
				if (left == 1) { q[1] = start; left--; i++; }
				else if (!t[i + 1]) { q[1] = p[i + 1]; i += 2; left -= 2; }
				else { q[1] = mid(p[i], p[i + 1]); i++; left--; }
				fn(arg, 2, q);
			}
		}
		fn(arg, 4, &start);                     /* the figure is complete */
	}
}

struct topath { struct path *p; int ox, oy; rx_pt26 cur; };
static POINT place_of(const struct topath *t, double x, double y) { return (POINT){ t->ox + m_round(x / 4), t->oy - m_round(y / 4) }; }
static void to_path(void *arg, int kind, const rx_pt26 *p)
{
	struct topath *t = arg;
	switch (kind) {
	case 0: path_add(t->p, PT_MOVETO, place_of(t, p->x, p->y)); t->cur = *p; break;
	case 1: path_add(t->p, PT_LINETO, place_of(t, p->x, p->y)); t->cur = *p; break;
	case 2:
		path_add(t->p, PT_BEZIERTO, place_of(t, (t->cur.x + 2.0 * p[0].x) / 3, (t->cur.y + 2.0 * p[0].y) / 3));
		path_add(t->p, PT_BEZIERTO, place_of(t, (p[1].x + 2.0 * p[0].x) / 3, (p[1].y + 2.0 * p[0].y) / 3));
		path_add(t->p, PT_BEZIERTO, place_of(t, p[1].x, p[1].y));
		t->cur = p[1];
		break;
	case 3: for (int i = 0; i < 3; i++) path_add(t->p, PT_BEZIERTO, place_of(t, p[i].x, p[i].y)); t->cur = p[2]; break;
	case 4: if (t->p->n) t->p->type[t->p->n - 1] |= PT_CLOSEFIGURE; break;
	}
}

/* ---- drawing ---------------------------------------------------------------------------------------------- */

/* a bar along the line of text: background, underline, strikeout. Offsets in pixels along and across (down) from the pen */
static void bar(struct dc *dc, const struct rfont *r, double x, double y, double from, double to, double top, double bottom, COLORREF c, const RECT *limit, RECT *drawn)
{
	struct ink k;
	const struct rgn *clip = dc_clip(dc);
	RECT q;
	ink_solid(&k, dc->surf, c);
	if (!r->turned) {
		q = (RECT){ m_round(x + from), m_round(y + top), m_round(x + to), m_round(y + bottom) };
		if (limit && !rect_and(&q, &q, limit)) return;
		surf_fill(dc->surf, &q, &k, 0xf0, clip);
	} else {
		struct poly p = { 0 };
		const double cn[4][2] = { { from, top }, { to, top }, { to, bottom }, { from, bottom } };
		for (int i = 0; i < 4; i++) poly_add(&p, m_round((x + cn[i][0] * r->cosa - cn[i][1] * r->sina) * 16), m_round((y + cn[i][0] * r->sina + cn[i][1] * r->cosa) * 16));
		poly_end(&p);
		struct rgn lim = { .n = 0 };
		if (limit) { rgn_rect(&lim, limit->left, limit->top, limit->right, limit->bottom); if (clip) rgn_op(&lim, &lim, clip, RGN_AND); clip = &lim; }
		SetRectEmpty(&q);
		poly_fill(dc->surf, (POINT){ 0, 0 }, &p, WINDING, &k, 0xf0, clip, &q);
		poly_done(&p);
		rgn_done(&lim);
	}
	ink_done(&k);
	if (q.left < q.right) UnionRect(drawn, drawn, &q);
}

BOOL text_out(struct dc *dc, int x, int y, UINT opt, const RECT *rc, const WCHAR *s, UINT n, const INT *dx)
{
	REC(dc, emf_text(dc, x, y, opt, rc, s, n, dx));
	BOOL path = in_path(dc);
	UINT align = dc->s.align;
	RECT box = { 0, 0, 0, 0 }, drawn = { 0, 0, 0, 0 };
	if (rc) box = lp_rect(dc, rc->left, rc->top, rc->right, rc->bottom);
	else opt &= ~(ETO_OPAQUE | ETO_CLIPPED);
	OffsetRect(&box, dc->o.x, dc->o.y);
	struct rfont *r = n ? font_realize(dc) : NULL;
	SCRATCH(struct glyph *, gl, n + 1);
	SCRATCH(int, at, n + 1);
	struct surf *sf = path ? dc->surf : dc_begin(dc);
	if (sf && (opt & ETO_OPAQUE) && !path) {
		struct ink k;
		ink_solid(&k, sf, dc->s.back);
		surf_fill(sf, &box, &k, 0xf0, dc_clip(dc));
		ink_done(&k);
		drawn = box;
	}
	if (r && gl && at) {
		font_lock();
		place(dc, r, opt, s, n, dx, gl, at);
		font_unlock();
		POINT p = align & TA_UPDATECP ? dc->s.cur : (POINT){ x, y };
		POINT start = p;
		lp2dp(dc, &p, 1);
		double width = at[n] / 64.0, px = p.x + (path ? 0 : dc->o.x), py = p.y + (path ? 0 : dc->o.y);
		/* what the point means: an end or the middle of the line, its top, base or bottom */
		double shift = (align & TA_CENTER) == TA_CENTER ? -m_floor(width / 2) : (align & TA_CENTER) == TA_RIGHT ? -width : 0;
		double down = (align & TA_BASELINE) == TA_BASELINE ? 0 : align & TA_BOTTOM ? -r->desc : r->asc;
		px += shift * r->cosa - down * r->sina;
		py += shift * r->sina + down * r->cosa;
		if (align & TA_UPDATECP && (align & TA_CENTER) != TA_CENTER) {
			double w = logical(at[n], r->xs) * ((align & TA_CENTER) == TA_RIGHT ? -1 : 1);
			if (!r->turned) dc->s.cur = (POINT){ start.x + (int)w, start.y };
			else { POINT e = { m_round(p.x + width * r->cosa * (w < 0 ? -1 : 1)), m_round(p.y + width * r->sina * (w < 0 ? -1 : 1)) }; dp2lp(dc, &e, 1); dc->s.cur = e; }
		}
		const LOGFONTW *lf = &r->lf;
		const rx_facemetrics *m = font_metrics(r);
		int ub = m_round(-(double)m->underpos * r->ppem / m->upem), ut = max(m_round((double)m->underthick * r->ppem / m->upem), 1);
		int sb = m_round(-(double)m->strikepos * r->ppem / m->upem), st = max(m_round((double)m->strikethick * r->ppem / m->upem), 1);
		if (ub < 1) ub = 1;
		if (path) {
			const rx_fonts *ff = fonts();
			struct contour c;
			for (UINT i = 0; i < n; i++) if (gl[i] && gl[i]->gid != 0xffffff) {
				void *sz = gl[i]->gid >> 24 ? r->link[(gl[i]->gid >> 24) - 1].sz : r->sz;
				double u = at[i] / 64.0;
				struct topath t = { &dc->path, m_round((px + u * r->cosa) * 16), m_round((py + u * r->sina) * 16), { 0, 0 } };
				if (outline_get(ff, sz, gl[i]->gid & 0xffffff, &c)) outline_walk(&c, to_path, &t);
				outline_put(&c);
			}
			dc->path.newfig = TRUE;
		} else if (sf) {
			const RECT *limit = opt & ETO_CLIPPED ? &box : NULL;
			if (dc->s.bkmode == OPAQUE && !(opt & ETO_OPAQUE && !r->turned && box.left <= px && box.top <= py - r->asc && box.right >= px + width && box.bottom >= py + r->desc))
				bar(dc, r, px, py, 0, width, -r->asc, r->desc, dc->s.back, limit, &drawn);
			/* where ink can be */
			RECT area = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
			SCRATCH(POINT, q, n + 1);
			if (q) for (UINT i = 0; i < n; i++) if (gl[i] && gl[i]->bits) {
				const struct glyph *g = gl[i];
				if (!r->turned) q[i] = (POINT){ m_round(px + at[i] / 64.0) + g->left, m_round(py) - g->top };
				else { double u = at[i] / 64.0; q[i] = (POINT){ m_round(px + u * r->cosa) + g->left, m_round(py + u * r->sina) - g->top }; }
				if (q[i].x < area.left) area.left = q[i].x;
				if (q[i].y < area.top) area.top = q[i].y;
				if (q[i].x + g->w > area.right) area.right = q[i].x + g->w;
				if (q[i].y + g->h > area.bottom) area.bottom = q[i].y + g->h;
			}
			if (q && opt & ETO_PDY && dx) {
				/* the second number of each pair moves what follows up */
				int64_t up = 0;
				for (UINT i = 0; i < n; i++) { q[i].y -= m_round(up * r->ys); up += dx[2 * i + 1]; }
				area.top = INT_MIN / 2; area.bottom = INT_MAX / 2;
			}
			RECT all = { 0, 0, sf->w, sf->h };
			if (q && area.left < area.right && rect_and(&area, &area, &all) && (!limit || rect_and(&area, &area, limit))) {
				COLORREF c = dc->s.text;
				uint32_t raw = px_raw(sf, c);
				if (c >> 24) c = px_color(sf, raw);
				struct paint pt = { c, raw, GetBValue(c), GetGValue(c), GetRValue(c), fonts()->smooth() == 3, r->flags };
				const struct rgn *clip = dc_clip(dc);
				const RECT *cr = clip ? rgn_rects(clip) : &area;
				int cn = clip ? clip->n : 1;
				RECT part;
				for (int k = clip ? rgn_first(clip, area.top) : 0; k < cn && cr[k].top < area.bottom; k++) if (rect_and(&part, &cr[k], &area))
					for (UINT i = 0; i < n; i++) if (gl[i] && gl[i]->bits) put(sf, gl[i], q[i].x, q[i].y, &part, &pt);
				UnionRect(&drawn, &drawn, &area);
			}
			mem_put(q_h);
			if (lf->lfUnderline) bar(dc, r, px, py, 0, width, ub, ub + ut, dc->s.text, limit, &drawn);
			if (lf->lfStrikeOut) bar(dc, r, px, py, 0, width, sb, sb + st, dc->s.text, limit, &drawn);
		}
	}
	if (sf && !path) dc_end(dc, &drawn);
	mem_put(gl_h);
	mem_put(at_h);
	return TRUE;
}

EXPORT WINBOOL WINAPI ExtTextOutW(HDC h, int x, int y, UINT opt, const RECT *rc, LPCWSTR s, UINT n, const INT *dx)
{
	struct dc *dc = dc_get(h);
	if (!dc || (n && !s) || n > 0x7fffff) return FALSE;
	return text_out(dc, x, y, opt, rc, s, n, dx);
}
EXPORT WINBOOL WINAPI TextOutW(HDC h, int x, int y, LPCWSTR s, int n) { return n >= 0 && ExtTextOutW(h, x, y, 0, NULL, s, n, NULL); }

/* text in the code page of the font, with its distances */
struct wtext { WCHAR *s, buf[256]; int n; INT *dx; };
static BOOL wide_text(struct dc *dc, struct wtext *w, const char *s, int n, const INT *dx, UINT opt)
{
	struct rfont *r = font_realize(dc);
	UINT cp = r ? font_codepage(r) : CP_ACP;
	w->dx = NULL;
	w->s = w->buf;
	if (n <= 0) { w->n = 0; return n == 0; }
	if (n > COUNT(w->buf) && !(w->s = mem_raw((SIZE_T)n * 2))) return FALSE;
	w->n = MultiByteToWideChar(cp, 0, s, n, w->s, n);
	if (dx && w->n != n) {
		/* some characters are two bytes: their distances add up */
		int step = opt & ETO_PDY ? 2 : 1;
		w->dx = mem_get((SIZE_T)w->n * step * sizeof *w->dx);
		for (int i = 0, k = 0; w->dx && i < n && k < w->n; k++) {
			int m = i + 1 < n && IsDBCSLeadByteEx(cp, s[i]) ? 2 : 1;
			for (int j = 0; j < m; j++) for (int c = 0; c < step; c++) w->dx[k * step + c] += dx[(i + j) * step + c];
			i += m;
		}
	}
	return TRUE;
}
static void wide_done(struct wtext *w) { if (w->s != w->buf) mem_put(w->s); mem_put(w->dx); }

EXPORT WINBOOL WINAPI ExtTextOutA(HDC h, int x, int y, UINT opt, const RECT *rc, LPCSTR s, UINT n, const INT *dx)
{
	struct dc *dc = dc_get(h);
	struct wtext w;
	if (!dc || (n && !s)) return FALSE;
	if (opt & ETO_GLYPH_INDEX) return text_out(dc, x, y, opt, rc, (const WCHAR *)s, n, dx);
	if (!wide_text(dc, &w, s, n, dx, opt)) return FALSE;
	BOOL ok = text_out(dc, x, y, opt, rc, w.s, w.n, w.dx ? w.dx : dx);
	wide_done(&w);
	return ok;
}
EXPORT WINBOOL WINAPI TextOutA(HDC h, int x, int y, LPCSTR s, int n) { return n >= 0 && ExtTextOutA(h, x, y, 0, NULL, s, n, NULL); }
EXPORT WINBOOL WINAPI PolyTextOutW(HDC h, const POLYTEXTW *p, int n) { for (; n > 0; n--, p++) if (!ExtTextOutW(h, p->x, p->y, p->uiFlags, &p->rcl, p->lpstr, p->n, p->pdx)) return FALSE; return TRUE; }
EXPORT WINBOOL WINAPI PolyTextOutA(HDC h, const POLYTEXTA *p, int n) { for (; n > 0; n--, p++) if (!ExtTextOutA(h, p->x, p->y, p->uiFlags, &p->rcl, p->lpstr, p->n, p->pdx)) return FALSE; return TRUE; }

/* ---- measuring --------------------------------------------------------------------------------------------------- */

static BOOL extent(struct dc *dc, UINT opt, const WCHAR *s, int n, int max, INT *fit, INT *dx, SIZE *o)
{
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r || n < 0 || (n && !s) || !o) return FALSE;
	SCRATCH(int, at, n + 1);
	if (!at) return FALSE;
	font_lock();
	place(dc, r, opt, s, n, NULL, NULL, at);
	font_unlock();
	*o = (SIZE){ logical(at[n], r->xs), m_round((r->asc + r->desc) / r->ys) };
	if (fit || dx) {
		int k = 0;
		for (; k < n; k++) {
			int w = logical(at[k + 1], r->xs);
			if (fit && w > max) break;
			if (dx) dx[k] = w;
		}
		if (fit) *fit = k;
	}
	mem_put(at_h);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetTextExtentPoint32W(HDC h, LPCWSTR s, int n, LPSIZE o) { return extent(dc_get(h), 0, s, n, 0, NULL, NULL, o); }
EXPORT WINBOOL WINAPI GetTextExtentPointW(HDC h, LPCWSTR s, int n, LPSIZE o) { return extent(dc_get(h), 0, s, n, 0, NULL, NULL, o); }
EXPORT WINBOOL WINAPI GetTextExtentPointI(HDC h, LPWORD s, int n, LPSIZE o) { return extent(dc_get(h), ETO_GLYPH_INDEX, s, n, 0, NULL, NULL, o); }
EXPORT WINBOOL WINAPI GetTextExtentExPointW(HDC h, LPCWSTR s, int n, int m, LPINT fit, LPINT dx, LPSIZE o) { return extent(dc_get(h), 0, s, n, m, fit, dx, o); }
EXPORT WINBOOL WINAPI GetTextExtentExPointI(HDC h, LPWORD s, int n, int m, LPINT fit, LPINT dx, LPSIZE o) { return extent(dc_get(h), ETO_GLYPH_INDEX, s, n, m, fit, dx, o); }
EXPORT WINBOOL WINAPI GetTextExtentExPointA(HDC h, LPCSTR s, int n, int m, LPINT fit, LPINT dx, LPSIZE o)
{
	struct dc *dc = dc_get(h);
	struct wtext w;
	if (!dc || !wide_text(dc, &w, s, n, NULL, 0)) return FALSE;
	BOOL ok = extent(dc, 0, w.s, w.n, m, fit, dx, o);
	if (ok && w.n != n && (fit || dx)) {
		/* back from characters to bytes */
		UINT cp = font_codepage(dc->rf);
		int have = fit ? *fit : w.n, bytes = 0;
		AUTOFREE INT *t = dx ? mem_raw((SIZE_T)(have + 1) * sizeof *t) : NULL;
		if (t) memcpy(t, dx, have * sizeof *t);
		for (int k = 0; k < have && bytes < n; k++) { int b = bytes + 1 < n && IsDBCSLeadByteEx(cp, s[bytes]) ? 2 : 1; for (int j = 0; j < b; j++, bytes++) if (t) dx[bytes] = t[k]; }
		if (fit) *fit = bytes;
	}
	wide_done(&w);
	return ok;
}
EXPORT WINBOOL WINAPI GetTextExtentPoint32A(HDC h, LPCSTR s, int n, LPSIZE o) { return GetTextExtentExPointA(h, s, n, 0, NULL, NULL, o); }
EXPORT WINBOOL WINAPI GetTextExtentPointA(HDC h, LPCSTR s, int n, LPSIZE o) { return GetTextExtentExPointA(h, s, n, 0, NULL, NULL, o); }

/* measures of single characters: fn gets each glyph */
enum { BYCHAR, BYBYTE, BYGLYPH };
struct cursor { struct dc *dc; struct rfont *r; UINT cp; };
static struct glyph *glyph_of(struct cursor *c, UINT ch, int how)
{
	if (how == BYGLYPH) return font_glyph(c->r, ch & 0xffff, FALSE);
	if (how == BYBYTE) {
		char b[2] = { ch >> 8, ch };
		WCHAR w = 0;
		MultiByteToWideChar(c->cp, 0, ch > 255 ? b : b + 1, ch > 255 ? 2 : 1, &w, 1);
		ch = w;
	}
	return font_glyph(c->r, font_gid(c->r, ch, TRUE), FALSE);
}
static BOOL measure(HDC h, struct cursor *c) { c->dc = dc_get(h); c->r = c->dc ? font_realize(c->dc) : NULL; if (c->r) c->cp = font_codepage(c->r); return c->r != NULL; }

static BOOL widths(HDC h, UINT first, UINT last, const WORD *list, int how, INT *o, FLOAT *fo)
{
	struct cursor c;
	if (last < first || !measure(h, &c)) return FALSE;
	font_lock();
	for (UINT i = first; i <= last; i++) {
		const struct glyph *g = glyph_of(&c, list ? list[i - first] : i, how);
		double w = (g ? along(c.r, g) : 0) / 64.0 / c.r->xs;
		if (o) *o++ = m_round(w); else *fo++ = (FLOAT)w;
	}
	font_unlock();
	return TRUE;
}
EXPORT WINBOOL WINAPI GetCharWidth32W(HDC h, UINT a, UINT b, LPINT o) { return widths(h, a, b, NULL, BYCHAR, o, NULL); }
EXPORT WINBOOL WINAPI GetCharWidthW(HDC h, UINT a, UINT b, LPINT o) { return widths(h, a, b, NULL, BYCHAR, o, NULL); }
EXPORT WINBOOL WINAPI GetCharWidth32A(HDC h, UINT a, UINT b, LPINT o) { return widths(h, a, b, NULL, BYBYTE, o, NULL); }
EXPORT WINBOOL WINAPI GetCharWidthA(HDC h, UINT a, UINT b, LPINT o) { return widths(h, a, b, NULL, BYBYTE, o, NULL); }
EXPORT WINBOOL WINAPI GetCharWidthFloatW(HDC h, UINT a, UINT b, PFLOAT o) { return widths(h, a, b, NULL, BYCHAR, NULL, o); }
EXPORT WINBOOL WINAPI GetCharWidthFloatA(HDC h, UINT a, UINT b, PFLOAT o) { return widths(h, a, b, NULL, BYBYTE, NULL, o); }
EXPORT WINBOOL WINAPI GetCharWidthI(HDC h, UINT a, UINT n, LPWORD g, LPINT o) { return !n || widths(h, a, a + n - 1, g, BYGLYPH, o, NULL); }

static BOOL abc(HDC h, UINT first, UINT last, const WORD *list, int how, ABC *o, ABCFLOAT *fo)
{
	struct cursor c;
	if (last < first || !measure(h, &c)) return FALSE;
	font_lock();
	for (UINT i = first; i <= last; i++) {
		static const struct glyph none;
		const struct glyph *g = glyph_of(&c, list ? list[i - first] : i, how);
		if (!g) g = &none;
		double s = c.r->xs;
		if (o) { ABC a = { m_round(g->lsb / s), m_round(g->bw / s), 0 }; a.abcC = m_round(g->adv / s) - a.abcA - (int)a.abcB; *o++ = a; }
		else *fo++ = (ABCFLOAT){ (FLOAT)(g->lsb / s), (FLOAT)(g->bw / s), (FLOAT)((g->adv - g->lsb - g->bw) / s) };
	}
	font_unlock();
	return TRUE;
}
EXPORT WINBOOL WINAPI GetCharABCWidthsW(HDC h, UINT a, UINT b, LPABC o) { return abc(h, a, b, NULL, BYCHAR, o, NULL); }
EXPORT WINBOOL WINAPI GetCharABCWidthsA(HDC h, UINT a, UINT b, LPABC o) { return abc(h, a, b, NULL, BYBYTE, o, NULL); }
EXPORT WINBOOL WINAPI GetCharABCWidthsFloatW(HDC h, UINT a, UINT b, LPABCFLOAT o) { return abc(h, a, b, NULL, BYCHAR, NULL, o); }
EXPORT WINBOOL WINAPI GetCharABCWidthsFloatA(HDC h, UINT a, UINT b, LPABCFLOAT o) { return abc(h, a, b, NULL, BYBYTE, NULL, o); }
EXPORT WINBOOL WINAPI GetCharABCWidthsI(HDC h, UINT a, UINT n, LPWORD g, LPABC o) { return !n || abc(h, a, a + n - 1, g, BYGLYPH, o, NULL); }

EXPORT DWORD WINAPI GetGlyphIndicesW(HDC h, LPCWSTR s, int n, LPWORD o, DWORD f)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r) return GDI_ERROR;
	if (!s && !o && !n) return font_metrics(r)->glyphs;
	if (!o) return n;
	font_lock();
	for (int i = 0; i < n; i++) { uint32_t g = font_gid(r, s[i], FALSE); o[i] = g ? g : f & GGI_MARK_NONEXISTING_GLYPHS ? 0xffff : 0; }
	font_unlock();
	return n;
}
EXPORT DWORD WINAPI GetGlyphIndicesA(HDC h, LPCSTR s, int n, LPWORD o, DWORD f)
{
	struct dc *dc = dc_get(h);
	struct wtext w;
	if (!dc) return GDI_ERROR;
	if (!s) return GetGlyphIndicesW(h, NULL, n, o, f);
	if (!wide_text(dc, &w, s, n, NULL, 0)) return GDI_ERROR;
	DWORD k = GetGlyphIndicesW(h, w.s, w.n, o, f);
	wide_done(&w);
	return k;
}

EXPORT DWORD WINAPI GetCharacterPlacementW(HDC h, LPCWSTR s, int n, int most, LPGCP_RESULTSW o, DWORD f)
{
	struct dc *dc = dc_get(h);
	SIZE z = { 0, 0 };
	if (!dc || n < 0) return 0;
	if (!o) return extent(dc, 0, s, n, 0, NULL, NULL, &z) ? (DWORD)MAKELONG(z.cx, z.cy) : 0;
	int fit = min(n, (int)o->nGlyphs);
	AUTOFREE INT *dx = mem_raw((SIZE_T)(n + 1) * sizeof *dx);
	if (!dx || !extent(dc, 0, s, fit, most, f & GCP_MAXEXTENT ? &fit : NULL, dx, &z)) return 0;
	for (int i = 0; i < fit; i++) {
		int from = i ? dx[i - 1] : 0;
		if (o->lpDx) o->lpDx[i] = dx[i] - from;
		if (o->lpCaretPos) o->lpCaretPos[i] = from;
		if (o->lpOrder) o->lpOrder[i] = i;
		if (o->lpClass) o->lpClass[i] = s[i] >= '0' && s[i] <= '9' ? GCPCLASS_LATINNUMBER : GCPCLASS_LATIN;
		if (o->lpOutString) o->lpOutString[i] = s[i];
	}
	if (o->lpGlyphs) GetGlyphIndicesW(h, s, fit, (WORD *)o->lpGlyphs, 0);
	o->nGlyphs = fit;
	o->nMaxFit = fit;
	return MAKELONG(fit ? dx[fit - 1] : 0, z.cy);
}
EXPORT DWORD WINAPI GetCharacterPlacementA(HDC h, LPCSTR s, int n, int most, LPGCP_RESULTSA o, DWORD f)
{
	struct dc *dc = dc_get(h);
	struct wtext w;
	if (!dc || !wide_text(dc, &w, s, n, NULL, 0)) return 0;
	GCP_RESULTSW r;
	if (o) {
		memcpy(&r, o, sizeof r);
		r.lpOutString = NULL;
		if (o->lpOutString) memcpy(o->lpOutString, s, min(n, (int)o->nGlyphs));
	}
	DWORD k = GetCharacterPlacementW(h, w.s, w.n, most, o ? &r : NULL, f);
	if (o) { o->nGlyphs = r.nGlyphs; o->nMaxFit = r.nMaxFit; }
	wide_done(&w);
	return k;
}

/* ---- GetGlyphOutline ---------------------------------------------------------------------------------------------------- */

struct native { BYTE *b; DWORD n, max; TTPOLYGONHEADER *head; DWORD headat; TTPOLYCURVE *cur; DWORD curat; int kind; BOOL cubic; rx_pt26 at; };
static void *grow(struct native *o, DWORD k)
{
	void *p = o->b && o->n + k <= o->max ? o->b + o->n : NULL;
	o->n += k;
	return p;
}
static POINTFX fixed_of(rx_pt26 p) { union { LONG l; FIXED f; } x = { p.x * 1024 }, y = { p.y * 1024 }; return (POINTFX){ x.f, y.f }; }
static void curve(struct native *o, int kind, const rx_pt26 *p, int n)
{
	if (o->kind != kind) {
		o->curat = o->n;
		o->cur = grow(o, offsetof(TTPOLYCURVE, apfx));
		if (o->cur) { o->cur->wType = kind; o->cur->cpfx = 0; }
		o->kind = kind;
	}
	for (int i = 0; i < n; i++) {
		POINTFX *q = grow(o, sizeof *q);
		if (q) *q = fixed_of(p[i]);
		if (o->cur) o->cur->cpfx++;
	}
}
static void to_native(void *arg, int kind, const rx_pt26 *p)
{
	struct native *o = arg;
	switch (kind) {
	case 0:
		o->headat = o->n;
		o->head = grow(o, sizeof *o->head);
		if (o->head) { o->head->dwType = TT_POLYGON_TYPE; o->head->pfxStart = fixed_of(*p); }
		o->kind = 0;
		o->at = *p;
		break;
	case 1: curve(o, TT_PRIM_LINE, p, 1); o->at = *p; break;
	case 2:
		if (o->cubic) {
			rx_pt26 q[3] = { { (o->at.x + 2 * p[0].x) / 3, (o->at.y + 2 * p[0].y) / 3 }, { (p[1].x + 2 * p[0].x) / 3, (p[1].y + 2 * p[0].y) / 3 }, p[1] };
			curve(o, TT_PRIM_CSPLINE, q, 3);
		} else { o->kind = 0; curve(o, TT_PRIM_QSPLINE, p, 2); }
		o->at = p[1];
		break;
	case 3:
		if (o->cubic) curve(o, TT_PRIM_CSPLINE, p, 3);
		else {
			/* one quadratic curve near enough: through the same ends and middle */
			rx_pt26 q[2] = { { (int)((3.0 * (p[0].x + p[1].x) - o->at.x - p[2].x) / 4), (int)((3.0 * (p[0].y + p[1].y) - o->at.y - p[2].y) / 4) }, p[2] };
			o->kind = 0;
			curve(o, TT_PRIM_QSPLINE, q, 2);
		}
		o->at = p[2];
		break;
	case 4: if (o->head) o->head->cb = o->n - o->headat; break;
	}
}

static double fixv(FIXED f) { return f.value + f.fract / 65536.0; }

static DWORD glyph_outline(HDC h, UINT ch, int how, UINT fmt, GLYPHMETRICS *gm, DWORD size, void *buf, const MAT2 *m2)
{
	struct cursor c;
	const rx_fonts *ff = fonts();
	BOOL nohint = (fmt & GGO_UNHINTED) != 0;
	if (fmt & GGO_GLYPH_INDEX) how = BYGLYPH;
	fmt &= ~(GGO_GLYPH_INDEX | GGO_UNHINTED);
	if (!gm || !m2 || !measure(h, &c)) return GDI_ERROR;
	if (how == BYBYTE) { char b[2] = { ch >> 8, ch }; WCHAR w = 0; MultiByteToWideChar(c.cp, 0, ch > 255 ? b : b + 1, ch > 255 ? 2 : 1, &w, 1); ch = w; }
	font_lock();
	struct rfont *r = c.r;
	uint32_t gid = how == BYGLYPH ? ch : font_gid(r, ch, TRUE);
	const struct face *face = gid >> 24 && gid != 0xffffff ? r->link[(gid >> 24) - 1].face : NULL;
	void *sz = NULL;
	rx_glyph g;
	DWORD need = GDI_ERROR;
	/* first the font's own turning, then the program's matrix */
	double a = fixv(m2->eM11), b = fixv(m2->eM12), d = fixv(m2->eM21), e = fixv(m2->eM22);
	BOOL same = a == 1 && e == 1 && b == 0 && d == 0;
	int32_t mt[4] = { m_round(a * r->matrix[0] + d * r->matrix[2]), m_round(a * r->matrix[1] + d * r->matrix[3]), m_round(b * r->matrix[0] + e * r->matrix[2]), m_round(b * r->matrix[1] + e * r->matrix[3]) };
	uint32_t flags = (r->flags & ~(RXF_MONO | RXF_LCD)) | (fmt == GGO_BITMAP ? RXF_MONO : 0) | (nohint ? RXF_NOHINT : 0);
	sz = font_sized(face ? face : r->face, r->ppemx, r->ppem * 64, same && !r->turned ? NULL : mt, flags);
	if (sz && ff->glyph(sz, gid & 0xffffff, &g)) {
		*gm = (GLYPHMETRICS){ .gmBlackBoxX = max(g.w, 1), .gmBlackBoxY = max(g.h, 1), .gmptGlyphOrigin = { g.left, g.top }, .gmCellIncX = (g.advx + 32) >> 6, .gmCellIncY = (g.advy + 32) >> 6 };
		int row = 0;
		switch (fmt) {
		case GGO_METRICS: need = 1; break;
		case GGO_BITMAP: row = (g.w + 31) / 32 * 4; need = row * g.h; break;
		case GGO_GRAY2_BITMAP: case GGO_GRAY4_BITMAP: case GGO_GRAY8_BITMAP: row = (g.w + 3) & ~3; need = row * g.h; break;
		case GGO_NATIVE: case GGO_BEZIER: {
			struct contour o;
			struct native n = { .b = buf, .max = size, .cubic = fmt == GGO_BEZIER };
			if (outline_get(ff, sz, gid & 0xffffff, &o)) { outline_walk(&o, to_native, &n); need = n.n; }
			outline_put(&o);
			if (buf && need > size) need = GDI_ERROR;
			break;
		}
		default: SetLastError(ERROR_INVALID_PARAMETER);
		}
		if (row && buf && size && need != GDI_ERROR) {
			if (size < need) need = GDI_ERROR;
			else {
				int top = fmt == GGO_GRAY2_BITMAP ? 4 : fmt == GGO_GRAY4_BITMAP ? 16 : 64;
				memset(buf, 0, need);
				for (int y = 0; y < g.h; y++) {
					BYTE *q = (BYTE *)buf + y * row;
					const uint8_t *p = g.bits + y * g.pitch;
					if (fmt == GGO_BITMAP) memcpy(q, p, (g.w + 7) / 8); else for (int x = 0; x < g.w; x++) q[x] = (p[x] * top + 127) / 255;
				}
			}
		}
	}
	if (sz) ff->size_close(sz);
	font_unlock();
	return need;
}
EXPORT DWORD WINAPI GetGlyphOutlineW(HDC h, UINT ch, UINT f, LPGLYPHMETRICS g, DWORD n, LPVOID b, const MAT2 *m) { return glyph_outline(h, ch & 0xffff, BYCHAR, f, g, n, b, m); }
EXPORT DWORD WINAPI GetGlyphOutlineA(HDC h, UINT ch, UINT f, LPGLYPHMETRICS g, DWORD n, LPVOID b, const MAT2 *m) { return glyph_outline(h, ch, BYBYTE, f, g, n, b, m); }
