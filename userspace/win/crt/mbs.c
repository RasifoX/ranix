/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * mbs.c: _mbs* functions: strings of the multibyte code page. Only the four
 * East Asian code pages have characters of two bytes here, as on Windows; with
 * every other one, UTF-8 too, each byte counts as a character.
 */
#include "crt.h"

UINT g_mbcp;                                    /* 0 = single bytes */
BYTE g_mbctype[257];                            /* [1 + byte]: the bits below, read by old programs */
BYTE g_mbcasemap[256];
#define MB_KANA 0x01
#define MB_LEAD 0x04
#define MB_TRAIL 0x08
#define MB_UP 0x10
#define MB_LOW 0x20
#define LEAD(c) (g_mbctype[1 + (BYTE)(c)] & MB_LEAD)
#define TRAIL(c) (g_mbctype[1 + (BYTE)(c)] & MB_TRAIL)

static void range(int from, int to, BYTE bit) { for (int i = from; i <= to; i++) g_mbctype[1 + i] |= bit; }
EXPORT int __cdecl _setmbcp(int cp)
{
	if (cp == -2) cp = GetOEMCP();
	else if (cp == -3 || cp == -4) cp = GetACP();
	else if (cp == 0) cp = -1;
	if (cp == CP_UTF8) cp = -1;             /* no lead bytes in this sense */
	if (cp > 0 && !IsValidCodePage(cp)) return fail(EINVAL);
	lock(LOCK_LOCALE);
	memset(g_mbctype, 0, sizeof g_mbctype);
	for (int i = 0; i < 256; i++) g_mbcasemap[i] = i >= 'a' && i <= 'z' ? i - 32 : i >= 'A' && i <= 'Z' ? i + 32 : 0;
	range('A', 'Z', MB_UP);
	range('a', 'z', MB_LOW);
	g_mbcp = 0;
	switch (cp) {
	case 932: range(0x81, 0x9f, MB_LEAD); range(0xe0, 0xfc, MB_LEAD); range(0x40, 0x7e, MB_TRAIL); range(0x80, 0xfc, MB_TRAIL); range(0xa1, 0xdf, MB_KANA); g_mbcp = cp; break;
	case 936: range(0x81, 0xfe, MB_LEAD); range(0x40, 0x7e, MB_TRAIL); range(0x80, 0xfe, MB_TRAIL); g_mbcp = cp; break;
	case 949: range(0x81, 0xfe, MB_LEAD); range(0x41, 0x5a, MB_TRAIL); range(0x61, 0x7a, MB_TRAIL); range(0x81, 0xfe, MB_TRAIL); g_mbcp = cp; break;
	case 950: range(0x81, 0xfe, MB_LEAD); range(0x40, 0x7e, MB_TRAIL); range(0xa1, 0xfe, MB_TRAIL); g_mbcp = cp; break;
	}
	unlock(LOCK_LOCALE);
	return 0;
}
EXPORT int __cdecl _getmbcp(void) { return g_mbcp; }
BYTE *__cdecl mbctype_address(void) { return g_mbctype; }
BYTE *__cdecl mbcasemap_address(void) { return g_mbcasemap; }
void mbs_init(void) { _setmbcp(-3); }

EXPORT int __cdecl _ismbblead(unsigned c) { return LEAD(c) != 0; }
EXPORT int __cdecl _ismbbtrail(unsigned c) { return TRAIL(c) != 0; }
EXPORT int __cdecl _ismbblead_l(unsigned c, locale_t_ l) { (void)l; return LEAD(c) != 0; }
EXPORT int __cdecl _ismbbtrail_l(unsigned c, locale_t_ l) { (void)l; return TRAIL(c) != 0; }
EXPORT int __cdecl _ismbbkana(unsigned c) { return g_mbctype[1 + (BYTE)c] & MB_KANA; }
EXPORT int __cdecl _ismbbkalnum(unsigned c) { return g_mbctype[1 + (BYTE)c] & MB_KANA; }
EXPORT int __cdecl _ismbbkpunct(unsigned c) { return g_mbcp == 932 && (BYTE)c >= 0xa1 && (BYTE)c <= 0xa5; }
EXPORT int __cdecl _ismbbkprint(unsigned c) { return g_mbctype[1 + (BYTE)c] & MB_KANA; }
EXPORT int __cdecl _ismbbalpha(unsigned c) { return ctype_of((BYTE)c, T_ALPHA) || _ismbbkana(c); }
EXPORT int __cdecl _ismbbalnum(unsigned c) { return ctype_of((BYTE)c, T_ALNUM) || _ismbbkana(c); }
EXPORT int __cdecl _ismbbgraph(unsigned c) { return ctype_of((BYTE)c, T_ALNUM | T_PUNCT) || _ismbbkana(c); }
EXPORT int __cdecl _ismbbprint(unsigned c) { return c == ' ' || _ismbbgraph(c); }
EXPORT int __cdecl _ismbbpunct(unsigned c) { return ctype_of((BYTE)c, T_PUNCT) || _ismbbkpunct(c); }

/* characters as numbers: one byte, or lead << 8 | trail */
INLINE unsigned get(const BYTE *s, int *n) { if (LEAD(s[0]) && s[1]) { *n = 2; return s[0] << 8 | s[1]; } *n = 1; return s[0]; }
INLINE int size(const BYTE *s) { return LEAD(s[0]) && s[1] ? 2 : 1; }

static USHORT ctype_wide(unsigned c)            /* CT_CTYPE1 of a character of two bytes */
{
	char b[2] = { (char)(c >> 8), (char)c };
	WCHAR w;
	WORD t = 0;
	if (LEAD(c >> 8) && MultiByteToWideChar(g_mbcp, 0, b, 2, &w, 1) == 1) GetStringTypeW(CT_CTYPE1, &w, 1, &t);
	return t;
}
#define MBC_IS(name, narrow, wide) EXPORT int __cdecl name(unsigned c) { return c > 0xff ? (ctype_wide(c) & (wide)) != 0 : (narrow); }
MBC_IS(_ismbcalpha, _ismbbalpha(c), C1_ALPHA)
MBC_IS(_ismbcalnum, _ismbbalnum(c), C1_ALPHA | C1_DIGIT)
MBC_IS(_ismbcdigit, c >= '0' && c <= '9', C1_DIGIT)
MBC_IS(_ismbcgraph, _ismbbgraph(c), C1_ALPHA | C1_DIGIT | C1_PUNCT)
MBC_IS(_ismbclower, ctype_of(c, T_LOWER), C1_LOWER)
MBC_IS(_ismbcupper, ctype_of(c, T_UPPER), C1_UPPER)
MBC_IS(_ismbcprint, _ismbbprint(c), C1_ALPHA | C1_DIGIT | C1_PUNCT | C1_SPACE)
MBC_IS(_ismbcpunct, _ismbbpunct(c), C1_PUNCT)
MBC_IS(_ismbcspace, isspace(c), C1_SPACE)
EXPORT int __cdecl _ismbclegal(unsigned c) { return LEAD(c >> 8) && TRAIL(c); }
EXPORT int __cdecl _ismbchira(unsigned c) { return g_mbcp == 932 && c >= 0x829f && c <= 0x82f1; }
EXPORT int __cdecl _ismbckata(unsigned c) { return g_mbcp == 932 && c >= 0x8340 && c <= 0x8396 && c != 0x837f; }
EXPORT int __cdecl _ismbcsymbol(unsigned c) { return g_mbcp == 932 && c >= 0x8141 && c <= 0x81ac && c != 0x817f; }
EXPORT int __cdecl _ismbcl0(unsigned c) { return g_mbcp == 932 && _ismbclegal(c) && c < 0x889f; }
EXPORT int __cdecl _ismbcl1(unsigned c) { return g_mbcp == 932 && _ismbclegal(c) && c >= 0x889f && c <= 0x9872; }
EXPORT int __cdecl _ismbcl2(unsigned c) { return g_mbcp == 932 && _ismbclegal(c) && c >= 0x989f && c <= 0xeaa4; }

static unsigned mapped(unsigned c, DWORD how)
{
	char b[2] = { (char)(c >> 8), (char)c };
	WCHAR w;
	if (c < 0x100) return how == LCMAP_UPPERCASE ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c);
	if (!LEAD(c >> 8) || MultiByteToWideChar(g_mbcp, 0, b, 2, &w, 1) != 1) return c;
	w = how == LCMAP_UPPERCASE ? RtlUpcaseUnicodeChar(w) : RtlDowncaseUnicodeChar(w);
	BOOL lost = FALSE;
	return WideCharToMultiByte(g_mbcp, 0, &w, 1, b, 2, NULL, &lost) == 2 && !lost ? (unsigned)(BYTE)b[0] << 8 | (BYTE)b[1] : c;
}
EXPORT unsigned __cdecl _mbctoupper(unsigned c) { return mapped(c, LCMAP_UPPERCASE); }
EXPORT unsigned __cdecl _mbctolower(unsigned c) { return mapped(c, LCMAP_LOWERCASE); }

/* ---- where a character begins ---------------------------------------------------------------------------- */

EXPORT int __cdecl _mbsbtype(const BYTE *s, SIZE_T at)          /* 0 single, 1 lead, 2 trail, -1 illegal */
{
	int t = 0;
	NEED(s, -1);
	for (SIZE_T i = 0; i <= at; i++) {
		if (t == 1) t = TRAIL(s[i]) ? 2 : -1;
		else t = LEAD(s[i]) ? 1 : 0;
		if (!s[i]) return i == at && t != -1 ? 0 : -1;
	}
	return t;
}
EXPORT int __cdecl _mbbtype(BYTE c, int before) { return before == 1 ? (TRAIL(c) ? 2 : -1) : LEAD(c) ? 1 : c >= 0x20 && c != 0x7f ? 0 : c ? 0 : -1; }
EXPORT int __cdecl _ismbslead(const BYTE *s, const BYTE *at) { return _mbsbtype(s, at - s) == 1 ? -1 : 0; }
EXPORT int __cdecl _ismbstrail(const BYTE *s, const BYTE *at) { return _mbsbtype(s, at - s) == 2 ? -1 : 0; }
EXPORT SIZE_T __cdecl _mbclen(const BYTE *s) { return size(s); }
EXPORT BYTE *__cdecl _mbsinc(const BYTE *s) { return (BYTE *)s + size(s); }
EXPORT BYTE *__cdecl _mbsdec(const BYTE *start, const BYTE *at)
{
	NEED(start && at, NULL);
	if (at <= start) return NULL;
	at--;
	const BYTE *p = at;                     /* an odd number of lead bytes in front: this is a trail byte */
	while (p > start && LEAD(p[-1])) p--;
	return (BYTE *)at - ((at - p) & 1);
}
EXPORT BYTE *__cdecl _mbsninc(const BYTE *s, SIZE_T n) { if (!s) return NULL; while (n-- && *s) s += size(s); return (BYTE *)s; }
EXPORT unsigned __cdecl _mbsnextc(const BYTE *s) { int n; NEED(s, 0); return get(s, &n); }
EXPORT void __cdecl _mbccpy(BYTE *d, const BYTE *s) { d[0] = s[0]; if (LEAD(s[0])) d[1] = s[1]; }
EXPORT int __cdecl _mbccpy_s(BYTE *d, SIZE_T max, int *used, const BYTE *s)
{
	NEED(d && max && s, EINVAL);
	int n = size(s);
	if (n > (int)max) { *d = 0; return errno = ERANGE; }
	memcpy(d, s, n);
	if (used) *used = n;
	return 0;
}

/* ---- lengths and counts -------------------------------------------------------------------------------------- */

EXPORT SIZE_T __cdecl _mbslen(const BYTE *s) { SIZE_T n = 0; NEED(s, (SIZE_T)-1); if (!g_mbcp) return strlen((const char *)s); for (; *s; s += size(s)) n++; return n; }
EXPORT SIZE_T __cdecl _mbsnccnt(const BYTE *s, SIZE_T bytes) { SIZE_T n = 0; for (const BYTE *e = s + bytes; s < e && *s; s += size(s)) { if (s + size(s) > e) break; n++; } return n; }
EXPORT SIZE_T __cdecl _mbsnbcnt(const BYTE *s, SIZE_T chars) { const BYTE *b = s; while (chars-- && *s) s += size(s); return s - b; }
EXPORT SIZE_T __cdecl _mbsnlen(const BYTE *s, SIZE_T max) { SIZE_T n = 0, i = 0; while (i < max && s[i]) { i += size(s + i); n++; } return i < max || (i == max && !s[i]) ? n : max; }

/* ---- copying: n counts characters, nb bytes -------------------------------------------------------------------- */

EXPORT BYTE *__cdecl _mbsncpy(BYTE *d, const BYTE *s, SIZE_T n)
{
	BYTE *r = d;
	NEED((d && s) || !n, NULL);
	for (; n && *s; n--) { int k = size(s); *d++ = *s++; if (k == 2) *d++ = *s++; }
	memset(d, 0, n);
	return r;
}
EXPORT BYTE *__cdecl _mbsnbcpy(BYTE *d, const BYTE *s, SIZE_T n)
{
	BYTE *r = d;
	NEED((d && s) || !n, NULL);
	while (n && *s) { int k = size(s); if (k > (int)n) break; memcpy(d, s, k); d += k; s += k; n -= k; }
	memset(d, 0, n);
	return r;
}
EXPORT BYTE *__cdecl _mbsncat(BYTE *d, const BYTE *s, SIZE_T n)
{
	BYTE *e = d + strlen((char *)d);
	for (; n && *s; n--) { int k = size(s); memcpy(e, s, k); e += k; s += k; }
	*e = 0;
	return d;
}
EXPORT BYTE *__cdecl _mbsnbcat(BYTE *d, const BYTE *s, SIZE_T n)
{
	BYTE *e = d + strlen((char *)d);
	while (n && *s) { int k = size(s); if (k > (int)n) break; memcpy(e, s, k); e += k; s += k; n -= k; }
	*e = 0;
	return d;
}

/* the _s functions: whole characters or an error, never a cut one. count: characters or bytes, TRUNCATE_ = what fits */
static int copy_s(BYTE *d, SIZE_T max, const BYTE *s, SIZE_T count, BOOL bytes, BOOL append)
{
	SIZE_T at = 0;
	if (!count && !append && d && max) { *d = 0; return 0; }
	NEED(d && max, EINVAL);
	if (append) { while (at < max && d[at]) at++; NEED(at < max, (*d = 0, EINVAL)); }
	if (!s) { *d = 0; errno = EINVAL; bad_param(); return EINVAL; }
	BOOL cut = count == TRUNCATE_;
	while (*s && count) {
		int k = size(s);
		if (bytes && !cut && k > (int)count) break;
		if (at + k >= max) {
			if (cut) { d[at] = 0; return 80; }      /* STRUNCATE */
			*d = 0;
			errno = ERANGE;
			bad_param();
			return ERANGE;
		}
		memcpy(d + at, s, k);
		at += k;
		s += k;
		if (!cut) count -= bytes ? k : 1;
	}
	d[at] = 0;
	return 0;
}
#define ALL ((SIZE_T)-2)
EXPORT int __cdecl _mbscpy_s(BYTE *d, SIZE_T max, const BYTE *s) { return copy_s(d, max, s, ALL, FALSE, FALSE); }
EXPORT int __cdecl _mbscat_s(BYTE *d, SIZE_T max, const BYTE *s) { return copy_s(d, max, s, ALL, FALSE, TRUE); }
EXPORT int __cdecl _mbsncpy_s(BYTE *d, SIZE_T max, const BYTE *s, SIZE_T n) { return copy_s(d, max, s, n, FALSE, FALSE); }
EXPORT int __cdecl _mbsncat_s(BYTE *d, SIZE_T max, const BYTE *s, SIZE_T n) { return copy_s(d, max, s, n, FALSE, TRUE); }
EXPORT int __cdecl _mbsnbcpy_s(BYTE *d, SIZE_T max, const BYTE *s, SIZE_T n) { return copy_s(d, max, s, n, TRUE, FALSE); }
EXPORT int __cdecl _mbsnbcat_s(BYTE *d, SIZE_T max, const BYTE *s, SIZE_T n) { return copy_s(d, max, s, n, TRUE, TRUE); }

/* ---- comparing: by the numbers of the characters ------------------------------------------------------------------- */

INLINE int compare(const BYTE *a, const BYTE *b, SIZE_T n, BOOL bytes, BOOL fold)
{
	NEED((a && b) || !n, INT_MAX);
	for (; n; ) {
		int ka, kb;
		unsigned x = get(a, &ka), y = get(b, &kb);
		if (bytes && ((ka == 2 && n == 1) || (kb == 2 && n == 1))) { x = *a; y = *b; ka = kb = 1; }
		if (fold) { x = mapped(x, LCMAP_LOWERCASE); y = mapped(y, LCMAP_LOWERCASE); }
		if (x != y) return x < y ? -1 : 1;
		if (!x) return 0;
		a += ka;
		b += kb;
		n -= bytes ? ka : 1;
	}
	return 0;
}
EXPORT int __cdecl _mbscmp(const BYTE *a, const BYTE *b) { return compare(a, b, SIZE_MAX / 2, FALSE, FALSE); }
EXPORT int __cdecl _mbsicmp(const BYTE *a, const BYTE *b) { return compare(a, b, SIZE_MAX / 2, FALSE, TRUE); }
EXPORT int __cdecl _mbsncmp(const BYTE *a, const BYTE *b, SIZE_T n) { return compare(a, b, n, FALSE, FALSE); }
EXPORT int __cdecl _mbsnicmp(const BYTE *a, const BYTE *b, SIZE_T n) { return compare(a, b, n, FALSE, TRUE); }
EXPORT int __cdecl _mbsnbcmp(const BYTE *a, const BYTE *b, SIZE_T n) { return compare(a, b, n, TRUE, FALSE); }
EXPORT int __cdecl _mbsnbicmp(const BYTE *a, const BYTE *b, SIZE_T n) { return compare(a, b, n, TRUE, TRUE); }
static int collate(const BYTE *a, int na, const BYTE *b, int nb, DWORD flags)
{
	int r = CompareStringA(LOCALE_USER_DEFAULT, flags, (const char *)a, na, (const char *)b, nb);
	return r ? r - 2 : INT_MAX;
}
static int upto(const BYTE *s, SIZE_T n) { SIZE_T l = strnlen((const char *)s, n); return l > INT_MAX ? INT_MAX : (int)l; }
EXPORT int __cdecl _mbscoll(const BYTE *a, const BYTE *b) { return collate(a, -1, b, -1, SORT_STRINGSORT); }
EXPORT int __cdecl _mbsicoll(const BYTE *a, const BYTE *b) { return collate(a, -1, b, -1, SORT_STRINGSORT | NORM_IGNORECASE); }
EXPORT int __cdecl _mbsncoll(const BYTE *a, const BYTE *b, SIZE_T n) { return collate(a, (int)_mbsnbcnt(a, n), b, (int)_mbsnbcnt(b, n), SORT_STRINGSORT); }
EXPORT int __cdecl _mbsnicoll(const BYTE *a, const BYTE *b, SIZE_T n) { return collate(a, (int)_mbsnbcnt(a, n), b, (int)_mbsnbcnt(b, n), SORT_STRINGSORT | NORM_IGNORECASE); }
EXPORT int __cdecl _mbsnbcoll(const BYTE *a, const BYTE *b, SIZE_T n) { return collate(a, upto(a, n), b, upto(b, n), SORT_STRINGSORT); }
EXPORT int __cdecl _mbsnbicoll(const BYTE *a, const BYTE *b, SIZE_T n) { return collate(a, upto(a, n), b, upto(b, n), SORT_STRINGSORT | NORM_IGNORECASE); }

/* ---- searching ------------------------------------------------------------------------------------------------------- */

EXPORT BYTE *__cdecl _mbschr(const BYTE *s, unsigned c)
{
	int n;
	NEED(s, NULL);
	for (;; s += n) { unsigned x = get(s, &n); if (x == c) return (BYTE *)s; if (!x) return NULL; }
}
EXPORT BYTE *__cdecl _mbsrchr(const BYTE *s, unsigned c)
{
	const BYTE *r = NULL;
	int n;
	NEED(s, NULL);
	for (;; s += n) { unsigned x = get(s, &n); if (x == c) r = s; if (!x) return (BYTE *)r; }
}
static const BYTE *find_any(const BYTE *s, const BYTE *set, BOOL member)
{
	int n;
	for (; *s; s += n) { unsigned x = get(s, &n); if ((_mbschr(set, x) != NULL) == member) break; }
	return s;
}
EXPORT SIZE_T __cdecl _mbsspn(const BYTE *s, const BYTE *set) { NEED(s && set, 0); return find_any(s, set, FALSE) - s; }
EXPORT SIZE_T __cdecl _mbscspn(const BYTE *s, const BYTE *set) { NEED(s && set, 0); return find_any(s, set, TRUE) - s; }
EXPORT BYTE *__cdecl _mbsspnp(const BYTE *s, const BYTE *set) { NEED(s && set, NULL); s = find_any(s, set, FALSE); return *s ? (BYTE *)s : NULL; }
EXPORT BYTE *__cdecl _mbspbrk(const BYTE *s, const BYTE *set) { NEED(s && set, NULL); s = find_any(s, set, TRUE); return *s ? (BYTE *)s : NULL; }
EXPORT BYTE *__cdecl _mbsstr(const BYTE *s, const BYTE *t)
{
	NEED(s && t, NULL);
	if (!g_mbcp) return (BYTE *)strstr((const char *)s, (const char *)t);
	SIZE_T n = strlen((const char *)t);
	for (; ; s += size(s)) { if (!strncmp((const char *)s, (const char *)t, n)) return (BYTE *)s; if (!*s) return NULL; }
}
EXPORT BYTE *__cdecl _mbstok_s(BYTE *s, const BYTE *set, BYTE **at)
{
	NEED(set && at && (s || *at), NULL);
	if (!s) s = *at;
	s = (BYTE *)find_any(s, set, FALSE);
	if (!*s) { *at = s; return NULL; }
	BYTE *e = (BYTE *)find_any(s, set, TRUE);
	*at = e;
	if (*e) { int n = size(e); *e = 0; *at = e + n; }
	return s;
}
EXPORT BYTE *__cdecl _mbstok(BYTE *s, const BYTE *set) { struct ptd *p = ptd(); if (!s && !p->mbtok) return NULL; return _mbstok_s(s, set, &p->mbtok); }

/* ---- changing in place ------------------------------------------------------------------------------------------------- */

static int change_case(BYTE *s, SIZE_T max, DWORD how)
{
	NEED(s && strnlen((char *)s, max) < max, EINVAL);
	for (int n; *s; s += n) { unsigned c = mapped(get(s, &n), how); if (n == 2) { s[0] = c >> 8; s[1] = (BYTE)c; } else s[0] = (BYTE)c; }
	return 0;
}
EXPORT int __cdecl _mbsupr_s(BYTE *s, SIZE_T n) { return change_case(s, n, LCMAP_UPPERCASE); }
EXPORT int __cdecl _mbslwr_s(BYTE *s, SIZE_T n) { return change_case(s, n, LCMAP_LOWERCASE); }
EXPORT BYTE *__cdecl _mbsupr(BYTE *s) { return !s || change_case(s, SIZE_MAX, LCMAP_UPPERCASE) ? NULL : s; }
EXPORT BYTE *__cdecl _mbslwr(BYTE *s) { return !s || change_case(s, SIZE_MAX, LCMAP_LOWERCASE) ? NULL : s; }
EXPORT BYTE *__cdecl _mbsrev(BYTE *s)
{
	NEED(s, NULL);
	SIZE_T n = strlen((char *)s);
	for (SIZE_T i = 0; i + 1 < n; i++) if (LEAD(s[i])) { BYTE t = s[i]; s[i] = s[i + 1]; s[++i] = t; }       /* pairs first, the turn puts them right again */
	for (SIZE_T a = 0, b = n; a + 1 < b; a++) { b--; BYTE t = s[a]; s[a] = s[b]; s[b] = t; }
	return s;
}
static BYTE *set_all(BYTE *s, unsigned c, SIZE_T n, BOOL bytes)
{
	BYTE *r = s;
	NEED(s, NULL);
	while (*s && n) {
		if (c > 0xff && (!s[1] || (bytes && n < 2))) { *s++ = ' '; n--; continue; }     /* no room for a whole one */
		if (c > 0xff) *s++ = c >> 8;
		*s++ = (BYTE)c;
		n -= bytes && c > 0xff ? 2 : 1;
	}
	return r;
}
EXPORT BYTE *__cdecl _mbsset(BYTE *s, unsigned c) { return set_all(s, c, SIZE_MAX, FALSE); }
EXPORT BYTE *__cdecl _mbsnset(BYTE *s, unsigned c, SIZE_T n) { return set_all(s, c, n, FALSE); }
EXPORT BYTE *__cdecl _mbsnbset(BYTE *s, unsigned c, SIZE_T n) { return set_all(s, c, n, TRUE); }
EXPORT BYTE *__cdecl _mbsdup(const BYTE *s) { return (BYTE *)cdup((const char *)s); }

/* Japanese only: JIS and Shift-JIS, half width and full width */
EXPORT unsigned __cdecl _mbcjistojms(unsigned c)
{
	unsigned h = c >> 8, l = c & 0xff;
	if (g_mbcp != 932) return c;
	if (h < 0x21 || h > 0x7e || l < 0x21 || l > 0x7e) { errno = EILSEQ; return 0; }
	l += h & 1 ? (l <= 0x5f ? 0x1f : 0x20) : 0x7e;
	h = (h - 0x21) / 2 + 0x81;
	if (h > 0x9f) h += 0x40;
	return h << 8 | l;
}
EXPORT unsigned __cdecl _mbcjmstojis(unsigned c)
{
	unsigned h = c >> 8, l = c & 0xff;
	if (g_mbcp != 932) return c;
	if (!LEAD(h) || !TRAIL(l)) { errno = EILSEQ; return 0; }
	h = (h - (h >= 0xe0 ? 0xc1 : 0x81)) * 2 + 0x21;
	if (l >= 0x9f) { h++; l -= 0x7e; } else l -= l > 0x7e ? 0x20 : 0x1f;
	return h > 0x7e ? 0 : h << 8 | l;
}
static unsigned width(unsigned c, DWORD how)
{
	char b[2] = { (char)(c >> 8), (char)c };
	WCHAR w, o;
	BOOL lost = FALSE;
	if (g_mbcp != 932 || MultiByteToWideChar(932, 0, c > 0xff ? b : b + 1, c > 0xff ? 2 : 1, &w, 1) != 1 || LCMapStringW(0x411, how, &w, 1, &o, 1) != 1) return c;
	int n = WideCharToMultiByte(932, 0, &o, 1, b, 2, NULL, &lost);
	return n <= 0 || lost ? c : n == 2 ? (unsigned)(BYTE)b[0] << 8 | (BYTE)b[1] : (BYTE)b[0];
}
EXPORT unsigned __cdecl _mbbtombc(unsigned c) { return width(c, LCMAP_FULLWIDTH); }
EXPORT unsigned __cdecl _mbctombb(unsigned c) { return width(c, LCMAP_HALFWIDTH); }
EXPORT unsigned __cdecl _mbctohira(unsigned c) { return _ismbckata(c) && c <= 0x8393 ? c - 0xa1 - (c > 0x837f) : c; }
EXPORT unsigned __cdecl _mbctokata(unsigned c) { return _ismbchira(c) ? c + 0xa1 + (c + 0xa1 > 0x837e) : c; }
