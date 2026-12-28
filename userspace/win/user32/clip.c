/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * clip.c: the clipboard, shared with the desktop. While a window of this
 * process owns it the data is here and the desktop asks for it; else it is
 * asked from the desktop when a program looks.
 */
#include "user.h"
#include "names.h"
#include <shellapi.h>
#include <shlobj.h>

NTDLL NTSTATUS NTAPI RtxUnixToDos(const char *, WCHAR *, ULONG);
NTDLL NTSTATUS NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);
BYTE *png_write(const uint32_t *px, int w, int h, DWORD *size);
uint32_t *png_read(const BYTE *, DWORD, int *w, int *h);

struct cf { struct cf *next; UINT fmt; HANDLE data; BOOL made; };       /* data NULL: the owner makes it when it is wanted; made: from another format */

static struct {
	DWORD tid;                              /* thread that has it open */
	HWND wnd;                               /* with this window */
	HWND owner;                             /* emptied it last */
	BOOL mine;                              /* our data is what the desktop has */
	BOOL changed;
	DWORD seq;
	struct cf *first;
	BOOL fetched;                           /* the list below is what the desktop offers now */
	HWND viewer;
	HWND listen[64];
	int nlisten;
	char *targets;                          /* what the desktop offers, a line each */
} cb = { .seq = 1 };

static UINT html_format(void) { static UINT f; if (!f) f = RegisterClipboardFormatW(L"HTML Format"); return f; }
static UINT png_format(void) { static UINT f; if (!f) f = RegisterClipboardFormatW(L"PNG"); return f; }
static BOOL is_handle(UINT f) { return f == CF_BITMAP || f == CF_PALETTE || f == CF_ENHMETAFILE; }

static void drop(struct cf *c)
{
	if (c->data) {
		if (c->fmt == CF_ENHMETAFILE) DeleteEnhMetaFile(c->data);
		else if (is_handle(c->fmt)) DeleteObject(c->data);
		else GlobalFree(c->data);
	}
	mem_put(c);
}
static void clear(void) { while (cb.first) { struct cf *c = cb.first; cb.first = c->next; drop(c); } }
static struct cf *get(UINT f) { for (struct cf *c = cb.first; c; c = c->next) if (c->fmt == f) return c; return NULL; }
static struct cf *add(UINT f, HANDLE h)
{
	struct cf *c = mem_get(sizeof *c), **p = &cb.first;
	if (!c) return NULL;
	c->fmt = f;
	c->data = h;
	while (*p) p = &(*p)->next;
	*p = c;
	return c;
}
static HGLOBAL block(const void *d, SIZE_T n, SIZE_T zeros)
{
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n + zeros);
	void *p = g ? GlobalLock(g) : NULL;
	if (p) { if (d) memcpy(p, d, n); GlobalUnlock(g); }
	return g;
}

/* everybody who wants to know hears that it is another one now */
static void told(void)
{
	HWND list[64], v;
	user_lock();
	int n = cb.nlisten;
	memcpy(list, cb.listen, sizeof list);
	v = cb.viewer;
	user_unlock();
	for (int i = 0; i < n; i++) PostMessageW(list[i], WM_CLIPBOARDUPDATE, 0, 0);
	if (v && wnd_peek(v)) SendNotifyMessageW(v, WM_DRAWCLIPBOARD, (WPARAM)cb.owner, 0);
}

/* ---- file names ------------------------------------------------------------------------------------------------ */

static int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

/* "file:///home/a%20b" lines as the list Windows programs know */
HGLOBAL files_from_uris(const char *s, POINT at)
{
	WCHAR *out = mem_get(65536 * 2);
	SIZE_T n = 0;
	if (!out) return NULL;
	while (*s) {
		char path[4096];
		int k = 0;
		const char *e = s;
		while (*e && *e != '\n' && *e != '\r') e++;
		if (!strncmp(s, "file://", 7)) { s += 7; while (s < e && *s != '/') s++; }
		if (*s == '/') {
			for (; s < e && k < COUNT(path) - 1; s++) if (*s == '%' && s + 2 < e + 1 && hex(s[1]) >= 0 && hex(s[2]) >= 0) { path[k++] = (char)(hex(s[1]) << 4 | hex(s[2])); s += 2; } else path[k++] = *s;
			path[k] = 0;
			if (n + 4200 < 65536 && !RtxUnixToDos(path, out + n, 4096)) n += wcslen(out + n) + 1;
		}
		s = e;
		while (*s == '\n' || *s == '\r') s++;
	}
	HGLOBAL g = NULL;
	if (n) {
		DROPFILES d = { sizeof d, at, FALSE, TRUE };
		g = block(NULL, sizeof d + (n + 1) * 2, 0);
		BYTE *p = g ? GlobalLock(g) : NULL;
		if (p) { memcpy(p, &d, sizeof d); memcpy(p + sizeof d, out, n * 2); GlobalUnlock(g); }
	}
	mem_put(out);
	return g;
}
static char *uris_from_files(HGLOBAL g, SIZE_T *len)
{
	const DROPFILES *d = GlobalLock(g);
	char *out = d ? mem_get(65536 * 3) : NULL;
	SIZE_T n = 0;
	if (!out) return NULL;
	const BYTE *p = (const BYTE *)d + d->pFiles;
	while (d->fWide ? *(const WCHAR *)p : *p) {
		AUTOFREE WCHAR *w = d->fWide ? NULL : wide_of(CP_ACP, (const char *)p, -1);
		char path[4096];
		if (NT_SUCCESS(RtxDosToUnix(w ? w : (const WCHAR *)p, path, sizeof path)) && n + 3 * strlen(path) + 16 < 65536 * 3) {
			strcpy(out + n, "file://");
			n += 7;
			for (const char *c = path; *c; c++) {
				static const char dig[] = "0123456789ABCDEF";
				if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || strchr("/-_.~", *c)) out[n++] = *c;
				else { out[n++] = '%'; out[n++] = dig[(BYTE)*c >> 4]; out[n++] = dig[*c & 15]; }
			}
			out[n++] = '\r'; out[n++] = '\n';
		}
		p += d->fWide ? (wcslen((const WCHAR *)p) + 1) * 2 : strlen((const char *)p) + 1;
	}
	GlobalUnlock(g);
	*len = n;
	return out;
}

/* ---- pictures ---------------------------------------------------------------------------------------------------------- */

static int dib_head(const BITMAPINFOHEADER *h) { return (int)h->biSize + (h->biCompression == BI_BITFIELDS && h->biSize == sizeof *h ? 12 : 0) + (h->biBitCount <= 8 ? (int)(h->biClrUsed ? min(h->biClrUsed, 256u) : 1u << h->biBitCount) * 4 : (int)h->biClrUsed * 4); }

static HGLOBAL dib_of_bitmap(HBITMAP b, BOOL v5)
{
	BITMAP i;
	if (!GetObjectW(b, sizeof i, &i)) return NULL;
	int bpp = i.bmBitsPixel <= 8 ? 8 : i.bmBitsPixel <= 24 ? 24 : 32, row = (i.bmWidth * bpp + 31) / 32 * 4;
	DWORD hs = v5 ? sizeof(BITMAPV5HEADER) : sizeof(BITMAPINFOHEADER), pal = bpp == 8 ? 1024 : 0;
	HGLOBAL g = block(NULL, hs + pal + (SIZE_T)row * i.bmHeight, 0);
	BYTE *p = g ? GlobalLock(g) : NULL;
	if (!p) return NULL;
	BITMAPINFOHEADER *h = (BITMAPINFOHEADER *)p;
	*h = (BITMAPINFOHEADER){ hs, i.bmWidth, i.bmHeight, 1, (WORD)bpp, BI_RGB, (DWORD)(row * i.bmHeight), 0, 0, 0, 0 };
	if (v5) ((BITMAPV5HEADER *)p)->bV5CSType = 0x73524742;        /* "sRGB" */
	HDC dc = CreateCompatibleDC(NULL);
	GetDIBits(dc, b, 0, (UINT)i.bmHeight, p + hs + pal, (BITMAPINFO *)h, DIB_RGB_COLORS);
	DeleteDC(dc);
	GlobalUnlock(g);
	return g;
}
static HBITMAP bitmap_of_dib(HGLOBAL g)
{
	const BITMAPINFO *b = GlobalLock(g);
	if (!b) return NULL;
	HDC dc = GetDC(NULL);
	HBITMAP r = CreateDIBitmap(dc, &b->bmiHeader, CBM_INIT, (const BYTE *)b + dib_head(&b->bmiHeader), b, DIB_RGB_COLORS);
	ReleaseDC(NULL, dc);
	GlobalUnlock(g);
	return r;
}
/* any DIB as rows of 32 bits, the top one first */
static uint32_t *pixels_of_dib(HGLOBAL g, int *w, int *h)
{
	const BITMAPINFO *b = GlobalLock(g);
	if (!b) return NULL;
	int cx = b->bmiHeader.biWidth, cy = abs(b->bmiHeader.biHeight);
	uint32_t *px = cx > 0 && cy > 0 && cx < 32768 && cy < 32768 ? mem_get((SIZE_T)cx * cy * 4) : NULL;
	if (px) {
		BITMAPINFO o = { .bmiHeader = { sizeof o.bmiHeader, cx, -cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0 } };
		void *bits;
		HDC dc = CreateCompatibleDC(NULL);
		HBITMAP s = CreateDIBSection(dc, &o, DIB_RGB_COLORS, &bits, NULL, 0);
		if (s) {
			HGDIOBJ old = SelectObject(dc, s);
			SetDIBitsToDevice(dc, 0, 0, (DWORD)cx, (DWORD)cy, 0, 0, 0, (UINT)cy, (const BYTE *)b + dib_head(&b->bmiHeader), b, DIB_RGB_COLORS);
			SelectObject(dc, old);
			memcpy(px, bits, (SIZE_T)cx * cy * 4);
			DeleteObject(s);
		}
		DeleteDC(dc);
		/* no transparency in the original: all of it is there */
		for (SIZE_T i = 0; i < (SIZE_T)cx * cy; i++) px[i] |= 0xff000000;
		*w = cx;
		*h = cy;
	}
	GlobalUnlock(g);
	return px;
}
static HGLOBAL dib_of_pixels(const uint32_t *px, int w, int h)
{
	BITMAPINFOHEADER b = { sizeof b, w, h, 1, 32, BI_RGB, (DWORD)(w * h * 4), 0, 0, 0, 0 };
	HGLOBAL g = block(NULL, sizeof b + (SIZE_T)w * h * 4, 0);
	BYTE *p = g ? GlobalLock(g) : NULL;
	if (!p) return NULL;
	memcpy(p, &b, sizeof b);
	for (int y = 0; y < h; y++) memcpy(p + sizeof b + (SIZE_T)(h - 1 - y) * w * 4, px + (SIZE_T)y * w, (SIZE_T)w * 4);
	GlobalUnlock(g);
	return g;
}

/* ---- what the desktop has --------------------------------------------------------------------------------------------------- */

static BOOL offered(const char *t)
{
	SIZE_T n = strlen(t);
	for (const char *p = cb.targets; p && *p;) {
		const char *e = strchr(p, '\n');
		SIZE_T k = e ? (SIZE_T)(e - p) : strlen(p);
		if (k == n && !_strnicmp(p, t, n)) return TRUE;
		p = e ? e + 1 : NULL;
	}
	return FALSE;
}
static const char *text_target(void)
{
	static const char *const t[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain;charset=UTF-8", "text/plain", "STRING", "TEXT" };
	for (int i = 0; i < COUNT(t); i++) if (offered(t[i])) return t[i];
	return NULL;
}
/* the formats another program offers, without their data */
static void look(void)
{
	if (cb.mine || cb.fetched || !drv) return;
	char b[8192];
	int n = drv->clip_targets(b, sizeof b - 1);
	user_lock();
	clear();
	mem_put(cb.targets);
	cb.targets = NULL;
	if (n > 0) { b[min(n, (int)sizeof b - 1)] = 0; cb.targets = mem_raw(strlen(b) + 1); if (cb.targets) strcpy(cb.targets, b); }
	if (text_target()) add(CF_UNICODETEXT, NULL);
	if (offered("text/html")) add(html_format(), NULL);
	if (offered("image/png")) add(png_format(), NULL);
	if (offered("image/png") || offered("image/bmp")) add(CF_DIB, NULL);
	if (offered("text/uri-list")) add(CF_HDROP, NULL);
	cb.fetched = TRUE;
	user_unlock();
}

static HGLOBAL html_in(const char *s, SIZE_T n)
{
	/* the header with the places of the parts that Windows programs expect */
	static const char pre[] = "<html><body>\r\n<!--StartFragment-->", post[] = "<!--EndFragment-->\r\n</body></html>";
	char head[160];
	int k = _snprintf(head, sizeof head, "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\nStartFragment:%010u\r\nEndFragment:%010u\r\n", 0, 0, 0, 0);
	unsigned h = (unsigned)k, f = h + (unsigned)sizeof pre - 1, e = f + (unsigned)n, end = e + (unsigned)sizeof post - 1;
	_snprintf(head, sizeof head, "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\nStartFragment:%010u\r\nEndFragment:%010u\r\n", h, end, f, e);
	HGLOBAL g = block(NULL, end + 1, 0);
	char *p = g ? GlobalLock(g) : NULL;
	if (!p) return NULL;
	memcpy(p, head, h); memcpy(p + h, pre, sizeof pre - 1); memcpy(p + f, s, n); memcpy(p + e, post, sizeof post - 1);
	GlobalUnlock(g);
	return g;
}

static HANDLE fetch(UINT f)
{
	void *d = NULL;
	int64_t n;
	HANDLE r = NULL;
	if (f == CF_UNICODETEXT) {
		const char *t = text_target();
		n = t ? drv->clip_get(t, &d) : -1;
		if (n < 0) return NULL;
		AUTOFREE WCHAR *w = wide_of(t[0] == 'S' || t[0] == 'T' ? 28591 : CP_UTF8, d, (int)n);
		/* lines end with two characters here */
		SIZE_T k = 0, extra = 0;
		for (k = 0; w && w[k]; k++) extra += w[k] == '\n' && (!k || w[k - 1] != '\r');
		HGLOBAL g = block(NULL, (k + extra + 1) * 2, 0);
		WCHAR *o = g ? GlobalLock(g) : NULL;
		if (o) { for (SIZE_T i = 0; i < k; i++) { if (w[i] == '\n' && (!i || w[i - 1] != '\r')) *o++ = '\r'; *o++ = w[i]; } GlobalUnlock(g); }
		r = g;
	} else if (f == html_format()) { n = drv->clip_get("text/html", &d); if (n >= 0) r = html_in(d, (SIZE_T)n); }
	else if (f == png_format()) { n = drv->clip_get("image/png", &d); if (n >= 0) r = block(d, (SIZE_T)n, 0); }
	else if (f == CF_DIB) {
		if (offered("image/bmp") && (n = drv->clip_get("image/bmp", &d)) > 54) r = block((char *)d + 14, (SIZE_T)n - 14, 0);
		else if ((n = drv->clip_get("image/png", &d)) > 0) { int w, h; AUTOFREE uint32_t *px = png_read(d, (DWORD)n, &w, &h); if (px) r = dib_of_pixels(px, w, h); }
	} else if (f == CF_HDROP) {
		n = drv->clip_get("text/uri-list", &d);
		AUTOFREE char *s = n >= 0 ? mem_get((SIZE_T)n + 1) : NULL;
		if (s) { memcpy(s, d, (SIZE_T)n); r = files_from_uris(s, (POINT){ 0, 0 }); }
	}
	if (d) drv->release(d);
	return r;
}

/* ---- one format, made from another when it is not there ------------------------------------------------------------------------- */

static HANDLE data_of(UINT f)
{
	struct cf *c = get(f);
	if (!c) return NULL;
	if (c->data) return c->data;
	if (!cb.mine) { HANDLE h = fetch(f); if ((c = get(f))) c->data = h; return h; }
	/* the owner makes it now: SetClipboardData fills it in */
	if (cb.owner && wnd_peek(cb.owner)) SendMessageW(cb.owner, WM_RENDERFORMAT, f, 0);
	c = get(f);
	return c ? c->data : NULL;
}
static BOOL can_make(UINT f)
{
	switch (f) {
	case CF_TEXT: case CF_OEMTEXT: case CF_UNICODETEXT: case CF_LOCALE: return get(CF_TEXT) || get(CF_UNICODETEXT) || get(CF_OEMTEXT);
	case CF_BITMAP: case CF_DIB: case CF_DIBV5: return get(CF_BITMAP) || get(CF_DIB) || get(CF_DIBV5);
	}
	return FALSE;
}
static HANDLE made(UINT f)
{
	HANDLE h, r = NULL;
	if (f == CF_LOCALE) { LCID l = GetUserDefaultLCID(); r = block(&l, sizeof l, 0); }
	else if (f == CF_TEXT || f == CF_OEMTEXT || f == CF_UNICODETEXT) {
		AUTOFREE WCHAR *w = NULL;
		UINT cp = f == CF_OEMTEXT ? CP_OEMCP : CP_ACP;
		if (f != CF_UNICODETEXT && get(CF_UNICODETEXT) && (h = data_of(CF_UNICODETEXT))) { const WCHAR *s = GlobalLock(h); if (s) w = wcs_dup(s); GlobalUnlock(h); }
		for (int i = 0; i < 2 && !w; i++) { UINT o = i ? CF_OEMTEXT : CF_TEXT; if (o == f || !get(o) || !(h = data_of(o))) continue; const char *s = GlobalLock(h); if (s) w = wide_of(i ? CP_OEMCP : CP_ACP, s, -1); GlobalUnlock(h); }
		if (!w) return NULL;
		if (f == CF_UNICODETEXT) r = block(w, (wcslen(w) + 1) * 2, 0); else { AUTOFREE char *a = ansi_of(cp, w, -1); if (a) r = block(a, strlen(a) + 1, 0); }
	} else if (f == CF_BITMAP) { UINT o = get(CF_DIB) ? CF_DIB : CF_DIBV5; if (get(o) && (h = data_of(o))) r = bitmap_of_dib(h); }
	else if (f == CF_DIB || f == CF_DIBV5) {
		if (get(CF_BITMAP) && (h = data_of(CF_BITMAP))) r = dib_of_bitmap(h, f == CF_DIBV5);
		else {
			UINT o = f == CF_DIB ? CF_DIBV5 : CF_DIB;
			HBITMAP b = get(o) && (h = data_of(o)) ? bitmap_of_dib(h) : NULL;
			if (b) { r = dib_of_bitmap(b, f == CF_DIBV5); DeleteObject(b); }
		}
	}
	if (r) { struct cf *c = add(f, r); if (c) c->made = TRUE; }
	return r;
}

/* ---- the calls -------------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI OpenClipboard(HWND h)
{
	BOOL ok = FALSE;
	if (h && !wnd_get(h)) return FALSE;
	if (!drv) desk_open();
	if (!drv) return fail(ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION);         /* nobody would get the data */
	user_lock();
	if (!cb.tid || (cb.tid == GetCurrentThreadId() && cb.wnd == h)) { cb.tid = GetCurrentThreadId(); cb.wnd = h; cb.changed = FALSE; ok = TRUE; }
	user_unlock();
	if (!ok) return fail(ERROR_ACCESS_DENIED);
	look();
	return TRUE;
}
static BOOL opened(void) { return cb.tid == GetCurrentThreadId() ? TRUE : fail(ERROR_CLIPBOARD_NOT_OPEN); }

static void announce(void)
{
	const char *t[12];
	int n = 0;
	user_lock();
	if (can_make(CF_UNICODETEXT)) { t[n++] = "UTF8_STRING"; t[n++] = "text/plain;charset=utf-8"; t[n++] = "text/plain"; t[n++] = "STRING"; t[n++] = "TEXT"; }
	if (can_make(CF_DIB)) { t[n++] = "image/png"; t[n++] = "image/bmp"; }
	if (get(html_format())) t[n++] = "text/html";
	if (get(CF_HDROP)) t[n++] = "text/uri-list";
	const struct wnd *o = wnd_peek(cb.owner);
	const struct wnd *top = o ? top_of((struct wnd *)o) : NULL;
	uint64_t native = top && top->top ? top->top->native : 0;
	cb.mine = TRUE;
	user_unlock();
	if (drv) drv->clip_own(native, t, n);
}
EXPORT WINBOOL WINAPI CloseClipboard(void)
{
	if (!opened()) return FALSE;
	BOOL changed = cb.changed;
	if (changed) { announce(); cb.seq++; }
	cb.changed = FALSE;
	cb.wnd = NULL;
	cb.tid = 0;
	if (changed) told();
	return TRUE;
}
EXPORT WINBOOL WINAPI EmptyClipboard(void)
{
	if (!opened()) return FALSE;
	if (cb.mine && cb.owner && wnd_peek(cb.owner)) SendMessageW(cb.owner, WM_DESTROYCLIPBOARD, 0, 0);
	user_lock();
	clear();
	cb.owner = cb.wnd;
	cb.mine = TRUE;
	cb.changed = TRUE;
	cb.fetched = FALSE;
	user_unlock();
	return TRUE;
}
EXPORT HANDLE WINAPI SetClipboardData(UINT f, HANDLE h)
{
	/* while the owner renders, nobody else has it open */
	if (cb.tid != GetCurrentThreadId() && !(cb.owner && wnd_peek(cb.owner) && wnd_peek(cb.owner)->q->tid == GetCurrentThreadId())) { SetLastError(ERROR_CLIPBOARD_NOT_OPEN); return NULL; }
	user_lock();
	if (!cb.mine) { clear(); cb.mine = TRUE; cb.owner = cb.wnd; }
	struct cf *c = get(f);
	BOOL late = c && !c->data && h && !cb.tid;
	if (c) {
		if (c->data && c->data != h) { if (f == CF_ENHMETAFILE) DeleteEnhMetaFile(c->data); else if (is_handle(f)) DeleteObject(c->data); else GlobalFree(c->data); }
		c->data = h;
		c->made = FALSE;
	} else c = add(f, h);
	/* what was made from an older one is out of date */
	for (struct cf **p = &cb.first; *p;) if ((*p)->made && *p != c) { struct cf *o = *p; *p = o->next; drop(o); } else p = &(*p)->next;
	if (!late && cb.tid == GetCurrentThreadId()) cb.changed = TRUE;
	user_unlock();
	return c ? h : NULL;
}
EXPORT HANDLE WINAPI GetClipboardData(UINT f)
{
	if (!opened()) return NULL;
	look();
	HANDLE h = get(f) ? data_of(f) : NULL;
	if (!h && can_make(f)) h = made(f);
	if (!h) SetLastError(ERROR_NOT_FOUND);
	return h;
}
EXPORT WINBOOL WINAPI IsClipboardFormatAvailable(UINT f)
{
	if (!drv) desk_open();
	look();
	user_lock();
	BOOL r = get(f) || can_make(f);
	user_unlock();
	return r;
}
/* those that are there, then those that can be made of them */
static int formats(UINT *o, int max)
{
	static const BYTE extra[] = { CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT, CF_LOCALE, CF_BITMAP, CF_DIB, CF_DIBV5 };
	int n = 0;
	look();
	user_lock();
	for (const struct cf *c = cb.first; c && n < max; c = c->next) if (!c->made) o[n++] = c->fmt;
	for (int i = 0; i < COUNT(extra) && n < max; i++) { const struct cf *c = get(extra[i]); if ((!c || c->made) && can_make(extra[i])) o[n++] = extra[i]; }
	user_unlock();
	return n;
}
EXPORT UINT WINAPI EnumClipboardFormats(UINT f)
{
	UINT l[256];
	if (!opened()) return 0;
	int n = formats(l, COUNT(l));
	SetLastError(0);
	if (!f) return n ? l[0] : 0;
	for (int i = 0; i + 1 < n; i++) if (l[i] == f) return l[i + 1];
	return 0;
}
EXPORT int WINAPI CountClipboardFormats(void) { UINT l[256]; if (!drv) desk_open(); return formats(l, COUNT(l)); }
EXPORT int WINAPI GetPriorityClipboardFormat(UINT *p, int n)
{
	UINT l[4];
	if (!formats(l, 4)) return 0;
	for (int i = 0; i < n; i++) if (IsClipboardFormatAvailable(p[i])) return (int)p[i];
	return -1;
}
EXPORT WINBOOL WINAPI GetUpdatedClipboardFormats(PUINT o, UINT max, PUINT n)
{
	UINT l[256];
	int k = formats(l, COUNT(l));
	if (n) *n = (UINT)k;
	if (!o || max < (UINT)k) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(o, l, (SIZE_T)k * sizeof *o);
	return TRUE;
}
EXPORT HWND WINAPI GetClipboardOwner(void) { return cb.mine ? cb.owner : NULL; }
EXPORT HWND WINAPI GetOpenClipboardWindow(void) { return cb.wnd; }
EXPORT DWORD WINAPI GetClipboardSequenceNumber(void) { if (!drv) desk_open(); return cb.seq; }
EXPORT HWND WINAPI GetClipboardViewer(void) { return cb.viewer; }
EXPORT HWND WINAPI SetClipboardViewer(HWND h)
{
	struct wnd *w = wnd_get(h);
	if (!w) return NULL;
	HWND old = cb.viewer;
	cb.viewer = h;
	SendMessageW(h, WM_DRAWCLIPBOARD, (WPARAM)cb.owner, 0);
	return old;
}
EXPORT WINBOOL WINAPI ChangeClipboardChain(HWND h, HWND next)
{
	if (cb.viewer == h) { cb.viewer = next; return TRUE; }
	return cb.viewer && wnd_peek(cb.viewer) ? SendMessageW(cb.viewer, WM_CHANGECBCHAIN, (WPARAM)h, (LPARAM)next) == 0 : FALSE;
}
EXPORT WINBOOL WINAPI AddClipboardFormatListener(HWND h)
{
	BOOL ok = FALSE;
	if (!wnd_get(h)) return FALSE;
	if (!drv) desk_open();
	user_lock();
	int i;
	for (i = 0; i < cb.nlisten && cb.listen[i] != h; i++) ;
	if (i == cb.nlisten && i < COUNT(cb.listen)) { cb.listen[cb.nlisten++] = h; ok = TRUE; }
	user_unlock();
	return ok ? TRUE : fail(ERROR_INVALID_PARAMETER);
}
EXPORT WINBOOL WINAPI RemoveClipboardFormatListener(HWND h)
{
	BOOL ok = FALSE;
	user_lock();
	for (int i = 0; i < cb.nlisten; i++) if (cb.listen[i] == h) { cb.listen[i] = cb.listen[--cb.nlisten]; ok = TRUE; break; }
	user_unlock();
	return ok ? TRUE : fail(ERROR_INVALID_PARAMETER);
}

/* ---- the other side asks -------------------------------------------------------------------------------------------------------------- */

struct asked { int request; char target[64]; };

static void reply(int request, const char *t)
{
	HANDLE h;
	if (!_strnicmp(t, "text/html", 9)) {
		h = data_of(html_format());
		const char *s = h ? GlobalLock(h) : NULL, *a = s ? strstr(s, "StartHTML:") : NULL, *b = s ? strstr(s, "EndHTML:") : NULL;
		SIZE_T from = 0, to = s ? strlen(s) : 0, v;
		if (a) { for (a += 10, v = 0; *a >= '0' && *a <= '9'; a++) v = v * 10 + (SIZE_T)(*a - '0'); if (v <= to) from = v; }
		if (b) { for (b += 8, v = 0; *b >= '0' && *b <= '9'; b++) v = v * 10 + (SIZE_T)(*b - '0'); if (v <= to && v >= from) to = v; }
		drv->clip_reply(request, s ? s + from : NULL, s ? to - from : 0);
		if (s) GlobalUnlock(h);
		return;
	}
	if (!strncmp(t, "image/", 6)) {
		h = get(CF_DIB) ? data_of(CF_DIB) : can_make(CF_DIB) ? made(CF_DIB) : NULL;
		int w = 0, k = 0;
		DWORD n = 0;
		if (h && !strcmp(t, "image/bmp")) {
			const BITMAPINFOHEADER *b = GlobalLock(h);
			SIZE_T size = GlobalSize(h);
			AUTOFREE BYTE *o = b ? mem_raw(size + 14) : NULL;
			if (o) { BITMAPFILEHEADER f = { 0x4d42, (DWORD)size + 14, 0, 0, 14 + (DWORD)dib_head(b) }; memcpy(o, &f, 14); memcpy(o + 14, b, size); }
			drv->clip_reply(request, o, o ? size + 14 : 0);
			GlobalUnlock(h);
			return;
		}
		AUTOFREE uint32_t *px = h ? pixels_of_dib(h, &w, &k) : NULL;
		AUTOFREE BYTE *o = px ? png_write(px, w, k, &n) : NULL;
		drv->clip_reply(request, o, n);
		return;
	}
	if (!strcmp(t, "text/uri-list")) {
		h = data_of(CF_HDROP);
		SIZE_T n = 0;
		AUTOFREE char *s = h ? uris_from_files(h, &n) : NULL;
		drv->clip_reply(request, s, n);
		return;
	}
	h = get(CF_UNICODETEXT) ? data_of(CF_UNICODETEXT) : NULL;
	if (!h && can_make(CF_UNICODETEXT)) h = made(CF_UNICODETEXT);
	const WCHAR *s = h ? GlobalLock(h) : NULL;
	AUTOFREE char *a = s ? ansi_of(!strcmp(t, "STRING") ? 28591 : CP_UTF8, s, -1) : NULL;
	if (s) GlobalUnlock(h);
	SIZE_T n = 0;
	/* one character ends a line there */
	if (a) for (SIZE_T i = 0; a[i]; i++) if (a[i] != '\r' || a[i + 1] != '\n') a[n++] = a[i];
	drv->clip_reply(request, a, n);
}
static DWORD WINAPI answer(void *p)
{
	struct asked *a = p;
	reply(a->request, a->target);
	mem_put(a);
	return 0;
}
/* the input thread: it must not wait for the program, which may have to make the data first */
void clip_ask(int request, const char *target)
{
	BOOL late = FALSE;
	user_lock();
	for (const struct cf *c = cb.first; c; c = c->next) late |= !c->data;
	BOOL mine = cb.mine;
	user_unlock();
	if (!mine) { drv->clip_reply(request, NULL, 0); return; }
	if (!late) { reply(request, target); return; }
	struct asked *a = mem_get(sizeof *a);
	if (!a) { drv->clip_reply(request, NULL, 0); return; }
	a->request = request;
	_snprintf(a->target, sizeof a->target - 1, "%s", target);
	HANDLE t = CreateThread(NULL, 0, answer, a, 0, NULL);
	if (t) CloseHandle(t); else { mem_put(a); drv->clip_reply(request, NULL, 0); }
}
void clip_lost(void)
{
	HWND o;
	user_lock();
	o = cb.mine ? cb.owner : NULL;
	if (cb.tid == 0 || !cb.changed) { clear(); cb.mine = FALSE; cb.owner = NULL; }
	cb.fetched = FALSE;
	cb.seq++;
	user_unlock();
	if (o && wnd_peek(o)) SendNotifyMessageW(o, WM_DESTROYCLIPBOARD, 0, 0);
	told();
}

/* the owner goes: what it promised is made now, the data stays */
void clip_window_gone(struct wnd *w)
{
	HWND h = w->h;
	RemoveClipboardFormatListener(h);
	if (cb.viewer == h) cb.viewer = NULL;
	if (cb.owner != h || !cb.mine) { if (cb.wnd == h && cb.tid == GetCurrentThreadId()) CloseClipboard(); return; }
	BOOL late = FALSE;
	for (const struct cf *c = cb.first; c; c = c->next) late |= !c->data;
	if (late) send(w, WM_RENDERALLFORMATS, 0, 0);
	if (cb.wnd == h && cb.tid == GetCurrentThreadId()) CloseClipboard();
	user_lock();
	for (struct cf **p = &cb.first; *p;) if (!(*p)->data) { struct cf *c = *p; *p = c->next; drop(c); } else p = &(*p)->next;
	cb.owner = NULL;
	user_unlock();
}
void clip_thread(struct queue *q)
{
	user_lock();
	if (cb.tid == q->tid) { cb.tid = 0; cb.wnd = NULL; }
	user_unlock();
}
