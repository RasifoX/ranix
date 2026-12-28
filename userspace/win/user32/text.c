/* SPDX-License-Identifier: EUPL-1.2 */
/* text.c: DrawText, tabs, letters, wsprintf */
#include "user.h"
#include "names.h"
#include <stdarg.h>

/* ---- DrawText ------------------------------------------------------------------------------------------------ */

static int width_of(HDC dc, const WCHAR *s, int n) { SIZE z = { 0, 0 }; if (n > 0) GetTextExtentPoint32W(dc, s, n, &z); return z.cx; }

struct line { WCHAR *s; int n; int mark; };             /* mark: character to underline, -1 = none */
struct fmt { HDC dc; UINT f; int tab, lh; };

static int tabbed(const struct fmt *t, const WCHAR *s, int n)
{
	if (!(t->f & DT_EXPANDTABS)) return width_of(t->dc, s, n);
	int x = 0;
	for (int i = 0; i < n;) {
		int k = i;
		while (k < n && s[k] != '\t') k++;
		x += width_of(t->dc, s + i, k - i);
		if (k < n) { x = (x / t->tab + 1) * t->tab; k++; }
		i = k;
	}
	return x;
}
static void out(const struct fmt *t, int x, int y, const RECT *clip, const WCHAR *s, int n)
{
	int x0 = x;
	UINT o = clip ? ETO_CLIPPED : 0;
	if (!(t->f & DT_EXPANDTABS)) { ExtTextOutW(t->dc, x, y, o, clip, s, n, NULL); return; }
	for (int i = 0; i < n;) {
		int k = i;
		while (k < n && s[k] != '\t') k++;
		if (k > i) ExtTextOutW(t->dc, x, y, o, clip, s + i, k - i, NULL);
		x += width_of(t->dc, s + i, k - i);
		if (k < n) { x = x0 + ((x - x0) / t->tab + 1) * t->tab; k++; }
		i = k;
	}
}

static BOOL wide_letter(WCHAR c) { return (c >= 0x2e80 && c < 0xa000) || (c >= 0xac00 && c < 0xd7a4) || (c >= 0xf900 && c < 0xfb00) || (c >= 0xff00 && c < 0xffe7); }

/* how many of n characters go on a line of this width; *next = where the next line begins */
static int fit(const struct fmt *t, const WCHAR *s, int n, int width, int *next)
{
	int end = 0, best = -1;
	if (!(t->f & DT_WORDBREAK) || tabbed(t, s, n) <= width) { *next = n; return n; }
	/* the longest beginning that fits, by halves */
	int lo = 0, hi = n;
	while (lo < hi) { int m = (lo + hi + 1) / 2; if (tabbed(t, s, m) <= width) lo = m; else hi = m - 1; }
	end = lo;
	/* back to where a word ends */
	for (int i = min(end, n - 1); i > 0; i--) {
		if (s[i] == ' ' || s[i] == '\t') { best = i; break; }
		if (!(t->f & DT_NOFULLWIDTHCHARBREAK) && i <= end && (wide_letter(s[i]) || wide_letter(s[i - 1]))) { best = i; break; }
	}
	if (best > 0) {
		int e = best, k = best;
		while (k < n && (s[k] == ' ' || (s[k] == '\t' && k == best))) k++;
		while (e > 0 && s[e - 1] == ' ') e--;
		*next = k;
		return e;
	}
	if (t->f & DT_EDITCONTROL) { end = max(end, 1); *next = end; return end; }
	/* one word that is too long: it stays whole */
	int i = max(end, 1);
	while (i < n && s[i] != ' ' && s[i] != '\t') i++;
	best = i;
	while (i < n && s[i] == ' ') i++;
	*next = i;
	return best;
}

/* shortens a line with three dots; buf has room for n + 4. Returns the new length */
static int shorten(const struct fmt *t, WCHAR *s, int n, int width)
{
	static const WCHAR dots[] = L"...";
	int dw = width_of(t->dc, dots, 3);
	if (t->f & DT_PATH_ELLIPSIS) {
		/* the last part of a path stays, the middle goes */
		int slash = n;
		while (slash > 0 && s[slash - 1] != '\\' && s[slash - 1] != '/') slash--;
		if (slash > 0) {
			slash--;
			int tail = width_of(t->dc, s + slash, n - slash), k = 0;
			while (k < slash && width_of(t->dc, s, k + 1) + dw + tail <= width) k++;
			if (tail + dw <= width || !(t->f & (DT_END_ELLIPSIS | DT_WORD_ELLIPSIS))) {
				memmove(s + k + 3, s + slash, (SIZE_T)(n - slash) * 2);
				memcpy(s + k, dots, 6);
				return k + 3 + n - slash;
			}
		}
	}
	int k = 0, hi = n;
	while (k < hi) { int m = (k + hi + 1) / 2; if (tabbed(t, s, m) + dw <= width) k = m; else hi = m - 1; }
	if (!k && n) k = 1;
	memcpy(s + k, dots, 6);
	return k + 3;
}

EXPORT int WINAPI DrawTextExW(HDC dc, LPWSTR text, int n, LPRECT rc, UINT f, LPDRAWTEXTPARAMS p)
{
	TEXTMETRICW m;
	if (!text || !rc) return 0;
	if (n < 0) n = (int)wcslen(text);
	if (!GetTextMetricsW(dc, &m)) return 0;
	struct fmt t = { dc, f, 8 * max((int)m.tmAveCharWidth, 1), m.tmHeight + (f & DT_EXTERNALLEADING ? m.tmExternalLeading : 0) };
	if (f & DT_TABSTOP) { t.tab = max((int)(f >> 8 & 0xff), 1) * m.tmAveCharWidth; f &= 0xffff00ff; t.f = f; }
	if (p && p->iTabLength && f & DT_TABSTOP) t.tab = p->iTabLength * m.tmAveCharWidth;
	RECT r = *rc;
	if (p) { r.left += p->iLeftMargin * m.tmAveCharWidth; r.right -= p->iRightMargin * m.tmAveCharWidth; p->uiLengthDrawn = (UINT)n; }
	int width = rc_w(&r), y = r.top, widest = 0, lines = 0;
	if (!n) { if (f & DT_CALCRECT) { rc->right = rc->left; rc->bottom = rc->top + (f & DT_SINGLELINE ? t.lh : 0); return f & DT_SINGLELINE ? t.lh : 0; } return f & DT_SINGLELINE ? t.lh : 0; }
	WCHAR small[256], *buf = n < 240 ? small : mem_raw((SIZE_T)(n + 8) * 2);
	if (!buf) return 0;
	UINT align = 0;
	if (!(f & DT_CALCRECT)) align = SetTextAlign(dc, TA_LEFT | TA_TOP | (f & DT_RTLREADING ? TA_RTLREADING : 0));
	if (f & DT_SINGLELINE) {
		if (f & DT_BOTTOM) y = r.bottom - t.lh; else if (f & DT_VCENTER) y = r.top + (rc_h(&r) - t.lh) / 2;
	}
	/* long lines and those that do not fit are clipped */
	int i = 0;
	BOOL multi = !(f & DT_SINGLELINE);
	while (i < n || (!lines && !n)) {
		/* one paragraph without its & signs */
		int k = 0, mark = -1, start = i;
		BOOL more = FALSE;
		for (; i < n; i++) {
			WCHAR c = text[i];
			if (multi && (c == '\r' || c == '\n')) { if (c == '\r' && i + 1 < n && text[i + 1] == '\n') i++; i++; more = TRUE; break; }
			if (!multi && (c == '\r' || c == '\n')) continue;
			if (c == '&' && !(f & DT_NOPREFIX)) {
				if (i + 1 >= n) break;
				if (text[i + 1] == '&') i++; else { mark = k; continue; }
			} else if (c == 30 && !(f & DT_NOPREFIX)) { mark = k; continue; }
			buf[k++] = c;
		}
		if (i >= n && !more && k == 0 && lines && start < n && multi) break;
		int at = 0;
		do {
			int next, len = fit(&t, buf + at, k - at, width, &next);
			if (!multi) { len = k; next = k; }
			WCHAR *s = buf + at;
			int w = tabbed(&t, s, len);
			BOOL last = at + next >= k && i >= n;
			if (w > width && f & (DT_END_ELLIPSIS | DT_PATH_ELLIPSIS | DT_WORD_ELLIPSIS) && (last || !multi || f & DT_WORD_ELLIPSIS)) {
				if (at + next >= k) { len = shorten(&t, s, len, width); w = tabbed(&t, s, len); if (f & DT_MODIFYSTRING && !lines && !multi && f & DT_NOPREFIX) { memcpy(text, s, (SIZE_T)len * 2); if (len < n + 4) text[len] = 0; } }
			}
			widest = max(widest, w);
			if (!(f & DT_CALCRECT) && (y < r.bottom || f & DT_NOCLIP)) {
				int x = f & DT_CENTER ? r.left + (width - w) / 2 : f & DT_RIGHT ? r.right - w : r.left;
				const RECT *clip = f & DT_NOCLIP || (x >= r.left && x + w <= r.right && y >= r.top && y + t.lh <= r.bottom) ? NULL : &r;
				if (!(f & DT_PREFIXONLY)) out(&t, x, y, clip, s, len);
				if (mark >= at && mark < at + len && !(f & DT_HIDEPREFIX)) {
					/* the line under a letter that works with Alt */
					int a = x + tabbed(&t, s, mark - at), b = x + tabbed(&t, s, mark - at + 1), uy = y + m.tmAscent + 1;
					HPEN pen = CreatePen(PS_SOLID, max(m.tmHeight / 16, 1), GetTextColor(dc));
					HGDIOBJ o = SelectObject(dc, pen);
					if (!clip || (uy >= r.top && uy < r.bottom)) { MoveToEx(dc, clip ? max(a, (int)r.left) : a, uy, NULL); LineTo(dc, clip ? min(b, (int)r.right) : b, uy); }
					SelectObject(dc, o);
					DeleteObject(pen);
				}
			}
			y += t.lh;
			lines++;
			at += next;
			if (!(f & DT_CALCRECT) && !(f & DT_NOCLIP) && y >= r.bottom && multi) { i = n; at = k; more = FALSE; }
		} while (at < k);
		/* a final line break makes one more empty line */
		if (more && i >= n && f & DT_EDITCONTROL) { y += t.lh; lines++; }
		if (!more) break;
	}
	if (buf != small) mem_put(buf);
	if (!(f & DT_CALCRECT)) SetTextAlign(dc, align);
	if (f & DT_CALCRECT) {
		if (p) widest += (p->iLeftMargin + p->iRightMargin) * m.tmAveCharWidth;
		rc->right = rc->left + widest;
		rc->bottom = y;
	}
	return y - (multi || !(f & (DT_VCENTER | DT_BOTTOM)) ? r.top : rc->top);
}
EXPORT int WINAPI DrawTextW(HDC dc, LPCWSTR s, int n, LPRECT r, UINT f)
{
	DRAWTEXTPARAMS p = { sizeof p, 0, 0, 0, 0 };
	return DrawTextExW(dc, (LPWSTR)s, n, r, f & ~(f & DT_MODIFYSTRING ? 0u : 0u), f & DT_TABSTOP ? NULL : &p);
}
EXPORT int WINAPI DrawTextExA(HDC dc, LPSTR s, int n, LPRECT r, UINT f, LPDRAWTEXTPARAMS p)
{
	if (!s || !n) return DrawTextExW(dc, s ? (LPWSTR)L"" : NULL, 0, r, f, p);
	int len = MultiByteToWideChar(CP_ACP, 0, s, n, NULL, 0);
	AUTOFREE WCHAR *w = mem_get((SIZE_T)(len + 8) * 2);
	if (!w) return 0;
	MultiByteToWideChar(CP_ACP, 0, s, n, w, len);
	if (n < 0) len--;
	int h = DrawTextExW(dc, w, len, r, f, p);
	if (f & DT_MODIFYSTRING && f & (DT_END_ELLIPSIS | DT_PATH_ELLIPSIS | DT_WORD_ELLIPSIS)) WideCharToMultiByte(CP_ACP, 0, w, -1, s, n < 0 ? (int)strlen(s) + 4 : n, NULL, NULL);
	return h;
}
EXPORT int WINAPI DrawTextA(HDC dc, LPCSTR s, int n, LPRECT r, UINT f) { return DrawTextExA(dc, (LPSTR)s, n, r, f, NULL); }

/* ---- tabs at given places -------------------------------------------------------------------------------------------- */

static LONG tab_run(HDC dc, int x, int y, const WCHAR *s, int n, int nt, const INT *tabs, int origin, BOOL draw)
{
	TEXTMETRICW m;
	GetTextMetricsW(dc, &m);
	int x0 = x, every = nt == 1 ? tabs[0] : 8 * m.tmAveCharWidth;
	if (every < 1) every = nt == 1 && every < 0 ? -every : 8 * m.tmAveCharWidth;
	for (int i = 0; i < n;) {
		int k = i;
		while (k < n && s[k] != '\t') k++;
		int w = width_of(dc, s + i, k - i);
		if (draw && k > i) { RECT r = { x, y, x + w, y + m.tmHeight }; ExtTextOutW(dc, x, y, GetBkMode(dc) == OPAQUE ? ETO_OPAQUE : 0, &r, s + i, k - i, NULL); }
		x += w;
		if (k < n) {
			int at = x - origin, to = -1;
			for (int j = 0; nt > 1 && j < nt && to < 0; j++) if (abs(tabs[j]) > at) to = abs(tabs[j]);
			if (to < 0) to = (at / every + 1) * every;
			if (draw && GetBkMode(dc) == OPAQUE) { RECT r = { x, y, origin + to, y + m.tmHeight }; ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, NULL, 0, NULL); }
			x = origin + to;
			k++;
		}
		i = k;
	}
	return MAKELONG(x - x0, m.tmHeight);
}
EXPORT LONG WINAPI TabbedTextOutW(HDC dc, int x, int y, LPCWSTR s, int n, int nt, const INT *t, int o) { return tab_run(dc, x, y, s, n < 0 ? (int)wcslen(s) : n, nt, t, o, TRUE); }
EXPORT LONG WINAPI TabbedTextOutA(HDC dc, int x, int y, LPCSTR s, int n, int nt, const INT *t, int o) { AUTOFREE WCHAR *w = wide_of(CP_ACP, s, n); return tab_run(dc, x, y, w, (int)wcslen(w), nt, t, o, TRUE); }
EXPORT DWORD WINAPI GetTabbedTextExtentW(HDC dc, LPCWSTR s, int n, int nt, const INT *t) { return (DWORD)tab_run(dc, 0, 0, s, n < 0 ? (int)wcslen(s) : n, nt, t, 0, FALSE); }
EXPORT DWORD WINAPI GetTabbedTextExtentA(HDC dc, LPCSTR s, int n, int nt, const INT *t) { AUTOFREE WCHAR *w = wide_of(CP_ACP, s, n); return (DWORD)tab_run(dc, 0, 0, w, (int)wcslen(w), nt, t, 0, FALSE); }

/* ---- letters ------------------------------------------------------------------------------------------------------------- */

EXPORT DWORD WINAPI CharUpperBuffW(LPWSTR s, DWORD n) { if (!s || !n) return 0; LCMapStringW(LOCALE_USER_DEFAULT, LCMAP_UPPERCASE, s, (int)n, s, (int)n); return n; }
EXPORT DWORD WINAPI CharLowerBuffW(LPWSTR s, DWORD n) { if (!s || !n) return 0; LCMapStringW(LOCALE_USER_DEFAULT, LCMAP_LOWERCASE, s, (int)n, s, (int)n); return n; }
static LPWSTR letters(LPWSTR s, BOOL up)
{
	if ((ULONG_PTR)s >> 16 == 0) { WCHAR c = LOWORD(s); if (up) CharUpperBuffW(&c, 1); else CharLowerBuffW(&c, 1); return (LPWSTR)(ULONG_PTR)c; }
	if (up) CharUpperBuffW(s, (DWORD)wcslen(s)); else CharLowerBuffW(s, (DWORD)wcslen(s));
	return s;
}
EXPORT LPWSTR WINAPI CharUpperW(LPWSTR s) { return letters(s, TRUE); }
EXPORT LPWSTR WINAPI CharLowerW(LPWSTR s) { return letters(s, FALSE); }
static DWORD letters_a(LPSTR s, DWORD n, BOOL up)
{
	if (!s || !n) return 0;
	AUTOFREE WCHAR *w = wide_of(CP_ACP, s, (int)n);
	DWORD k = (DWORD)MultiByteToWideChar(CP_ACP, 0, s, (int)n, NULL, 0);
	if (up) CharUpperBuffW(w, k); else CharLowerBuffW(w, k);
	WideCharToMultiByte(CP_ACP, 0, w, (int)k, s, (int)n, NULL, NULL);
	return n;
}
EXPORT DWORD WINAPI CharUpperBuffA(LPSTR s, DWORD n) { return letters_a(s, n, TRUE); }
EXPORT DWORD WINAPI CharLowerBuffA(LPSTR s, DWORD n) { return letters_a(s, n, FALSE); }
EXPORT LPSTR WINAPI CharUpperA(LPSTR s) { if ((ULONG_PTR)s >> 16 == 0) { char c = (char)(ULONG_PTR)s; letters_a(&c, 1, TRUE); return (LPSTR)(ULONG_PTR)(BYTE)c; } letters_a(s, (DWORD)strlen(s), TRUE); return s; }
EXPORT LPSTR WINAPI CharLowerA(LPSTR s) { if ((ULONG_PTR)s >> 16 == 0) { char c = (char)(ULONG_PTR)s; letters_a(&c, 1, FALSE); return (LPSTR)(ULONG_PTR)(BYTE)c; } letters_a(s, (DWORD)strlen(s), FALSE); return s; }

static WORD kind_of(WCHAR c) { WORD k = 0; GetStringTypeW(CT_CTYPE1, &c, 1, &k); return k; }
static WCHAR wide_char(char c) { WCHAR w = 0; MultiByteToWideChar(CP_ACP, 0, &c, 1, &w, 1); return w; }
EXPORT WINBOOL WINAPI IsCharAlphaW(WCHAR c) { return (kind_of(c) & C1_ALPHA) != 0; }
EXPORT WINBOOL WINAPI IsCharAlphaA(CHAR c) { return IsCharAlphaW(wide_char(c)); }
EXPORT WINBOOL WINAPI IsCharAlphaNumericW(WCHAR c) { return (kind_of(c) & (C1_ALPHA | C1_DIGIT)) != 0; }
EXPORT WINBOOL WINAPI IsCharAlphaNumericA(CHAR c) { return IsCharAlphaNumericW(wide_char(c)); }
EXPORT WINBOOL WINAPI IsCharUpperW(WCHAR c) { return (kind_of(c) & C1_UPPER) != 0; }
EXPORT WINBOOL WINAPI IsCharUpperA(CHAR c) { return IsCharUpperW(wide_char(c)); }
EXPORT WINBOOL WINAPI IsCharLowerW(WCHAR c) { return (kind_of(c) & C1_LOWER) != 0; }
EXPORT WINBOOL WINAPI IsCharLowerA(CHAR c) { return IsCharLowerW(wide_char(c)); }

EXPORT LPWSTR WINAPI CharNextW(LPCWSTR s) { if (!*s) return (LPWSTR)s; s++; while (*s >= 0x300 && *s < 0x370) s++; return (LPWSTR)s; }
EXPORT LPWSTR WINAPI CharPrevW(LPCWSTR start, LPCWSTR s) { if (s <= start) return (LPWSTR)start; s--; while (s > start && *s >= 0x300 && *s < 0x370) s--; return (LPWSTR)s; }
EXPORT LPSTR WINAPI CharNextExA(WORD cp, LPCSTR s, DWORD f) { UNUSED(f); if (!*s) return (LPSTR)s; return (LPSTR)(s + (IsDBCSLeadByteEx(cp, (BYTE)*s) && s[1] ? 2 : 1)); }
EXPORT LPSTR WINAPI CharPrevExA(WORD cp, LPCSTR start, LPCSTR s, DWORD f) { LPCSTR p = start; while (p < s) { LPCSTR n = CharNextExA(cp, p, f); if (n >= s || n == p) break; p = n; } return (LPSTR)p; }
EXPORT LPSTR WINAPI CharNextA(LPCSTR s) { return CharNextExA((WORD)GetACP(), s, 0); }
EXPORT LPSTR WINAPI CharPrevA(LPCSTR start, LPCSTR s) { return CharPrevExA((WORD)GetACP(), start, s, 0); }

EXPORT WINBOOL WINAPI CharToOemBuffW(LPCWSTR s, LPSTR d, DWORD n) { return s && d && WideCharToMultiByte(CP_OEMCP, 0, s, (int)n, d, (int)n, NULL, NULL); }
EXPORT WINBOOL WINAPI CharToOemW(LPCWSTR s, LPSTR d) { return s && d && CharToOemBuffW(s, d, (DWORD)wcslen(s) + 1); }
EXPORT WINBOOL WINAPI CharToOemBuffA(LPCSTR s, LPSTR d, DWORD n) { if (!s || !d) return FALSE; AUTOFREE WCHAR *w = wide_of(CP_ACP, s, (int)n); WideCharToMultiByte(CP_OEMCP, 0, w, -1, d, (int)n, NULL, NULL); return TRUE; }
EXPORT WINBOOL WINAPI CharToOemA(LPCSTR s, LPSTR d) { return s && CharToOemBuffA(s, d, (DWORD)strlen(s) + 1); }
EXPORT WINBOOL WINAPI OemToCharBuffW(LPCSTR s, LPWSTR d, DWORD n) { return s && d && MultiByteToWideChar(CP_OEMCP, 0, s, (int)n, d, (int)n); }
EXPORT WINBOOL WINAPI OemToCharW(LPCSTR s, LPWSTR d) { return s && OemToCharBuffW(s, d, (DWORD)strlen(s) + 1); }
EXPORT WINBOOL WINAPI OemToCharBuffA(LPCSTR s, LPSTR d, DWORD n) { if (!s || !d) return FALSE; AUTOFREE WCHAR *w = wide_of(CP_OEMCP, s, (int)n); WideCharToMultiByte(CP_ACP, 0, w, -1, d, (int)n, NULL, NULL); return TRUE; }
EXPORT WINBOOL WINAPI OemToCharA(LPCSTR s, LPSTR d) { return s && OemToCharBuffA(s, d, (DWORD)strlen(s) + 1); }

/* ---- wsprintf ---------------------------------------------------------------------------------------------------------------- */

struct put { WCHAR *w; char *a; int n; };
static void put(struct put *o, WCHAR c)
{
	if (o->n >= 1023) return;
	if (o->w) { o->w[o->n++] = c; return; }
	if (c < 0x80) { o->a[o->n++] = (char)c; return; }
	char b[8];
	int k = WideCharToMultiByte(CP_ACP, 0, &c, 1, b, sizeof b, NULL, NULL);
	for (int i = 0; i < k && o->n < 1023; i++) o->a[o->n++] = b[i];
}
static void put_byte(struct put *o, char c) { if (o->a) { if (o->n < 1023) o->a[o->n++] = c; } else put(o, wide_char(c)); }

/* one of the two formats is given */
static int print(struct put *o, const WCHAR *fw, const char *fa, va_list ap)
{
#define NEXT (fw ? *fw : (WCHAR)(BYTE)*fa)
#define STEP (fw ? (void)fw++ : (void)fa++)
	for (WCHAR c; (c = NEXT); ) {
		STEP;
		if (c != '%') { if (fw) put(o, c); else put_byte(o, (char)c); continue; }
		if (NEXT == '%') { put(o, '%'); STEP; continue; }
		BOOL left = FALSE, alt = FALSE, zero = FALSE;
		for (;; STEP) { if (NEXT == '-') left = TRUE; else if (NEXT == '#') alt = TRUE; else if (NEXT == '0') zero = TRUE; else break; }
		int width = 0, prec = -1, size = 0;             /* size: 'l', 'h', 'w', 64 */
		if (NEXT == '*') { width = va_arg(ap, int); if (width < 0) { left = TRUE; width = -width; } STEP; }
		while (NEXT >= '0' && NEXT <= '9') { width = width * 10 + NEXT - '0'; STEP; }
		if (NEXT == '.') { STEP; prec = 0; if (NEXT == '*') { prec = va_arg(ap, int); STEP; } while (NEXT >= '0' && NEXT <= '9') { prec = prec * 10 + NEXT - '0'; STEP; } }
		if (NEXT == 'I') {
			STEP;
			if (NEXT == '6') { STEP; if (NEXT == '4') STEP; size = 64; } else if (NEXT == '3') { STEP; if (NEXT == '2') STEP; } else size = 64;
		} else if (NEXT == 'l' || NEXT == 'h' || NEXT == 'w') { size = NEXT; STEP; if (size == 'l' && NEXT == 'l') { STEP; size = 64; } }
		c = NEXT;
		if (!c) break;
		STEP;
		WCHAR tmp[72];
		const WCHAR *sw = NULL;
		const char *sa = NULL;
		int n = 0, zeros = 0, pre = 0;
		WCHAR prefix[3];
		switch (c) {
		case 'c': case 'C': {
			BOOL w = size == 'l' || size == 'w' || (size != 'h' && (c == 'c') == (o->w != NULL));
			WCHAR v = (WCHAR)va_arg(ap, int);
			tmp[0] = w ? v : wide_char((char)v);
			sw = tmp;
			n = 1;
			if (width > n && !left) while (width-- > n) put(o, ' ');
			put(o, tmp[0]);
			while (left && width-- > n) put(o, ' ');
			continue;
		}
		case 's': case 'S': {
			BOOL w = size == 'l' || size == 'w' || (size != 'h' && (c == 's') == (o->w != NULL));
			const void *v = va_arg(ap, const void *);
			if (!v) { sw = L"(null)"; w = TRUE; } else if (w) sw = v; else sa = v;
			if (w) while ((prec < 0 || n < prec) && sw[n]) n++; else while ((prec < 0 || n < prec) && sa[n]) n++;
			break;
		}
		case 'd': case 'i': case 'u': case 'x': case 'X': case 'p': case 'P': {
			ULONGLONG v;
			BOOL neg = FALSE;
			if (c == 'p' || c == 'P') { v = (ULONGLONG)(ULONG_PTR)va_arg(ap, void *); prec = 16; c = 'X'; }
			else if (size == 64) v = va_arg(ap, ULONGLONG);
			else { v = va_arg(ap, UINT); if (size == 'h') v = c == 'd' || c == 'i' ? (ULONGLONG)(LONGLONG)(short)v : (WORD)v; else if (c == 'd' || c == 'i') v = (ULONGLONG)(LONGLONG)(int)v; }
			if ((c == 'd' || c == 'i') && (LONGLONG)v < 0) { neg = TRUE; v = 0 - v; }
			unsigned base = c == 'x' || c == 'X' ? 16 : 10;
			int k = COUNT(tmp);
			do { unsigned d = (unsigned)(v % base); tmp[--k] = (WCHAR)(d < 10 ? '0' + d : (c == 'x' ? 'a' : 'A') + d - 10); v /= base; } while (v);
			sw = tmp + k;
			n = COUNT(tmp) - k;
			if (neg) prefix[pre++] = '-';
			if (alt && base == 16) { prefix[pre++] = '0'; prefix[pre++] = c; }
			if (prec > n) zeros = prec - n;
			else if (zero && !left && prec < 0 && width > n + pre) zeros = width - n - pre;
			break;
		}
		default: put(o, c); continue;
		}
		int pad = width - n - zeros - pre;
		if (!left) while (pad-- > 0) put(o, ' ');
		for (int i = 0; i < pre; i++) put(o, prefix[i]);
		while (zeros-- > 0) put(o, '0');
		for (int i = 0; i < n; i++) if (sw) put(o, sw[i]); else put_byte(o, sa[i]);
		if (left) while (pad-- > 0) put(o, ' ');
	}
	if (o->w) o->w[o->n] = 0; else o->a[o->n] = 0;
	return o->n;
}
EXPORT int WINAPI wvsprintfW(LPWSTR o, LPCWSTR f, va_list ap) { struct put p = { o, NULL, 0 }; return print(&p, f, NULL, ap); }
EXPORT int WINAPI wvsprintfA(LPSTR o, LPCSTR f, va_list ap) { struct put p = { NULL, o, 0 }; return print(&p, NULL, f, ap); }
EXPORT int WINAPIV wsprintfW(LPWSTR o, LPCWSTR f, ...) { va_list ap; va_start(ap, f); int n = wvsprintfW(o, f, ap); va_end(ap); return n; }
EXPORT int WINAPIV wsprintfA(LPSTR o, LPCSTR f, ...) { va_list ap; va_start(ap, f); int n = wvsprintfA(o, f, ap); va_end(ap); return n; }

EXPORT WINBOOL WINAPI MessageBeep(UINT k) { UNUSED(k); if (!drv) desk_open(); if (drv) drv->beep(); return TRUE; }
