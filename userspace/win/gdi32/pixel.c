/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * pixel.c: pixels in memory. Every depth from 1 to 32 bits is read and written
 * a row at a time as "raw" values (the number stored in the pixel), raster
 * operations work on raw values of the destination, and `struct xl` turns raw
 * values of one surface into those of another. 32 bits to 32 bits, the usual
 * case, has short cuts everywhere.
 */
#include "gdi.h"
#include <emmintrin.h>

#define CHUNK 512                       /* pixels handled at a time, on the stack */

int dib_stride(int w, int bpp) { return (int)((((LONG64)w * bpp + 31) & ~31ll) / 8); }

/* ---- formats -------------------------------------------------------------------- */

static void channel(uint32_t mask, uint8_t *shift, uint8_t *width)
{
	*shift = 0;
	*width = 0;
	if (!mask) return;
	while (!(mask & 1)) { mask >>= 1; ++*shift; }
	while (mask & 1) { mask >>= 1; ++*width; }
}

void surf_masks(struct surf *s, uint32_t r, uint32_t g, uint32_t b)
{
	s->mask[0] = r; s->mask[1] = g; s->mask[2] = b;
	for (int i = 0; i < 3; i++) channel(s->mask[i], &s->shift[i], &s->width[i]);
	if (s->bpp == 16) s->fmt = PF_16;
	else if (s->bpp == 32) s->fmt = r == 0xff0000 && g == 0xff00 && b == 0xff ? PF_BGRX : PF_32;
}

void surf_format(struct surf *s, int bpp)
{
	s->bpp = bpp;
	switch (bpp) {
	case 1: s->fmt = PF_1; break;
	case 4: s->fmt = PF_4; break;
	case 8: s->fmt = PF_8; break;
	case 16: surf_masks(s, 0x7c00, 0x3e0, 0x1f); break;
	case 24: s->fmt = PF_24; surf_masks(s, 0xff0000, 0xff00, 0xff); break;
	default: s->bpp = 32; surf_masks(s, 0xff0000, 0xff00, 0xff);
	}
}

void row_get(const struct surf *s, int x, int y, int n, uint32_t *o)
{
	const uint8_t *p = surf_row(s, y);
	switch (s->fmt) {
	case PF_1: for (int i = 0; i < n; i++, x++) o[i] = p[x >> 3] >> (7 - (x & 7)) & 1; break;
	case PF_4: for (int i = 0; i < n; i++, x++) o[i] = x & 1 ? p[x >> 1] & 15 : p[x >> 1] >> 4; break;
	case PF_8: for (int i = 0; i < n; i++) o[i] = p[x + i]; break;
	case PF_16: for (int i = 0; i < n; i++) o[i] = ((const uint16_t *)p)[x + i]; break;
	case PF_24: p += x * 3; for (int i = 0; i < n; i++, p += 3) o[i] = p[0] | p[1] << 8 | p[2] << 16; break;
	default: memcpy(o, p + x * 4, (SIZE_T)n * 4);
	}
}

void row_put(struct surf *s, int x, int y, int n, const uint32_t *v)
{
	uint8_t *p = surf_row(s, y);
	switch (s->fmt) {
	case PF_1: for (int i = 0; i < n; i++, x++) { uint8_t b = 0x80 >> (x & 7); if (v[i] & 1) p[x >> 3] |= b; else p[x >> 3] &= ~b; } break;
	case PF_4: for (int i = 0; i < n; i++, x++) p[x >> 1] = x & 1 ? (p[x >> 1] & 0xf0) | (v[i] & 15) : (p[x >> 1] & 15) | (v[i] & 15) << 4; break;
	case PF_8: for (int i = 0; i < n; i++) p[x + i] = v[i]; break;
	case PF_16: for (int i = 0; i < n; i++) ((uint16_t *)p)[x + i] = v[i]; break;
	case PF_24: p += x * 3; for (int i = 0; i < n; i++, p += 3) { p[0] = v[i]; p[1] = v[i] >> 8; p[2] = v[i] >> 16; } break;
	default: memcpy(p + x * 4, v, (SIZE_T)n * 4);
	}
}

/* ---- colours ------------------------------------------------------------------------ */

static inline uint32_t widen(uint32_t v, int bits)
{
	if (bits >= 8) return v >> (bits - 8);
	if (!bits) return 0;
	v <<= 8 - bits;
	while (bits < 8) { v |= v >> bits; bits *= 2; }
	return v;
}
static inline uint32_t narrow(uint32_t v, int bits) { return bits >= 8 ? v << (bits - 8) : v >> (8 - bits); }

static inline uint32_t raw_rgb(const struct surf *s, uint32_t v)
{
	return widen((v & s->mask[0]) >> s->shift[0], s->width[0]) << 16 | widen((v & s->mask[1]) >> s->shift[1], s->width[1]) << 8 | widen((v & s->mask[2]) >> s->shift[2], s->width[2]);
}
static inline uint32_t rgb_raw(const struct surf *s, uint32_t v)
{
	return narrow(v >> 16 & 255, s->width[0]) << s->shift[0] | narrow(v >> 8 & 255, s->width[1]) << s->shift[1] | narrow(v & 255, s->width[2]) << s->shift[2];
}

#define INVERSE 4096

static uint32_t nearest(const struct surf *s, uint32_t rgb)
{
	int r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255, best = INT_MAX, at = 0;
	if (!s->pal) return r * 30 + g * 59 + b * 11 >= 12750;
	for (int i = 0; i < s->npal && best; i++) {
		int dr = s->pal[i].rgbRed - r, dg = s->pal[i].rgbGreen - g, db = s->pal[i].rgbBlue - b, d = dr * dr + dg * dg + db * db;
		if (d < best) { best = d; at = i; }
	}
	return at;
}

static uint32_t to_index(const struct surf *s, uint32_t rgb)
{
	rgb &= 0xffffff;
	if (!s->pal || s->npal <= 2) return nearest(s, rgb);
	volatile LONG64 *c = s->inverse;
	if (!c) {
		c = mem_get(INVERSE * sizeof *c);
		if (!c) return nearest(s, rgb);
		if (InterlockedCompareExchangePointer(&((struct surf *)s)->inverse, (void *)c, NULL)) { mem_put((void *)c); c = s->inverse; }
	}
	/* an entry: 1 << 40 | colour << 8 | index */
	volatile LONG64 *e = &c[(rgb * 2654435761u) >> 20];
	LONG64 v = *e;
	if (v >> 8 == (1ll << 32 | rgb)) return v & 255;
	uint32_t i = nearest(s, rgb);
	*e = 1ll << 40 | (LONG64)rgb << 8 | i;
	return i;
}

void surf_palette_changed(struct surf *s)
{
	if (s->inverse) memset(s->inverse, 0, INVERSE * sizeof(LONG64));
	s->palserial++;
}

void surf_done(struct surf *s) { mem_put(s->inverse); s->inverse = NULL; }

static inline uint32_t pal_rgb(const struct surf *s, uint32_t i)
{
	if (!s->pal) return i & 1 ? 0xffffff : 0;
	if (i >= (uint32_t)s->npal) return 0;
	return s->pal[i].rgbRed << 16 | s->pal[i].rgbGreen << 8 | s->pal[i].rgbBlue;
}

void raw_to_rgb(const struct surf *s, uint32_t *px, int n)
{
	switch (s->fmt) {
	case PF_1: case PF_4: case PF_8: for (int i = 0; i < n; i++) px[i] = pal_rgb(s, px[i]); break;
	case PF_16: case PF_32: for (int i = 0; i < n; i++) px[i] = raw_rgb(s, px[i]); break;
	}
}

void rgb_to_raw(const struct surf *s, uint32_t *px, int n)
{
	switch (s->fmt) {
	case PF_1: case PF_4: case PF_8: for (int i = 0; i < n; i++) px[i] = to_index(s, px[i]); break;
	case PF_16: case PF_32: for (int i = 0; i < n; i++) px[i] = rgb_raw(s, px[i]); break;
	}
}

uint32_t px_raw(const struct surf *s, COLORREF c)
{
	/* PALETTEINDEX(n) on a surface with a palette */
	if (c >> 24 == 1 && s->bpp <= 8) return c & 0xff;
	uint32_t v = (c & 0xff) << 16 | (c & 0xff00) | (c >> 16 & 0xff);
	rgb_to_raw(s, &v, 1);
	return v;
}

COLORREF px_color(const struct surf *s, uint32_t v)
{
	raw_to_rgb(s, &v, 1);
	return (v & 0xff) << 16 | (v & 0xff00) | (v >> 16 & 0xff);
}

/* ---- from one surface to another ---------------------------------------------------------- */

enum { XL_SAME, XL_TABLE, XL_KEY, XL_RGB };

static BOOL same_palette(const struct surf *a, const struct surf *b)
{
	if (a->pal == b->pal) return TRUE;
	return a->pal && b->pal && a->npal == b->npal && !memcmp(a->pal, b->pal, a->npal * sizeof *a->pal);
}

void xl_make(struct xl *x, const struct surf *d, const struct surf *s, COLORREF text, COLORREF back, COLORREF srcback)
{
	x->d = d;
	x->s = s;
	BOOL smono = s->fmt == PF_1 && !s->pal, dmono = d->fmt == PF_1 && !d->pal;
	if (smono && dmono) x->kind = XL_SAME;
	else if (smono) {
		x->kind = XL_TABLE;
		x->tab[0] = px_raw(d, text);
		x->tab[1] = px_raw(d, back);
	} else if (dmono) {
		x->kind = XL_KEY;
		x->key = px_raw(s, srcback);
		if (s->bpp > 8) { raw_to_rgb(s, &x->key, 1); x->key &= 0xffffff; }
	} else if (s->bpp <= 8) {
		if (s->bpp == d->bpp && same_palette(s, d)) { x->kind = XL_SAME; return; }
		x->kind = XL_TABLE;
		for (int i = 0; i < 1 << s->bpp; i++) x->tab[i] = pal_rgb(s, i);
		rgb_to_raw(d, x->tab, 1 << s->bpp);
	} else if (d->bpp > 8 && ((s->fmt >= PF_24 && d->fmt >= PF_24 && s->fmt != PF_32 && d->fmt != PF_32)
		|| (s->bpp == d->bpp && !memcmp(s->mask, d->mask, sizeof s->mask)))) x->kind = XL_SAME;
	else x->kind = XL_RGB;
}

void xl_row(const struct xl *x, uint32_t *px, int n)
{
	switch (x->kind) {
	case XL_TABLE: for (int i = 0; i < n; i++) px[i] = x->tab[px[i] & 255]; break;
	case XL_KEY:
		if (x->s->bpp > 8) raw_to_rgb(x->s, px, n);
		for (int i = 0; i < n; i++) px[i] = (px[i] & 0xffffff) == x->key;
		break;
	case XL_RGB: raw_to_rgb(x->s, px, n); rgb_to_raw(x->d, px, n); break;
	}
}

/* ---- raster operations ------------------------------------------------------------------------ */

/* drawing modes R2_* as ternary operations of the pen (P) and the destination */
int rop2_to_3(int r2)
{
	static const uint8_t r[17] = { 0xf0, 0x00, 0x05, 0x0a, 0x0f, 0x50, 0x55, 0x5a, 0x5f, 0xa0, 0xa5, 0xaa, 0xaf, 0xf0, 0xf5, 0xfa, 0xff };
	return r[r2 >= 1 && r2 <= 16 ? r2 : 0];
}

void rop_row(int rop, uint32_t *d, const uint32_t *s, const uint32_t *p, int n)
{
#define EACH(e) for (int i = 0; i < n; i++) d[i] = (e); break
	switch (rop) {
	case 0x00: EACH(0);
	case 0xff: EACH(~0u);
	case 0xaa: break;
	case 0x55: EACH(~d[i]);
	case 0xcc: EACH(s[i]);
	case 0x33: EACH(~s[i]);
	case 0xf0: EACH(p[i]);
	case 0x0f: EACH(~p[i]);
	case 0x5a: EACH(d[i] ^ p[i]);
	case 0x66: EACH(d[i] ^ s[i]);
	case 0x88: EACH(d[i] & s[i]);
	case 0xee: EACH(d[i] | s[i]);
	case 0x44: EACH(s[i] & ~d[i]);
	case 0x22: EACH(d[i] & ~s[i]);
	case 0xbb: EACH(d[i] | ~s[i]);
	case 0x11: EACH(~(d[i] | s[i]));
	case 0xc0: EACH(s[i] & p[i]);
	case 0xa0: EACH(d[i] & p[i]);
	case 0xfa: EACH(d[i] | p[i]);
	case 0xfb: EACH(d[i] | p[i] | ~s[i]);
	case 0xb8: EACH(p[i] ^ (s[i] & (d[i] ^ p[i])));
	case 0xe2: EACH(d[i] ^ (s[i] & (p[i] ^ d[i])));
	case 0xca: EACH(d[i] ^ (p[i] & (s[i] ^ d[i])));
	case 0xac: EACH(s[i] ^ (p[i] & (d[i] ^ s[i])));
	default:
		for (int i = 0; i < n; i++) {
			uint32_t D = d[i], S = s ? s[i] : 0, P = p ? p[i] : 0, v = 0;
			for (int k = 0; k < 8; k++) if (rop >> k & 1) v |= (k & 4 ? P : ~P) & (k & 2 ? S : ~S) & (k & 1 ? D : ~D);
			d[i] = v;
		}
	}
#undef EACH
}

static void fill32(uint32_t *p, int n, uint32_t v)
{
	while (n && ((ULONG_PTR)p & 15)) { *p++ = v; n--; }
	__m128i x = _mm_set1_epi32(v);
	for (; n >= 16; n -= 16, p += 16) {
		_mm_store_si128((__m128i *)p, x); _mm_store_si128((__m128i *)p + 1, x);
		_mm_store_si128((__m128i *)p + 2, x); _mm_store_si128((__m128i *)p + 3, x);
	}
	for (; n; n--) *p++ = v;
}

/* one solid value over a row */
static void row_fill(struct surf *s, int x, int y, int n, uint32_t v)
{
	uint8_t *p = surf_row(s, y);
	switch (s->fmt) {
	case PF_1:
		for (; n && (x & 7); x++, n--) { if (v & 1) p[x >> 3] |= 0x80 >> (x & 7); else p[x >> 3] &= ~(0x80 >> (x & 7)); }
		memset(p + (x >> 3), v & 1 ? 0xff : 0, n >> 3);
		for (x += n & ~7, n &= 7; n; x++, n--) { if (v & 1) p[x >> 3] |= 0x80 >> (x & 7); else p[x >> 3] &= ~(0x80 >> (x & 7)); }
		break;
	case PF_4: for (; n; x++, n--) p[x >> 1] = x & 1 ? (p[x >> 1] & 0xf0) | (v & 15) : (p[x >> 1] & 15) | (v & 15) << 4; break;
	case PF_8: memset(p + x, v, n); break;
	case PF_16: for (uint16_t *q = (uint16_t *)p + x; n; n--) *q++ = v; break;
	case PF_24: for (p += x * 3; n; n--, p += 3) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; } break;
	default: fill32((uint32_t *)p + x, n, v);
	}
}

/* ---- brushes ----------------------------------------------------------------------------------- */

void ink_solid(struct ink *k, const struct surf *s, COLORREF c)
{
	*k = (struct ink){ .solid = TRUE, .px = px_raw(s, c) };
}

void ink_done(struct ink *k)
{
	if (k->pat != k->small) mem_put(k->pat);
	if (k->mask != k->smallmask) mem_put(k->mask);
	k->pat = NULL;
	k->mask = NULL;
}

static inline int wrap(int v, int m) { v %= m; return v < 0 ? v + m : v; }

/* the pattern along a row */
static void ink_row(const struct ink *k, int x, int y, int n, uint32_t *o)
{
	if (k->solid) { fill32(o, n, k->px); return; }
	const uint32_t *p = k->pat + wrap(y - k->oy, k->h) * k->w;
	x = wrap(x - k->ox, k->w);
	for (int i = 0; i < n; i++) { o[i] = p[x]; if (++x == k->w) x = 0; }
}

/* the row again where the brush has holes */
static void ink_holes(const struct ink *k, int x, int y, int n, uint32_t *v, const uint32_t *old)
{
	const uint8_t *m = k->mask + wrap(y - k->oy, k->h) * k->w;
	x = wrap(x - k->ox, k->w);
	for (int i = 0; i < n; i++) { if (!m[x]) v[i] = old[i]; if (++x == k->w) x = 0; }
}

static void fill_part(struct surf *s, const RECT *r, const struct ink *k, int rop)
{
	int w = r->right - r->left;
	if (rop == 0xaa || (k->none && rop_uses_p(rop))) return;
	if (rop == 0xf0 && k->solid) { for (int y = r->top; y < r->bottom; y++) row_fill(s, r->left, y, w, k->px); return; }
	if (rop == 0 || rop == 0xff) { for (int y = r->top; y < r->bottom; y++) row_fill(s, r->left, y, w, rop ? ~0u : 0); return; }
	uint32_t p[CHUNK], d[CHUNK], old[CHUNK];
	BOOL holes = k->holes && !k->solid && k->mask, needd = rop_uses_d(rop) || holes;
	for (int y = r->top; y < r->bottom; y++) for (int x = r->left; x < r->right; x += CHUNK) {
		int n = min(CHUNK, r->right - x);
		if (rop_uses_p(rop)) ink_row(k, x, y, n, p);
		if (needd) row_get(s, x, y, n, d);
		if (holes) memcpy(old, d, n * 4);
		rop_row(rop, d, NULL, p, n);
		if (holes) ink_holes(k, x, y, n, d, old);
		row_put(s, x, y, n, d);
	}
}

/* calls `body` with RECT c = every part of `rect` that the clip lets through */
#define CLIPPED(surf, rect, clip, body) do { \
	RECT b_ = { 0, 0, (surf)->w, (surf)->h }, c; \
	if (!rect_and(&b_, &b_, (rect))) break; \
	if (!(clip)) { c = b_; body } \
	else if ((clip)->n && rect_and(&c, &b_, &(clip)->box)) { \
		const RECT *q_ = rgn_rects(clip); \
		RECT all_ = c; \
		for (int i_ = rgn_first(clip, all_.top); i_ < (clip)->n && q_[i_].top < all_.bottom; i_++) if (rect_and(&c, &all_, &q_[i_])) { body } \
	} } while (0)

void surf_fill(struct surf *s, const RECT *r, const struct ink *k, int rop, const struct rgn *clip)
{
	CLIPPED(s, r, clip, { fill_part(s, &c, k, rop); });
}

void surf_span(struct surf *s, int y, int l, int r, const struct ink *k, int rop, const struct rgn *clip)
{
	RECT x = { l, y, r, y + 1 };
	surf_fill(s, &x, k, rop, clip);
}

/* ---- copies ----------------------------------------------------------------------------------------- */

static void blit_part(struct surf *d, const RECT *r, const struct surf *s, int sx, int sy, const struct ink *k, const struct xl *x, int rop)
{
	int w = r->right - r->left, h = r->bottom - r->top;
	/* same memory: go in the direction that reads before it writes */
	BOOL same = d->bits == s->bits, up = same && (sy < r->top), left = same && sy == r->top && sx < r->left;
	if (rop == 0xcc && x->kind == XL_SAME && d->bpp == s->bpp && d->bpp >= 8) {
		int b = d->bpp / 8;
		for (int i = 0; i < h; i++) {
			int y = up ? h - 1 - i : i;
			memmove(surf_row(d, r->top + y) + (LONG_PTR)r->left * b, surf_row(s, sy + y) + (LONG_PTR)sx * b, (SIZE_T)w * b);
		}
		return;
	}
	uint32_t p[CHUNK], q[CHUNK], o[CHUNK];
	BOOL needd = rop_uses_d(rop), needp = rop_uses_p(rop) && k;
	int chunks = (w + CHUNK - 1) / CHUNK;
	for (int i = 0; i < h; i++) {
		int y = up ? h - 1 - i : i;
		for (int j = 0; j < chunks; j++) {
			int at = (left ? chunks - 1 - j : j) * CHUNK, n = min(CHUNK, w - at);
			row_get(s, sx + at, sy + y, n, q);
			xl_row(x, q, n);
			if (rop == 0xcc) { row_put(d, r->left + at, r->top + y, n, q); continue; }
			if (needp) ink_row(k, r->left + at, r->top + y, n, p);
			if (needd) row_get(d, r->left + at, r->top + y, n, o);
			rop_row(rop, o, q, needp ? p : q, n);
			row_put(d, r->left + at, r->top + y, n, o);
		}
	}
}

void surf_blit(struct surf *d, const RECT *dr, const struct surf *s, int sx, int sy, const struct ink *k, const struct xl *x, int rop, const struct rgn *clip)
{
	/* only where the source has pixels */
	RECT r = *dr, in = { dr->left - sx, dr->top - sy, dr->left - sx + s->w, dr->top - sy + s->h };
	if (!rect_and(&r, &r, &in)) return;
	sx += r.left - dr->left;
	sy += r.top - dr->top;
	if (clip && clip->n > 1 && d->bits == s->bits) {
		/* parts of one copy may feed each other: take the source aside */
		struct surf t = *s;
		RECT all = { 0, 0, d->w, d->h };
		RECT v = r;
		if (!rect_and(&v, &v, &all) || !rect_and(&v, &v, &clip->box)) return;
		sx += v.left - r.left; sy += v.top - r.top;
		t.w = v.right - v.left; t.h = v.bottom - v.top;
		t.stride = dib_stride(t.w + 32, 32);
		uint8_t *m = mem_raw((SIZE_T)t.stride * t.h);
		if (!m) return;
		t.bits = m;
		int off = 0;
		if (s->bpp >= 8) for (int y = 0; y < t.h; y++) memcpy(m + (SIZE_T)y * t.stride, surf_row(s, sy + y) + sx * (s->bpp / 8), (SIZE_T)t.w * (s->bpp / 8));
		else {
			off = sx & 7;
			for (int y = 0; y < t.h; y++) memcpy(m + (SIZE_T)y * t.stride, surf_row(s, sy + y) + (sx - off) * s->bpp / 8, ((t.w + off) * s->bpp + 7) / 8);
			t.w += off;
		}
		CLIPPED(d, &v, clip, { blit_part(d, &c, &t, off + c.left - v.left, c.top - v.top, k, x, rop); });
		mem_put(m);
		return;
	}
	CLIPPED(d, &r, clip, { blit_part(d, &c, s, sx + c.left - r.left, sy + c.top - r.top, k, x, rop); });
}

/* ---- stretching ----------------------------------------------------------------------------------------- */

struct stretch {
	const struct surf *s;
	RECT sr;
	int dw, dh, sw, sh;
	BOOL flipx, flipy;
	int mode;
	const struct xl *x;
	int *map;                       /* destination column to source column */
	int xfirst, xn;                 /* the columns that are visible */
	uint32_t *row;                  /* the finished row, raw destination values */
	uint32_t *src;                  /* a source row */
	int srcy, rowy0, rowy1;
	uint32_t *acc;                  /* averaging: r, g, b, a sums */
};

static inline int src_at(int i, int dn, int sn) { return (int)(((2 * (LONG64)i + 1) * sn) / (2 * (LONG64)dn)); }

static const uint32_t *source_row(struct stretch *t, int y)
{
	if (t->srcy != y) { row_get(t->s, t->sr.left, t->sr.top + y, t->sw, t->src); t->srcy = y; }
	return t->src;
}

/* rows y0..y1-1 of the source become one row; the removed ones are left out, ANDed or ORed as the mode says */
static void nearest_row(struct stretch *t, int y0, int y1)
{
	uint32_t *o = t->row;
	if (t->mode == COLORONCOLOR || (y1 - y0 <= 1 && t->sw <= t->dw)) {
		int y = y0 + (y1 - y0 - 1) / 2;
		if (t->s->bpp == 32) {
			const uint32_t *p = (const uint32_t *)surf_row(t->s, t->sr.top + y) + t->sr.left;
			for (int i = 0; i < t->xn; i++) o[i] = p[t->map[i]];
		} else {
			const uint32_t *p = source_row(t, y);
			for (int i = 0; i < t->xn; i++) o[i] = p[t->map[i]];
		}
		xl_row(t->x, o, t->xn);
		return;
	}
	BOOL and = t->mode != WHITEONBLACK;
	for (int y = y0; y < max(y1, y0 + 1); y++) {
		uint32_t *p = (uint32_t *)source_row(t, y);
		if (t->s->bpp > 8) raw_to_rgb(t->s, p, t->sw);
		for (int i = 0; i < t->xn; i++) {
			int d = t->flipx ? t->dw - 1 - (t->xfirst + i) : t->xfirst + i, a = (int)((LONG64)d * t->sw / t->dw), b = (int)((LONG64)(d + 1) * t->sw / t->dw);
			uint32_t v = p[min(a, t->sw - 1)];
			for (int k = a + 1; k < b; k++) v = and ? v & p[k] : v | p[k];
			o[i] = y == y0 ? v : and ? o[i] & v : o[i] | v;
		}
		t->srcy = -1;
	}
	if (t->s->bpp > 8) { if (t->x->kind == XL_KEY) { for (int i = 0; i < t->xn; i++) o[i] = (o[i] & 0xffffff) == t->x->key; } else rgb_to_raw(t->x->d, o, t->xn); }
	else xl_row(t->x, o, t->xn);
}

/* every destination pixel is the mean of the source area it covers */
static void average_row(struct stretch *t, int dy)
{
	/* in units of 1/dh source rows: the row covers from dy*sh to (dy+1)*sh */
	LONG64 a = (LONG64)dy * t->sh, b = a + t->sh;
	uint32_t *acc = t->acc;
	double fy = 1.0 / t->sh, fx = 1.0 / t->sw;
	memset(acc, 0, (SIZE_T)t->xn * 16);
	for (int y = (int)(a / t->dh); (LONG64)y * t->dh < b && y < t->sh; y++) {
		LONG64 c0 = max(a, (LONG64)y * t->dh), c1 = min(b, (LONG64)(y + 1) * t->dh);
		uint32_t wy = (uint32_t)((c1 - c0) * fy * 4096 + 0.5);
		uint32_t *p = (uint32_t *)source_row(t, y);
		if (!wy) continue;
		raw_to_rgb(t->s, p, t->sw);
		t->srcy = -1;
		for (int i = 0; i < t->xn; i++) {
			int d = t->flipx ? t->dw - 1 - (t->xfirst + i) : t->xfirst + i;
			LONG64 l = (LONG64)d * t->sw, r = l + t->sw;
			int x0 = (int)(l / t->dw), x1 = (int)((r + t->dw - 1) / t->dw);
			uint32_t sb = 0, sg = 0, sr = 0, sa = 0;
			if (x1 - x0 <= 1) { uint32_t v = p[x0]; sb = (v & 255) << 8; sg = (v >> 8 & 255) << 8; sr = (v >> 16 & 255) << 8; sa = (v >> 24) << 8; }
			else {
				double tb = 0, tg = 0, tr = 0, ta = 0;
				for (int x = x0; x < x1 && x < t->sw; x++) {
					double wx = (min(r, (LONG64)(x + 1) * t->dw) - max(l, (LONG64)x * t->dw)) * fx;
					uint32_t v = p[x];
					tb += (v & 255) * wx; tg += (v >> 8 & 255) * wx; tr += (v >> 16 & 255) * wx; ta += (v >> 24) * wx;
				}
				sb = (uint32_t)(tb * 256 + .5); sg = (uint32_t)(tg * 256 + .5); sr = (uint32_t)(tr * 256 + .5); sa = (uint32_t)(ta * 256 + .5);
			}
			acc[i * 4] += sb * wy >> 4; acc[i * 4 + 1] += sg * wy >> 4; acc[i * 4 + 2] += sr * wy >> 4; acc[i * 4 + 3] += sa * wy >> 4;
		}
	}
	for (int i = 0; i < t->xn; i++) {
		uint32_t v[4];
		for (int k = 0; k < 4; k++) { v[k] = (acc[i * 4 + k] + 0x8000) >> 16; if (v[k] > 255) v[k] = 255; }
		t->row[i] = v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24;
	}
	if (t->x->kind == XL_KEY) { for (int i = 0; i < t->xn; i++) t->row[i] = (t->row[i] & 0xffffff) == t->x->key; }
	else rgb_to_raw(t->x->d, t->row, t->xn);
}

/*
 * dr: where the whole picture goes, sr: where it comes from, both ordered and
 * sr inside the source; mirrored when flipx or flipy.
 */
void surf_stretch(struct surf *d, const RECT *dr, BOOL flipx, BOOL flipy, const struct surf *s, const RECT *sr, const struct ink *k, const struct xl *x, int rop, int mode, const struct rgn *clip)
{
	struct stretch t = { .s = s, .sr = *sr, .dw = dr->right - dr->left, .dh = dr->bottom - dr->top, .sw = sr->right - sr->left, .sh = sr->bottom - sr->top,
		.flipx = flipx, .flipy = flipy, .mode = mode, .x = x, .srcy = -1, .rowy0 = -1 };
	RECT v = { 0, 0, d->w, d->h };
	if (t.dw <= 0 || t.dh <= 0 || t.sw <= 0 || t.sh <= 0 || !rect_and(&v, &v, dr)) return;
	if (clip && (!clip->n || !rect_and(&v, &v, &clip->box))) return;
	struct surf copy;
	uint8_t *aside = NULL;
	if (d->bits == s->bits) {
		/* source and destination overlap: work from a copy */
		copy = *s;
		copy.stride = dib_stride(s->w, s->bpp);
		copy.bits = aside = mem_raw((SIZE_T)copy.stride * s->h);
		if (!aside) return;
		for (int y = 0; y < s->h; y++) memcpy(surf_row(&copy, y), surf_row(s, y), copy.stride);
		t.s = &copy;
	}
	t.xfirst = v.left - dr->left;
	t.xn = v.right - v.left;
	BOOL smooth = mode == HALFTONE && !(s->fmt == PF_1 && !s->pal);
	/* what follows is one block: map, row, row to combine, pattern, source row, sums */
	SIZE_T n = (SIZE_T)t.xn * 4;
	uint8_t *m = mem_raw(n * 4 + (SIZE_T)t.sw * 4 + (smooth ? n * 4 : 0) + 64);
	if (!m) { mem_put(aside); return; }
	t.map = (int *)m;
	t.row = (uint32_t *)(m + n);
	uint32_t *o = (uint32_t *)(m + n * 2), *p = (uint32_t *)(m + n * 3);
	t.src = (uint32_t *)(m + n * 4);
	t.acc = (uint32_t *)(m + n * 4 + (SIZE_T)t.sw * 4);
	for (int i = 0; i < t.xn; i++) { int c = src_at(t.xfirst + i, t.dw, t.sw); t.map[i] = flipx ? t.sw - 1 - c : c; }
	BOOL needd = rop_uses_d(rop), needp = rop_uses_p(rop) && k;
	for (int y = v.top; y < v.bottom; y++) {
		int dy = y - dr->top;
		if (flipy) dy = t.dh - 1 - dy;
		if (smooth) average_row(&t, dy);
		else {
			int y0 = (int)((LONG64)dy * t.sh / t.dh), y1 = (int)((LONG64)(dy + 1) * t.sh / t.dh);
			if (t.sh <= t.dh || mode == COLORONCOLOR) { y0 = src_at(dy, t.dh, t.sh); y1 = y0 + 1; }
			if (y0 != t.rowy0 || y1 != t.rowy1) { nearest_row(&t, y0, y1); t.rowy0 = y0; t.rowy1 = y1; }
		}
		const uint32_t *from = t.row;
		if (rop != 0xcc) {
			if (needd) row_get(d, v.left, y, t.xn, o);
			if (needp) ink_row(k, v.left, y, t.xn, p);
			rop_row(rop, o, t.row, needp ? p : t.row, t.xn);
			from = o;
		}
		RECT line = { v.left, y, v.right, y + 1 };
		CLIPPED(d, &line, clip, { row_put(d, c.left, y, c.right - c.left, from + (c.left - v.left)); });
	}
	mem_put(m);
	mem_put(aside);
}
