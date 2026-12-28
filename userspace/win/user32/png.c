/* SPDX-License-Identifier: EUPL-1.2 */
/* png.c: reads the PNG pictures inside of icons (RFC 1950, 1951, 2083) */
#include "user.h"

/* ---- inflate: canonical Huffman codes, one bit at a time through counts of each length ----------------------- */

struct in { const BYTE *p; DWORD n, at; uint32_t bits; int have; BOOL bad; };
struct code { WORD count[16], sym[288]; };

static uint32_t take(struct in *s, int n)
{
	while (s->have < n) { if (s->at >= s->n) { s->bad = TRUE; return 0; } s->bits |= (uint32_t)s->p[s->at++] << s->have; s->have += 8; }
	uint32_t v = s->bits & ((1u << n) - 1);
	s->bits >>= n;
	s->have -= n;
	return v;
}
static void code_make(struct code *c, const BYTE *len, int n)
{
	WORD off[16];
	memset(c->count, 0, sizeof c->count);
	for (int i = 0; i < n; i++) c->count[len[i]]++;
	c->count[0] = 0;
	off[1] = 0;
	for (int i = 1; i < 15; i++) off[i + 1] = off[i] + c->count[i];
	for (int i = 0; i < n; i++) if (len[i]) c->sym[off[len[i]]++] = (WORD)i;
}
static int symbol(struct in *s, const struct code *c)
{
	int v = 0, first = 0, at = 0;
	for (int l = 1; l < 16; l++) {
		v |= (int)take(s, 1);
		int k = c->count[l];
		if (v - k < first) return c->sym[at + (v - first)];
		at += k;
		first = (first + k) << 1;
		v <<= 1;
		if (s->bad) break;
	}
	s->bad = TRUE;
	return 0;
}
static DWORD inflate(const BYTE *p, DWORD n, BYTE *o, DWORD max)
{
	static const WORD lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
	static const BYTE lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
	static const WORD dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
	static const BYTE order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
	struct in s = { p, n, 2, 0, 0, FALSE };          /* past the two bytes of zlib */
	struct code lit, dist;
	DWORD k = 0;
	for (BOOL last = FALSE; !last && !s.bad;) {
		last = (BOOL)take(&s, 1);
		int kind = (int)take(&s, 2);
		if (kind == 0) {
			s.bits = 0; s.have = 0;
			if (s.at + 4 > s.n) return 0;
			DWORD l = s.p[s.at] | (DWORD)s.p[s.at + 1] << 8;
			s.at += 4;
			if (s.at + l > s.n || k + l > max) return 0;
			memcpy(o + k, s.p + s.at, l);
			k += l;
			s.at += l;
			continue;
		}
		if (kind == 3) return 0;
		BYTE len[320] = { 0 };
		if (kind == 1) {
			for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
			code_make(&lit, len, 288);
			for (int i = 0; i < 30; i++) len[i] = 5;
			code_make(&dist, len, 30);
		} else {
			int nl = (int)take(&s, 5) + 257, nd = (int)take(&s, 5) + 1, nc = (int)take(&s, 4) + 4, i = 0;
			BYTE cl[19] = { 0 };
			for (int j = 0; j < nc; j++) cl[order[j]] = (BYTE)take(&s, 3);
			code_make(&lit, cl, 19);
			while (i < nl + nd && !s.bad) {
				int v = symbol(&s, &lit), r = 1;
				BYTE x = (BYTE)v;
				if (v == 16) { if (!i) return 0; x = len[i - 1]; r = 3 + (int)take(&s, 2); }
				else if (v == 17) { x = 0; r = 3 + (int)take(&s, 3); }
				else if (v == 18) { x = 0; r = 11 + (int)take(&s, 7); }
				if (i + r > nl + nd) return 0;
				while (r--) len[i++] = x;
			}
			code_make(&lit, len, nl);
			code_make(&dist, len + nl, nd);
		}
		for (;;) {
			int v = symbol(&s, &lit);
			if (s.bad) return 0;
			if (v == 256) break;
			if (v < 256) { if (k >= max) return k; o[k++] = (BYTE)v; continue; }
			v -= 257;
			if (v >= 29) return 0;
			DWORD l = lbase[v] + take(&s, lext[v]);
			int d = symbol(&s, &dist);
			if (d >= 30 || s.bad) return 0;
			DWORD back = dbase[d] + take(&s, d < 2 ? 0 : d / 2 - 1);
			if (back > k) return 0;
			for (; l && k < max; l--, k++) o[k] = o[k - back];
		}
	}
	return k;
}

/* ---- the picture ------------------------------------------------------------------------------------------------ */

static DWORD be32(const BYTE *p) { return (DWORD)p[0] << 24 | (DWORD)p[1] << 16 | (DWORD)p[2] << 8 | p[3]; }
static int near_of(int a, int b, int c) { int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c); return pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }

/* pixels as 0xAARRGGBB, colours multiplied with alpha; free with mem_put */
uint32_t *png_read(const BYTE *p, DWORD n, int *pw, int *ph)
{
	static const BYTE sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
	static const BYTE parts[7] = { 1, 0, 3, 1, 2, 0, 4 };
	const BYTE *pal = NULL, *trns = NULL;
	DWORD npal = 0, ntrns = 0, zn = 0;
	if (n < 33 || memcmp(p, sig, 8) || be32(p + 12) != 0x49484452) return NULL;
	int w = (int)be32(p + 16), h = (int)be32(p + 20), depth = p[24], type = p[25];
	if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || type > 6 || !parts[type] || p[28]) return NULL;      /* no interlacing */
	AUTOFREE BYTE *z = mem_raw(n), *raw = NULL;
	for (DWORD at = 8; at + 12 <= n;) {
		DWORD l = be32(p + at), k = be32(p + at + 4);
		if (l > n - at - 12) break;
		if (k == 0x504c5445) { pal = p + at + 8; npal = l / 3; }
		else if (k == 0x74524e53) { trns = p + at + 8; ntrns = l; }
		else if (k == 0x49444154) { if (z) memcpy(z + zn, p + at + 8, l); zn += l; }
		at += l + 12;
	}
	int bpp = parts[type] * depth, row = (w * bpp + 7) / 8, step = max(bpp / 8, 1);
	DWORD need = (DWORD)(row + 1) * h;
	raw = mem_get(need + 8);
	if (!raw || !z || inflate(z, zn, raw, need) < need) return NULL;
	uint32_t *o = mem_raw((SIZE_T)w * h * 4);
	if (!o) return NULL;
	for (int y = 0; y < h; y++) {
		BYTE *c = raw + (SIZE_T)y * (row + 1) + 1, *u = y ? c - row - 1 : NULL;
		for (int x = 0; x < row; x++) {
			int a = x >= step ? c[x - step] : 0, b = u ? u[x] : 0, d = u && x >= step ? u[x - step] : 0;
			switch (c[-1]) {
			case 1: c[x] = (BYTE)(c[x] + a); break;
			case 2: c[x] = (BYTE)(c[x] + b); break;
			case 3: c[x] = (BYTE)(c[x] + (a + b) / 2); break;
			case 4: c[x] = (BYTE)(c[x] + near_of(a, b, d)); break;
			}
		}
		for (int x = 0; x < w; x++) {
			unsigned v[4] = { 0, 0, 0, 255 };
			for (int i = 0; i < parts[type]; i++) {
				int at = x * parts[type] + i;
				v[i] = depth == 16 ? c[at * 2] : depth == 8 ? c[at] : c[at * depth / 8] >> (8 - depth - at * depth % 8) & ((1 << depth) - 1);
			}
			unsigned r, g, b, a = 255;
			if (type == 3) { unsigned i = v[0]; r = g = b = 0; if (i < npal) { r = pal[3 * i]; g = pal[3 * i + 1]; b = pal[3 * i + 2]; } a = i < ntrns ? trns[i] : 255; }
			else if (type == 0 || type == 4) { r = g = b = depth < 8 ? v[0] * 255 / ((1u << depth) - 1) : v[0]; if (type == 4) a = v[1]; else if (ntrns >= 2 && v[0] == trns[1]) a = 0; }
			else { r = v[0]; g = v[1]; b = v[2]; if (type == 6) a = v[3]; else if (ntrns >= 6 && r == trns[1] && g == trns[3] && b == trns[5]) a = 0; }
			o[(SIZE_T)y * w + x] = a << 24 | (r * a + 127) / 255 << 16 | (g * a + 127) / 255 << 8 | (b * a + 127) / 255;
		}
	}
	*pw = w;
	*ph = h;
	return o;
}

/* ---- writing: rows as they are, in blocks without compression ------------------------------------------------------------------- */

static uint32_t crc(uint32_t c, const BYTE *p, SIZE_T n)
{
	static uint32_t t[256];
	if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ v >> 1 : v >> 1; t[i] = v; }
	for (c = ~c; n--; p++) c = t[(c ^ *p) & 255] ^ c >> 8;
	return ~c;
}
static BYTE *put32(BYTE *p, uint32_t v) { p[0] = (BYTE)(v >> 24); p[1] = (BYTE)(v >> 16); p[2] = (BYTE)(v >> 8); p[3] = (BYTE)v; return p + 4; }
static BYTE *chunk_end(BYTE *start, BYTE *p) { put32(start, (uint32_t)(p - start - 8)); return put32(p, crc(0, start + 4, (SIZE_T)(p - start - 4))); }

/* rows from the top, 0xAARRGGBB; free with mem_put */
BYTE *png_write(const uint32_t *px, int w, int h, DWORD *size)
{
	SIZE_T row = (SIZE_T)w * 4 + 1, raw = row * h, blocks = raw / 65535 + 1;
	BYTE *o = mem_raw(8 + 25 + 12 + 2 + blocks * 5 + raw + 4 + 12), *p = o, *c;
	*size = 0;
	if (!o) return NULL;
	memcpy(p, "\x89PNG\r\n\x1a\n", 8);
	p += 8;
	c = p;
	memcpy(p + 4, "IHDR", 4);
	p = put32(put32(p + 8, (uint32_t)w), (uint32_t)h);
	memcpy(p, "\x08\x06\0\0\0", 5);
	p = chunk_end(c, p + 5);
	c = p;
	memcpy(p + 4, "IDAT", 4);
	p += 8;
	*p++ = 0x78; *p++ = 0x01;
	uint32_t a = 1, b = 0;
	SIZE_T left = raw, room = 0;
	for (int y = 0; y < h; y++) for (SIZE_T x = 0; x < row; x++) {
		if (!room) { room = min(left, (SIZE_T)65535); left -= room; *p++ = !left; *p++ = (BYTE)room; *p++ = (BYTE)(room >> 8); *p++ = (BYTE)~room; *p++ = (BYTE)(~room >> 8); }
		uint32_t v = x ? px[(SIZE_T)y * w + (x - 1) / 4] : 0;
		static const BYTE shift[4] = { 16, 8, 0, 24 };
		BYTE q = x ? (BYTE)(v >> shift[(x - 1) & 3]) : 0;
		*p++ = q;
		room--;
		a = (a + q) % 65521;
		b = (b + a) % 65521;
	}
	p = chunk_end(c, put32(p, b << 16 | a));
	c = p;
	memcpy(p + 4, "IEND", 4);
	p = chunk_end(c, p + 8);
	*size = (DWORD)(p - o);
	return o;
}
