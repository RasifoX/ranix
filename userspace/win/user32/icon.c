/* SPDX-License-Identifier: EUPL-1.2 */
/* icon.c: icons and cursors */
#include "user.h"
#include "names.h"

uint32_t *png_read(const BYTE *, DWORD, int *w, int *h);

/* ---- handles: bit 0 set, 1-14 place, 16 set, 17-30 reuse ----------------------------------------------------- */

static struct icon *icons[16384];
static uint16_t gens[16384];
struct icon *icon_get(HICON h)
{
	uint32_t v = (uint32_t)(ULONG_PTR)h;
	struct icon *i = (v & 0x10001) == 0x10001 ? icons[v >> 1 & 0x3fff] : NULL;
	return i && i->self == h ? i : NULL;
}
/* takes over px */
static HICON icon_add(uint32_t *px, int w, int h, int hx, int hy, BOOL cursor)
{
	static int next = 1;
	struct icon *i = px ? mem_get(sizeof *i) : NULL;
	if (!i) { mem_put(px); return NULL; }
	*i = (struct icon){ .px = px, .w = w, .h = h, .hx = hx, .hy = hy, .cursor = cursor };
	user_lock();
	int k = next, n = 0;
	while (icons[k] && ++n < 16384) if (++k == 16384) k = 1;
	if (icons[k]) { user_unlock(); mem_put(px); mem_put(i); SetLastError(ERROR_NO_MORE_USER_HANDLES); return NULL; }
	next = k + 1 == 16384 ? 1 : k + 1;
	gens[k] = (gens[k] + 1) & 0x3fff;
	i->self = (HICON)(ULONG_PTR)(0x10001u | (uint32_t)k << 1 | (uint32_t)gens[k] << 17);
	icons[k] = i;
	user_unlock();
	return i->self;
}
static BOOL icon_drop(HICON h)
{
	struct icon *i = icon_get(h);
	if (!i) return fail(ERROR_INVALID_CURSOR_HANDLE);
	if (i->shared) return TRUE;
	user_lock();
	icons[(uint32_t)(ULONG_PTR)h >> 1 & 0x3fff] = NULL;
	user_unlock();
	if (i->native && drv) drv->cursor_free(i->native);
	if (i->dib) DeleteObject(i->dib);
	mem_put(i->px);
	mem_put(i);
	return TRUE;
}
EXPORT WINBOOL WINAPI DestroyIcon(HICON h) { return icon_drop(h); }
EXPORT WINBOOL WINAPI DestroyCursor(HCURSOR h) { return icon_drop(h); }

/* ---- another size -------------------------------------------------------------------------------------------------- */

/* the mean of the area a pixel covers when it gets smaller, between neighbours when it gets larger */
static uint32_t *scaled(const uint32_t *s, int w, int h, int cx, int cy)
{
	uint32_t *o = mem_raw((SIZE_T)cx * cy * 4);
	if (!o) return NULL;
	if (cx == w && cy == h) return memcpy(o, s, (SIZE_T)w * h * 4);
	for (int y = 0; y < cy; y++) for (int x = 0; x < cx; x++) {
		/* in 1/256 of a source pixel */
		int x0, x1, y0, y1;
		if (cx < w) { x0 = (int)((LONGLONG)x * w * 256 / cx); x1 = (int)((LONGLONG)(x + 1) * w * 256 / cx); } else { x0 = (int)((LONGLONG)(2 * x + 1) * w * 128 / cx) - 128; x1 = x0 + 256; }
		if (cy < h) { y0 = (int)((LONGLONG)y * h * 256 / cy); y1 = (int)((LONGLONG)(y + 1) * h * 256 / cy); } else { y0 = (int)((LONGLONG)(2 * y + 1) * h * 128 / cy) - 128; y1 = y0 + 256; }
		ULONGLONG a[4] = { 0 }, sum = 0;
		for (int v = y0 >> 8; v << 8 < y1; v++) {
			int wy = min(y1, (v + 1) << 8) - max(y0, v << 8), sy = max(0, min(v, h - 1));
			for (int u = x0 >> 8; u << 8 < x1; u++) {
				int wx = min(x1, (u + 1) << 8) - max(x0, u << 8);
				ULONGLONG f = (ULONGLONG)wx * wy;
				uint32_t p = s[(SIZE_T)sy * w + max(0, min(u, w - 1))];
				for (int k = 0; k < 4; k++) a[k] += (p >> (8 * k) & 255) * f;
				sum += f;
			}
		}
		uint32_t p = 0;
		for (int k = 0; k < 4; k++) p |= (uint32_t)((a[k] + sum / 2) / sum) << (8 * k);
		o[(SIZE_T)y * cx + x] = p;
	}
	return o;
}

/* ---- the system's own pictures, drawn for the size that is wanted ------------------------------------------------------ */

static double sq(double v) { return v * v; }
static double root(double v) { __asm__("sqrtsd %0, %0" : "+x"(v)); return v; }
/* distance of a point to a line piece */
static double seg(double x, double y, double x0, double y0, double x1, double y1)
{
	double dx = x1 - x0, dy = y1 - y0, t = ((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy);
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	return root(sq(x - x0 - t * dx) + sq(y - y0 - t * dy));
}
/* the colour at a point of the unit square, 0 = nothing there */
static uint32_t sys_point(int id, double x, double y)
{
	double r = root(sq(x - .5) + sq(y - .5));
	switch (id) {
	case 32513:                             /* error: white cross on a red disc */
		if (r > .47) return 0;
		return seg(x, y, .33, .33, .67, .67) < .05 || seg(x, y, .33, .67, .67, .33) < .05 ? 0xffffffff : 0xffe81123;
	case 32514:                             /* question */
		if (r > .47) return 0;
		if (root(sq(x - .5) + sq(y - .74)) < .055 || seg(x, y, .5, .53, .5, .61) < .042) return 0xffffffff;
		{ double d = root(sq(x - .5) + sq(y - .37)); if (d > .088 && d < .172 && !(x < .5 && y > .40)) return 0xffffffff; }
		return 0xff0078d7;
	case 32515: {                           /* warning: a yellow triangle */
		double e = (y - .06) * .56;
		if (y < .06 || y > .92 || x < .5 - e || x > .5 + e) return 0;
		return seg(x, y, .5, .36, .5, .60) < .042 || root(sq(x - .5) + sq(y - .755)) < .05 ? 0xff000000 : 0xffffc83d;
	}
	case 32516:                             /* information */
		if (r > .47) return 0;
		return root(sq(x - .5) + sq(y - .28)) < .055 || seg(x, y, .5, .45, .5, .74) < .042 ? 0xffffffff : 0xff0078d7;
	case 32518: {                           /* shield */
		double e = y < .5 ? .38 : .38 * root(1 - sq((y - .5) / .46));
		if (y < .06 || y > .95 || x < .5 - e || x > .5 + e) return 0;
		return (x < .5) == (y < .5) ? 0xff2d7dd2 : 0xffffc83d;
	}
	}
	/* a program: a window with a title bar */
	if (x < .08 || x > .92 || y < .14 || y > .86) return 0;
	if (x < .11 || x > .89 || y < .17 || y > .83) return 0xff5a6b7b;
	return y < .30 ? 0xff0078d7 : 0xffffffff;
}
static uint32_t *sys_icon(int id, int s)
{
	uint32_t *o = mem_raw((SIZE_T)s * s * 4);
	for (int y = 0; o && y < s; y++) for (int x = 0; x < s; x++) {
		unsigned c[4] = { 0 };
		for (int k = 0; k < 16; k++) {
			uint32_t p = sys_point(id, (x + (k % 4 + .5) / 4) / s, (y + (k / 4 + .5) / 4) / s);
			for (int i = 0; i < 4; i++) c[i] += p >> (8 * i) & 255;
		}
		o[(SIZE_T)y * s + x] = c[3] / 16 << 24 | c[2] / 16 << 16 | c[1] / 16 << 8 | c[0] / 16;
	}
	return o;
}

/* what the desktop's theme calls them, best name first */
static const struct { WORD id; BYTE hx, hy; const char *name; } syscur[] = {
	{ 32512, 0, 0, "default|left_ptr" }, { 32513, 16, 16, "text|xterm" }, { 32514, 16, 16, "wait|watch" }, { 32515, 16, 16, "crosshair|cross" }, { 32516, 16, 0, "up-arrow|sb_up_arrow" },
	{ 32640, 16, 16, "size_all|fleur" }, { 32641, 0, 0, "default|left_ptr" }, { 32642, 16, 16, "nwse-resize|size_fdiag|bottom_right_corner" }, { 32643, 16, 16, "nesw-resize|size_bdiag|bottom_left_corner" },
	{ 32644, 16, 16, "ew-resize|size_hor|sb_h_double_arrow" }, { 32645, 16, 16, "ns-resize|size_ver|sb_v_double_arrow" }, { 32646, 16, 16, "all-scroll|size_all|fleur" }, { 32648, 16, 16, "not-allowed|crossed_circle|circle" },
	{ 32649, 6, 0, "pointer|hand2" }, { 32650, 0, 0, "progress|left_ptr_watch|watch" }, { 32651, 0, 0, "help|question_arrow" },
};
static uint32_t *arrow(void)
{
	/* only for programs that look at the pixels: the desktop shows its own */
	static const char pic[19][13] = { "X...........", "XX..........", "X.X.........", "X..X........", "X...X.......", "X....X......", "X.....X.....", "X......X....", "X.......X...", "X........X..", "X.....XXXXX.", "X..X..X.....", "X.XX..X.....",
		"XX..X..X....", "X...X..X....", ".....X..X...", ".....X..X...", "......X.X...", "......XX...." };
	uint32_t *o = mem_get(32 * 32 * 4);
	for (int y = 0; o && y < 19; y++) {
		int first = -1, last = -1;
		for (int x = 0; x < 12; x++) if (pic[y][x] == 'X') { if (first < 0) first = x; last = x; }
		for (int x = first; x <= last && first >= 0; x++) o[y * 32 + x] = pic[y][x] == 'X' ? 0xff000000 : 0xffffffff;
	}
	return o;
}

/* ---- from resources ------------------------------------------------------------------------------------------------------- */

#pragma pack(push, 1)
struct dirent { BYTE w, h, colors, res; WORD planes, bits; DWORD bytes; WORD id; };
struct fileent { BYTE w, h, colors, res; WORD planes, bits; DWORD bytes, off; };
#pragma pack(pop)

/* the best of n pictures for a size; -1 = none. pick(i) gives width, height, depth */
static int best_of(int n, const BYTE *list, int size, BOOL icon, BOOL file, int cx, int cy)
{
	int best = -1, bw = 0, bd = -1;
	UNUSED(cy);
	for (int i = 0; i < n; i++) {
		const struct dirent *e = (const struct dirent *)(list + (SIZE_T)i * size);
		int w = icon || file ? (e->w ? e->w : 256) : *(const WORD *)e, d = icon ? (e->bits ? e->bits : e->colors ? 4 : 32) : file ? 32 : e->bits;
		BOOL better = best < 0 || (w == bw ? d > bd : bw == cx ? FALSE : w == cx ? TRUE : bw < cx ? w > bw : w > cx && w < bw);
		if (better) { best = i; bw = w; bd = d; }
	}
	return best;
}
EXPORT int WINAPI LookupIconIdFromDirectoryEx(PBYTE p, WINBOOL icon, int cx, int cy, UINT f)
{
	const WORD *h = (WORD *)p;
	if (!p || h[0] || h[1] != (icon ? 1 : 2) || !h[2]) return 0;
	if (!cx) cx = f & LR_DEFAULTSIZE || cy ? metric(icon ? SM_CXICON : SM_CXCURSOR) : 32;
	int i = best_of(h[2], p + 6, sizeof(struct dirent), icon, FALSE, cx, cy ? cy : cx);
	return i < 0 ? 0 : ((const struct dirent *)(p + 6))[i].id;
}
EXPORT int WINAPI LookupIconIdFromDirectory(PBYTE p, WINBOOL icon) { return LookupIconIdFromDirectoryEx(p, icon, metric(SM_CXICON), metric(SM_CYICON), 0); }

/* a picture with its mask below, as BITMAPINFOHEADER */
static uint32_t *dib_read(const BYTE *p, DWORD n, int *pw, int *ph)
{
	const BITMAPINFOHEADER *b = (const BITMAPINFOHEADER *)p;
	int w, h, bpp, core = n >= 12 && b->biSize == sizeof(BITMAPCOREHEADER);
	if (n < 16) return NULL;
	if (core) { const BITMAPCOREHEADER *c = (const void *)p; w = c->bcWidth; h = c->bcHeight / 2; bpp = c->bcBitCount; }
	else { if (n < sizeof *b || b->biSize < sizeof *b) return NULL; w = b->biWidth; h = abs(b->biHeight) / 2; bpp = b->biBitCount; }
	if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return NULL;
	int colours = bpp > 8 ? 0 : !core && b->biClrUsed ? (int)min(b->biClrUsed, 256u) : 1 << bpp;
	const BYTE *pal = p + (core ? sizeof(BITMAPCOREHEADER) : b->biSize), *px = pal + colours * (core ? 3 : 4);
	int row = (w * bpp + 31) / 32 * 4, mrow = (w + 31) / 32 * 4;
	const BYTE *mask = px + (SIZE_T)row * h;
	if (px + (SIZE_T)row * h > p + n) return NULL;
	BOOL masked = mask + (SIZE_T)mrow * h <= p + n, alpha = FALSE;
	uint32_t *o = mem_raw((SIZE_T)w * h * 4);
	for (int y = 0; o && y < h; y++) {
		const BYTE *s = px + (SIZE_T)(h - 1 - y) * row;
		for (int x = 0; x < w; x++) {
			uint32_t c = 0;
			switch (bpp) {
			case 1: case 4: case 8: { int i = s[x * bpp / 8] >> (8 - bpp - x * bpp % 8) & ((1 << bpp) - 1); if (i < colours) { const BYTE *q = pal + i * (core ? 3 : 4); c = q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16; } break; }
			case 16: { unsigned v = s[2 * x] | (unsigned)s[2 * x + 1] << 8; c = (v & 31) * 255 / 31 | (v >> 5 & 31) * 255 / 31 << 8 | (v >> 10 & 31) * 255 / 31 << 16; break; }
			case 24: c = s[3 * x] | (uint32_t)s[3 * x + 1] << 8 | (uint32_t)s[3 * x + 2] << 16; break;
			case 32: c = *(const uint32_t *)(s + 4 * x); alpha |= c >> 24 != 0; break;
			}
			o[(SIZE_T)y * w + x] = c;
		}
	}
	for (int y = 0; o && y < h; y++) for (int x = 0; x < w; x++) {
		uint32_t *v = &o[(SIZE_T)y * w + x], a = *v >> 24;
		if (alpha) *v = a << 24 | ((*v >> 16 & 255) * a + 127) / 255 << 16 | ((*v >> 8 & 255) * a + 127) / 255 << 8 | ((*v & 255) * a + 127) / 255;
		else if (masked && mask[(SIZE_T)(h - 1 - y) * mrow + x / 8] >> (7 - x % 8) & 1) *v = bpp <= 8 && (*v & 0xffffff) == 0xffffff ? 0xff000000 : 0;       /* white on "transparent" turns the screen over: black is as near as it gets */
		else *v |= 0xff000000;
	}
	*pw = w;
	*ph = h;
	return o;
}

static HICON from_bits(const BYTE *p, DWORD n, BOOL icon, int cx, int cy, UINT f, int hx, int hy)
{
	int w = 0, h = 0;
	if (!p || n < 16) return NULL;
	if (!icon && hx < 0) { hx = *(const WORD *)p; hy = ((const WORD *)p)[1]; p += 4; n -= 4; }
	uint32_t *px = n > 8 && !memcmp(p, "\x89PNG", 4) ? png_read(p, n, &w, &h) : dib_read(p, n, &w, &h);
	if (!px) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	if (f & LR_DEFAULTSIZE) { if (!cx) cx = metric(icon ? SM_CXICON : SM_CXCURSOR); if (!cy) cy = metric(icon ? SM_CYICON : SM_CYCURSOR); }
	if (!cx) cx = w;
	if (!cy) cy = h;
	if (hx < 0) hx = hy = -1;
	if (cx != w || cy != h) {
		uint32_t *q = scaled(px, w, h, cx, cy);
		mem_put(px);
		px = q;
		if (hx >= 0) { hx = hx * cx / w; hy = hy * cy / h; }
		w = cx; h = cy;
	}
	return icon_add(px, w, h, hx < 0 ? w / 2 : hx, hy < 0 ? h / 2 : hy, !icon);
}
EXPORT HICON WINAPI CreateIconFromResourceEx(PBYTE p, DWORD n, WINBOOL icon, DWORD ver, int cx, int cy, UINT f) { if (ver != 0x30000 && ver != 0x20000) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; } return from_bits(p, n, icon, cx, cy, f, -1, -1); }
EXPORT HICON WINAPI CreateIconFromResource(PBYTE p, DWORD n, WINBOOL icon, DWORD ver) { return CreateIconFromResourceEx(p, n, icon, ver, 0, 0, LR_DEFAULTSIZE); }

static HICON shared_find(HINSTANCE m, const WCHAR *name, int cx, BOOL cursor)
{
	for (int i = 1; i < 16384; i++) {
		const struct icon *c = icons[i];
		if (!c || !c->shared || c->mod != m || c->cursor != cursor || (cx && c->w != cx) || !c->res) continue;
		if (IS_INTRESOURCE(name) ? c->res == name : !IS_INTRESOURCE(c->res) && !_wcsicmp(c->res, name)) return c->self;
	}
	return NULL;
}
static HICON share(HICON h, HINSTANCE m, const WCHAR *name)
{
	struct icon *i = icon_get(h);
	if (i) { i->shared = TRUE; i->mod = m; i->res = IS_INTRESOURCE(name) ? (WCHAR *)name : wcs_dup(name); }
	return h;
}

static BYTE *file_read(const WCHAR *name, DWORD *n)
{
	HANDLE f = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return NULL;
	*n = GetFileSize(f, NULL);
	BYTE *p = *n && *n < 64 << 20 ? mem_raw(*n) : NULL;
	if (p && !ReadFile(f, p, *n, n, NULL)) { mem_put(p); p = NULL; }
	CloseHandle(f);
	return p;
}

/* .ico and .cur, and the first picture of .ani */
static HICON from_file(const BYTE *p, DWORD n, BOOL icon, int cx, int cy, UINT f)
{
	if (n > 12 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "ACON", 4)) {
		for (DWORD at = 12; at + 8 <= n;) {
			DWORD l = *(const DWORD *)(p + at + 4);
			if (!memcmp(p + at, "LIST", 4) && at + 12 <= n && !memcmp(p + at + 8, "fram", 4)) { at += 12; continue; }
			if (l > n - at - 8) break;
			if (!memcmp(p + at, "icon", 4)) return from_file(p + at + 8, l, icon, cx, cy, f);
			at += 8 + ((l + 1) & ~1u);
		}
		return NULL;
	}
	const WORD *h = (const WORD *)p;
	if (n < 22 || h[0] || (h[1] != 1 && h[1] != 2) || 6 + h[2] * sizeof(struct fileent) > n) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	int i = best_of(h[2], p + 6, sizeof(struct fileent), h[1] == 1, TRUE, cx ? cx : metric(SM_CXICON), cy);
	const struct fileent *e = (const struct fileent *)(p + 6) + i;
	if (i < 0 || e->off >= n || e->bytes > n - e->off) return NULL;
	return from_bits(p + e->off, e->bytes, icon, cx, cy, f, h[1] == 2 ? e->planes : 0, h[1] == 2 ? e->bits : 0);
}

static WORD sys_number(const WCHAR *name) { return IS_INTRESOURCE(name) ? LOWORD(name) : 0; }
HICON icon_load(HINSTANCE m, const WCHAR *name, int cx, int cy, UINT f, BOOL cursor)
{
	HICON h = NULL;
	if (!name) { SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND); return NULL; }
	if (f & LR_DEFAULTSIZE) { if (!cx) cx = metric(cursor ? SM_CXCURSOR : SM_CXICON); if (!cy) cy = metric(cursor ? SM_CYCURSOR : SM_CYICON); }
	if (f & LR_LOADFROMFILE) {
		DWORD n = 0;
		AUTOFREE BYTE *p = IS_INTRESOURCE(name) ? NULL : file_read(name, &n);
		return p ? from_file(p, n, !cursor, cx, cy, f) : NULL;
	}
	if (!m || m == user_module) {
		/* the system's own; every program shares them */
		WORD id = sys_number(name);
		if (id && id < 200 && m == user_module) id = (WORD)(32512 + id - 100);
		if ((h = shared_find(NULL, MAKEINTRESOURCEW(id), cursor ? 0 : cx, cursor))) return h;
		if (cursor) {
			for (int i = 0; i < COUNT(syscur); i++) if (syscur[i].id == id) { h = icon_add(arrow(), 32, 32, syscur[i].hx, syscur[i].hy, TRUE); struct icon *c = icon_get(h); if (c) c->name = syscur[i].name; break; }
		} else if (id >= 32512 && id <= 32518) { int s = cx ? cx : metric(SM_CXICON); h = icon_add(sys_icon(id, s), s, s, s / 2, s / 2, FALSE); }
		if (!h) { SetLastError(ERROR_RESOURCE_NAME_NOT_FOUND); return NULL; }
		return share(h, NULL, MAKEINTRESOURCEW(id));
	}
	if (f & LR_SHARED && (h = shared_find(m, name, cx, cursor))) return h;
	HRSRC r = FindResourceW(m, name, (LPCWSTR)(cursor ? RT_GROUP_CURSOR : RT_GROUP_ICON));
	BYTE *g = r ? LockResource(LoadResource(m, r)) : NULL;
	if (!g) return NULL;
	int id = LookupIconIdFromDirectoryEx(g, !cursor, cx, cy, f);
	HRSRC q = FindResourceW(m, MAKEINTRESOURCEW(id), (LPCWSTR)(cursor ? RT_CURSOR : RT_ICON));
	BYTE *p = q ? LockResource(LoadResource(m, q)) : NULL;
	if (!p) return NULL;
	h = from_bits(p, SizeofResource(m, q), !cursor, cx, cy, f, -1, -1);
	return h && f & LR_SHARED ? share(h, m, name) : h;
}
EXPORT HICON WINAPI LoadIconW(HINSTANCE m, LPCWSTR n) { return icon_load(m, n, 0, 0, LR_SHARED | LR_DEFAULTSIZE, FALSE); }
EXPORT HICON WINAPI LoadIconA(HINSTANCE m, LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadIconW(m, w ? w : (LPCWSTR)n); }
EXPORT HCURSOR WINAPI LoadCursorW(HINSTANCE m, LPCWSTR n) { return icon_load(m, n, 0, 0, LR_SHARED | LR_DEFAULTSIZE, TRUE); }
EXPORT HCURSOR WINAPI LoadCursorA(HINSTANCE m, LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadCursorW(m, w ? w : (LPCWSTR)n); }
EXPORT HCURSOR WINAPI LoadCursorFromFileW(LPCWSTR n) { return icon_load(NULL, n, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE, TRUE); }
EXPORT HCURSOR WINAPI LoadCursorFromFileA(LPCSTR n) { AUTOFREE WCHAR *w = IS_INTRESOURCE(n) ? NULL : wide_of(CP_ACP, n, -1); return LoadCursorFromFileW(w ? w : (LPCWSTR)n); }
EXPORT WINBOOL WINAPI SetSystemCursor(HCURSOR h, DWORD id) { UNUSED(id); return icon_drop(h); }

/* ---- made by the program ------------------------------------------------------------------------------------------------------- */

EXPORT HICON WINAPI CreateIconIndirect(PICONINFO i)
{
	int w, h;
	BOOL alpha;
	if (!i || !i->hbmMask) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	uint32_t *px = GdiRtxBitmapPixels(i->hbmColor, i->hbmMask, &w, &h, &alpha);
	return px ? icon_add(px, w, h, i->fIcon ? w / 2 : (int)i->xHotspot, i->fIcon ? h / 2 : (int)i->yHotspot, !i->fIcon) : NULL;
}
EXPORT HICON WINAPI CreateIcon(HINSTANCE m, int w, int h, BYTE planes, BYTE bpp, const BYTE *and, const BYTE *xor)
{
	UNUSED(m);
	HBITMAP a = CreateBitmap(w, h * (planes * bpp == 1 ? 2 : 1), 1, 1, NULL), c = planes * bpp == 1 ? NULL : CreateBitmap(w, h, planes, bpp, xor);
	LONG row = (w + 15) / 16 * 2;
	if (c) SetBitmapBits(a, (DWORD)(row * h), and);
	else { AUTOFREE BYTE *b = mem_raw((SIZE_T)row * h * 2); if (b) { memcpy(b, and, (SIZE_T)row * h); memcpy(b + (SIZE_T)row * h, xor, (SIZE_T)row * h); SetBitmapBits(a, (DWORD)(row * h * 2), b); } }
	ICONINFO i = { TRUE, 0, 0, a, c };
	HICON r = CreateIconIndirect(&i);
	DeleteObject(a);
	if (c) DeleteObject(c);
	return r;
}
EXPORT HCURSOR WINAPI CreateCursor(HINSTANCE m, int hx, int hy, int w, int h, const VOID *and, const VOID *xor)
{
	HICON r = CreateIcon(m, w, h, 1, 1, and, xor);
	struct icon *i = icon_get(r);
	if (i) { i->cursor = TRUE; i->hx = hx; i->hy = hy; }
	return r;
}
EXPORT HICON WINAPI CopyIcon(HICON h)
{
	const struct icon *i = icon_get(h);
	if (!i) { SetLastError(ERROR_INVALID_CURSOR_HANDLE); return NULL; }
	HICON n = icon_add(scaled(i->px, i->w, i->h, i->w, i->h), i->w, i->h, i->hx, i->hy, i->cursor);
	struct icon *k = icon_get(n);
	if (k) k->name = i->name;
	return n;
}
HICON icon_copy(HICON h, int cx, int cy, UINT f)
{
	const struct icon *i = icon_get(h);
	if (!i) return NULL;
	if (f & LR_DEFAULTSIZE) { if (!cx) cx = metric(SM_CXICON); if (!cy) cy = metric(SM_CYICON); }
	if (!cx) cx = i->w;
	if (!cy) cy = i->h;
	if (cx == i->w && cy == i->h && f & LR_COPYRETURNORG) return h;
	if (f & LR_COPYFROMRESOURCE && i->mod && i->res) { HICON n = icon_load(i->mod, i->res, cx, cy, 0, i->cursor); if (n) return n; }
	return icon_add(scaled(i->px, i->w, i->h, cx, cy), cx, cy, i->hx * cx / i->w, i->hy * cy / i->h, i->cursor);
}
EXPORT WINBOOL WINAPI GetIconInfo(HICON h, PICONINFO o)
{
	const struct icon *i = icon_get(h);
	if (!i || !o) return fail(ERROR_INVALID_CURSOR_HANDLE);
	BITMAPINFO b = { { sizeof(BITMAPINFOHEADER), i->w, -i->h, 1, 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0, 0, 0, 0 } } };
	int row = (i->w + 15) / 16 * 2;
	AUTOFREE BYTE *m = mem_get((SIZE_T)row * i->h);
	AUTOFREE uint32_t *px = mem_raw((SIZE_T)i->w * i->h * 4);
	if (!m || !px) return FALSE;
	/* programs expect the colours as they are, not multiplied */
	for (int y = 0; y < i->h; y++) for (int x = 0; x < i->w; x++) {
		uint32_t v = i->px[(SIZE_T)y * i->w + x], a = v >> 24;
		if (a < 128) m[(SIZE_T)y * row + x / 8] |= (BYTE)(0x80 >> x % 8);
		px[(SIZE_T)y * i->w + x] = !a ? 0 : a == 255 ? v : a << 24 | min((v >> 16 & 255) * 255 / a, 255u) << 16 | min((v >> 8 & 255) * 255 / a, 255u) << 8 | min((v & 255) * 255 / a, 255u);
	}
	HDC dc = GetDC(NULL);
	*o = (ICONINFO){ !i->cursor, (DWORD)i->hx, (DWORD)i->hy, CreateBitmap(i->w, i->h, 1, 1, m), CreateCompatibleBitmap(dc, i->w, i->h) };
	SetDIBits(dc, o->hbmColor, 0, (UINT)i->h, px, &b, DIB_RGB_COLORS);
	ReleaseDC(NULL, dc);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetIconInfoExW(HICON h, PICONINFOEXW o)
{
	const struct icon *i = icon_get(h);
	if (!o || o->cbSize != sizeof *o || !i) return FALSE;
	if (!GetIconInfo(h, (PICONINFO)&o->fIcon)) return FALSE;
	o->wResID = i->res && IS_INTRESOURCE(i->res) ? LOWORD(i->res) : 0;
	o->szModName[0] = o->szResName[0] = 0;
	if (i->mod) GetModuleFileNameW(i->mod, o->szModName, MAX_PATH);
	if (i->res && !IS_INTRESOURCE(i->res)) wcs_copy(o->szResName, i->res, MAX_PATH);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetIconInfoExA(HICON h, PICONINFOEXA o)
{
	ICONINFOEXW w = { .cbSize = sizeof w };
	if (!o || o->cbSize != sizeof *o || !GetIconInfoExW(h, &w)) return FALSE;
	o->fIcon = w.fIcon; o->xHotspot = w.xHotspot; o->yHotspot = w.yHotspot; o->hbmMask = w.hbmMask; o->hbmColor = w.hbmColor; o->wResID = w.wResID;
	WideCharToMultiByte(CP_ACP, 0, w.szModName, -1, o->szModName, MAX_PATH, NULL, NULL);
	WideCharToMultiByte(CP_ACP, 0, w.szResName, -1, o->szResName, MAX_PATH, NULL, NULL);
	return TRUE;
}

/* ---- drawing ----------------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI DrawIconEx(HDC dc, int x, int y, HICON h, int cx, int cy, UINT step, HBRUSH b, UINT f)
{
	struct icon *i = icon_get(h);
	UNUSED(step);
	if (!i) return fail(ERROR_INVALID_CURSOR_HANDLE);
	if (!cx) cx = f & DI_DEFAULTSIZE ? metric(SM_CXICON) : i->w;
	if (!cy) cy = f & DI_DEFAULTSIZE ? metric(SM_CYICON) : i->h;
	if (cx < 0 || cy < 0 || cx > 4096 || cy > 4096) return FALSE;
	user_lock();
	if (!i->dib || i->dw != cx || i->dh != cy) {
		BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), cx, -cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0, 0, 0, 0 } } };
		void *bits = NULL;
		if (i->dib) DeleteObject(i->dib);
		i->dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
		AUTOFREE uint32_t *px = i->dib ? scaled(i->px, i->w, i->h, cx, cy) : NULL;
		if (px) memcpy(bits, px, (SIZE_T)cx * cy * 4);
		i->dw = cx;
		i->dh = cy;
	}
	HDC m = CreateCompatibleDC(dc);
	HGDIOBJ o = SelectObject(m, i->dib);
	BLENDFUNCTION bl = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	BOOL ok;
	if (b) { RECT r = { x, y, x + cx, y + cy }; FillRect(dc, &r, b); }
	if ((f & DI_NORMAL) == DI_MASK) {
		ok = TRUE;
		for (int v = 0; v < cy; v++) for (int u = 0; u < cx; u++) SetPixelV(dc, x + u, y + v, i->px[(SIZE_T)(v * i->h / cy) * i->w + u * i->w / cx] >> 24 < 128 ? 0xffffff : 0);
	} else ok = GdiAlphaBlend(dc, x, y, cx, cy, m, 0, 0, cx, cy, bl);
	SelectObject(m, o);
	DeleteDC(m);
	user_unlock();
	return ok;
}
EXPORT WINBOOL WINAPI DrawIcon(HDC dc, int x, int y, HICON h) { return DrawIconEx(dc, x, y, h, 0, 0, 0, NULL, DI_NORMAL | DI_DEFAULTSIZE); }

/* ---- icons out of programs and files ------------------------------------------------------------------------------------------------------- */

struct pick { int want, at, id; WCHAR *name; };
static WINBOOL CALLBACK pick_one(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR lp)
{
	struct pick *p = (struct pick *)lp;
	UNUSED(m); UNUSED(type);
	if (p->want < 0 ? IS_INTRESOURCE(name) && LOWORD(name) == -p->want : p->at == p->want) { p->name = IS_INTRESOURCE(name) ? name : wcs_dup(name); p->id = 1; return FALSE; }
	p->at++;
	return TRUE;
}
EXPORT UINT WINAPI PrivateExtractIconsW(LPCWSTR file, int index, int cx, int cy, HICON *o, UINT *ids, UINT n, UINT f)
{
	DWORD size = 0;
	int w2 = HIWORD(cx), w = LOWORD(cx), h = LOWORD(cy), h2 = HIWORD(cy);
	AUTOFREE BYTE *p = file_read(file, &size);
	if (!p) return (UINT)-1;
	if (size > 4 && p[0] == 0 && p[1] == 0) {
		if (!o) return 1;
		o[0] = from_file(p, size, TRUE, w, h, f);
		if (w2 && n > 1) o[1] = from_file(p, size, TRUE, w2, h2, f);
		if (ids) ids[0] = 0;
		return o[0] != NULL;
	}
	HMODULE m = LoadLibraryExW(file, NULL, LOAD_LIBRARY_AS_DATAFILE);
	if (!m) return 0;
	UINT got = 0;
	struct pick k = { o ? index : 0x7fffffff, 0, 0, NULL };
	if (!o) { EnumResourceNamesW(m, (LPCWSTR)RT_GROUP_ICON, pick_one, (LONG_PTR)&k); FreeLibrary(m); return (UINT)k.at; }
	for (UINT i = 0; i < n; i++) {
		k = (struct pick){ index < 0 ? index : index + (int)i, 0, 0, NULL };
		if (index < 0 && i) break;
		EnumResourceNamesW(m, (LPCWSTR)RT_GROUP_ICON, pick_one, (LONG_PTR)&k);
		if (!k.id) break;
		o[i] = icon_load(m, k.name, w, h, f & ~(UINT)LR_SHARED, FALSE);
		if (ids) ids[i] = IS_INTRESOURCE(k.name) ? LOWORD(k.name) : 0;
		if (w2 && i + 1 < n) o[++i] = icon_load(m, k.name, w2, h2, f & ~(UINT)LR_SHARED, FALSE);
		if (!IS_INTRESOURCE(k.name)) mem_put(k.name);
		got = i + 1;
	}
	FreeLibrary(m);
	return got;
}
EXPORT UINT WINAPI PrivateExtractIconsA(LPCSTR file, int index, int cx, int cy, HICON *o, UINT *ids, UINT n, UINT f) { AUTOFREE WCHAR *w = wide_of(CP_ACP, file, -1); return PrivateExtractIconsW(w, index, cx, cy, o, ids, n, f); }
EXPORT UINT WINAPI PrivateExtractIconExW(LPCWSTR file, int index, HICON *big, HICON *small, UINT n)
{
	if (index == -1 && !big && !small) return PrivateExtractIconsW(file, 0, 0, 0, NULL, NULL, 0, 0);
	UINT a = big ? PrivateExtractIconsW(file, index, metric(SM_CXICON), metric(SM_CYICON), big, NULL, n, 0) : 0, b = small ? PrivateExtractIconsW(file, index, metric(SM_CXSMICON), metric(SM_CYSMICON), small, NULL, n, 0) : 0;
	return max(a, b);
}
EXPORT UINT WINAPI PrivateExtractIconExA(LPCSTR file, int index, HICON *big, HICON *small, UINT n) { AUTOFREE WCHAR *w = wide_of(CP_ACP, file, -1); return PrivateExtractIconExW(w, index, big, small, n); }
