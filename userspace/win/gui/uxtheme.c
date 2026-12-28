/* SPDX-License-Identifier: EUPL-1.2 */
/* uxtheme.dll: there are no themes, the controls have one look. Programs that ask fall back to the plain drawing calls. */
#define _UXTHEME_
#include "nt.h"
#include <uxtheme.h>
#include <vsstyle.h>
#include "guidll.h"

#define NOTHEME E_HANDLE
EXPORT WINBOOL WINAPI IsThemeActive(void) { return FALSE; }
EXPORT WINBOOL WINAPI IsAppThemed(void) { return FALSE; }
EXPORT WINBOOL WINAPI IsCompositionActive(void) { return TRUE; }
EXPORT HTHEME WINAPI OpenThemeData(HWND h, LPCWSTR c) { UNUSED(h); UNUSED(c); SetLastError(ERROR_NOT_FOUND); return NULL; }
EXPORT HTHEME WINAPI OpenThemeDataEx(HWND h, LPCWSTR c, DWORD f) { UNUSED(f); return OpenThemeData(h, c); }
EXPORT HTHEME WINAPI OpenThemeDataForDpi(HWND h, LPCWSTR c, UINT d) { UNUSED(d); return OpenThemeData(h, c); }
EXPORT HRESULT WINAPI CloseThemeData(HTHEME t) { UNUSED(t); return NOTHEME; }
EXPORT HTHEME WINAPI GetWindowTheme(HWND h) { UNUSED(h); return NULL; }
EXPORT HRESULT WINAPI SetWindowTheme(HWND h, LPCWSTR a, LPCWSTR b) { UNUSED(a); UNUSED(b); return IsWindow(h) ? S_OK : E_HANDLE; }
EXPORT HRESULT WINAPI SetWindowThemeAttribute(HWND h, enum WINDOWTHEMEATTRIBUTETYPE t, PVOID p, DWORD n) { UNUSED(t); UNUSED(p); UNUSED(n); return IsWindow(h) ? S_OK : E_HANDLE; }
EXPORT HRESULT WINAPI EnableThemeDialogTexture(HWND h, DWORD f) { UNUSED(h); UNUSED(f); return S_OK; }
EXPORT WINBOOL WINAPI IsThemeDialogTextureEnabled(HWND h) { UNUSED(h); return FALSE; }
EXPORT HRESULT WINAPI EnableTheming(WINBOOL e) { UNUSED(e); return S_OK; }
static DWORD props = STAP_ALLOW_NONCLIENT | STAP_ALLOW_CONTROLS;
EXPORT DWORD WINAPI GetThemeAppProperties(void) { return props; }
EXPORT void WINAPI SetThemeAppProperties(DWORD f) { props = f; }
EXPORT HRESULT WINAPI GetCurrentThemeName(LPWSTR a, int n, LPWSTR b, int m, LPWSTR c, int k) { if (a && n) *a = 0; if (b && m) *b = 0; if (c && k) *c = 0; return HRESULT_FROM_WIN32(ERROR_NOT_FOUND); }
EXPORT HRESULT WINAPI DrawThemeBackground(HTHEME t, HDC d, int p, int s, const RECT *r, const RECT *c) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(c); return NOTHEME; }
EXPORT HRESULT WINAPI DrawThemeBackgroundEx(HTHEME t, HDC d, int p, int s, const RECT *r, const DTBGOPTS *o) { UNUSED(o); return DrawThemeBackground(t, d, p, s, r, NULL); }
EXPORT HRESULT WINAPI DrawThemeText(HTHEME t, HDC d, int p, int s, LPCWSTR x, int n, DWORD f, DWORD g, const RECT *r) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(x); UNUSED(n); UNUSED(f); UNUSED(g); UNUSED(r); return NOTHEME; }
EXPORT HRESULT WINAPI DrawThemeTextEx(HTHEME t, HDC d, int p, int s, LPCWSTR x, int n, DWORD f, LPRECT r, const DTTOPTS *o) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(x); UNUSED(n); UNUSED(f); UNUSED(r); UNUSED(o); return NOTHEME; }
EXPORT HRESULT WINAPI DrawThemeEdge(HTHEME t, HDC d, int p, int s, LPCRECT r, UINT e, UINT f, LPRECT c) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(e); UNUSED(f); UNUSED(c); return NOTHEME; }
EXPORT HRESULT WINAPI DrawThemeIcon(HTHEME t, HDC d, int p, int s, const RECT *r, HIMAGELIST l, int i) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(l); UNUSED(i); return NOTHEME; }
EXPORT HRESULT WINAPI DrawThemeParentBackground(HWND h, HDC d, RECT *r)
{
	/* what is behind the control, drawn by its parent */
	HWND p = GetParent(h);
	POINT o = { 0, 0 }, was;
	if (!p) return E_HANDLE;
	MapWindowPoints(h, p, &o, 1);
	int s = SaveDC(d);
	if (r) IntersectClipRect(d, r->left, r->top, r->right, r->bottom);
	OffsetViewportOrgEx(d, -o.x, -o.y, &was);
	SendMessageW(p, WM_ERASEBKGND, (WPARAM)d, 0);
	SendMessageW(p, WM_PRINTCLIENT, (WPARAM)d, PRF_CLIENT);
	RestoreDC(d, s);
	return S_OK;
}
EXPORT HRESULT WINAPI DrawThemeParentBackgroundEx(HWND h, HDC d, DWORD f, const RECT *r) { UNUSED(f); return DrawThemeParentBackground(h, d, (RECT *)r); }
EXPORT HRESULT WINAPI GetThemeBackgroundContentRect(HTHEME t, HDC d, int p, int s, LPCRECT r, LPRECT c) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(c); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeBackgroundExtent(HTHEME t, HDC d, int p, int s, LPCRECT r, LPRECT c) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(c); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeBackgroundRegion(HTHEME t, HDC d, int p, int s, LPCRECT r, HRGN *g) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(g); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemePartSize(HTHEME t, HDC d, int p, int s, RECT *r, enum THEMESIZE e, SIZE *z) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(r); UNUSED(e); UNUSED(z); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeTextExtent(HTHEME t, HDC d, int p, int s, LPCWSTR x, int n, DWORD f, LPCRECT b, LPRECT r) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(x); UNUSED(n); UNUSED(f); UNUSED(b); UNUSED(r); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeTextMetrics(HTHEME t, HDC d, int p, int s, TEXTMETRIC *m) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(m); return NOTHEME; }
EXPORT HRESULT WINAPI HitTestThemeBackground(HTHEME t, HDC d, int p, int s, DWORD o, LPCRECT r, HRGN g, POINT q, WORD *h) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(o); UNUSED(r); UNUSED(g); UNUSED(q); UNUSED(h); return NOTHEME; }
EXPORT WINBOOL WINAPI IsThemePartDefined(HTHEME t, int p, int s) { UNUSED(t); UNUSED(p); UNUSED(s); return FALSE; }
EXPORT WINBOOL WINAPI IsThemeBackgroundPartiallyTransparent(HTHEME t, int p, int s) { UNUSED(t); UNUSED(p); UNUSED(s); return FALSE; }
#define PROP(name, type) EXPORT HRESULT WINAPI name(HTHEME t, int p, int s, int i, type o) { UNUSED(t); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(o); return NOTHEME; }
PROP(GetThemeColor, COLORREF *)
PROP(GetThemeBool, WINBOOL *)
PROP(GetThemeInt, int *)
PROP(GetThemeEnumValue, int *)
PROP(GetThemePosition, POINT *)
PROP(GetThemeRect, LPRECT)
PROP(GetThemeIntList, INTLIST *)
PROP(GetThemePropertyOrigin, enum PROPERTYORIGIN *)
EXPORT HRESULT WINAPI GetThemeFont(HTHEME t, HDC d, int p, int s, int i, LOGFONTW *f) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(f); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeMetric(HTHEME t, HDC d, int p, int s, int i, int *o) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(o); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeMargins(HTHEME t, HDC d, int p, int s, int i, LPRECT r, MARGINS *m) { UNUSED(t); UNUSED(d); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(r); UNUSED(m); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeString(HTHEME t, int p, int s, int i, LPWSTR b, int n) { UNUSED(t); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(b); UNUSED(n); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeFilename(HTHEME t, int p, int s, int i, LPWSTR b, int n) { UNUSED(t); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(b); UNUSED(n); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeBitmap(HTHEME t, int p, int s, int i, ULONG f, HBITMAP *b) { UNUSED(t); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(f); UNUSED(b); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeStream(HTHEME t, int p, int s, int i, VOID **o, DWORD *n, HINSTANCE h) { UNUSED(t); UNUSED(p); UNUSED(s); UNUSED(i); UNUSED(o); UNUSED(n); UNUSED(h); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeTransitionDuration(HTHEME t, int p, int a, int b, int i, DWORD *d) { UNUSED(t); UNUSED(p); UNUSED(a); UNUSED(b); UNUSED(i); if (d) *d = 0; return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeDocumentationProperty(LPCWSTR n, LPCWSTR p, LPWSTR b, int m) { UNUSED(n); UNUSED(p); if (b && m) *b = 0; return NOTHEME; }
EXPORT COLORREF WINAPI GetThemeSysColor(HTHEME t, int i) { UNUSED(t); return GetSysColor(i); }
EXPORT HBRUSH WINAPI GetThemeSysColorBrush(HTHEME t, int i) { UNUSED(t); return CreateSolidBrush(GetSysColor(i)); }
EXPORT int WINAPI GetThemeSysSize(HTHEME t, int i) { UNUSED(t); return GetSystemMetrics(i); }
EXPORT WINBOOL WINAPI GetThemeSysBool(HTHEME t, int i) { UNUSED(t); UNUSED(i); return FALSE; }
EXPORT HRESULT WINAPI GetThemeSysFont(HTHEME t, int i, LOGFONTW *f)
{
	NONCLIENTMETRICSW m = { .cbSize = sizeof m };
	UNUSED(t);
	if (!f || !SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0)) return E_INVALIDARG;
	switch (i) {
	case 801: *f = m.lfCaptionFont; break;
	case 802: *f = m.lfSmCaptionFont; break;
	case 803: *f = m.lfMenuFont; break;
	case 804: *f = m.lfStatusFont; break;
	case 805: *f = m.lfMessageFont; break;
	case 806: if (!SystemParametersInfoW(SPI_GETICONTITLELOGFONT, sizeof *f, f, 0)) return E_FAIL; break;
	default: return E_INVALIDARG;
	}
	return S_OK;
}
EXPORT HRESULT WINAPI GetThemeSysString(HTHEME t, int i, LPWSTR b, int n) { UNUSED(t); UNUSED(i); UNUSED(b); UNUSED(n); return NOTHEME; }
EXPORT HRESULT WINAPI GetThemeSysInt(HTHEME t, int i, int *o) { UNUSED(t); UNUSED(i); UNUSED(o); return NOTHEME; }

/* ---- drawing into memory first ------------------------------------------------------------------------------------------------- */

struct buffered { HDC to, dc; HBITMAP b; HGDIOBJ old; RECT r; DWORD *px; };
EXPORT HRESULT WINAPI BufferedPaintInit(void) { return S_OK; }
EXPORT HRESULT WINAPI BufferedPaintUnInit(void) { return S_OK; }
EXPORT HPAINTBUFFER WINAPI BeginBufferedPaint(HDC to, const RECT *r, BP_BUFFERFORMAT f, BP_PAINTPARAMS *p, HDC *o)
{
	UNUSED(f);
	if (o) *o = NULL;
	if (!to || !r || !o || r->right <= r->left || r->bottom <= r->top) return NULL;
	struct buffered *b = mem_get(sizeof *b);
	if (!b) return NULL;
	BITMAPINFO i = { { sizeof i.bmiHeader, r->right - r->left, -(r->bottom - r->top), 1, 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0 } } };
	b->to = to;
	b->r = *r;
	b->dc = CreateCompatibleDC(to);
	b->b = CreateDIBSection(to, &i, DIB_RGB_COLORS, (void **)&b->px, NULL, 0);
	if (!b->dc || !b->b) { if (b->dc) DeleteDC(b->dc); mem_put(b); return NULL; }
	b->old = SelectObject(b->dc, b->b);
	SelectObject(b->dc, GetCurrentObject(to, OBJ_FONT));
	SetWindowOrgEx(b->dc, r->left, r->top, NULL);
	if (!p || !(p->dwFlags & (BPPF_ERASE | BPPF_NOCLIP))) BitBlt(b->dc, r->left, r->top, r->right - r->left, r->bottom - r->top, to, r->left, r->top, SRCCOPY);
	*o = b->dc;
	return (HPAINTBUFFER)b;
}
EXPORT HRESULT WINAPI EndBufferedPaint(HPAINTBUFFER h, WINBOOL put)
{
	struct buffered *b = (struct buffered *)h;
	if (!b) return E_INVALIDARG;
	if (put) { SetViewportOrgEx(b->dc, 0, 0, NULL); SetWindowOrgEx(b->dc, 0, 0, NULL); BitBlt(b->to, b->r.left, b->r.top, b->r.right - b->r.left, b->r.bottom - b->r.top, b->dc, 0, 0, SRCCOPY); }
	SelectObject(b->dc, b->old);
	DeleteDC(b->dc);
	DeleteObject(b->b);
	mem_put(b);
	return S_OK;
}
EXPORT HDC WINAPI GetBufferedPaintDC(HPAINTBUFFER h) { return h ? ((struct buffered *)h)->dc : NULL; }
EXPORT HDC WINAPI GetBufferedPaintTargetDC(HPAINTBUFFER h) { return h ? ((struct buffered *)h)->to : NULL; }
EXPORT HRESULT WINAPI GetBufferedPaintTargetRect(HPAINTBUFFER h, RECT *r) { if (!h || !r) return E_POINTER; *r = ((struct buffered *)h)->r; return S_OK; }
EXPORT HRESULT WINAPI GetBufferedPaintBits(HPAINTBUFFER h, RGBQUAD **p, int *n) { struct buffered *b = (struct buffered *)h; if (!b || !p || !n) return E_POINTER; GdiFlush(); *p = (RGBQUAD *)b->px; *n = b->r.right - b->r.left; return S_OK; }
EXPORT HRESULT WINAPI BufferedPaintClear(HPAINTBUFFER h, const RECT *r) { struct buffered *b = (struct buffered *)h; if (!b) return E_INVALIDARG; int w = b->r.right - b->r.left; RECT q = r ? *r : b->r, c; if (IntersectRect(&c, &q, &b->r)) for (int y = c.top - b->r.top; y < c.bottom - b->r.top; y++) memset(b->px + y * w + c.left - b->r.left, 0, (SIZE_T)(c.right - c.left) * 4); return S_OK; }
EXPORT HRESULT WINAPI BufferedPaintSetAlpha(HPAINTBUFFER h, const RECT *r, BYTE a) { struct buffered *b = (struct buffered *)h; if (!b) return E_INVALIDARG; int w = b->r.right - b->r.left; RECT q = r ? *r : b->r, c; GdiFlush(); if (IntersectRect(&c, &q, &b->r)) for (int y = c.top - b->r.top; y < c.bottom - b->r.top; y++) for (int x = c.left - b->r.left; x < c.right - b->r.left; x++) b->px[y * w + x] = (b->px[y * w + x] & 0xffffff) | (DWORD)a << 24; return S_OK; }
EXPORT HANIMATIONBUFFER WINAPI BeginBufferedAnimation(HWND h, HDC to, const RECT *r, BP_BUFFERFORMAT f, BP_PAINTPARAMS *p, BP_ANIMATIONPARAMS *a, HDC *from, HDC *dc) { UNUSED(h); UNUSED(to); UNUSED(r); UNUSED(f); UNUSED(p); UNUSED(a); if (from) *from = NULL; if (dc) *dc = NULL; return NULL; }
EXPORT HRESULT WINAPI EndBufferedAnimation(HANIMATIONBUFFER h, WINBOOL u) { UNUSED(h); UNUSED(u); return E_INVALIDARG; }
EXPORT WINBOOL WINAPI BufferedPaintRenderAnimation(HWND h, HDC d) { UNUSED(h); UNUSED(d); return FALSE; }
EXPORT HRESULT WINAPI BufferedPaintStopAllAnimations(HWND h) { UNUSED(h); return S_OK; }
EXPORT WINBOOL WINAPI BeginPanningFeedback(HWND h) { UNUSED(h); return TRUE; }
EXPORT WINBOOL WINAPI EndPanningFeedback(HWND h, WINBOOL b) { UNUSED(h); UNUSED(b); return TRUE; }
EXPORT WINBOOL WINAPI UpdatePanningFeedback(HWND h, LONG x, LONG y, WINBOOL i) { UNUSED(h); UNUSED(x); UNUSED(y); UNUSED(i); return TRUE; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
