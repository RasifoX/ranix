/* SPDX-License-Identifier: EUPL-1.2 */
/* shlwapi.dll: paths, patterns, colours */
#include "small.h"
#include <shlwapi.h>
#undef NTDLL

/* one source for both alphabets */
#define T(n) n##A
#define CH char
#define NEXT(p) CharNextA_(p)
#define ATTR GetFileAttributesA
#define UP(c) ((c) >= 'a' && (c) <= 'z' ? (c) - 32 : (c))
static inline char *CharNextA_(const char *p) { return (char *)p + (*p && IsDBCSLeadByte(*p) && p[1] ? 2 : *p != 0); }
#include "shlwapi_path.h"
#undef T
#undef CH
#undef NEXT
#undef ATTR
#undef UP
static WCHAR CharUpperW_(WCHAR c) { WCHAR o = c; LCMapStringW(LOCALE_INVARIANT, LCMAP_UPPERCASE, &c, 1, &o, 1); return o; }
#define T(n) n##W
#define UP(c) CharUpperW_(c)
#define CH WCHAR
#define NEXT(p) ((WCHAR *)(p) + 1)
#define ATTR GetFileAttributesW
#include "shlwapi_path.h"
static void heap_drop(void *p) { void *q = *(void **)p; if (q) HeapFree(GetProcessHeap(), 0, q); }
#define AUTO_HEAP __attribute__((cleanup(heap_drop)))

/* what a name fits: * and ?, several patterns with ; between */
static BOOL fits(const WCHAR *n, const WCHAR *s, const WCHAR *e)
{
	const WCHAR *star = NULL, *back = NULL;
	for (;;) {
		if (s < e && *s == '*') { star = ++s; back = n; continue; }
		if (!*n && s == e) return TRUE;
		if (*n && s < e && (*s == '?' || CharUpperW_(*s) == CharUpperW_(*n))) { s++; n++; continue; }
		if (!star || !*back) return FALSE;
		s = star; n = ++back;
	}
}
EXPORT WINBOOL WINAPI PathMatchSpecW(const WCHAR *n, const WCHAR *s)
{
	if (!n || !s) return FALSE;
	for (;;) {
		while (*s == ' ') s++;
		const WCHAR *e = s;
		while (*e && *e != ';') e++;
		/* *.* is everything, also what has no dot */
		if ((e - s == 3 && s[0] == '*' && s[1] == '.' && s[2] == '*') || fits(n, s, e)) return TRUE;
		if (!*e) return FALSE;
		s = e + 1;
	}
}
EXPORT WINBOOL WINAPI PathMatchSpecA(const char *n, const char *s) { WCHAR a[1024], b[1024]; return n && s && MultiByteToWideChar(CP_ACP, 0, n, -1, a, 1024) && MultiByteToWideChar(CP_ACP, 0, s, -1, b, 1024) && PathMatchSpecW(a, b); }
EXPORT int WINAPI PathGetDriveNumberW(const WCHAR *p) { WCHAR c = p && p[0] && p[1] == ':' ? p[0] | 32 : 0; return c >= 'a' && c <= 'z' ? c - 'a' : -1; }
EXPORT WINBOOL WINAPI PathIsNetworkPathW(const WCHAR *p)
{
	if (!p) return FALSE;
	if (p[0] == '\\' && p[1] == '\\' && p[2] != '?' && p[2] != '.') return TRUE;
	WCHAR d[] = L"A:\\";
	int n = PathGetDriveNumberW(p);
	if (n < 0) return FALSE;
	d[0] += (WCHAR)n;
	return GetDriveTypeW(d) == DRIVE_REMOTE;
}
EXPORT WINBOOL WINAPI PathCompactPathExW(WCHAR *o, const WCHAR *s, UINT room, DWORD f)
{
	/* the name stays, the folders before it give way to three dots */
	(void)f;
	if (!o || !s || !room) return FALSE;
	int n = len_W(s), max = (int)room - 1;
	if (n <= max) { memmove(o, s, (SIZE_T)(n + 1) * 2); return TRUE; }
	const WCHAR *name = PathFindFileNameW(s);
	int k = len_W(name);
	if (name > s && k + 4 <= max) { int head = max - k - 4; memcpy(o, s, (SIZE_T)head * 2); for (int i = 0; i < 3; i++) o[head + i] = '.'; o[head + 3] = name[-1]; memcpy(o + head + 4, name, (SIZE_T)(k + 1) * 2); return TRUE; }
	int head = max > 3 ? max - 3 : 0;
	for (int i = 0; i < max; i++) o[i] = i < head ? name > s && head >= 0 ? name[i] : s[i] : '.';
	o[max] = 0;
	return TRUE;
}
static int hex(WCHAR c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
EXPORT HRESULT WINAPI PathCreateFromUrlW(const WCHAR *u, WCHAR *o, DWORD *room, DWORD f)
{
	static const WCHAR file[] = L"file:";
	(void)f;
	if (!u || !o || !room || !*room) return E_INVALIDARG;
	for (int i = 0; i < 5; i++) if ((u[i] | (i < 4 ? 32 : 0)) != file[i]) return E_INVALIDARG;
	u += 5;
	AUTO_HEAP char *b = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)len_W(u) * 3 + 8);
	int n = 0, sl = 0;
	if (!b) return E_OUTOFMEMORY;
	while (u[sl] == '/' || u[sl] == '\\') sl++;
	/* file:///C:/x and file://localhost/C:/x are of this machine, file://server/share is not */
	if (sl == 2) { static const WCHAR me[] = L"localhost/"; int k = 0; while (k < 10 && u[2 + k] == me[k]) k++; if (k == 10) u += 12; else if (u[2] && u[3] == ':') u += 2; else { b[n++] = '\\'; b[n++] = '\\'; u += 2; } }
	else if (sl >= 3) { u += sl; if (!(u[0] && (u[1] == ':' || u[1] == '|'))) b[n++] = '\\'; }
	/* %XX are bytes of UTF-8 */
	for (; *u && *u != '?' && *u != '#'; u++) {
		int a, c;
		if (*u == '%' && (a = hex(u[1])) >= 0 && (c = hex(u[2])) >= 0) { b[n++] = (char)(a * 16 + c); u += 2; }
		else if (*u == '/') b[n++] = '\\';
		else if (*u == '|' && n == 1) b[n++] = ':';
		else n += WideCharToMultiByte(CP_UTF8, 0, u, *u >= 0xd800 && *u < 0xdc00 && u[1] ? 2 : 1, b + n, 4, NULL, NULL), u += *u >= 0xd800 && *u < 0xdc00 && u[1];
	}
	b[n] = 0;
	int w = MultiByteToWideChar(CP_UTF8, 0, b, -1, NULL, 0);
	if ((DWORD)w > *room) { *room = (DWORD)w; return E_POINTER; }
	MultiByteToWideChar(CP_UTF8, 0, b, -1, o, w);
	*room = (DWORD)w - 1;
	return S_OK;
}
/* which program opens a kind of file: none is written down here */
EXPORT HRESULT WINAPI AssocQueryStringW(ASSOCF f, ASSOCSTR s, const WCHAR *a, const WCHAR *x, WCHAR *o, DWORD *n) { (void)f; (void)s; (void)a; (void)x; (void)o; if (!n) return E_INVALIDARG; return HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION); }

/* colours by hue, luminance and saturation, each 0 to 240 */
EXPORT void WINAPI ColorRGBToHLS(COLORREF c, WORD *h, WORD *l, WORD *s)
{
	int r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255, hi = r > g ? r > b ? r : b : g > b ? g : b, lo = r < g ? r < b ? r : b : g < b ? g : b, sum = hi + lo, d = hi - lo, hue = 160, sat = 0, lum = (sum * 240 + 255) / 510;
	if (d) {
		int k = lum <= 120 ? sum : 510 - sum;
		sat = (d * 240 + k / 2) / k;
		int R = ((hi - r) * 40 + d / 2) / d, G = ((hi - g) * 40 + d / 2) / d, B = ((hi - b) * 40 + d / 2) / d;
		hue = r == hi ? B - G : g == hi ? 80 + R - B : 160 + G - R;
		hue = hue < 0 ? hue + 240 : hue > 240 ? hue - 240 : hue;
	}
	if (h) *h = (WORD)hue;
	if (l) *l = (WORD)lum;
	if (s) *s = (WORD)sat;
}
static int part(int a, int b, int h) { h = h < 0 ? h + 240 : h > 240 ? h - 240 : h; int v = h < 40 ? a + ((b - a) * h + 20) / 40 : h < 120 ? b : h < 160 ? a + ((b - a) * (160 - h) + 20) / 40 : a; v = (v * 255 + 120) / 240; return v > 255 ? 255 : v; }
EXPORT COLORREF WINAPI ColorHLSToRGB(WORD h, WORD l, WORD s)
{
	if (!s) { int v = l * 255 / 240; return RGB(v, v, v); }
	int b = l <= 120 ? (l * (240 + s) + 120) / 240 : l + s - (l * s + 120) / 240, a = 2 * l - b;
	return RGB(part(a, b, h + 80), part(a, b, h), part(a, b, h - 80));
}
EXPORT COLORREF WINAPI ColorAdjustLuma(COLORREF c, int n, WINBOOL scale)
{
	WORD h, l, s;
	if (!n) return c;
	ColorRGBToHLS(c, &h, &l, &s);
	int v = scale ? n > 0 ? l + (240 - l) * n / 1000 : l * (n + 1000) / 1000 : l + n * 240 / 1000;
	return ColorHLSToRGB(h, (WORD)(v < 0 ? 0 : v > 240 ? 240 : v), s);
}
/* ---- strings whose two alphabets take a letter differently, or that are for one only ---- */

EXPORT LPSTR WINAPI StrChrA(LPCSTR s, WORD c) { for (; s && *s; s = CharNextA_(s)) if ((BYTE)*s == c || (IsDBCSLeadByte(*s) && (WORD)((BYTE)s[0] | (BYTE)s[1] << 8) == c)) return (LPSTR)s; return NULL; }
EXPORT LPWSTR WINAPI StrChrW(LPCWSTR s, WCHAR c) { for (; s && *s; s++) if (*s == c) return (LPWSTR)s; return NULL; }
EXPORT LPWSTR WINAPI StrChrIW(LPCWSTR s, WCHAR c) { for (; s && *s; s++) if (CharUpperW_(*s) == CharUpperW_(c)) return (LPWSTR)s; return NULL; }
EXPORT LPSTR WINAPI StrRChrA(LPCSTR s, LPCSTR end, WORD c) { LPSTR r = NULL; for (; s && *s && (!end || s < end); s = CharNextA_(s)) if ((BYTE)*s == c || (IsDBCSLeadByte(*s) && (WORD)((BYTE)s[0] | (BYTE)s[1] << 8) == c)) r = (LPSTR)s; return r; }
EXPORT LPWSTR WINAPI StrRChrW(LPCWSTR s, LPCWSTR end, WCHAR c) { LPWSTR r = NULL; for (; s && *s && (!end || s < end); s++) if (*s == c) r = (LPWSTR)s; return r; }
static int compared(int r) { return r ? r - CSTR_EQUAL : 0; }
EXPORT int WINAPI StrCmpW(LPCWSTR a, LPCWSTR b) { return compared(CompareStringW(LOCALE_USER_DEFAULT, 0, a, -1, b, -1)); }
EXPORT int WINAPI StrCmpIW(LPCWSTR a, LPCWSTR b) { return compared(CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE, a, -1, b, -1)); }
static int upto_A(LPCSTR s, int n) { int i = 0; while (i < n && s[i]) i++; return i; }
static int upto_W(LPCWSTR s, int n) { int i = 0; while (i < n && s[i]) i++; return i; }
EXPORT int WINAPI StrCmpNA(LPCSTR a, LPCSTR b, int n) { return compared(CompareStringA(LOCALE_USER_DEFAULT, 0, a, upto_A(a, n), b, upto_A(b, n))); }
EXPORT int WINAPI StrCmpNW(LPCWSTR a, LPCWSTR b, int n) { return compared(CompareStringW(LOCALE_USER_DEFAULT, 0, a, upto_W(a, n), b, upto_W(b, n))); }
EXPORT int WINAPI StrCmpNIA(LPCSTR a, LPCSTR b, int n) { return compared(CompareStringA(LOCALE_USER_DEFAULT, NORM_IGNORECASE, a, upto_A(a, n), b, upto_A(b, n))); }
/* "file 9" before "file 10": digits by their value, all else as text without case */
EXPORT int WINAPI StrCmpLogicalW(LPCWSTR a, LPCWSTR b)
{
	if (!a || !b) return 0;
	while (*a && *b) {
		if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
			while (*a == '0') a++;
			while (*b == '0') b++;
			int n = 0, d = 0;
			for (; a[n] >= '0' && a[n] <= '9' && b[n] >= '0' && b[n] <= '9'; n++) if (!d) d = a[n] - b[n];
			int more_a = a[n] >= '0' && a[n] <= '9', more_b = b[n] >= '0' && b[n] <= '9';
			if (more_a != more_b) return more_a ? 1 : -1;
			if (d) return d < 0 ? -1 : 1;
			a += n; b += n;
			continue;
		}
		int c = CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE, a, 1, b, 1) - CSTR_EQUAL;
		if (c) return c;
		a++; b++;
	}
	return *a ? 1 : *b ? -1 : 0;
}
EXPORT int WINAPI StrCmpNIW(LPCWSTR a, LPCWSTR b, int n) { return compared(CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE, a, upto_W(a, n), b, upto_W(b, n))); }
EXPORT LPWSTR WINAPI StrCpyW(LPWSTR o, LPCWSTR s) { return o && s ? memcpy(o, s, ((SIZE_T)len_W(s) + 1) * 2) : o; }
EXPORT LPWSTR WINAPI StrCatW(LPWSTR o, LPCWSTR s) { if (o && s) memcpy(o + len_W(o), s, ((SIZE_T)len_W(s) + 1) * 2); return o; }
EXPORT LPWSTR WINAPI StrCpyNW(LPWSTR o, LPCWSTR s, int n) { if (o && s && n > 0) { int k = upto_W(s, n - 1); memcpy(o, s, (SIZE_T)k * 2); o[k] = 0; } return o; }
EXPORT LPWSTR WINAPI StrCatBuffW(LPWSTR o, LPCWSTR s, int n) { int l = o ? len_W(o) : 0; if (o && s && l < n) StrCpyNW(o + l, s, n - l); return o; }
EXPORT LPSTR WINAPI StrCatBuffA(LPSTR o, LPCSTR s, int n) { int l = o ? len_A(o) : 0; if (o && s && l + 1 < n) { int k = upto_A(s, n - l - 1); memcpy(o + l, s, (SIZE_T)k); o[l + k] = 0; } return o; }
EXPORT HRESULT WINAPI SHStrDupW(LPCWSTR s, LPWSTR *o)        /* the heap of CoTaskMemAlloc */
{
	if (!o) return E_INVALIDARG;
	*o = NULL;
	if (!s) return E_INVALIDARG;
	SIZE_T n = ((SIZE_T)len_W(s) + 1) * 2;
	if (!(*o = HeapAlloc(GetProcessHeap(), 0, n))) return E_OUTOFMEMORY;
	memcpy(*o, s, n);
	return S_OK;
}
EXPORT void WINAPI PathUnquoteSpacesW(LPWSTR p) { int n = p ? len_W(p) : 0; if (n > 1 && *p == '"' && p[n - 1] == '"') { p[n - 1] = 0; memmove(p, p + 1, (SIZE_T)(n - 1) * 2); } }
EXPORT void WINAPI PathUnquoteSpacesA(LPSTR p) { int n = p ? len_A(p) : 0; if (n > 1 && *p == '"' && p[n - 1] == '"') { p[n - 1] = 0; memmove(p, p + 1, (SIZE_T)(n - 1)); } }
EXPORT void WINAPI PathQuoteSpacesW(LPWSTR p) { int n = p ? len_W(p) : 0; if (n && n + 3 <= MAX_PATH && StrChrW(p, ' ')) { memmove(p + 1, p, (SIZE_T)n * 2); p[0] = p[n + 1] = '"'; p[n + 2] = 0; } }
EXPORT void WINAPI PathQuoteSpacesA(LPSTR p) { int n = p ? len_A(p) : 0; if (n && n + 3 <= MAX_PATH && StrChrA(p, ' ')) { memmove(p + 1, p, (SIZE_T)n); p[0] = p[n + 1] = '"'; p[n + 2] = 0; } }

/* the key with all below it */
EXPORT DWORD WINAPI SHDeleteKeyW(HKEY h, LPCWSTR sub) { DWORD e = (DWORD)RegDeleteTreeW(h, sub); return e || !sub || !*sub ? e : (RegDeleteKeyW(h, sub), 0); }
EXPORT DWORD WINAPI SHDeleteKeyA(HKEY h, LPCSTR sub) { DWORD e = (DWORD)RegDeleteTreeA(h, sub); return e || !sub || !*sub ? e : (RegDeleteKeyA(h, sub), 0); }
DLL_MAIN
