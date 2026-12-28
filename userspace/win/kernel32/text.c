/* SPDX-License-Identifier: EUPL-1.2 */
/* text.c: code pages, character types, case and width, comparison, sort keys, normal forms */
#include "k32.h"
#include "unicode.h"
#include "collate.h"

/* ---- code pages ------------------------------------------------------------------------------ */

EXPORT UINT WINAPI GetACP(void) { return RtxCodePage(0); }
EXPORT UINT WINAPI GetOEMCP(void) { return RtxCodePage(1); }

EXPORT int WINAPI MultiByteToWideChar(UINT cp, DWORD flags, LPCCH s, int n, LPWSTR out, int max)
{
	ULONG bad = 0;
	if (!s || !n || max < 0 || (max && !out) || (const void *)s == (void *)out) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T k = RtxToWide(cp, s, n < 0 ? strlen(s) + 1 : (SIZE_T)n, max ? out : NULL, max, &bad);
	if (bad == ~0u) return fail(ERROR_INVALID_PARAMETER);
	if (bad && flags & MB_ERR_INVALID_CHARS) return fail(ERROR_NO_UNICODE_TRANSLATION);
	if (k == ~(SIZE_T)0) return fail(ERROR_INSUFFICIENT_BUFFER);
	return (int)k;
}
EXPORT int WINAPI WideCharToMultiByte(UINT cp, DWORD flags, LPCWCH s, int n, LPSTR out, int max, LPCCH def, LPBOOL used)
{
	ULONG bad = 0;
	if (!s || !n || max < 0 || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	if ((cp == 65001 || cp == 65000) && (def || used)) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T k = RtxFromWide(cp, s, n < 0 ? wcslen(s) + 1 : (SIZE_T)n, max ? out : NULL, max, def, !!(flags & WC_NO_BEST_FIT_CHARS), &bad);
	if (bad == ~0u) return fail(ERROR_INVALID_PARAMETER);
	if (used) *used = !!bad;
	if (bad && flags & WC_ERR_INVALID_CHARS && cp == 65001) return fail(ERROR_NO_UNICODE_TRANSLATION);
	if (k == ~(SIZE_T)0) return fail(ERROR_INSUFFICIENT_BUFFER);
	return (int)k;
}

/* the lead byte ranges as pairs, ended by 0 0 */
static void lead_ranges(const BYTE *map, BYTE *out)
{
	int k = 0;
	memset(out, 0, MAX_LEADBYTES);
	for (int i = 0; i < 256 && k < MAX_LEADBYTES - 2; i++) {
		if (!(map[i / 8] >> (i & 7) & 1)) continue;
		out[k++] = i;
		while (i < 255 && map[(i + 1) / 8] >> ((i + 1) & 7) & 1) i++;
		out[k++] = i;
	}
}
EXPORT WINBOOL WINAPI GetCPInfo(UINT cp, LPCPINFO i)
{
	BYTE lead[32];
	ULONG n = RtxCodePageInfo(cp, NULL, lead);
	if (!n || !i) return fail(ERROR_INVALID_PARAMETER);
	i->MaxCharSize = n;
	i->DefaultChar[0] = '?';
	i->DefaultChar[1] = 0;
	lead_ranges(lead, i->LeadByte);
	return TRUE;
}
static BOOL page_info(UINT cp, DWORD flags, CPINFOEXW *i)
{
	ULONG real;
	if (flags || !RtxCodePageInfo(cp, &real, NULL)) return fail(ERROR_INVALID_PARAMETER);
	GetCPInfo(cp, (CPINFO *)i);
	i->UnicodeDefaultChar = real == 65001 ? 0xfffd : '?';
	i->CodePage = real;
	char b[40];
	int n = _snprintf(b, sizeof b, real == 65001 ? "%u  (UTF-8)" : "%u", (unsigned)real);
	for (int k = 0; k <= n; k++) i->CodePageName[k] = b[k];
	return TRUE;
}
EXPORT WINBOOL WINAPI GetCPInfoExW(UINT cp, DWORD flags, LPCPINFOEXW i) { return page_info(cp, flags, i); }
EXPORT WINBOOL WINAPI GetCPInfoExA(UINT cp, DWORD flags, LPCPINFOEXA i)
{
	CPINFOEXW w;
	if (!page_info(cp, flags, &w)) return FALSE;
	memcpy(i, &w, offsetof(CPINFOEXA, CodePageName));
	to_ansi(w.CodePageName, wcslen(w.CodePageName), i->CodePageName, MAX_PATH);
	return TRUE;
}
EXPORT WINBOOL WINAPI IsValidCodePage(UINT cp) { return cp > 3 && RtxCodePageInfo(cp, NULL, NULL) != 0; }
EXPORT WINBOOL WINAPI IsDBCSLeadByteEx(UINT cp, BYTE c) { BYTE lead[32]; return RtxCodePageInfo(cp, NULL, lead) == 2 && lead[c / 8] >> (c & 7) & 1; }
EXPORT WINBOOL WINAPI IsDBCSLeadByte(BYTE c) { return IsDBCSLeadByteEx(CP_ACP, c); }
EXPORT WINBOOL WINAPI EnumSystemCodePagesW(CODEPAGE_ENUMPROCW fn, DWORD flags)
{
	static const WORD pages[] = { 437, 720, 737, 775, 850, 852, 855, 857, 858, 860, 861, 862, 863, 864, 865, 866, 869, 874, 932, 936, 949, 950, 1250, 1251, 1252, 1253, 1254, 1255, 1256, 1257, 1258,
		20866, 21866, 28591, 28592, 28593, 28594, 28595, 28596, 28597, 28598, 28599, 28603, 28605, 65000, 65001 };
	(void)flags;
	for (SIZE_T i = 0; i < COUNT(pages); i++) {
		WCHAR b[8];
		int n = 0, v = pages[i], d = 10000;
		if (!RtxCodePageInfo(pages[i], NULL, NULL)) continue;
		for (; d; d /= 10) if (v >= d || n) b[n++] = '0' + v / d % 10;
		b[n] = 0;
		if (!fn(b)) break;
	}
	return TRUE;
}

/* ---- types ---------------------------------------------------------------------------------------- */

static inline ULONG kind(WCHAR c) { return type_stage2[type_stage1[c >> 8]][c & 255]; }
static inline BYTE ccc(WCHAR c) { return c < 0x300 ? 0 : ccc_stage2[ccc_stage1[c >> 8]][c & 255]; }

EXPORT WINBOOL WINAPI GetStringTypeW(DWORD what, LPCWCH s, int n, LPWORD out)
{
	if (!s || !out || !n || (what != CT_CTYPE1 && what != CT_CTYPE2 && what != CT_CTYPE3)) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T k = n < 0 ? wcslen(s) + 1 : (SIZE_T)n;
	for (SIZE_T i = 0; i < k; i++) { ULONG t = kind(s[i]); out[i] = what == CT_CTYPE1 ? type_kinds[t].c1 : what == CT_CTYPE2 ? type_kinds[t].c2 : type_kinds[t].c3; }
	return TRUE;
}
EXPORT WINBOOL WINAPI GetStringTypeExW(LCID l, DWORD what, LPCWCH s, int n, LPWORD out) { (void)l; return GetStringTypeW(what, s, n, out); }
EXPORT WINBOOL WINAPI GetStringTypeExA(LCID l, DWORD what, LPCSTR s, int n, LPWORD out)
{
	(void)l;
	if (!s || !n) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T k = n < 0 ? strlen(s) + 1 : (SIZE_T)n, m = RtxToWide(0, s, k, NULL, 0, NULL);
	WCHAR *w = mem_get(m * 2);
	RtxToWide(0, s, k, w, m, NULL);
	BOOL r = GetStringTypeW(what, w, m, out);
	mem_put(w);
	return r;
}
EXPORT WINBOOL WINAPI GetStringTypeA(LCID l, DWORD what, LPCSTR s, int n, LPWORD out) { return GetStringTypeExA(l, what, s, n, out); }

EXPORT WINBOOL WINAPI IsCharAlphaRtx(WCHAR c) { return !!(type_kinds[kind(c)].c1 & C1_ALPHA); }        /* for user32 */

/* ---- taking characters apart ------------------------------------------------------------------------------ */

/* one step of the decomposition of c, NULL when it has none */
static const WCHAR *split(WCHAR c, BOOL compat, ULONG *n)
{
	int lo = 0, hi = COUNT(dec) - 1;
	if (c < 0xa0) return NULL;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (dec[m].c == c) { if (dec[m].compat && !compat) return NULL; *n = dec[m].n; return dec_pool + dec[m].at; }
		if (dec[m].c < c) lo = m + 1; else hi = m - 1;
	}
	return NULL;
}

/* full decomposition of c into out[], at most 32; Hangul syllables by arithmetic */
static ULONG apart(WCHAR c, BOOL compat, WCHAR *out)
{
	ULONG n = 0, k;
	if (c < 0xa0) { out[0] = c; return 1; }
	if (c >= 0xac00 && c <= 0xd7a3) {
		ULONG s = c - 0xac00;
		out[0] = 0x1100 + s / 588;
		out[1] = 0x1161 + s % 588 / 28;
		if (!(s % 28)) return 2;
		out[2] = 0x11a7 + s % 28;
		return 3;
	}
	const WCHAR *d = split(c, compat, &k);
	if (!d) { out[0] = c; return 1; }
	for (ULONG i = 0; i < k; i++) { if (n > 14) break; n += apart(d[i], compat, out + n); }
	return n;
}

/* ---- normal forms --------------------------------------------------------------------------------------------- */

/* marks in the order of their classes */
static void order(WCHAR *s, SIZE_T n)
{
	for (SIZE_T i = 1; i < n; i++) {
		BYTE c = ccc(s[i]);
		WCHAR w = s[i];
		SIZE_T j = i;
		if (!c) continue;
		while (j && ccc(s[j - 1]) > c) { s[j] = s[j - 1]; j--; }
		s[j] = w;
	}
}
static WCHAR together(WCHAR a, WCHAR b)
{
	if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176) return 0xac00 + ((a - 0x1100) * 21 + b - 0x1161) * 28;
	if (a >= 0xac00 && a <= 0xd7a3 && !((a - 0xac00) % 28) && b > 0x11a7 && b < 0x11c3) return a + b - 0x11a7;
	int lo = 0, hi = COUNT(comp) - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (comp[m].a == a && comp[m].b == b) return comp[m].c;
		if (comp[m].a < a || (comp[m].a == a && comp[m].b < b)) lo = m + 1; else hi = m - 1;
	}
	return 0;
}
static SIZE_T compose(WCHAR *s, SIZE_T n)
{
	SIZE_T start = ~(SIZE_T)0, k = 0;
	int last = -1;
	for (SIZE_T i = 0; i < n; i++) {
		BYTE c = ccc(s[i]);
		WCHAR t;
		if (start != ~(SIZE_T)0 && (last < c || (last == -1 && !c)) && (t = together(s[start], s[i]))) { s[start] = t; continue; }
		if (!c) { start = k; last = -1; } else last = c;
		s[k++] = s[i];
	}
	return k;
}

/* the normal form in new memory */
static WCHAR *normal(int form, const WCHAR *s, SIZE_T n, SIZE_T *out)
{
	BOOL compat = form == NormalizationKC || form == NormalizationKD;
	SIZE_T k = 0, cap = n * 3 + 32;
	WCHAR *t = mem_get(cap * 2);
	for (SIZE_T i = 0; i < n; i++) {
		if (k + 32 > cap) { WCHAR *u = mem_get((cap * 2 + 32) * 2); memcpy(u, t, k * 2); mem_put(t); t = u; cap = cap * 2 + 32; }
		k += apart(s[i], compat, t + k);
	}
	order(t, k);
	if (form == NormalizationC || form == NormalizationKC) k = compose(t, k);
	*out = k;
	return t;
}
EXPORT int WINAPI NormalizeString(NORM_FORM form, LPCWSTR s, int n, LPWSTR out, int max)
{
	SIZE_T k, len;
	if (!s || (form != NormalizationC && form != NormalizationD && form != NormalizationKC && form != NormalizationKD)) return fail(ERROR_INVALID_PARAMETER);
	len = n < 0 ? wcslen(s) + 1 : (SIZE_T)n;
	/* an odd half of a pair is an error, at its place */
	for (SIZE_T i = 0; i < len; i++) if ((s[i] & 0xf800) == 0xd800) { if ((s[i] & 0xfc00) == 0xd800 && i + 1 < len && (s[i + 1] & 0xfc00) == 0xdc00) i++; else { set_error(ERROR_NO_UNICODE_TRANSLATION); return -(int)i; } }
	WCHAR *t = normal(form, s, len, &k);
	set_error(0);
	if (!out || !max) { mem_put(t); return k; }
	if (k > (SIZE_T)max) { mem_put(t); set_error(ERROR_INSUFFICIENT_BUFFER); return -(int)k; }
	memcpy(out, t, k * 2);
	mem_put(t);
	return k;
}
EXPORT WINBOOL WINAPI IsNormalizedString(NORM_FORM form, LPCWSTR s, int n)
{
	SIZE_T k, len = n < 0 ? wcslen(s) + 1 : (SIZE_T)n, i = 0;
	set_error(0);
	while (i < len && s[i] < (form == NormalizationC ? 0x300 : 0x80)) i++;
	if (i == len) return TRUE;
	WCHAR *t = normal(form, s, len, &k);
	BOOL same = k == len && !memcmp(s, t, k * 2);
	mem_put(t);
	return same;
}

/* ---- comparison ------------------------------------------------------------------------------------------------- */

/* letters a language sorts as their own, after another one: "z<A<B" = A and B follow z in this order */
static const struct { const char *lang; const WCHAR *rules; } tailor[] = {
	{ "tr", L"c<\xe7 g<\x11f h<\x131 i<i o<\xf6 s<\x15f u<\xfc" }, { "az", L"c<\xe7 e<\x259 g<\x11f h<\x131 i<i o<\xf6 s<\x15f u<\xfc" },
	{ "sv", L"z<\xe5<\xe4<\xf6" }, { "fi", L"z<\xe5<\xe4<\xf6" }, { "da", L"z<\xe6<\xf8<\xe5" }, { "nb", L"z<\xe6<\xf8<\xe5" }, { "nn", L"z<\xe6<\xf8<\xe5" }, { "no", L"z<\xe6<\xf8<\xe5" },
	{ "es", L"n<\xf1" }, { "pl", L"a<\x105 c<\x107 e<\x119 l<\x142 n<\x144 o<\xf3 s<\x15b z<\x17a<\x17c" }, { "cs", L"c<\x10d r<\x159 s<\x161 z<\x17e" }, { "sk", L"a<\xe4 c<\x10d o<\xf4 s<\x161 z<\x17e" },
	{ "hr", L"c<\x10d<\x107 d<\x111 s<\x161 z<\x17e" }, { "sl", L"c<\x10d<\x107 d<\x111 s<\x161 z<\x17e" }, { "hu", L"o<\xf6 u<\xfc" }, { "ro", L"a<\x103<\xe2 i<\xee s<\x219 t<\x21b" },
	{ "et", L"s<\x161<z<\x17e w<\xf5<\xe4<\xf6<\xfc" }, { "lt", L"c<\x10d s<\x161 z<\x17e" }, { "lv", L"c<\x10d g<\x123 k<\x137 l<\x13c n<\x146 s<\x161 z<\x17e" },
};

static DWORD weight(WCHAR c) { ULONG b = collate_index[c / COLLATE_BLOCK]; return collate[b * COLLATE_BLOCK + c % COLLATE_BLOCK]; }

/* what a text gives, one weight after the other: primary (0 = a mark), secondary, tertiary */
struct walk { const WCHAR *s, *end; const WCHAR *rules; DWORD flags; WCHAR d[32]; ULONG nd, id; BOOL digits; };
struct unit { ULONG p; WORD s; BYTE t; BYTE minus; };

static const WCHAR *rules_of(const WCHAR *lang)
{
	if (!lang) return NULL;
	for (SIZE_T i = 0; i < COUNT(tailor); i++) { const char *l = tailor[i].lang; if (lang[0] == l[0] && lang[1] == l[1] && (lang[2] == '-' || !lang[2] || lang[2] == '_')) return tailor[i].rules; }
	return NULL;
}

static BOOL tailored(const WCHAR *r, WCHAR c, struct unit *u)
{
	WCHAR low = r[0] == 'c' && r[2] == 0xe7 && c == 'I' ? 0x131 : c == 0x130 ? 'i' : RtlDowncaseUnicodeChar(c), base = 0;
	ULONG step = 0;
	for (; *r; r++) {
		if (*r == ' ') { base = 0; step = 0; continue; }
		if (*r == '<') { step++; continue; }
		if (!base) { base = *r; continue; }
		if (*r != low) continue;
		if (base == low) return FALSE;          /* "i<i": stays, only listed for its neighbour */
		u->p = (weight(base) >> 16) * 8 + step;
		u->s = 0x20;
		u->t = c == low ? 2 : 8;
		return TRUE;
	}
	return FALSE;
}

static BOOL unit_of(struct walk *w, struct unit *u)
{
	for (;;) {
		WCHAR c;
		u->minus = 0;
		if (w->id < w->nd) c = w->d[w->id++];
		else {
			if (w->s >= w->end) return FALSE;
			c = *w->s++;
			if (w->digits && c >= '0' && c <= '9') {        /* a number: its length, then its digits */
				const WCHAR *z = w->s - 1;
				while (z + 1 < w->end && *z == '0' && z[1] >= '0' && z[1] <= '9') z++;
				const WCHAR *e = z;
				while (e < w->end && *e >= '0' && *e <= '9') e++;
				ULONG n = e - z;
				w->nd = w->id = 0;
				if (n < 32) { memcpy(w->d, z, n * 2); w->nd = n; }
				w->s = e;
				u->p = (weight('0') >> 16) * 8 + 1 + (n > 6 ? 6 : n);
				u->s = 0x20; u->t = 2;
				return TRUE;
			}
			if (w->rules && tailored(w->rules, c, u)) goto done;
			if (c >= 0xa0) {
				w->nd = apart(c, TRUE, w->d);
				w->id = 0;
				if (w->nd > 1 || w->d[0] != c) continue;
				w->nd = 0;
			}
		}
		DWORD v = weight(c);
		if (!v) {
			/* ideographs and what the table does not know: by code point, behind the rest */
			if (c < 0x20 || (type_kinds[kind(c)].c1 & (C1_CNTRL | C1_DEFINED)) != C1_DEFINED) continue;
			u->p = (0x6000 + (c >= 0x3400 ? 0x4000 : 0)) * 8 + c;
			u->s = 0x20; u->t = 2;
			goto done;
		}
		if (v & 1) {
			if (w->flags & NORM_IGNORESYMBOLS) continue;
			/* word sort: a hyphen or an apostrophe counts only when all else is equal */
			if (!(w->flags & SORT_STRINGSORT) && (c == '-' || c == '\'')) { u->p = 0; u->s = 0; u->t = 0; u->minus = c == '-' ? 2 : 1; return TRUE; }
		}
		u->p = (v >> 16) * 8;
		u->s = v >> 6 & 511;
		u->t = v >> 1 & 31;
		if (!u->p && w->flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC)) continue;
done:
		if (w->flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) { if (u->t >= 8 && u->t <= 12) u->t = 2; }
		if (w->flags & NORM_IGNOREWIDTH && u->t == 3) u->t = 2;
		if (w->flags & NORM_IGNOREKANATYPE && u->t >= 13) u->t = 2;
		return TRUE;
	}
}

static int collate_strings(const WCHAR *lang, DWORD flags, const WCHAR *a, SIZE_T na, const WCHAR *b, SIZE_T nb)
{
	struct walk x = { .s = a, .end = a + na, .rules = rules_of(lang), .flags = flags, .digits = !!(flags & SORT_DIGITSASNUMBERS) }, y = x;
	struct unit u, v;
	int second = 0, third = 0, minus = 0;
	y.s = b;
	y.end = b + nb;
	BOOL hu = unit_of(&x, &u), hv = unit_of(&y, &v);
	for (;;) {
		/* what has no primary weight belongs to the letter before it */
		while ((hu && !u.p) || (hv && !v.p)) {
			ULONG su = hu && !u.p ? u.s : 0, sv = hv && !v.p ? v.s : 0;
			if (hu && !u.p && u.minus && !(hv && !v.p && v.minus)) { if (!minus) minus = 1; hu = unit_of(&x, &u); continue; }
			if (hv && !v.p && v.minus && !(hu && !u.p && u.minus)) { if (!minus) minus = -1; hv = unit_of(&y, &v); continue; }
			if (!second && su != sv) second = su < sv ? -1 : 1;
			if (!minus && hu && hv && !u.p && !v.p && u.minus != v.minus) minus = u.minus < v.minus ? -1 : 1;
			if (hu && !u.p) hu = unit_of(&x, &u);
			if (hv && !v.p) hv = unit_of(&y, &v);
		}
		if (!hu || !hv) break;
		if (u.p != v.p) return u.p < v.p ? -1 : 1;
		if (!second && u.s != v.s) second = u.s < v.s ? -1 : 1;
		if (!third && u.t != v.t) third = u.t < v.t ? -1 : 1;
		hu = unit_of(&x, &u);
		hv = unit_of(&y, &v);
	}
	if (hu != hv) return hu ? 1 : -1;
	return second ? second : third ? third : minus;
}

const WCHAR *lang_of(LCID);                     /* locale.c */

EXPORT int WINAPI CompareStringEx(LPCWSTR loc, DWORD flags, LPCWCH a, int na, LPCWCH b, int nb, LPNLSVERSIONINFO v, LPVOID r, LPARAM p)
{
	(void)v; (void)r; (void)p;
	if (!a || !b) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T x = na < 0 ? wcslen(a) : (SIZE_T)na, y = nb < 0 ? wcslen(b) : (SIZE_T)nb;
	set_error(0);
	if (x == y && !memcmp(a, b, x * 2)) return CSTR_EQUAL;
	return collate_strings(loc ? loc : lang_of(LOCALE_USER_DEFAULT), flags, a, x, b, y) + CSTR_EQUAL;
}
EXPORT int WINAPI CompareStringW(LCID l, DWORD flags, LPCWCH a, int na, LPCWCH b, int nb) { return CompareStringEx(lang_of(l), flags, a, na, b, nb, NULL, NULL, 0); }
EXPORT int WINAPI CompareStringA(LCID l, DWORD flags, LPCCH a, int na, LPCCH b, int nb)
{
	if (!a || !b) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T x = na < 0 ? strlen(a) : (SIZE_T)na, y = nb < 0 ? strlen(b) : (SIZE_T)nb, m = RtxToWide(0, a, x, NULL, 0, NULL), n = RtxToWide(0, b, y, NULL, 0, NULL);
	WCHAR *w = mem_get((m + n) * 2 + 2);
	RtxToWide(0, a, x, w, m, NULL);
	RtxToWide(0, b, y, w + m, n, NULL);
	int r = CompareStringW(l, flags, w, m, w + m, n);
	mem_put(w);
	return r;
}
EXPORT int WINAPI CompareStringOrdinal(LPCWCH a, int na, LPCWCH b, int nb, WINBOOL nocase)
{
	if (!a || !b) return fail(ERROR_INVALID_PARAMETER);
	LONG r = RtlCompareUnicodeStrings(a, na < 0 ? wcslen(a) : (SIZE_T)na, b, nb < 0 ? wcslen(b) : (SIZE_T)nb, !!nocase);
	return r < 0 ? CSTR_LESS_THAN : r > 0 ? CSTR_GREATER_THAN : CSTR_EQUAL;
}

/* ---- searching ------------------------------------------------------------------------------------------------------- */

EXPORT int WINAPI FindNLSStringEx(LPCWSTR loc, DWORD flags, LPCWSTR s, int n, LPCWSTR what, int m, LPINT found, LPNLSVERSIONINFO v, LPVOID r, LPARAM p)
{
	(void)v; (void)r; (void)p;
	if (!s || !what || n < -1 || m < -1) { set_error(ERROR_INVALID_PARAMETER); return -1; }
	int len = n < 0 ? (int)wcslen(s) : n, k = m < 0 ? (int)wcslen(what) : m;
	DWORD how = flags & 0x0fffffff & ~(DWORD)(FIND_STARTSWITH | FIND_ENDSWITH | FIND_FROMSTART | FIND_FROMEND);
	BOOL back = flags & (FIND_FROMEND | FIND_ENDSWITH);
	set_error(0);
	if (!loc) loc = lang_of(LOCALE_USER_DEFAULT);
	for (int i = back ? len : 0; back ? i >= 0 : i <= len; i += back ? -1 : 1) {
		if (flags & FIND_STARTSWITH && i) break;
		/* a match may be shorter or longer than the pattern: accents typed as marks */
		for (int d = 0; d <= k + 2; d++) {
			for (int sign = 0; sign < (d ? 2 : 1); sign++) {
				int l = sign ? k - d : k + d;
				if (l < 0 || i + l > len || (!l && k)) continue;
				if (flags & FIND_ENDSWITH && i + l != len) continue;
				if (i + l < len && ccc(s[i + l]) && !(how & NORM_IGNORENONSPACE)) continue;
				if (l == k ? !memcmp(s + i, what, k * 2) || !collate_strings(loc, how, s + i, l, what, k) : !collate_strings(loc, how, s + i, l, what, k)) { if (found) *found = l; return i; }
			}
		}
	}
	return -1;
}
EXPORT int WINAPI FindNLSString(LCID l, DWORD flags, LPCWSTR s, int n, LPCWSTR what, int m, LPINT found) { return FindNLSStringEx(lang_of(l), flags, s, n, what, m, found, NULL, NULL, 0); }
EXPORT int WINAPI FindStringOrdinal(DWORD flags, LPCWSTR s, int n, LPCWSTR what, int m, WINBOOL nocase)
{
	int len = n < 0 ? (int)wcslen(s) : n, k = m < 0 ? (int)wcslen(what) : m;
	BOOL back = flags & (FIND_FROMEND | FIND_ENDSWITH);
	set_error(0);
	for (int i = back ? len - k : 0; i >= 0 && i + k <= len; i += back ? -1 : 1) {
		if (!RtlCompareUnicodeStrings(s + i, k, what, k, !!nocase)) return i;
		if (flags & (FIND_STARTSWITH | FIND_ENDSWITH)) break;
	}
	return -1;
}

/* ---- mapping ------------------------------------------------------------------------------------------------------------- */

static BOOL turkic(const WCHAR *l) { return l && ((l[0] | 32) == 't' ? (l[1] | 32) == 'r' : (l[0] | 32) == 'a' && (l[1] | 32) == 'z') && (!l[2] || l[2] == '-'); }

/* bytes that compare like the strings: primaries, 1, secondaries, 1, tertiaries, 1, hyphens, 0 */
static SIZE_T sort_key(const WCHAR *lang, DWORD flags, const WCHAR *s, SIZE_T n, BYTE *out, SIZE_T max)
{
	SIZE_T k = 0;
#define B(v) do { if (out) { if (k == max) return ~(SIZE_T)0; out[k] = (v); } k++; } while (0)
	for (int level = 0; level < 4; level++) {
		struct walk w = { .s = s, .end = s + n, .rules = rules_of(lang), .flags = flags, .digits = !!(flags & SORT_DIGITSASNUMBERS) };
		struct unit u;
		SIZE_T skip = 0, at = 0;                /* ordinary values at the end are left away */
		while (unit_of(&w, &u)) {
			at++;
			if (level == 0) { if (!u.p) continue; B(2 + u.p / 0xfc04); ULONG r = u.p % 0xfc04; B(2 + r / 254); B(2 + r % 254); }
			else if (level == 3) { if (u.minus) { B(2 + (at >> 8 & 0x7f)); B(2 + (at & 0x7f)); B(1 + u.minus); } }
			else {
				if (u.minus) continue;
				BYTE v = level == 1 ? (u.s > 0xf0 ? 0xf2 : u.s + 2) : u.t + 2, usual = level == 1 ? 0x22 : 4;
				if (v == usual && u.p) { skip++; continue; }
				for (; skip; skip--) B(usual);
				B(v);
			}
		}
		if (level < 3) B(1);
	}
	B(1);
	B(0);
#undef B
	return k;
}

static WCHAR half_or_full(WCHAR c, BOOL full)
{
	if (full) { if (c == ' ') return 0x3000; if (c > 32 && c < 127) return c + 0xfee0; if (c == 0xa5) return 0xffe5; if (c == 0xa2) return 0xffe0; if (c == 0xa3) return 0xffe1; if (c == 0x20a9) return 0xffe6; }
	else { if (c == 0x3000) return ' '; if (c > 0xff00 && c < 0xff5f) return c - 0xfee0; if (c == 0xffe5) return 0xa5; if (c == 0xffe0) return 0xa2; if (c == 0xffe1) return 0xa3; if (c == 0xffe6) return 0x20a9; }
	return c;
}

EXPORT int WINAPI LCMapStringEx(LPCWSTR loc, DWORD flags, LPCWSTR s, int n, LPWSTR out, int max, LPNLSVERSIONINFO v, LPVOID r, LPARAM p)
{
	(void)v; (void)r; (void)p;
	if (!s || !n || max < 0) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T len = n < 0 ? wcslen(s) + 1 : (SIZE_T)n;
	if (!loc) loc = lang_of(LOCALE_USER_DEFAULT);
	if (flags & LCMAP_SORTKEY) {
		SIZE_T k = sort_key(loc, flags & ~(DWORD)LCMAP_SORTKEY, s, n < 0 ? len - 1 : len, max ? (BYTE *)out : NULL, max);
		return k == ~(SIZE_T)0 ? fail(ERROR_INSUFFICIENT_BUFFER) : (int)k;
	}
	if (flags & LCMAP_HASH) {                       /* equal for equal strings: over the sort key */
		SIZE_T k = sort_key(loc, flags & 0x1003f, s, n < 0 ? len - 1 : len, NULL, 0);
		BYTE *b = mem_get(k);
		ULONG h = 5381;
		sort_key(loc, flags & 0x1003f, s, n < 0 ? len - 1 : len, b, k);
		for (SIZE_T i = 0; i < k; i++) h = h * 33 ^ b[i];
		mem_put(b);
		if (max < 4) return max ? fail(ERROR_INSUFFICIENT_BUFFER) : 4;
		memcpy(out, &h, 4);
		return 4;
	}
	if (flags & LCMAP_SORTHANDLE) { if (max >= 8) memset(out, 0, 8); return 8; }
	BOOL turk = flags & LCMAP_LINGUISTIC_CASING && turkic(loc), start = TRUE;
	SIZE_T k = 0;
	for (SIZE_T i = 0; i < len; i++) {
		WCHAR c = s[i];
		if (flags & (NORM_IGNORENONSPACE | NORM_IGNORESYMBOLS)) {
			if (flags & NORM_IGNORENONSPACE && ccc(c)) continue;
			if (flags & NORM_IGNORESYMBOLS && type_kinds[kind(c)].c1 & C1_PUNCT) continue;
		}
		BOOL title = (flags & LCMAP_TITLECASE) == LCMAP_TITLECASE, up = flags & LCMAP_UPPERCASE, low = flags & LCMAP_LOWERCASE;
		if (title) { BOOL letter = type_kinds[kind(c)].c1 & C1_ALPHA || c == '\''; up = start; low = !start; start = !letter; }
		if (up) c = turk && c == 'i' ? 0x130 : turk && c == 0x131 ? 'I' : RtlUpcaseUnicodeChar(c);
		else if (low) c = turk && c == 'I' ? 0x131 : turk && c == 0x130 ? 'i' : RtlDowncaseUnicodeChar(c);
		if (flags & LCMAP_HIRAGANA && c >= 0x30a1 && c <= 0x30f6) c -= 0x60;
		if (flags & LCMAP_KATAKANA && c >= 0x3041 && c <= 0x3096) c += 0x60;
		if (flags & (LCMAP_FULLWIDTH | LCMAP_HALFWIDTH)) c = half_or_full(c, !!(flags & LCMAP_FULLWIDTH));
		if (flags & LCMAP_BYTEREV) c = __builtin_bswap16(c);
		if (max) { if (k == (SIZE_T)max) return fail(ERROR_INSUFFICIENT_BUFFER); out[k] = c; }
		k++;
	}
	return k;
}
EXPORT int WINAPI LCMapStringW(LCID l, DWORD flags, LPCWSTR s, int n, LPWSTR out, int max) { return LCMapStringEx(lang_of(l), flags, s, n, out, max, NULL, NULL, 0); }
EXPORT int WINAPI LCMapStringA(LCID l, DWORD flags, LPCSTR s, int n, LPSTR out, int max)
{
	if (!s || !n) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T len = n < 0 ? strlen(s) + 1 : (SIZE_T)n, m = RtxToWide(0, s, len, NULL, 0, NULL);
	WCHAR *w = mem_get(m * 4 + 2), *t = w + m;
	int r;
	RtxToWide(0, s, len, w, m, NULL);
	if (flags & (LCMAP_SORTKEY | LCMAP_HASH)) r = LCMapStringW(l, flags, w, n < 0 ? (int)m - 1 : (int)m, (WCHAR *)out, max);
	else {
		SIZE_T k = LCMapStringW(l, flags, w, m, t, m), b = RtxFromWide(0, t, k, NULL, 0, NULL, FALSE, NULL);
		if (!max) r = b;
		else if (b > (SIZE_T)max) r = fail(ERROR_INSUFFICIENT_BUFFER);
		else { RtxFromWide(0, t, k, out, b, NULL, FALSE, NULL); r = b; }
	}
	mem_put(w);
	return r;
}

EXPORT int WINAPI FoldStringW(DWORD flags, LPCWCH s, int n, LPWSTR out, int max)
{
	if (!s || !n) return fail(ERROR_INVALID_PARAMETER);
	SIZE_T len = n < 0 ? wcslen(s) + 1 : (SIZE_T)n, k = len;
	WCHAR *t = NULL;
	if (flags & (MAP_COMPOSITE | MAP_PRECOMPOSED | MAP_FOLDCZONE)) t = normal(flags & MAP_COMPOSITE ? (flags & MAP_FOLDCZONE ? NormalizationKD : NormalizationD) : flags & MAP_FOLDCZONE ? NormalizationKC : NormalizationC, s, len, &k);
	else { t = mem_get(k * 2); memcpy(t, s, k * 2); }
	if (flags & MAP_FOLDDIGITS) for (SIZE_T i = 0; i < k; i++) {
		/* every run of digits starts at a multiple of ten of its block: 0 is where the run begins */
		if (t[i] < 128 || !(type_kinds[kind(t[i])].c1 & C1_DIGIT)) continue;
		WCHAR z = t[i];
		while (type_kinds[kind(z - 1)].c1 & C1_DIGIT && t[i] - z < 9) z--;
		t[i] = '0' + t[i] - z;
	}
	int r = (int)k;
	if (max) { if (k > (SIZE_T)max) r = fail(ERROR_INSUFFICIENT_BUFFER); else memcpy(out, t, k * 2); }
	mem_put(t);
	return r;
}
