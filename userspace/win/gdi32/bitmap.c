/* SPDX-License-Identifier: EUPL-1.2 */
/* bitmap.c: bitmaps, DIBs, and the calls that copy pixels */
#include "gdi.h"

/* ---- device independent bitmaps ------------------------------------------------------ */

/* any of the documented headers as a BITMAPINFOHEADER */
int dib_header(const BITMAPINFO *bi, BITMAPINFOHEADER *h, DWORD masks[3], int *ncolors, SIZE_T *size)
{
	DWORD hs = bi->bmiHeader.biSize;
	memset(h, 0, sizeof *h);
	if (hs == sizeof(BITMAPCOREHEADER)) {
		const BITMAPCOREHEADER *c = (const BITMAPCOREHEADER *)bi;
		*h = (BITMAPINFOHEADER){ sizeof *h, c->bcWidth, c->bcHeight, c->bcPlanes, c->bcBitCount, BI_RGB, 0, 0, 0, 0, 0 };
	} else if (hs >= sizeof(BITMAPINFOHEADER)) memcpy(h, bi, sizeof *h);
	else return 0;
	h->biSize = sizeof *h;
	int bpp = h->biBitCount;
	if (h->biWidth <= 0 || !h->biHeight || h->biHeight == INT_MIN || h->biWidth > 0x3ffffff || (bpp != 0 && bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)) return 0;
	BOOL fields = h->biCompression == BI_BITFIELDS || h->biCompression == 6 /* BI_ALPHABITFIELDS */;
	*ncolors = bpp && bpp <= 8 ? h->biClrUsed && h->biClrUsed <= 1u << bpp ? (int)h->biClrUsed : 1 << bpp : h->biClrUsed <= 256 ? (int)h->biClrUsed : 0;
	*size = hs + (SIZE_T)*ncolors * (hs == sizeof(BITMAPCOREHEADER) ? 3 : 4);
	if (fields && hs == sizeof(BITMAPINFOHEADER)) *size += h->biCompression == BI_BITFIELDS ? 12 : 16;
	if (fields) { if (bpp != 16 && bpp != 32) return 0; memcpy(masks, (const BYTE *)bi + sizeof(BITMAPINFOHEADER), 12); }
	else if (bpp == 16) { masks[0] = 0x7c00; masks[1] = 0x3e0; masks[2] = 0x1f; }
	else { masks[0] = 0xff0000; masks[1] = 0xff00; masks[2] = 0xff; }
	return bpp ? bpp : 1;
}

static void dib_colors(struct dc *dc, const BITMAPINFO *bi, UINT usage, int bpp, int n, RGBQUAD *q)
{
	const BYTE *t = (const BYTE *)bi + bi->bmiHeader.biSize;
	BOOL core = bi->bmiHeader.biSize == sizeof(BITMAPCOREHEADER);
	memset(q, 0, 256 * sizeof *q);
	if (usage == DIB_PAL_COLORS) {
		const struct pal *p = dc ? ob_get(dc->s.pal, OBJ_PAL) : NULL;
		for (int i = 0; i < n; i++) {
			WORD k = ((const WORD *)t)[i];
			if (p && p->n) { const PALETTEENTRY *e = &p->e[k % p->n]; q[i] = (RGBQUAD){ e->peBlue, e->peGreen, e->peRed, 0 }; }
		}
	} else if (usage == 2 /* DIB_PAL_INDICES */) {
		const struct surf *s = dc ? dc->surf : NULL;
		for (int i = 0; i < 1 << bpp; i++) if (s && s->pal && i < s->npal) q[i] = s->pal[i];
	} else if (core) for (int i = 0; i < n; i++, t += 3) q[i] = (RGBQUAD){ t[0], t[1], t[2], 0 };
	else memcpy(q, t, (SIZE_T)n * 4);
}

BOOL dib_surf(struct dc *dc, const BITMAPINFO *bi, UINT usage, const void *bits, struct surf *s, RGBQUAD q[256])
{
	BITMAPINFOHEADER h;
	DWORD m[3];
	int n;
	SIZE_T size;
	memset(s, 0, sizeof *s);
	if (!dib_header(bi, &h, m, &n, &size) || !h.biBitCount || h.biCompression == BI_RLE4 || h.biCompression == BI_RLE8) return FALSE;
	if (usage == DIB_PAL_COLORS) size -= (SIZE_T)n * 2;
	if (!bits) bits = (const BYTE *)bi + size;
	s->w = h.biWidth;
	s->h = abs(h.biHeight);
	surf_format(s, h.biBitCount);
	if (h.biBitCount > 8) surf_masks(s, m[0], m[1], m[2]);
	else { dib_colors(dc, bi, usage, h.biBitCount, n, q); s->pal = q; s->npal = n; }
	int st = dib_stride(s->w, s->bpp);
	s->stride = h.biHeight > 0 ? -st : st;
	s->bits = (uint8_t *)bits + (h.biHeight > 0 ? (SIZE_T)(s->h - 1) * st : 0);
	return TRUE;
}

/* run length coded DIBs become a plain one; pixels the code skips stay 0 and are marked in `seen` when that is not NULL */
static uint8_t *rle_decode(const BITMAPINFOHEADER *h, const BYTE *p, SIZE_T len, struct surf *s)
{
	BOOL four = h->biCompression == BI_RLE4;
	int st = dib_stride(h->biWidth, h->biBitCount), x = 0, y = 0;
	uint8_t *m = mem_get((SIZE_T)st * h->biHeight);
	const BYTE *e = p + len;
	if (!m) return NULL;
	s->stride = -st;
	s->bits = m + (SIZE_T)(h->biHeight - 1) * st;
#define PUT(v) do { if (x < h->biWidth && y < h->biHeight) { uint8_t *q_ = m + (SIZE_T)y * st; \
	if (four) q_[x >> 1] = x & 1 ? (q_[x >> 1] & 0xf0) | (v) : (q_[x >> 1] & 15) | (v) << 4; else q_[x] = (v); } x++; } while (0)
	while (p + 1 < e) {
		int n = p[0], v = p[1];
		p += 2;
		if (n) { for (int i = 0; i < n; i++) PUT(four ? i & 1 ? v & 15 : v >> 4 : v); continue; }
		if (v == 0) { x = 0; y++; continue; }
		if (v == 1) break;
		if (v == 2) { if (p + 1 >= e) break; x += p[0]; y += p[1]; p += 2; continue; }
		int bytes = four ? (v + 1) / 2 : v;
		if (p + bytes > e) break;
		for (int i = 0; i < v; i++) PUT(four ? i & 1 ? p[i / 2] & 15 : p[i / 2] >> 4 : p[i]);
		p += (bytes + 1) & ~1;
	}
#undef PUT
	return m;
}

static BOOL is_rle(const BITMAPINFO *bi)
{
	return bi->bmiHeader.biSize >= sizeof(BITMAPINFOHEADER) && (bi->bmiHeader.biCompression == BI_RLE4 || bi->bmiHeader.biCompression == BI_RLE8);
}

/* as dib_surf, also for run length coding; *mem is to be freed */
static BOOL dib_open(struct dc *dc, const BITMAPINFO *bi, UINT usage, const void *bits, struct surf *s, RGBQUAD q[256], uint8_t **mem)
{
	*mem = NULL;
	if (!is_rle(bi)) return dib_surf(dc, bi, usage, bits, s, q);
	BITMAPINFOHEADER h;
	DWORD m[3];
	int n;
	SIZE_T size;
	if (!dib_header(bi, &h, m, &n, &size) || h.biHeight < 0) return FALSE;
	memset(s, 0, sizeof *s);
	s->w = h.biWidth;
	s->h = h.biHeight;
	surf_format(s, h.biBitCount);
	dib_colors(dc, bi, usage, h.biBitCount, n, q);
	s->pal = q;
	s->npal = n;
	*mem = rle_decode(&h, bits, h.biSizeImage ? h.biSizeImage : (SIZE_T)-1 / 4, s);
	return *mem != NULL;
}

/* ---- making and freeing ------------------------------------------------------------------ */

static struct bitmap *bitmap_new(int w, int h, int bpp, HGDIOBJ *out)
{
	if (w <= 0 || h <= 0 || (LONG64)w * h > 0x40000000) { SetLastError(ERROR_INVALID_PARAMETER); *out = NULL; return NULL; }
	struct bitmap *b = ob_new(OBJ_BITMAP, sizeof *b, out);
	if (!b) return NULL;
	b->s.w = w;
	b->s.h = h;
	surf_format(&b->s, bpp <= 1 ? 1 : bpp <= 4 ? 4 : bpp <= 8 ? 8 : bpp <= 16 ? 16 : bpp <= 24 ? 24 : 32);
	b->s.stride = ((w * b->s.bpp + 15) >> 4) * 2;           /* device bitmaps: rows end on a WORD */
	return b;
}

/* zeroed pages; big ones come from the kernel, which does not touch them before they are used */
static void *pixels_new(SIZE_T n) { return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }

static void grey_palette(struct bitmap *b)
{
	if (b->s.bpp == 1 || b->s.bpp > 8) return;
	const struct pal *p = ob_get(GetStockObject(DEFAULT_PALETTE), OBJ_PAL);
	int n = 1 << b->s.bpp;
	for (int i = 0; p && i < 20; i++) {
		int at = i < 10 || n == 16 ? i : n - 20 + i;
		if (at < n) b->colors[at] = (RGBQUAD){ p->e[i].peBlue, p->e[i].peGreen, p->e[i].peRed, 0 };
	}
	b->s.pal = b->colors;
	b->s.npal = n;
}

EXPORT HBITMAP WINAPI CreateBitmap(int w, int h, UINT planes, UINT bpp, const void *bits)
{
	HGDIOBJ o;
	if (!w || !h) return GetStockObject(DEFAULT_BITMAP);
	struct bitmap *b = bitmap_new(w, h, planes * bpp, &o);
	if (!b) return NULL;
	b->s.bits = pixels_new((SIZE_T)b->s.stride * h + 16);
	if (!b->s.bits) { ob_free(&b->g); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	grey_palette(b);
	if (bits) memcpy(b->s.bits, bits, (SIZE_T)b->s.stride * h);
	return o;
}
EXPORT HBITMAP WINAPI CreateBitmapIndirect(const BITMAP *bm)
{
	if (!bm || bm->bmType) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	HBITMAP h = CreateBitmap(bm->bmWidth, abs(bm->bmHeight), bm->bmPlanes, bm->bmBitsPixel, NULL);
	struct bitmap *b = ob_get(h, OBJ_BITMAP);
	if (b && bm->bmBits) for (int y = 0; y < b->s.h; y++) memcpy(surf_row(&b->s, y), (const BYTE *)bm->bmBits + (LONG_PTR)y * bm->bmWidthBytes, min(b->s.stride, (int)bm->bmWidthBytes));
	return h;
}
EXPORT HBITMAP WINAPI CreateCompatibleBitmap(HDC hdc, int w, int h)
{
	struct dc *dc = dc_get(hdc);
	if (!dc) return NULL;
	if (!w || !h) return GetStockObject(DEFAULT_BITMAP);
	if (dc->g.type != OBJ_MEMDC) return CreateBitmap(w, h, 1, 32, NULL);
	struct bitmap *b = dc_bitmap(dc);
	if (!b->dib || b->s.bpp > 8) return CreateBitmap(w, h, 1, b->s.bpp, NULL);
	/* a DIB section with a colour table: the new one has the same */
	struct { BITMAPINFOHEADER h; RGBQUAD q[256]; } bi = { { sizeof(BITMAPINFOHEADER), w, h, 1, b->s.bpp, BI_RGB, 0, 0, 0, 0, 0 }, { { 0 } } };
	memcpy(bi.q, b->colors, sizeof bi.q);
	void *p;
	return CreateDIBSection(NULL, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &p, NULL, 0);
}
EXPORT HBITMAP WINAPI CreateDiscardableBitmap(HDC hdc, int w, int h) { return CreateCompatibleBitmap(hdc, w, h); }

EXPORT HBITMAP WINAPI CreateDIBSection(HDC hdc, const BITMAPINFO *bi, UINT usage, void **bits, HANDLE section, DWORD offset)
{
	BITMAPINFOHEADER h;
	DWORD m[3];
	int n;
	SIZE_T size;
	HGDIOBJ o;
	if (bits) *bits = NULL;
	if (!bi || !dib_header(bi, &h, m, &n, &size) || !h.biBitCount || h.biCompression == BI_RLE4 || h.biCompression == BI_RLE8) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	int st = dib_stride(h.biWidth, h.biBitCount), rows = abs(h.biHeight);
	SIZE_T bytes = (SIZE_T)st * rows;
	struct bitmap *b = bitmap_new(h.biWidth, rows, h.biBitCount, &o);
	if (!b) return NULL;
	uint8_t *p;
	if (section) {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		DWORD base = offset & ~(si.dwAllocationGranularity - 1);
		b->view = MapViewOfFile(section, FILE_MAP_WRITE, 0, base, bytes + (offset - base));
		p = b->view ? (uint8_t *)b->view + (offset - base) : NULL;
	} else p = pixels_new(bytes + 16);
	if (!p) { ob_free(&b->g); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	b->dib = TRUE;
	b->section = section;
	b->offset = section ? offset : 0;
	b->app = p;
	b->s.stride = h.biHeight > 0 ? -st : st;
	b->s.bits = h.biHeight > 0 ? p + bytes - st : p;
	b->bih = h;
	b->bih.biSizeImage = (DWORD)bytes;
	b->bih.biPlanes = 1;
	if (h.biBitCount > 8) {
		surf_masks(&b->s, m[0], m[1], m[2]);
		if (h.biBitCount != 24) {
			if (h.biCompression == BI_BITFIELDS || h.biBitCount == 16) memcpy(b->fields, m, sizeof b->fields);
			if (h.biBitCount == 16) b->bih.biCompression = BI_BITFIELDS;
		}
	} else {
		struct dc *dc = hdc ? ob_get(hdc, 0) : NULL;
		dib_colors(dc, bi, usage, h.biBitCount, n, b->colors);
		b->s.pal = b->colors;
		b->s.npal = 1 << h.biBitCount;
		b->bih.biClrUsed = 1 << h.biBitCount;
	}
	if (bits) *bits = p;
	return o;
}

/* called when the bitmap goes away */
void bitmap_released(struct bitmap *b)
{
	surf_done(&b->s);
	if (b->view) UnmapViewOfFile(b->view);
	else if (b->dib) VirtualFree(b->app, 0, MEM_RELEASE);
	else if (b->s.bits) VirtualFree(b->s.bits, 0, MEM_RELEASE);
}

EXPORT LONG WINAPI GetBitmapBits(HBITMAP h, LONG max, LPVOID out)
{
	struct bitmap *b = ob_get(h, OBJ_BITMAP);
	if (!b) return 0;
	int st = ((b->s.w * b->s.bpp + 15) >> 4) * 2;
	LONG all = st * b->s.h, done = 0;
	if (!out) return all;
	if (max < 0 || max > all) max = all;
	for (int y = 0; done < max; y++) { int n = min(st, max - done); memcpy((BYTE *)out + done, surf_row(&b->s, y), n); done += n; }
	return done;
}
EXPORT LONG WINAPI SetBitmapBits(HBITMAP h, DWORD max, const void *in)
{
	struct bitmap *b = ob_get(h, OBJ_BITMAP);
	if (!b || !in) return 0;
	int st = ((b->s.w * b->s.bpp + 15) >> 4) * 2;
	LONG all = st * b->s.h, len = (LONG)max < 0 ? -(LONG)max : (LONG)max, done = 0;
	len = min(len, all);
	for (int y = 0; done < len; y++) { int n = min(st, len - done); memcpy(surf_row(&b->s, y), (const BYTE *)in + done, n); done += n; }
	return done;
}
EXPORT WINBOOL WINAPI GetBitmapDimensionEx(HBITMAP h, LPSIZE s) { struct bitmap *b = ob_get(h, OBJ_BITMAP); if (b) *s = b->dim; return b != NULL; }
EXPORT WINBOOL WINAPI SetBitmapDimensionEx(HBITMAP h, int w, int ht, LPSIZE old)
{
	struct bitmap *b = ob_get(h, OBJ_BITMAP);
	if (!b) return FALSE;
	if (old) *old = b->dim;
	b->dim = (SIZE){ w, ht };
	return TRUE;
}

EXPORT UINT WINAPI SetDIBColorTable(HDC hdc, UINT first, UINT n, const RGBQUAD *q)
{
	struct dc *dc = dc_get(hdc);
	struct bitmap *b = dc && dc->g.type == OBJ_MEMDC ? dc_bitmap(dc) : NULL;
	if (!b || !b->dib || b->s.bpp > 8 || first >= (UINT)b->s.npal) return 0;
	n = min(n, (UINT)b->s.npal - first);
	memcpy(b->colors + first, q, n * sizeof *q);
	for (UINT i = 0; i < n; i++) b->colors[first + i].rgbReserved = 0;
	surf_palette_changed(&b->s);
	return n;
}
EXPORT UINT WINAPI GetDIBColorTable(HDC hdc, UINT first, UINT n, RGBQUAD *q)
{
	struct dc *dc = dc_get(hdc);
	struct bitmap *b = dc && dc->g.type == OBJ_MEMDC ? dc_bitmap(dc) : NULL;
	if (!b || !b->dib || b->s.bpp > 8 || first >= (UINT)b->s.npal) return 0;
	n = min(n, (UINT)b->s.npal - first);
	memcpy(q, b->colors + first, n * sizeof *q);
	return n;
}

/* ---- DIB to bitmap and back ------------------------------------------------------------------ */

EXPORT int WINAPI SetDIBits(HDC hdc, HBITMAP hbm, UINT first, UINT lines, const void *bits, const BITMAPINFO *bi, UINT usage)
{
	struct bitmap *b = ob_get(hbm, OBJ_BITMAP);
	struct dc *dc = hdc ? ob_get(hdc, 0) : NULL;
	struct surf s;
	RGBQUAD q[256];
	uint8_t *mem;
	if (!b || !bi || !bits) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	if (!dib_open(dc, bi, usage, bits, &s, q, &mem)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	int total = s.h;
	if (first >= (UINT)total) { mem_put(mem); return 0; }
	lines = min(lines, total - first);
	/* `bits` begins with scan line `first`: count from the bottom of a bottom-up DIB */
	int top = s.stride < 0 ? total - (int)(first + lines) : (int)first;
	if (!mem) { if (s.stride < 0) s.bits = (uint8_t *)bits + (SIZE_T)(lines - 1) * -s.stride; s.h = lines; }
	else s.bits += (LONG_PTR)top * s.stride;
	struct xl x;
	COLORREF text = dc ? dc->s.text : 0, back = dc ? dc->s.back : 0xffffff;
	xl_make(&x, &b->s, &s, text, back, 0xffffff);
	RECT r = { 0, top, s.w, top + (int)lines };
	surf_blit(&b->s, &r, &s, 0, 0, NULL, &x, 0xcc, NULL);
	mem_put(mem);
	return lines;
}

EXPORT int WINAPI GetDIBits(HDC hdc, HBITMAP hbm, UINT first, UINT lines, LPVOID bits, LPBITMAPINFO bi, UINT usage)
{
	struct bitmap *b = ob_get(hbm, OBJ_BITMAP);
	struct dc *dc = dc_get(hdc);
	if (!b || !dc || !bi) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	BOOL core = bi->bmiHeader.biSize == sizeof(BITMAPCOREHEADER);
	if (!core && bi->bmiHeader.biSize < sizeof(BITMAPINFOHEADER)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	int bpp = core ? ((BITMAPCOREHEADER *)bi)->bcBitCount : bi->bmiHeader.biBitCount;
	if (!bpp) {
		/* only: what is it? */
		if (core) { BITMAPCOREHEADER *c = (BITMAPCOREHEADER *)bi; c->bcWidth = b->s.w; c->bcHeight = b->s.h; c->bcPlanes = 1; c->bcBitCount = b->s.bpp; return b->s.h; }
		BITMAPINFOHEADER *h = &bi->bmiHeader;
		h->biWidth = b->s.w;
		h->biHeight = b->dib && b->s.stride > 0 ? -b->s.h : b->s.h;
		h->biPlanes = 1;
		h->biBitCount = b->s.bpp;
		h->biCompression = b->s.bpp == 16 || b->s.bpp == 32 ? BI_BITFIELDS : BI_RGB;
		h->biSizeImage = dib_stride(b->s.w, b->s.bpp) * b->s.h;
		h->biXPelsPerMeter = h->biYPelsPerMeter = 0;
		h->biClrUsed = h->biClrImportant = 0;
		return b->s.h;
	}
	BITMAPINFOHEADER h;
	DWORD m[3];
	int n;
	SIZE_T size;
	/* the masks and the colour table of the buffer are output */
	if (!core && bi->bmiHeader.biCompression == BI_BITFIELDS && (bpp == 16 || bpp == 32)) {
		DWORD *f = (DWORD *)((BYTE *)bi + sizeof(BITMAPINFOHEADER));
		if (b->s.bpp == bpp && b->s.mask[0]) memcpy(f, b->s.mask, 12);
		else if (bpp == 16) { f[0] = 0x7c00; f[1] = 0x3e0; f[2] = 0x1f; }
		else { f[0] = 0xff0000; f[1] = 0xff00; f[2] = 0xff; }
	}
	if (!core && bpp <= 8) bi->bmiHeader.biClrUsed = 0;
	if (!dib_header(bi, &h, m, &n, &size)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	RGBQUAD q[256] = { { 0 } };
	if (bpp <= 8) {
		int k = 1 << bpp;
		if (b->s.bpp <= bpp && b->s.pal) memcpy(q, b->s.pal, min(b->s.npal, k) * sizeof *q);
		else if (bpp == 1) q[1] = (RGBQUAD){ 255, 255, 255, 0 };
		else if (b->s.bpp == 1) q[1] = (RGBQUAD){ 255, 255, 255, 0 };
		else {
			const struct pal *p = ob_get(GetStockObject(DEFAULT_PALETTE), OBJ_PAL);
			for (int i = 0; i < 20; i++) {
				int at = bpp == 4 ? i < 8 ? i : i >= 12 ? i - 4 : -1 : i < 10 ? i : 236 + i;
				if (at >= 0) q[at] = (RGBQUAD){ p->e[i].peBlue, p->e[i].peGreen, p->e[i].peRed, 0 };
			}
			/* a colour cube between the system colours */
			if (bpp == 8) for (int i = 0; i < 216; i++) q[10 + i] = (RGBQUAD){ i / 36 * 51, i / 6 % 6 * 51, i % 6 * 51, 0 };
		}
		BYTE *t = (BYTE *)bi + bi->bmiHeader.biSize;
		if (usage == DIB_PAL_COLORS) for (int i = 0; i < k; i++) ((WORD *)t)[i] = i;
		else if (core) for (int i = 0; i < k; i++, t += 3) { t[0] = q[i].rgbBlue; t[1] = q[i].rgbGreen; t[2] = q[i].rgbRed; }
		else memcpy(t, q, k * sizeof *q);
	}
	int st = dib_stride(h.biWidth, bpp), total = abs(h.biHeight);
	if (!core) bi->bmiHeader.biSizeImage = st * total;
	if (!bits) return b->s.h;
	if (first >= (UINT)total) return 0;
	lines = min(lines, total - first);
	struct surf d = { .w = h.biWidth, .h = lines };
	surf_format(&d, bpp);
	if (bpp > 8) surf_masks(&d, m[0], m[1], m[2]); else { d.pal = q; d.npal = 1 << bpp; }
	int top;
	if (h.biHeight > 0) { d.stride = -st; d.bits = (uint8_t *)bits + (SIZE_T)(lines - 1) * st; top = b->s.h - (int)(first + lines); }
	else { d.stride = st; d.bits = bits; top = first; }
	struct xl x;
	xl_make(&x, &d, &b->s, 0, 0xffffff, 0xffffff);
	for (UINT y = 0; y < lines; y++) memset(surf_row(&d, y), 0, st);
	RECT r = { 0, 0, min(d.w, b->s.w), lines };
	surf_blit(&d, &r, &b->s, 0, top, NULL, &x, 0xcc, NULL);
	surf_done(&d);
	return lines;
}

EXPORT HBITMAP WINAPI CreateDIBitmap(HDC hdc, const BITMAPINFOHEADER *h, DWORD init, const void *bits, const BITMAPINFO *bi, UINT usage)
{
	if (!h) return NULL;
	int w, ht;
	if (h->biSize == sizeof(BITMAPCOREHEADER)) { w = ((const BITMAPCOREHEADER *)h)->bcWidth; ht = ((const BITMAPCOREHEADER *)h)->bcHeight; }
	else { w = h->biWidth; ht = abs(h->biHeight); }
	HBITMAP b = hdc ? CreateCompatibleBitmap(hdc, w, ht) : CreateBitmap(w, ht, 1, 1, NULL);
	if (b && (init & CBM_INIT) && bits) SetDIBits(hdc, b, 0, ht, bits, bi, usage);
	return b;
}

/* ---- the source of a copy ----------------------------------------------------------------------- */

struct source {
	struct dc *dc;
	struct surf *s;
	POINT o;                        /* of the device coordinates in it */
	struct surf shot;               /* a picture of the screen */
};

static BOOL source_open(struct source *q, struct dc *dc, const RECT *want)
{
	*q = (struct source){ .dc = dc };
	if (dc->screen) {
		int w = want->right - want->left, h = want->bottom - want->top;
		if (w <= 0 || h <= 0 || (LONG64)w * h > 1 << 28) return FALSE;
		q->shot = (struct surf){ .w = w, .h = h, .stride = w * 4 };
		surf_format(&q->shot, 32);
		q->shot.bits = mem_get((SIZE_T)w * h * 4);
		if (!q->shot.bits) return FALSE;
		RECT r = *want;
		OffsetRect(&r, dc->o.x, dc->o.y);
		GdiRtxCapture(&r, (uint32_t *)q->shot.bits, w * 4);
		q->s = &q->shot;
		q->o = (POINT){ -want->left, -want->top };
		return TRUE;
	}
	q->s = dc_begin(dc);
	q->o = dc->o;
	return q->s != NULL;
}
static void source_close(struct source *q) { if (q->dc->screen) mem_put(q->shot.bits); else if (q->s) dc_end(q->dc, NULL); }

/* ---- the calls that copy ------------------------------------------------------------------------------- */

/* a box in logical units as an ordered device rectangle; TRUE in *fx, *fy when it is mirrored */
static RECT box(const struct dc *dc, int x, int y, int w, int h, BOOL *mx, BOOL *my)
{
	POINT p[2] = { { x, y }, { x + w, y + h } };
	lp2dp(dc, p, 2);
	RECT r = { p[0].x, p[0].y, p[1].x, p[1].y };
	*mx = r.left > r.right;
	*my = r.top > r.bottom;
	/* a mirrored box covers the pixels right of and below its smaller corner */
	if (*mx) { int t = r.left; r.left = r.right; r.right = t; if (w < 0) OffsetRect(&r, 1, 0); }
	if (*my) { int t = r.top; r.top = r.bottom; r.bottom = t; if (h < 0) OffsetRect(&r, 0, 1); }
	return r;
}

EXPORT WINBOOL WINAPI PatBlt(HDC hdc, int x, int y, int w, int h, DWORD rop)
{
	struct dc *dc = dc_get(hdc);
	BOOL mx, my;
	int r3 = rop >> 16 & 255;
	if (!dc) return FALSE;
	if (rop_uses_s(r3)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	struct emfblt e = { EMR_BITBLT, x, y, w, h, 0, 0, 0, 0, rop, 0, 0, NULL };
	REC(dc, emf_blt(dc, &e, NULL, NULL, NULL));
	RECT r = box(dc, x, y, w, h, &mx, &my);
	struct surf *s = dc_begin(dc);
	if (!s) return TRUE;
	struct ink k;
	OffsetRect(&r, dc->o.x, dc->o.y);
	dc_ink(dc, &k);
	k.holes = FALSE;
	surf_fill(s, &r, &k, r3, dc_clip(dc));
	ink_done(&k);
	dc_end(dc, &r);
	return TRUE;
}

/* every copy with a source surface ends here; dr and sr in surface coordinates */
static BOOL copy(struct dc *dc, RECT dr, BOOL mx, BOOL my, const struct surf *s, RECT sr, COLORREF srcback, int r3)
{
	struct surf *d = dc_begin(dc);
	struct xl x;
	struct ink k = { .none = TRUE };
	if (!d) return TRUE;
	OffsetRect(&dr, dc->o.x, dc->o.y);
	xl_make(&x, d, s, dc->s.text, dc->s.back, srcback);
	if (rop_uses_p(r3)) { dc_ink(dc, &k); k.holes = FALSE; }
	int dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
	if (dw == sw && dh == sh && !mx && !my) surf_blit(d, &dr, s, sr.left, sr.top, &k, &x, r3, dc_clip(dc));
	else if (dw > 0 && dh > 0 && sw > 0 && sh > 0) {
		/* the part of the source that exists, and where it goes */
		RECT in = { 0, 0, s->w, s->h }, c;
		if (rect_and(&c, &sr, &in)) {
			if (!EqualRect(&c, &sr)) {
				RECT a = sr, o = dr;
				if (mx) { a.left = sr.left + sr.right - c.right; a.right = sr.left + sr.right - c.left; } else { a.left = c.left; a.right = c.right; }
				if (my) { a.top = sr.top + sr.bottom - c.bottom; a.bottom = sr.top + sr.bottom - c.top; } else { a.top = c.top; a.bottom = c.bottom; }
				dr.left = o.left + (int)((LONG64)(a.left - sr.left) * dw / sw);
				dr.right = o.left + (int)((LONG64)(a.right - sr.left) * dw / sw);
				dr.top = o.top + (int)((LONG64)(a.top - sr.top) * dh / sh);
				dr.bottom = o.top + (int)((LONG64)(a.bottom - sr.top) * dh / sh);
				sr = c;
			}
			surf_stretch(d, &dr, mx, my, s, &sr, &k, &x, r3, dc->s.stretch, dc_clip(dc));
		}
	}
	if (rop_uses_p(r3)) ink_done(&k);
	dc_end(dc, &dr);
	return TRUE;
}

EXPORT WINBOOL WINAPI StretchBlt(HDC hd, int x, int y, int w, int h, HDC hs, int sx, int sy, int sw, int sh, DWORD rop)
{
	struct dc *dc = dc_get(hd), *sdc;
	int r3 = rop >> 16 & 255;
	if (!dc) return FALSE;
	if (!rop_uses_s(r3)) return PatBlt(hd, x, y, w, h, rop);
	if (!(sdc = dc_get(hs))) return FALSE;
	if (sdc->g.type != OBJ_DC && sdc->g.type != OBJ_MEMDC) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
	BOOL mx, my, nx, ny;
	RECT dr = box(dc, x, y, w, h, &mx, &my), sr = box(sdc, sx, sy, sw, sh, &nx, &ny);
	struct source q;
	if (!source_open(&q, sdc, &sr)) return TRUE;
	OffsetRect(&sr, q.o.x, q.o.y);
	if (dc->emf) { struct emfblt e = { EMR_STRETCHBLT, x, y, w, h, sx, sy, sw, sh, rop, 0, 0, NULL }; emf_blt(dc, &e, q.s, sdc, NULL); }
	else copy(dc, dr, mx != nx, my != ny, q.s, sr, sdc->s.back, r3);
	source_close(&q);
	return TRUE;
}

EXPORT WINBOOL WINAPI BitBlt(HDC hd, int x, int y, int w, int h, HDC hs, int sx, int sy, DWORD rop)
{
	struct dc *dc = dc_get(hd), *sdc;
	int r3 = rop >> 16 & 255;
	if (!dc) return FALSE;
	if (!rop_uses_s(r3)) return PatBlt(hd, x, y, w, h, rop);
	if (!(sdc = dc_get(hs))) return FALSE;
	if (sdc->g.type != OBJ_DC && sdc->g.type != OBJ_MEMDC) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
	if (dc->emf) return StretchBlt(hd, x, y, w, h, hs, sx, sy, w, h, rop);
	BOOL mx, my, nx, ny;
	RECT dr = box(dc, x, y, w, h, &mx, &my), sr = box(sdc, sx, sy, w, h, &nx, &ny);
	struct source q;
	if (!source_open(&q, sdc, &sr)) return TRUE;
	OffsetRect(&sr, q.o.x, q.o.y);
	copy(dc, dr, mx != nx, my != ny, q.s, sr, sdc->s.back, r3);
	source_close(&q);
	return TRUE;
}

EXPORT int WINAPI StretchDIBits(HDC hdc, int x, int y, int w, int h, int sx, int sy, int sw, int sh, const void *bits, const BITMAPINFO *bi, UINT usage, DWORD rop)
{
	struct dc *dc = dc_get(hdc);
	int r3 = rop >> 16 & 255;
	if (!dc || !bi) return 0;
	if (!bits || !rop_uses_s(r3)) return PatBlt(hdc, x, y, w, h, rop) ? abs(bi->bmiHeader.biHeight) : 0;
	struct surf s;
	RGBQUAD q[256];
	uint8_t *mem;
	if (!dib_open(dc, bi, usage, bits, &s, q, &mem)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	if (dc->emf) { emf_dibits(dc, x, y, w, h, sx, sy, sw, sh, 0, s.h, bits, bi, usage, rop); mem_put(mem); return s.h; }
	BOOL mx, my, nx = sw < 0, ny = sh < 0;
	RECT dr = box(dc, x, y, w, h, &mx, &my), sr = { sx, sy, sx + sw, sy + sh };
	if (nx) { sr.left = sx + sw; sr.right = sx; }
	if (ny) { sr.top = sy + sh; sr.bottom = sy; }
	/* the source rectangle of a bottom-up DIB counts from its lower edge */
	if (s.stride < 0) { int t = s.h - sr.bottom; sr.bottom = s.h - sr.top; sr.top = t; }
	copy(dc, dr, mx != nx, my != ny, &s, sr, 0xffffff, r3);
	mem_put(mem);
	return s.h;
}

EXPORT int WINAPI SetDIBitsToDevice(HDC hdc, int x, int y, DWORD w, DWORD h, int sx, int sy, UINT first, UINT lines, const void *bits, const BITMAPINFO *bi, UINT usage)
{
	struct dc *dc = dc_get(hdc);
	struct surf s;
	RGBQUAD q[256];
	uint8_t *mem;
	if (!dc || !bi || !bits) return 0;
	if (!dib_open(dc, bi, usage, bits, &s, q, &mem)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	int total = s.h, n = min((int)lines, total - (int)first);
	if (n <= 0) { mem_put(mem); return 0; }
	if (dc->emf) { emf_dibits(dc, x, y, w, h, sx, sy, w, h, first, lines, bits, bi, usage, SRCCOPY); mem_put(mem); return n; }
	POINT p = { x, y };
	lp2dp(dc, &p, 1);
	/* sizes are device units here. The part of the picture that `bits` holds: rows top .. top + n from the top */
	int top = s.stride < 0 ? total - (int)first - n : (int)first;
	int want = s.stride < 0 ? total - sy - (int)h : sy;        /* first wanted row from the top */
	if (!mem && s.stride < 0) s.bits = (uint8_t *)bits + (SIZE_T)(n - 1) * -s.stride;
	else if (mem) s.bits += (LONG_PTR)top * s.stride;
	s.h = n;
	RECT dr = { p.x, p.y, p.x + (int)w, p.y + (int)h }, sr = { sx, want - top, sx + (int)w, want - top + (int)h };
	copy(dc, dr, FALSE, FALSE, &s, sr, 0xffffff, 0xcc);
	mem_put(mem);
	return n;
}

EXPORT WINBOOL WINAPI MaskBlt(HDC hd, int x, int y, int w, int h, HDC hs, int sx, int sy, HBITMAP hm, int mx, int my, DWORD rop)
{
	struct dc *dc = dc_get(hd), *sdc = hs ? dc_get(hs) : NULL;
	struct bitmap *m = hm ? ob_get(hm, OBJ_BITMAP) : NULL;
	int fg = rop >> 16 & 255, bg = rop >> 24 & 255;
	if (!dc) return FALSE;
	if (!m) return BitBlt(hd, x, y, w, h, hs, sx, sy, rop & 0xffffff);
	if (m->s.bpp != 1) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	/* two pictures of the result, the mask chooses: with a memory DC that has the size of the box */
	HDC t = CreateCompatibleDC(hd);
	BOOL ax, ay;
	RECT dr = box(dc, x, y, w, h, &ax, &ay), sr = { 0 };
	int dw = dr.right - dr.left, dh = dr.bottom - dr.top;
	HBITMAP b1 = CreateBitmap(dw, dh, 1, 32, NULL), b2 = CreateBitmap(dw, dh, 1, 32, NULL);
	struct bitmap *p1 = ob_get(b1, OBJ_BITMAP), *p2 = ob_get(b2, OBJ_BITMAP);
	BOOL ok = FALSE;
	if (t && p1 && p2) {
		struct dc *tdc = dc_get(t);
		tdc->s.text = dc->s.text; tdc->s.back = dc->s.back; tdc->s.brush = dc->s.brush; tdc->s.dcbrush = dc->s.dcbrush;
		tdc->s.org = (POINT){ dc->s.org.x - dr.left, dc->s.org.y - dr.top };
		for (int i = 0; i < 2; i++) {
			SelectObject(t, i ? b2 : b1);
			int gm = dc->s.gmode;
			BitBlt(t, 0, 0, dw, dh, NULL, 0, 0, BLACKNESS);
			struct surf *d = dc_begin(dc);
			if (d) {
				struct xl xx;
				RECT all = { 0, 0, dw, dh };
				xl_make(&xx, &(i ? p2 : p1)->s, d, 0, 0xffffff, 0xffffff);
				surf_blit(&(i ? p2 : p1)->s, &all, d, dr.left + dc->o.x, dr.top + dc->o.y, NULL, &xx, 0xcc, NULL);
				dc_end(dc, NULL);
			}
			dc->s.gmode = gm;
			if (sdc) StretchBlt(t, 0, 0, dw, dh, hs, sx, sy, w, h, (DWORD)(i ? bg : fg) << 16);
			else PatBlt(t, 0, 0, dw, dh, (DWORD)(i ? bg : fg) << 16);
		}
		tdc->s.brush = GetStockObject(WHITE_BRUSH);
		/* mask bit 1: foreground operation */
		for (int r = 0; r < dh; r++) for (int c = 0; c < dw; c++) {
			int cx = mx + (int)((LONG64)c * abs(w) / max(dw, 1)), cy = my + (int)((LONG64)r * abs(h) / max(dh, 1));
			BOOL on = cx >= 0 && cy >= 0 && cx < m->s.w && cy < m->s.h && (surf_row(&m->s, cy)[cx >> 3] >> (7 - (cx & 7)) & 1);
			if (!on) ((uint32_t *)surf_row(&p1->s, r))[c] = ((uint32_t *)surf_row(&p2->s, r))[c];
		}
		sr = (RECT){ 0, 0, dw, dh };
		SelectObject(t, GetStockObject(DEFAULT_BITMAP));
		ok = copy(dc, dr, FALSE, FALSE, &p1->s, sr, 0xffffff, 0xcc);
	}
	if (t) DeleteDC(t);
	DeleteObject(b1);
	DeleteObject(b2);
	return ok;
}

EXPORT WINBOOL WINAPI PlgBlt(HDC hd, const POINT *pt, HDC hs, int sx, int sy, int sw, int sh, HBITMAP hm, int mx, int my)
{
	struct dc *dc = dc_get(hd), *sdc = dc_get(hs);
	struct bitmap *m = hm ? ob_get(hm, OBJ_BITMAP) : NULL;
	if (!dc || !sdc || !pt) return FALSE;
	POINT p[3] = { pt[0], pt[1], pt[2] };
	lp2dp(dc, p, 3);
	BOOL ax, ay;
	RECT sr = box(sdc, sx, sy, sw, sh, &ax, &ay), all;
	int ux = p[1].x - p[0].x, uy = p[1].y - p[0].y, vx = p[2].x - p[0].x, vy = p[2].y - p[0].y;
	LONG64 det = (LONG64)ux * vy - (LONG64)uy * vx;
	if (!det) return TRUE;
	all.left = min(min(p[0].x, p[1].x), min(p[2].x, p[1].x + vx));
	all.right = max(max(p[0].x, p[1].x), max(p[2].x, p[1].x + vx)) + 1;
	all.top = min(min(p[0].y, p[1].y), min(p[2].y, p[1].y + vy));
	all.bottom = max(max(p[0].y, p[1].y), max(p[2].y, p[1].y + vy)) + 1;
	struct source q;
	if (!source_open(&q, sdc, &sr)) return TRUE;
	struct surf *d = dc_begin(dc);
	if (d) {
		struct xl x;
		const struct rgn *clip = dc_clip(dc);
		xl_make(&x, d, q.s, dc->s.text, dc->s.back, sdc->s.back);
		int w = sr.right - sr.left, h = sr.bottom - sr.top;
		RECT in = { 0, 0, d->w, d->h }, r = all;
		OffsetRect(&r, dc->o.x, dc->o.y);
		if (rect_and(&r, &r, &in)) for (int yy = r.top; yy < r.bottom; yy++) for (int xx = r.left; xx < r.right; xx++) {
			/* the middle of the pixel in the source */
			double fx = xx - dc->o.x + 0.5 - p[0].x, fy = yy - dc->o.y + 0.5 - p[0].y, a = (fx * vy - fy * vx) / det, b = (fy * ux - fx * uy) / det;
			if (a < 0 || b < 0 || a >= 1 || b >= 1 || (clip && !rgn_has(clip, xx, yy))) continue;
			int cx = (int)(a * w), cy = (int)(b * h), qx = sr.left + q.o.x + cx, qy = sr.top + q.o.y + cy;
			if (m) { int kx = mx + cx, ky = my + cy; if (kx < 0 || ky < 0 || kx >= m->s.w || ky >= m->s.h || !(surf_row(&m->s, ky)[kx >> 3] >> (7 - (kx & 7)) & 1)) continue; }
			if (qx < 0 || qy < 0 || qx >= q.s->w || qy >= q.s->h) continue;
			uint32_t v;
			row_get(q.s, qx, qy, 1, &v);
			xl_row(&x, &v, 1);
			row_put(d, xx, yy, 1, &v);
		}
		OffsetRect(&all, dc->o.x, dc->o.y);
		dc_end(dc, &all);
	}
	source_close(&q);
	return TRUE;
}

/* ---- single pixels ----------------------------------------------------------------------------------- */

EXPORT COLORREF WINAPI GetPixel(HDC hdc, int x, int y)
{
	struct dc *dc = dc_get(hdc);
	POINT p = { x, y };
	COLORREF c = CLR_INVALID;
	if (!dc) return CLR_INVALID;
	lp2dp(dc, &p, 1);
	RECT r = { p.x, p.y, p.x + 1, p.y + 1 };
	struct source q;
	if (!source_open(&q, dc, &r)) return CLR_INVALID;
	int sx = p.x + q.o.x, sy = p.y + q.o.y;
	const struct rgn *clip = dc->screen ? NULL : dc_clip(dc);
	if (sx >= 0 && sy >= 0 && sx < q.s->w && sy < q.s->h && (!clip || rgn_has(clip, sx, sy))) {
		uint32_t v;
		row_get(q.s, sx, sy, 1, &v);
		c = px_color(q.s, v);
	}
	source_close(&q);
	return c;
}

EXPORT WINBOOL WINAPI SetPixelV(HDC hdc, int x, int y, COLORREF c) { return SetPixel(hdc, x, y, c) != CLR_INVALID; }

EXPORT COLORREF WINAPI SetPixel(HDC hdc, int x, int y, COLORREF c)
{
	struct dc *dc = dc_get(hdc);
	POINT p = { x, y };
	COLORREF got = CLR_INVALID;
	if (!dc) return CLR_INVALID;
	if (dc->emf) { emf_pixel(dc, x, y, c); return c; }
	lp2dp(dc, &p, 1);
	struct surf *s = dc_begin(dc);
	if (!s) return CLR_INVALID;
	p.x += dc->o.x;
	p.y += dc->o.y;
	const struct rgn *clip = dc_clip(dc);
	RECT r = { p.x, p.y, p.x + 1, p.y + 1 };
	if (p.x >= 0 && p.y >= 0 && p.x < s->w && p.y < s->h && (!clip || rgn_has(clip, p.x, p.y))) {
		uint32_t v = px_raw(s, c);
		row_put(s, p.x, p.y, 1, &v);
		got = px_color(s, v);
		dc_end(dc, &r);
	} else dc_end(dc, NULL);
	return got;
}

/* ---- blending ------------------------------------------------------------------------------------------- */

/* o = s + d * (1 - alpha of s), s premultiplied; the usual rounding of x / 255 */
static void over_row(uint32_t *d, const uint32_t *s, int n)
{
	for (int i = 0; i < n; i++) {
		uint32_t v = s[i], a = 255 - (v >> 24);
		if (a == 0) { d[i] = v; continue; }
		if (a == 255 && !v) continue;
		uint32_t rb = (d[i] & 0xff00ff) * a + 0x800080, ag = (d[i] >> 8 & 0xff00ff) * a + 0x800080;
		rb = (rb + (rb >> 8 & 0xff00ff)) >> 8 & 0xff00ff;
		ag = (ag + (ag >> 8 & 0xff00ff)) & 0xff00ff00;
		/* a source that is not premultiplied must not run over */
		uint32_t x = rb | ag, lo = (x & 0xff00ff) + (v & 0xff00ff), hi = (x >> 8 & 0xff00ff) + (v >> 8 & 0xff00ff);
		lo |= 0x1000100 - (lo >> 8 & 0xff00ff);
		hi |= 0x1000100 - (hi >> 8 & 0xff00ff);
		d[i] = (lo & 0xff00ff) | (hi & 0xff00ff) << 8;
	}
}
static void scale_row(uint32_t *s, int n, uint32_t a)
{
	if (a == 255) return;
	for (int i = 0; i < n; i++) {
		uint32_t rb = (s[i] & 0xff00ff) * a + 0x800080, ag = (s[i] >> 8 & 0xff00ff) * a + 0x800080;
		s[i] = ((rb + (rb >> 8 & 0xff00ff)) >> 8 & 0xff00ff) | ((ag + (ag >> 8 & 0xff00ff)) & 0xff00ff00);
	}
}

EXPORT WINBOOL WINAPI GdiAlphaBlend(HDC hd, int x, int y, int w, int h, HDC hs, int sx, int sy, int sw, int sh, BLENDFUNCTION f)
{
	struct dc *dc = dc_get(hd), *sdc = dc_get(hs);
	if (!dc || !sdc) return FALSE;
	if (f.BlendOp != AC_SRC_OVER || f.BlendFlags || w < 0 || h < 0 || sw < 0 || sh < 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	BOOL mx, my, nx, ny, alpha = f.AlphaFormat & AC_SRC_ALPHA;
	RECT dr = box(dc, x, y, w, h, &mx, &my), sr = box(sdc, sx, sy, sw, sh, &nx, &ny);
	struct source q;
	if (!source_open(&q, sdc, &sr)) return TRUE;
	OffsetRect(&sr, q.o.x, q.o.y);
	if (alpha && q.s->bpp != 32) { source_close(&q); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	if (sr.left < 0 || sr.top < 0 || sr.right > q.s->w || sr.bottom > q.s->h) { source_close(&q); SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	if (dc->emf) {
		struct emfblt e = { EMR_ALPHABLEND, x, y, w, h, sx, sy, sw, sh, *(DWORD *)&f, 0, 0, NULL };
		emf_blt(dc, &e, q.s, sdc, NULL);
		source_close(&q);
		return TRUE;
	}
	struct surf *d = dc_begin(dc);
	int dw = dr.right - dr.left, dh = dr.bottom - dr.top, qw = sr.right - sr.left, qh = sr.bottom - sr.top;
	if (d && dw > 0 && dh > 0 && qw > 0 && qh > 0) {
		RECT r = dr, v, in = { 0, 0, d->w, d->h };
		const struct rgn *clip = dc_clip(dc);
		OffsetRect(&r, dc->o.x, dc->o.y);
		if (rect_and(&v, &r, &in) && (!clip || (clip->n && rect_and(&v, &v, &clip->box)))) {
			int n = v.right - v.left, last = -1;
			uint32_t *line = mem_raw(((SIZE_T)n * 2 + qw) * 4), *old = line + n, *src = old + n;
			for (int yy = v.top; line && yy < v.bottom; yy++) {
				int cy = (int)(((2 * (LONG64)(yy - r.top) + 1) * qh) / (2 * (LONG64)dh));
				if (my != ny) cy = qh - 1 - cy;
				if (cy != last) {
					row_get(q.s, sr.left, sr.top + cy, qw, src);
					if (q.s->fmt != PF_BGRX) { if (q.s->fmt == PF_1 && !q.s->pal) { for (int i = 0; i < qw; i++) src[i] = src[i] ? 0xffffff : 0; } else raw_to_rgb(q.s, src, qw); }
					if (!alpha) for (int i = 0; i < qw; i++) src[i] |= 0xff000000;
					scale_row(src, qw, f.SourceConstantAlpha);
					last = cy;
				}
				const uint32_t *from = src + (v.left - r.left);
				if (dw != qw || mx != nx) {
					for (int i = 0; i < n; i++) {
						int cx = (int)(((2 * (LONG64)(v.left - r.left + i) + 1) * qw) / (2 * (LONG64)dw));
						line[i] = src[mx != nx ? qw - 1 - cx : cx];
					}
					from = line;
				}
				RECT one = { v.left, yy, v.right, yy + 1 }, c;
				const RECT *cr = clip ? rgn_rects(clip) : &one;
				int nc = clip ? clip->n : 1;
				for (int i = clip ? rgn_first(clip, yy) : 0; i < nc && cr[i].top <= yy; i++) if (rect_and(&c, &one, &cr[i])) {
					int len = c.right - c.left;
					if (d->fmt == PF_BGRX) over_row((uint32_t *)surf_row(d, yy) + c.left, from + (c.left - v.left), len);
					else {
						row_get(d, c.left, yy, len, old);
						raw_to_rgb(d, old, len);
						over_row(old, from + (c.left - v.left), len);
						rgb_to_raw(d, old, len);
						row_put(d, c.left, yy, len, old);
					}
				}
			}
			mem_put(line);
		}
		dc_end(dc, &r);
	} else if (d) dc_end(dc, NULL);
	source_close(&q);
	return TRUE;
}

EXPORT WINBOOL WINAPI GdiTransparentBlt(HDC hd, int x, int y, int w, int h, HDC hs, int sx, int sy, int sw, int sh, UINT key)
{
	struct dc *dc = dc_get(hd), *sdc = dc_get(hs);
	if (!dc || !sdc || w < 0 || h < 0 || sw < 0 || sh < 0) return FALSE;
	BOOL mx, my, nx, ny;
	RECT dr = box(dc, x, y, w, h, &mx, &my), sr = box(sdc, sx, sy, sw, sh, &nx, &ny);
	struct source q;
	if (!source_open(&q, sdc, &sr)) return TRUE;
	OffsetRect(&sr, q.o.x, q.o.y);
	if (dc->emf) {
		struct emfblt e = { EMR_TRANSPARENTBLT, x, y, w, h, sx, sy, sw, sh, key, 0, 0, NULL };
		emf_blt(dc, &e, q.s, sdc, NULL);
		source_close(&q);
		return TRUE;
	}
	struct surf *d = dc_begin(dc);
	int dw = dr.right - dr.left, dh = dr.bottom - dr.top, qw = sr.right - sr.left, qh = sr.bottom - sr.top;
	if (d && dw > 0 && dh > 0 && qw > 0 && qh > 0) {
		struct xl xx;
		const struct rgn *clip = dc_clip(dc);
		uint32_t k = px_raw(q.s, key), keymask = q.s->bpp == 32 ? 0xffffff : ~0u;
		xl_make(&xx, d, q.s, dc->s.text, dc->s.back, sdc->s.back);
		RECT r = dr, v, in = { 0, 0, d->w, d->h };
		OffsetRect(&r, dc->o.x, dc->o.y);
		if (rect_and(&v, &r, &in) && (!clip || (clip->n && rect_and(&v, &v, &clip->box)))) {
			int n = v.right - v.left;
			uint32_t *line = mem_raw((SIZE_T)n * 8), *out = line + n;
			for (int yy = v.top; line && yy < v.bottom; yy++) {
				int cy = (int)(((2 * (LONG64)(yy - r.top) + 1) * qh) / (2 * (LONG64)dh)) + sr.top;
				if (cy < 0 || cy >= q.s->h) continue;
				row_get(d, v.left, yy, n, out);
				for (int i = 0; i < n; i++) {
					int cx = (int)(((2 * (LONG64)(v.left - r.left + i) + 1) * qw) / (2 * (LONG64)dw)) + sr.left;
					if (cx < 0 || cx >= q.s->w || (clip && clip->n > 1 && !rgn_has(clip, v.left + i, yy))) continue;
					uint32_t p;
					row_get(q.s, cx, cy, 1, &p);
					if ((p & keymask) == (k & keymask)) continue;
					xl_row(&xx, &p, 1);
					out[i] = p;
				}
				row_put(d, v.left, yy, n, out);
			}
			mem_put(line);
		}
		dc_end(dc, &r);
	} else if (d) dc_end(dc, NULL);
	source_close(&q);
	return TRUE;
}

/* ---- gradients ----------------------------------------------------------------------------------------------- */

static void grad_pixels(struct surf *d, int y, int l, int n, const uint32_t *rgb, const struct rgn *clip)
{
	uint32_t t[512];
	RECT one = { l, y, l + n, y + 1 }, in = { 0, 0, d->w, d->h }, c;
	if (!rect_and(&one, &one, &in)) return;
	const RECT *cr = clip ? rgn_rects(clip) : &one;
	int nc = clip ? clip->n : 1;
	for (int i = clip ? rgn_first(clip, y) : 0; i < nc && cr[i].top <= y; i++) if (rect_and(&c, &one, &cr[i]))
		for (int x = c.left; x < c.right; x += 512) {
			int k = min(512, c.right - x);
			memcpy(t, rgb + (x - l), (SIZE_T)k * 4);
			rgb_to_raw(d, t, k);
			row_put(d, x, y, k, t);
		}
}
static uint32_t mix(const TRIVERTEX *a, const TRIVERTEX *b, int i, int n)
{
	uint32_t r = a->Red + (LONG64)(b->Red - a->Red) * i / n, g = a->Green + (LONG64)(b->Green - a->Green) * i / n, l = a->Blue + (LONG64)(b->Blue - a->Blue) * i / n;
	return (r >> 8 & 255) << 16 | (g >> 8 & 255) << 8 | (l >> 8 & 255);
}

EXPORT WINBOOL WINAPI GdiGradientFill(HDC hdc, PTRIVERTEX v, ULONG nv, PVOID mesh, ULONG n, ULONG mode)
{
	struct dc *dc = dc_get(hdc);
	if (!dc || !v || !mesh || mode > GRADIENT_FILL_TRIANGLE) return FALSE;
	const ULONG *idx = mesh;
	int per = mode == GRADIENT_FILL_TRIANGLE ? 3 : 2;
	for (ULONG i = 0; i < n * per; i++) if (idx[i] >= nv) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	REC(dc, emf_gradient(dc, v, nv, mesh, n, mode));
	struct surf *d = dc_begin(dc);
	if (!d) return TRUE;
	const struct rgn *clip = dc_clip(dc);
	uint32_t *line = mem_raw((SIZE_T)(d->w + 16) * 4);
	RECT all = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
	for (ULONG i = 0; line && i < n; i++, idx += per) {
		POINT p[3];
		for (int k = 0; k < per; k++) p[k] = (POINT){ v[idx[k]].x, v[idx[k]].y };
		lp2dp(dc, p, per);
		RECT r = { INT_MAX, INT_MAX, INT_MIN, INT_MIN };
		for (int k = 0; k < per; k++) {
			p[k].x += dc->o.x; p[k].y += dc->o.y;
			r.left = min(r.left, p[k].x); r.right = max(r.right, p[k].x); r.top = min(r.top, p[k].y); r.bottom = max(r.bottom, p[k].y);
		}
		all.left = min(all.left, r.left); all.right = max(all.right, r.right); all.top = min(all.top, r.top); all.bottom = max(all.bottom, r.bottom);
		RECT in = { 0, 0, d->w, d->h }, c;
		if (!rect_and(&c, &r, &in)) continue;
		int w = r.right - r.left, h = r.bottom - r.top;
		if (mode == GRADIENT_FILL_RECT_H) {
			const TRIVERTEX *a = &v[idx[0]], *b = &v[idx[1]];
			if (p[0].x > p[1].x) { a = &v[idx[1]]; b = &v[idx[0]]; }
			for (int x = c.left; x < c.right; x++) line[x - c.left] = mix(a, b, x - r.left, w);
			for (int y = c.top; y < c.bottom; y++) grad_pixels(d, y, c.left, c.right - c.left, line, clip);
		} else if (mode == GRADIENT_FILL_RECT_V) {
			const TRIVERTEX *a = &v[idx[0]], *b = &v[idx[1]];
			if (p[0].y > p[1].y) { a = &v[idx[1]]; b = &v[idx[0]]; }
			for (int y = c.top; y < c.bottom; y++) {
				uint32_t q = mix(a, b, y - r.top, h);
				for (int x = 0; x < c.right - c.left; x++) line[x] = q;
				grad_pixels(d, y, c.left, c.right - c.left, line, clip);
			}
		} else {
			const TRIVERTEX *a = &v[idx[0]], *b = &v[idx[1]], *e = &v[idx[2]];
			double det = (double)(p[1].y - p[2].y) * (p[0].x - p[2].x) + (double)(p[2].x - p[1].x) * (p[0].y - p[2].y);
			if (det == 0) continue;
			for (int y = c.top; y < c.bottom; y++) {
				int first = -1, count = 0;
				for (int x = c.left; x < c.right; x++) {
					double s = ((double)(p[1].y - p[2].y) * (x - p[2].x) + (double)(p[2].x - p[1].x) * (y - p[2].y)) / det;
					double t = ((double)(p[2].y - p[0].y) * (x - p[2].x) + (double)(p[0].x - p[2].x) * (y - p[2].y)) / det, u = 1 - s - t;
					if (s < 0 || t < 0 || u < 0) { if (first >= 0) break; continue; }
					if (first < 0) first = x;
					uint32_t R = a->Red * s + b->Red * t + e->Red * u, G = a->Green * s + b->Green * t + e->Green * u, B = a->Blue * s + b->Blue * t + e->Blue * u;
					line[count++] = (R >> 8 & 255) << 16 | (G >> 8 & 255) << 8 | (B >> 8 & 255);
				}
				if (count) grad_pixels(d, y, first, count, line, clip);
			}
		}
	}
	mem_put(line);
	dc_end(dc, all.left < all.right ? &all : NULL);
	return TRUE;
}

/* ---- for user32 --------------------------------------------------------------------------------------------------- */

EXPORT uint32_t *WINAPI GdiRtxBitmapPixels(HBITMAP color, HBITMAP mask, int *pw, int *ph, BOOL *alpha)
{
	struct bitmap *c = color ? ob_get(color, OBJ_BITMAP) : NULL, *m = mask ? ob_get(mask, OBJ_BITMAP) : NULL;
	if (!c && !m) return NULL;
	int w = c ? c->s.w : m->s.w, h = c ? c->s.h : m->s.h / 2;
	uint32_t *px = mem_get((SIZE_T)w * h * 4), *t = mem_raw((SIZE_T)w * 4);
	if (!px || !t) { mem_put(px); mem_put(t); return NULL; }
	BOOL has = FALSE;
	if (c) for (int y = 0; y < h; y++) {
		uint32_t *o = px + (SIZE_T)y * w;
		row_get(&c->s, 0, y, w, o);
		raw_to_rgb(&c->s, o, w);
		if (c->s.fmt == PF_BGRX) for (int x = 0; x < w; x++) has |= o[x] >> 24 != 0;
	}
	if (!has) for (int y = 0; y < h; y++) {
		uint32_t *o = px + (SIZE_T)y * w;
		if (m && y < m->s.h) row_get(&m->s, 0, y, min(w, m->s.w), t); else memset(t, 0, (SIZE_T)w * 4);
		if (m && m->s.bpp > 1) for (int x = 0; x < w; x++) t[x] = (t[x] & 0xffffff) != 0;
		if (c) for (int x = 0; x < w; x++) o[x] = t[x] ? 0 : (o[x] & 0xffffff) | 0xff000000;
		else {
			/* AND mask above XOR mask */
			uint32_t *q = mem_raw((SIZE_T)w * 4);
			row_get(&m->s, 0, y + h, w, q);
			for (int x = 0; x < w; x++) o[x] = t[x] ? q[x] ? 0xff000000 : 0 : q[x] ? 0xffffffff : 0xff000000;
			mem_put(q);
		}
	} else for (SIZE_T i = 0; i < (SIZE_T)w * h; i++) {
		uint32_t a = px[i] >> 24;
		if (a != 255) scale_row(&px[i], 1, a), px[i] = (px[i] & 0xffffff) | a << 24;
	}
	mem_put(t);
	*pw = w;
	*ph = h;
	if (alpha) *alpha = has;
	return px;
}

EXPORT WINBOOL WINAPI RtxGetDCBits(HDC hdc, void *out)
{
	struct { uint32_t size; void *bits; int32_t width, height, stride, bpp; } *o = out;
	struct dc *dc = dc_get(hdc);
	struct bitmap *b = dc && dc->g.type == OBJ_MEMDC ? dc_bitmap(dc) : NULL;
	if (!b) return FALSE;
	o->bits = b->s.bits; o->width = b->s.w; o->height = b->s.h; o->stride = b->s.stride; o->bpp = b->s.bpp;
	return TRUE;
}
