/* SPDX-License-Identifier: EUPL-1.2 */
/* locale.c: setlocale, character types, multibyte characters, comparing by language */
#include "crt.h"

struct lcdata g_c_locale, *g_lc = &g_c_locale;
BOOL g_lc_set;

static USHORT g_wtypes[257];            /* types of the characters below 256, for the wide functions; [0] is WEOF */

/* ---- character types ------------------------------------------------------------------------- */

int wide_type(WCHAR c, unsigned mask)
{
	WORD t;
	if (c < 256) return g_wtypes[c + 1] & mask;
	return c != WEOF_ && GetStringTypeW(CT_CTYPE1, &c, 1, &t) ? t & mask : 0;
}

#define PRINT (T_ALNUM | T_PUNCT | T_BLANK)
#define GRAPH (T_ALNUM | T_PUNCT)
#define IS(name, mask) \
	EXPORT int __cdecl is##name(int c) { return ctype_of(c, mask); } \
	EXPORT int __cdecl _is##name##_l(int c, locale_t_ l) { return lc_of(l)->pctype[c] & (mask); } \
	EXPORT int __cdecl isw##name(WCHAR c) { return wide_type(c, mask); } \
	EXPORT int __cdecl _isw##name##_l(WCHAR c, locale_t_ l) { (void)l; return wide_type(c, mask); }
IS(alpha, T_ALPHA)
IS(upper, T_UPPER)
IS(lower, T_LOWER)
IS(digit, T_DIGIT)
IS(xdigit, T_HEX)
IS(space, T_SPACE)
IS(punct, T_PUNCT)
IS(alnum, T_ALNUM)
IS(print, PRINT)
IS(graph, GRAPH)
IS(cntrl, T_CONTROL)
/* a tab is blank, but the table does not say so: it would count as printable */
EXPORT int __cdecl isblank(int c) { return c == '\t' ? T_BLANK : (int)ctype_of(c, T_BLANK); }
EXPORT int __cdecl _isblank_l(int c, locale_t_ l) { return c == '\t' ? T_BLANK : lc_of(l)->pctype[c] & T_BLANK; }
EXPORT int __cdecl iswblank(WCHAR c) { return c == '\t' ? T_BLANK : wide_type(c, T_BLANK); }
EXPORT int __cdecl _iswblank_l(WCHAR c, locale_t_ l) { (void)l; return iswblank(c); }

EXPORT int __cdecl _isctype(int c, int mask) { return c >= -1 && c <= 255 ? lc_now()->pctype[c] & mask : 0; }
EXPORT int __cdecl _isctype_l(int c, int mask, locale_t_ l) { return c >= -1 && c <= 255 ? lc_of(l)->pctype[c] & mask : 0; }
EXPORT int __cdecl iswctype(WCHAR c, USHORT mask) { return wide_type(c, mask); }
EXPORT int __cdecl _iswctype_l(WCHAR c, USHORT mask, locale_t_ l) { (void)l; return wide_type(c, mask); }
EXPORT int __cdecl is_wctype(WCHAR c, USHORT mask) { return wide_type(c, mask); }
EXPORT int __cdecl isleadbyte(int c) { return ctype_of((BYTE)c, T_LEAD); }
EXPORT int __cdecl _isleadbyte_l(int c, locale_t_ l) { return lc_of(l)->pctype[(BYTE)c] & T_LEAD; }
EXPORT int __cdecl __isascii(int c) { return (unsigned)c < 128; }
EXPORT int __cdecl iswascii(WCHAR c) { return c < 128; }
EXPORT int __cdecl __toascii(int c) { return c & 127; }
EXPORT int __cdecl __iscsymf(int c) { return isalpha(c & 255) || c == '_'; }
EXPORT int __cdecl __iscsym(int c) { return isalnum(c & 255) || c == '_'; }
EXPORT int __cdecl __iswcsymf(WCHAR c) { return iswalpha(c) || c == '_'; }
EXPORT int __cdecl __iswcsym(WCHAR c) { return iswalnum(c) || c == '_'; }
EXPORT const USHORT *__cdecl __pctype_func(void) { return lc_now()->pctype; }
EXPORT const USHORT *__cdecl __pwctype_func(void) { return g_wtypes + 1; }
EXPORT USHORT __cdecl wctype(const char *name)
{
	static const struct { const char *name; USHORT mask; } t[] = {
		{ "alnum", T_ALNUM }, { "alpha", T_ALPHA }, { "blank", T_BLANK }, { "cntrl", T_CONTROL }, { "digit", T_DIGIT }, { "graph", GRAPH },
		{ "lower", T_LOWER }, { "print", PRINT }, { "punct", T_PUNCT }, { "space", T_SPACE }, { "upper", T_UPPER }, { "xdigit", T_HEX },
	};
	for (ULONG i = 0; i < COUNT(t); i++) if (!strcmp(name, t[i].name)) return t[i].mask;
	return 0;
}

WCHAR up_wide(struct lcdata *l, WCHAR c)
{
	if (!l->name[CAT_CTYPE] || c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
	return RtlUpcaseUnicodeChar(c);
}
WCHAR low_wide(struct lcdata *l, WCHAR c)
{
	if (!l->name[CAT_CTYPE] || c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
	return RtlDowncaseUnicodeChar(c);
}
EXPORT int __cdecl toupper(int c) { return (unsigned)c < 256 ? lc_now()->up[c] : c; }
EXPORT int __cdecl tolower(int c) { return (unsigned)c < 256 ? lc_now()->low[c] : c; }
EXPORT int __cdecl _toupper_l(int c, locale_t_ l) { return (unsigned)c < 256 ? lc_of(l)->up[c] : c; }
EXPORT int __cdecl _tolower_l(int c, locale_t_ l) { return (unsigned)c < 256 ? lc_of(l)->low[c] : c; }
EXPORT int __cdecl _toupper(int c) { return c - 'a' + 'A'; }
EXPORT int __cdecl _tolower(int c) { return c - 'A' + 'a'; }
EXPORT WCHAR __cdecl towupper(WCHAR c) { return up_wide(lc_now(), c); }
EXPORT WCHAR __cdecl towlower(WCHAR c) { return low_wide(lc_now(), c); }
EXPORT WCHAR __cdecl _towupper_l(WCHAR c, locale_t_ l) { return up_wide(lc_of(l), c); }
EXPORT WCHAR __cdecl _towlower_l(WCHAR c, locale_t_ l) { return low_wide(lc_of(l), c); }
EXPORT USHORT __cdecl wctrans(const char *s) { return !strcmp(s, "tolower") ? 1 : !strcmp(s, "toupper") ? 2 : 0; }
EXPORT WCHAR __cdecl towctrans(WCHAR c, USHORT how) { return how == 1 ? towlower(c) : how == 2 ? towupper(c) : c; }

/* ---- building a locale --------------------------------------------------------------------------- */

static char *to_text(const WCHAR *s, UINT cp)
{
	int n = WideCharToMultiByte(cp ? cp : CP_ACP, 0, s, -1, NULL, 0, NULL, NULL);
	char *d = malloc(n + 1);
	if (d) WideCharToMultiByte(cp ? cp : CP_ACP, 0, s, -1, d, n, NULL, NULL);
	return d;
}

static void info(const WCHAR *name, LCTYPE t, UINT cp, WCHAR **w, char **a)
{
	WCHAR b[80];
	*b = 0;
	if (name) GetLocaleInfoEx(name, t, b, COUNT(b));
	*w = wdup(b);
	*a = to_text(b, cp);
}
static char number(const WCHAR *name, LCTYPE t)
{
	DWORD v = 0;
	return GetLocaleInfoEx(name, t | LOCALE_RETURN_NUMBER, (WCHAR *)&v, 2) ? (char)v : CHAR_MAX;
}
/* "3;2;0" to bytes */
static char *grouping(const WCHAR *name, LCTYPE t)
{
	WCHAR b[16] = { 0 };
	char *d = calloc(1, 16);
	int n = 0;
	if (!d || !GetLocaleInfoEx(name, t, b, COUNT(b))) return d;
	for (WCHAR *p = b; *p; p++) if (*p >= '1' && *p <= '9') d[n++] = *p - '0';
	if (n && b[n * 2 - 1] != ';') d[n] = CHAR_MAX;          /* without a 0 at the end the last group does not repeat */
	return d;
}

static void conv_fill(struct lcdata *l)
{
	struct lconv_ *c = &l->conv;
	const WCHAR *num = l->name[CAT_NUMERIC], *mon = l->name[CAT_MONETARY];
	UINT cp = l->cp;
	static WCHAR dot[] = L".", none[] = L"";
	if (num) {
		info(num, LOCALE_SDECIMAL, cp, &c->w_decimal_point, &c->decimal_point);
		info(num, LOCALE_STHOUSAND, cp, &c->w_thousands_sep, &c->thousands_sep);
		c->grouping = grouping(num, LOCALE_SGROUPING);
	} else {
		c->decimal_point = ".";
		c->w_decimal_point = dot;
		c->thousands_sep = c->grouping = "";
		c->w_thousands_sep = none;
	}
	l->point = *c->w_decimal_point;
	if (!mon) {
		c->int_curr_symbol = c->currency_symbol = c->mon_decimal_point = c->mon_thousands_sep = c->mon_grouping = c->positive_sign = c->negative_sign = "";
		c->w_int_curr_symbol = c->w_currency_symbol = c->w_mon_decimal_point = c->w_mon_thousands_sep = c->w_positive_sign = c->w_negative_sign = none;
		memset(&c->int_frac_digits, CHAR_MAX, 8);
		return;
	}
	info(mon, LOCALE_SINTLSYMBOL, cp, &c->w_int_curr_symbol, &c->int_curr_symbol);
	info(mon, LOCALE_SCURRENCY, cp, &c->w_currency_symbol, &c->currency_symbol);
	info(mon, LOCALE_SMONDECIMALSEP, cp, &c->w_mon_decimal_point, &c->mon_decimal_point);
	info(mon, LOCALE_SMONTHOUSANDSEP, cp, &c->w_mon_thousands_sep, &c->mon_thousands_sep);
	info(mon, LOCALE_SPOSITIVESIGN, cp, &c->w_positive_sign, &c->positive_sign);
	info(mon, LOCALE_SNEGATIVESIGN, cp, &c->w_negative_sign, &c->negative_sign);
	c->mon_grouping = grouping(mon, LOCALE_SMONGROUPING);
	c->int_frac_digits = number(mon, LOCALE_IINTLCURRDIGITS);
	c->frac_digits = number(mon, LOCALE_ICURRDIGITS);
	c->p_cs_precedes = number(mon, LOCALE_IPOSSYMPRECEDES);
	c->p_sep_by_space = number(mon, LOCALE_IPOSSEPBYSPACE);
	c->n_cs_precedes = number(mon, LOCALE_INEGSYMPRECEDES);
	c->n_sep_by_space = number(mon, LOCALE_INEGSEPBYSPACE);
	c->p_sign_posn = number(mon, LOCALE_IPOSSIGNPOSN);
	c->n_sign_posn = number(mon, LOCALE_INEGSIGNPOSN);
}

/* types and case of the bytes of a code page */
static void bytes_fill(struct lcdata *l)
{
	CPINFO ci;
	l->pctype = l->types + 1;
	for (int c = 0; c < 256; c++) { l->up[c] = c >= 'a' && c <= 'z' ? c - 32 : c; l->low[c] = c >= 'A' && c <= 'Z' ? c + 32 : c; }
	for (int c = 0; c < 128; c++) l->types[c + 1] = g_wtypes[c + 1];
	l->mb_max = 1;
	if (!l->name[CAT_CTYPE]) return;
	if (GetCPInfo(l->cp, &ci)) l->mb_max = ci.MaxCharSize;
	if (l->cp == CP_UTF8) return;
	for (int i = 0; ci.LeadByte[i] && i < MAX_LEADBYTES; i += 2)
		for (int c = ci.LeadByte[i]; c <= ci.LeadByte[i + 1]; c++) { l->lead[c] = 1; l->types[c + 1] = T_LEAD; }
	for (int c = 128; c < 256; c++) {
		char b = c, r;
		WCHAR w, x;
		if (l->lead[c] || MultiByteToWideChar(l->cp, MB_ERR_INVALID_CHARS, &b, 1, &w, 1) != 1) continue;
		l->types[c + 1] = wide_type(w, 0x1ff);
		x = RtlUpcaseUnicodeChar(w);
		BOOL bad = FALSE;
		if (x != w && WideCharToMultiByte(l->cp, 0, &x, 1, &r, 1, NULL, &bad) == 1 && !bad) l->up[c] = r;
		x = RtlDowncaseUnicodeChar(w);
		if (x != w && WideCharToMultiByte(l->cp, 0, &x, 1, &r, 1, NULL, &bad) == 1 && !bad) l->low[c] = r;
	}
}

/* one category as setlocale was asked for it: the name of the locale (NULL = C), its text, its code page */
struct cat { WCHAR name[LOCALE_NAME_MAX_LENGTH], text[160]; BOOL c; UINT cp; };

/*
 * Locales are never freed: programs keep what setlocale(LC_ALL, NULL) gave
 * them and pass it in again later. The same choice gives the same one.
 */
static struct lcdata *g_all[64];
static int g_nall;

static BOOL same(const WCHAR *a, const WCHAR *b) { return a == b || (a && b && !wcscmp(a, b)); }

static struct lcdata *build(const struct cat *k)
{
	for (int i = 0; i < g_nall; i++) {
		struct lcdata *l = g_all[i];
		BOOL eq = l->cp == (k[CAT_CTYPE].c ? 0 : k[CAT_CTYPE].cp);
		for (int c = 1; c < CATS && eq; c++) eq = same(l->name[c], k[c].c ? NULL : k[c].name) && same(l->wtext[c], k[c].text);
		if (eq) return l;
	}
	struct lcdata *l = calloc(1, sizeof *l);
	if (!l) return NULL;
	for (int c = 1; c < CATS; c++) {
		l->name[c] = k[c].c ? NULL : wdup(k[c].name);
		l->wtext[c] = wdup(k[c].text);
		l->text[c] = to_text(k[c].text, CP_ACP);
	}
	/* LC_ALL: one text when they are all alike, otherwise the list that setlocale takes again */
	BOOL alike = TRUE;
	for (int c = 2; c < CATS; c++) if (wcscmp(k[c].text, k[1].text)) alike = FALSE;
	if (alike) l->wtext[0] = wdup(k[1].text);
	else {
		static const WCHAR *const names[CATS] = { NULL, L"LC_COLLATE=", L"LC_CTYPE=", L"LC_MONETARY=", L"LC_NUMERIC=", L"LC_TIME=" };
		WCHAR *t = calloc(CATS * 180, sizeof *t);
		if (!t) return NULL;
		for (int c = 1; c < CATS; c++) { if (c > 1) wcscat(t, L";"); wcscat(t, names[c]); wcscat(t, k[c].text); }
		l->wtext[0] = t;
	}
	l->text[0] = to_text(l->wtext[0], CP_ACP);
	l->cp = k[CAT_CTYPE].c ? 0 : k[CAT_CTYPE].cp;
	l->collate_cp = k[CAT_COLLATE].c ? 0 : k[CAT_COLLATE].cp;
	bytes_fill(l);
	conv_fill(l);
	if (g_nall < (int)COUNT(g_all)) g_all[g_nall++] = l;
	return l;
}

/* ---- what a name means ------------------------------------------------------------------------------ */

struct find { const WCHAR *lang, *land; WCHAR *out; };

static BOOL CALLBACK find_one(LPWSTR name, DWORD flags, LPARAM p)
{
	struct find *f = (struct find *)p;
	static const LCTYPE langs[] = { LOCALE_SENGLANGUAGE, LOCALE_SABBREVLANGNAME, LOCALE_SISO639LANGNAME }, lands[] = { LOCALE_SENGCOUNTRY, LOCALE_SABBREVCTRYNAME, LOCALE_SISO3166CTRYNAME };
	WCHAR b[100];
	BOOL ok = FALSE;
	(void)flags;
	for (int i = 0; i < 3 && !ok; i++) ok = GetLocaleInfoEx(name, langs[i], b, COUNT(b)) && !_wcsicmp(b, f->lang);
	if (!ok) return TRUE;
	if (f->land) {
		ok = FALSE;
		for (int i = 0; i < 3 && !ok; i++) ok = GetLocaleInfoEx(name, lands[i], b, COUNT(b)) && !_wcsicmp(b, f->land);
		if (!ok) return TRUE;
	} else if (!wcschr(name, '-')) {
		/* a language alone: the country people expect with it */
		if (!ResolveLocaleName(name, b, COUNT(b)) || !*b) return TRUE;
		wcscpy(f->out, b);
		return FALSE;
	}
	if (!wcschr(name, '-')) return TRUE;
	wcscpy(f->out, name);
	return FALSE;
}

static BOOL resolve(const WCHAR *s, struct cat *k)
{
	static const struct { const WCHAR *old, *name; } old[] = {
		{ L"american", L"en-US" }, { L"american english", L"en-US" }, { L"american-english", L"en-US" }, { L"english-american", L"en-US" }, { L"english-us", L"en-US" },
		{ L"english-usa", L"en-US" }, { L"us", L"en-US" }, { L"usa", L"en-US" }, { L"english-uk", L"en-GB" }, { L"uk", L"en-GB" }, { L"english-aus", L"en-AU" },
		{ L"english-can", L"en-CA" }, { L"german-austrian", L"de-AT" }, { L"german-swiss", L"de-CH" }, { L"swiss", L"de-CH" }, { L"french-canadian", L"fr-CA" },
		{ L"french-swiss", L"fr-CH" }, { L"spanish-mexican", L"es-MX" }, { L"portuguese-brazilian", L"pt-BR" }, { L"chinese-simplified", L"zh-CN" },
		{ L"chinese-traditional", L"zh-TW" }, { L"chinese", L"zh-CN" }, { L"norwegian", L"nb-NO" }, { L"norwegian-bokmal", L"nb-NO" },
	};
	WCHAR lang[100], *land = NULL, *page;
	memset(k, 0, sizeof *k);
	if (!wcscmp(s, L"C")) { k->c = TRUE; wcscpy(k->text, s); return TRUE; }
	if (wcslen(s) >= COUNT(lang)) return FALSE;
	wcscpy(lang, s);
	if ((page = wcsrchr(lang, '.'))) *page++ = 0;
	BOOL plain = FALSE;             /* the text stays as it was given: "tr-TR" */
	if (!*lang) { if (!GetUserDefaultLocaleName(k->name, COUNT(k->name))) return FALSE; }
	else {
		for (ULONG i = 0; i < COUNT(old); i++) if (!_wcsicmp(lang, old[i].old)) wcscpy(k->name, old[i].name);
		if (!*k->name && wcslen(lang) < LOCALE_NAME_MAX_LENGTH && wcschr(lang, '-') && IsValidLocaleName(lang)) { wcscpy(k->name, lang); plain = TRUE; }
		if (!*k->name) {
			if ((land = wcschr(lang, '_'))) *land++ = 0;
			struct find f = { lang, land, k->name };
			EnumSystemLocalesEx(find_one, LOCALE_ALL, (LPARAM)&f, NULL);
			plain = land && wcslen(lang) == 2 && wcslen(land) == 2;
			if (land) land[-1] = '_';
			if (!*k->name) return FALSE;
		}
	}
	/* the code page: a number, or by name; without one the one of the system or the language */
	DWORD cp = 0;
	if (page && *page >= '0' && *page <= '9') { for (; *page >= '0' && *page <= '9'; page++) cp = cp * 10 + (*page - '0'); if (*page) return FALSE; }
	else if (page && (!_wcsicmp(page, L"utf8") || !_wcsicmp(page, L"utf-8"))) cp = CP_UTF8;
	else if (page && !_wcsicmp(page, L"OCP")) GetLocaleInfoEx(k->name, LOCALE_IDEFAULTCODEPAGE | LOCALE_RETURN_NUMBER, (WCHAR *)&cp, 2);
	else if (page && _wcsicmp(page, L"ACP")) return FALSE;
	if (!cp && !*lang && !page) cp = GetACP();
	if (!cp) GetLocaleInfoEx(k->name, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, (WCHAR *)&cp, 2);
	if (!cp || cp == 1) cp = CP_UTF8;               /* a language without one */
	if (!IsValidCodePage(cp) || cp == CP_UTF7) return FALSE;
	k->cp = cp;
	if (plain) { wcscpy(k->text, s); return TRUE; }
	WCHAR a[80] = { 0 }, b[80] = { 0 }, num[8], *p = num + 7;
	GetLocaleInfoEx(k->name, LOCALE_SENGLANGUAGE, a, COUNT(a));
	GetLocaleInfoEx(k->name, LOCALE_SENGCOUNTRY, b, COUNT(b));
	a[60] = b[60] = 0;
	wcscpy(k->text, a);
	wcscat(k->text, L"_");
	wcscat(k->text, b);
	wcscat(k->text, L".");
	for (*p = 0; cp; cp /= 10) *--p = '0' + cp % 10;
	wcscat(k->text, k->cp == CP_UTF8 ? L"utf8" : p);
	return TRUE;
}

static void cats_of(const struct lcdata *l, struct cat *k)
{
	for (int c = 1; c < CATS; c++) {
		memset(&k[c], 0, sizeof k[c]);
		k[c].c = !l->name[c];
		if (l->name[c]) wcscpy(k[c].name, l->name[c]);
		wcscpy(k[c].text, l->wtext[c]);
		k[c].cp = c == CAT_COLLATE ? l->collate_cp : l->cp;
	}
}

/* the locale that `from` becomes when cat is set to s */
static struct lcdata *changed(const struct lcdata *from, int cat, const WCHAR *s)
{
	static const WCHAR *const names[CATS] = { NULL, L"LC_COLLATE=", L"LC_CTYPE=", L"LC_MONETARY=", L"LC_NUMERIC=", L"LC_TIME=" };
	struct cat *k = malloc(CATS * sizeof *k), one;
	struct lcdata *l = NULL;
	if (!k) return NULL;
	cats_of(from, k);
	if (cat == CAT_ALL && !wcsncmp(s, L"LC_", 3)) {
		WCHAR b[180];
		while (*s) {
			int c = 1;
			while (c < CATS && wcsncmp(s, names[c], wcslen(names[c]))) c++;
			if (c == CATS) goto out;
			s += wcslen(names[c]);
			SIZE_T n = 0;
			while (*s && *s != ';') { if (n >= COUNT(b) - 1) goto out; b[n++] = *s++; }
			b[n] = 0;
			if (*s) s++;
			if (!resolve(b, &one)) goto out;
			k[c] = one;
		}
	} else {
		if (!resolve(s, &one)) goto out;
		for (int c = 1; c < CATS; c++) if (cat == CAT_ALL || cat == c) k[c] = one;
	}
	l = build(k);
out:
	free(k);
	return l;
}

#ifdef MSVCRT
EXPORT const USHORT *_pctype;           /* of the global locale */
EXPORT int __mb_cur_max = 1;
EXPORT UINT __lc_codepage, __lc_collate_cp;
EXPORT LCID __lc_handle[CATS];
EXPORT int __setlc_active, __unguarded_readlc_active;
EXPORT const USHORT *_pwctype = g_wtypes + 1;
EXPORT USHORT _ctype[257];
EXPORT USHORT _wctype[257];
#endif
static LCID g_lcid[CATS];

static void global_set(struct lcdata *l)
{
	g_lc = l;
	if (l != &g_c_locale) g_lc_set = TRUE;
	for (int c = 1; c < CATS; c++) g_lcid[c] = l->name[c] ? LocaleNameToLCID(l->name[c], 0) : 0;
#ifdef MSVCRT
	_pctype = l->pctype;
	__mb_cur_max = l->mb_max;
	__lc_codepage = l->cp;
	__lc_collate_cp = l->collate_cp;
	memcpy(__lc_handle, g_lcid, sizeof g_lcid);
#endif
}

static struct lcdata *set(int cat, const WCHAR *s)
{
	NEED(cat >= 0 && cat < CATS, NULL);
	struct ptd *p = ptd();
	if (!s) return lc_now();
	lock(LOCK_LOCALE);
	struct lcdata *l = changed(p->lc_own && p->lc ? p->lc : g_lc, cat, s);
	if (l && p->lc_own) { p->lc = l; g_lc_set = TRUE; }
	else if (l) global_set(l);
	unlock(LOCK_LOCALE);
	return l;
}
EXPORT WCHAR *__cdecl _wsetlocale(int cat, const WCHAR *s) { struct lcdata *l = set(cat, s); return l ? l->wtext[cat] : NULL; }
EXPORT char *__cdecl setlocale(int cat, const char *s)
{
	WCHAR b[1200];
	int i = 0;
	for (; s && s[i] && i < (int)COUNT(b) - 1; i++) b[i] = (BYTE)s[i];
	b[i] = 0;
	/* names of countries may have letters outside of ASCII */
	if (s) for (int k = 0; k < i; k++) if (b[k] > 127) { MultiByteToWideChar(CP_ACP, 0, s, -1, b, COUNT(b)); break; }
	struct lcdata *l = set(cat, s ? b : NULL);
	return l ? l->text[cat] : NULL;
}

/* 1 a locale of its own, 2 the common one; what it was before */
EXPORT int __cdecl _configthreadlocale(int how)
{
	struct ptd *p = ptd();
	int old = p->lc_own ? 1 : 2;
	NEED(how >= -1 && how <= 2, -1);
	if (how == 1 && !p->lc_own) { p->lc_own = 1; p->lc = g_lc; }
	if (how == 2) { p->lc_own = 0; p->lc = NULL; }
	return old;
}
void locale_drop(struct lcdata *l) { (void)l; }

EXPORT struct lconv_ *__cdecl localeconv(void) { return &lc_now()->conv; }

static locale_t_ object(struct lcdata *l)
{
	locale_t_ o = l ? calloc(1, sizeof *o) : NULL;
	if (o) { o->lc = l; o->mb = l->lead; }
	return o;
}
EXPORT locale_t_ __cdecl _wcreate_locale(int cat, const WCHAR *s)
{
	if (cat < 0 || cat >= CATS || !s) return NULL;
	lock(LOCK_LOCALE);
	struct lcdata *l = changed(&g_c_locale, cat, s);
	unlock(LOCK_LOCALE);
	return object(l);
}
EXPORT locale_t_ __cdecl _create_locale(int cat, const char *s) { if (!s) return NULL; WTMP(w, s); return _wcreate_locale(cat, w.s); }
EXPORT locale_t_ __cdecl _get_current_locale(void) { return object(lc_now()); }
EXPORT void __cdecl _free_locale(locale_t_ l) { free(l); }

EXPORT UINT __cdecl ___lc_codepage_func(void) { return lc_now()->cp; }
EXPORT UINT __cdecl ___lc_collate_cp_func(void) { return lc_now()->collate_cp; }
EXPORT int __cdecl ___mb_cur_max_func(void) { return lc_now()->mb_max; }
EXPORT int __cdecl ___mb_cur_max_l_func(locale_t_ l) { return lc_of(l)->mb_max; }
EXPORT LCID *__cdecl ___lc_handle_func(void) { return g_lcid; }
EXPORT WCHAR **__cdecl ___lc_locale_name_func(void) { return lc_now()->name; }

/* ---- multibyte characters ----------------------------------------------------------------------------------- */

/* a character of UTF-8: bytes used, -1 bad, -2 cut off */
static int utf8(ULONG *out, const char *s, SIZE_T n)
{
	BYTE c = *s;
	int len = c < 0x80 ? 1 : c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c < 0xf5 ? 4 : 0;
	ULONG v = len == 1 ? c : c & (0x7f >> len);
	if (!len) return -1;
	for (int i = 1; i < len; i++) {
		if ((SIZE_T)i >= n) return -2;
		BYTE t = s[i];
		if ((t & 0xc0) != 0x80) return -1;
		v = v << 6 | (t & 63);
	}
	if ((len == 3 && (v < 0x800 || (v >> 11) == 0x1b)) || (len == 4 && (v < 0x10000 || v > 0x10ffff))) return -1;
	*out = v;
	return len;
}

int mb_to_wide(struct lcdata *l, WCHAR *w, const char *s, SIZE_T n)
{
	BYTE c = *s;
	if (!n) return -2;
	if (c < 128 || !l->name[CAT_CTYPE]) { *w = c; return c != 0; }
	if (l->cp == CP_UTF8) {
		ULONG v;
		int r = utf8(&v, s, n);
		if (r > 0) *w = v < 0x10000 ? v : 0xfffd;       /* no single WCHAR holds it */
		return r;
	}
	int len = l->lead[c] ? 2 : 1;
	if ((SIZE_T)len > n) return -2;
	return MultiByteToWideChar(l->cp, MB_ERR_INVALID_CHARS, s, len, w, 1) == 1 ? len : -1;
}

int wide_to_mb(struct lcdata *l, char *b, WCHAR w)
{
	if (w < 128) { *b = (char)w; return 1; }
	if (!l->name[CAT_CTYPE]) { if (w > 255) return -1; *b = (char)w; return 1; }
	if (l->cp == CP_UTF8) {
		if (w < 0x800) { b[0] = 0xc0 | w >> 6; b[1] = 0x80 | (w & 63); return 2; }
		if ((w & 0xf800) == 0xd800) return -1;
		b[0] = 0xe0 | w >> 12;
		b[1] = 0x80 | (w >> 6 & 63);
		b[2] = 0x80 | (w & 63);
		return 3;
	}
	BOOL bad = FALSE;
	int n = WideCharToMultiByte(l->cp, WC_NO_BEST_FIT_CHARS, &w, 1, b, 4, NULL, &bad);
	return bad || !n ? -1 : n;
}

static int one_wide(struct lcdata *l, WCHAR *w, const char *s, SIZE_T n)
{
	WCHAR t = 0;
	if (!s || !n) return 0;
	int r = mb_to_wide(l, &t, s, n);
	if (w) *w = t;
	return r < 0 ? fail(EILSEQ) : r;
}
EXPORT int __cdecl mbtowc(WCHAR *w, const char *s, SIZE_T n) { return one_wide(lc_now(), w, s, n); }
EXPORT int __cdecl _mbtowc_l(WCHAR *w, const char *s, SIZE_T n, locale_t_ l) { return one_wide(lc_of(l), w, s, n); }
EXPORT int __cdecl mblen(const char *s, SIZE_T n) { return one_wide(lc_now(), NULL, s, n); }
EXPORT int __cdecl _mblen_l(const char *s, SIZE_T n, locale_t_ l) { return one_wide(lc_of(l), NULL, s, n); }

static int one_mb(struct lcdata *l, char *b, WCHAR w) { if (!b) return 0; int r = wide_to_mb(l, b, w); return r < 0 ? fail(EILSEQ) : r; }
EXPORT int __cdecl wctomb(char *b, WCHAR w) { return one_mb(lc_now(), b, w); }
EXPORT int __cdecl _wctomb_l(char *b, WCHAR w, locale_t_ l) { return one_mb(lc_of(l), b, w); }
static int one_mb_s(struct lcdata *l, int *n, char *b, SIZE_T max, WCHAR w)
{
	char t[5];
	if (!b && max) { if (n) *n = 0; return 0; }
	if (n) *n = -1;
	int r = wide_to_mb(l, t, w);
	if (r < 0) return errno = EILSEQ;
	if ((SIZE_T)r > max && b) { errno = ERANGE; bad_param(); return ERANGE; }
	if (b) memcpy(b, t, r);
	if (n) *n = r;
	return 0;
}
EXPORT int __cdecl wctomb_s(int *n, char *b, SIZE_T max, WCHAR w) { return one_mb_s(lc_now(), n, b, max, w); }
EXPORT int __cdecl _wctomb_s_l(int *n, char *b, SIZE_T max, WCHAR w, locale_t_ l) { return one_mb_s(lc_of(l), n, b, max, w); }
EXPORT WCHAR __cdecl btowc(int c) { WCHAR w; char b = c; return c == EOF_ || mb_to_wide(lc_now(), &w, &b, 1) < 0 ? WEOF_ : w; }
EXPORT int __cdecl wctob(WCHAR w) { char b[5]; return w == WEOF_ || wide_to_mb(lc_now(), b, w) != 1 ? EOF_ : (BYTE)*b; }

/* a string; d NULL counts. Without the final 0; -1 for a bad character. *used: what of s was taken, NULL when all of it was */
static SIZE_T many_wide(struct lcdata *l, WCHAR *d, SIZE_T max, const char *s, const char **used)
{
	SIZE_T n = 0;
	for (;;) {
		WCHAR w = 0;
		ULONG v;
		if (d && n >= max) break;
		int r;
		if (l->cp == CP_UTF8 && (BYTE)*s >= 0xf0 && l->name[CAT_CTYPE] && (r = utf8(&v, s, 4)) == 4) {
			if (d && n + 2 > max) break;
			v -= 0x10000;
			if (d) { d[n] = 0xd800 | v >> 10; d[n + 1] = 0xdc00 | (v & 0x3ff); }
			n += 2;
			s += 4;
			continue;
		}
		r = mb_to_wide(l, &w, s, 4);
		if (r < 0) { errno = EILSEQ; if (used) *used = s; return (SIZE_T)-1; }
		if (d) d[n] = w;
		if (!r) { if (used) *used = NULL; return n; }
		n++;
		s += r;
	}
	if (used) *used = s;
	return n;
}
static SIZE_T many_mb(struct lcdata *l, char *d, SIZE_T max, const WCHAR *s, const WCHAR **used)
{
	SIZE_T n = 0;
	for (;;) {
		char b[5];
		int r, k = 1;
		if (l->cp == CP_UTF8 && l->name[CAT_CTYPE] && (*s & 0xfc00) == 0xd800 && (s[1] & 0xfc00) == 0xdc00) {
			ULONG v = 0x10000 + ((ULONG)(*s & 0x3ff) << 10) + (s[1] & 0x3ff);
			b[0] = 0xf0 | v >> 18;
			b[1] = 0x80 | (v >> 12 & 63);
			b[2] = 0x80 | (v >> 6 & 63);
			b[3] = 0x80 | (v & 63);
			r = 4;
			k = 2;
		} else r = wide_to_mb(l, b, *s);
		if (r < 0) { errno = EILSEQ; if (used) *used = s; return (SIZE_T)-1; }
		if (d && n + r > max) break;
		if (d) memcpy(d + n, b, r);
		if (!*s) { if (used) *used = NULL; return n; }
		n += r;
		s += k;
	}
	if (used) *used = s;
	return n;
}
EXPORT SIZE_T __cdecl mbstowcs(WCHAR *d, const char *s, SIZE_T n) { NEED(s, (SIZE_T)-1); return many_wide(lc_now(), d, n, s, NULL); }
EXPORT SIZE_T __cdecl _mbstowcs_l(WCHAR *d, const char *s, SIZE_T n, locale_t_ l) { NEED(s, (SIZE_T)-1); return many_wide(lc_of(l), d, n, s, NULL); }
EXPORT SIZE_T __cdecl wcstombs(char *d, const WCHAR *s, SIZE_T n) { NEED(s, (SIZE_T)-1); return many_mb(lc_now(), d, n, s, NULL); }
EXPORT SIZE_T __cdecl _wcstombs_l(char *d, const WCHAR *s, SIZE_T n, locale_t_ l) { NEED(s, (SIZE_T)-1); return many_mb(lc_of(l), d, n, s, NULL); }

/* n: at most so many characters, TRUNCATE_ as many as fit; *done counts the final 0 */
static int to_wide_s(struct lcdata *l, SIZE_T *done, WCHAR *d, SIZE_T max, const char *s, SIZE_T n)
{
	NEED((d && max) || (!d && !max), EINVAL);
	if (done) *done = 0;
	if (d) *d = 0;
	NEED(s, EINVAL);
	SIZE_T want = d ? (n < max ? n : max) : 0, k = many_wide(l, d, want, s, NULL);
	if (k == (SIZE_T)-1) { if (d) *d = 0; return errno; }
	if (d && k == max) {
		if (n != TRUNCATE_) { *d = 0; errno = ERANGE; bad_param(); return ERANGE; }
		d[max - 1] = 0;
		if (done) *done = max;
		return 80;
	}
	if (d) d[k] = 0;
	if (done) *done = k + 1;
	return 0;
}
static int to_mb_s(struct lcdata *l, SIZE_T *done, char *d, SIZE_T max, const WCHAR *s, SIZE_T n)
{
	const WCHAR *rest;
	NEED((d && max) || (!d && !max), EINVAL);
	if (done) *done = 0;
	if (d) *d = 0;
	NEED(s, EINVAL);
	SIZE_T want = d ? (n < max ? n : max) : 0, k = many_mb(l, d, want, s, &rest);
	if (k == (SIZE_T)-1) { if (d) *d = 0; return errno; }
	if (d && (k == max || (rest && want == max))) {
		if (n != TRUNCATE_) { *d = 0; errno = ERANGE; bad_param(); return ERANGE; }
		while (k >= max) { do k--; while (k && l->cp == CP_UTF8 && (d[k] & 0xc0) == 0x80); }
		d[k] = 0;
		if (done) *done = k + 1;
		return 80;
	}
	if (d) d[k] = 0;
	if (done) *done = k + 1;
	return 0;
}
EXPORT int __cdecl mbstowcs_s(SIZE_T *done, WCHAR *d, SIZE_T max, const char *s, SIZE_T n) { return to_wide_s(lc_now(), done, d, max, s, n); }
EXPORT int __cdecl _mbstowcs_s_l(SIZE_T *done, WCHAR *d, SIZE_T max, const char *s, SIZE_T n, locale_t_ l) { return to_wide_s(lc_of(l), done, d, max, s, n); }
EXPORT int __cdecl wcstombs_s(SIZE_T *done, char *d, SIZE_T max, const WCHAR *s, SIZE_T n) { return to_mb_s(lc_now(), done, d, max, s, n); }
EXPORT int __cdecl _wcstombs_s_l(SIZE_T *done, char *d, SIZE_T max, const WCHAR *s, SIZE_T n, locale_t_ l) { return to_mb_s(lc_of(l), done, d, max, s, n); }

/* the restartable ones: bytes of an unfinished character lie in the state */
struct mbstate { char b[4]; USHORT n, unused; };

EXPORT SIZE_T __cdecl mbrtowc(WCHAR *w, const char *s, SIZE_T n, struct mbstate *st)
{
	WCHAR t = 0;
	if (!st) st = (struct mbstate *)ptd()->mbstate;
	if (!s) { st->n = 0; return 0; }
	if (!n) return (SIZE_T)-2;
	char b[5];
	int have = st->n > 3 ? 0 : st->n, k = have;
	memcpy(b, st->b, have);
	for (SIZE_T i = 0; i < n && k < 4; i++) b[k++] = s[i];
	int r = mb_to_wide(lc_now(), &t, b, k);
	if (r == -2) { memcpy(st->b, b, k); st->n = k; return (SIZE_T)-2; }
	st->n = 0;
	if (r < 0) { errno = EILSEQ; return (SIZE_T)-1; }
	if (w) *w = t;
	return r ? (SIZE_T)(r - have) : 0;
}
EXPORT SIZE_T __cdecl mbrlen(const char *s, SIZE_T n, struct mbstate *st) { return mbrtowc(NULL, s, n, st); }
EXPORT int __cdecl mbsinit(const struct mbstate *st) { return !st || !st->n; }
EXPORT SIZE_T __cdecl wcrtomb(char *b, WCHAR w, struct mbstate *st)
{
	char t[5];
	(void)st;
	int r = b ? wide_to_mb(lc_now(), t, w) : 1;
	if (r < 0) { errno = EILSEQ; return (SIZE_T)-1; }
	if (b) memcpy(b, t, r);
	return r;
}
EXPORT int __cdecl wcrtomb_s(SIZE_T *n, char *b, SIZE_T max, WCHAR w, struct mbstate *st) { int r, e = one_mb_s(lc_now(), &r, b, max, w); (void)st; if (n) *n = r; return e; }
EXPORT SIZE_T __cdecl mbsrtowcs(WCHAR *d, const char **s, SIZE_T n, struct mbstate *st) { (void)st; NEED(s && *s, (SIZE_T)-1); return many_wide(lc_now(), d, n, *s, d ? s : NULL); }
EXPORT SIZE_T __cdecl wcsrtombs(char *d, const WCHAR **s, SIZE_T n, struct mbstate *st) { (void)st; NEED(s && *s, (SIZE_T)-1); return many_mb(lc_now(), d, n, *s, d ? s : NULL); }
EXPORT int __cdecl mbsrtowcs_s(SIZE_T *done, WCHAR *d, SIZE_T max, const char **s, SIZE_T n, struct mbstate *st) { (void)st; NEED(s, EINVAL); int e = to_wide_s(lc_now(), done, d, max, *s, n); if (!e && d) *s = NULL; return e; }
EXPORT int __cdecl wcsrtombs_s(SIZE_T *done, char *d, SIZE_T max, const WCHAR **s, SIZE_T n, struct mbstate *st) { (void)st; NEED(s, EINVAL); int e = to_mb_s(lc_now(), done, d, max, *s, n); if (!e && d) *s = NULL; return e; }

/* these are UTF-8 whatever the locale says */
EXPORT SIZE_T __cdecl mbrtoc32(ULONG *c, const char *s, SIZE_T n, struct mbstate *st)
{
	ULONG v = 0;
	char b[5];
	if (!st) st = (struct mbstate *)ptd()->mbstate;
	if (!s) { st->n = 0; return 0; }
	if (!n) return (SIZE_T)-2;
	int have = st->n > 3 ? 0 : st->n, k = have;
	memcpy(b, st->b, have);
	for (SIZE_T i = 0; i < n && k < 4; i++) b[k++] = s[i];
	int r = utf8(&v, b, k);
	if (r == -2) { memcpy(st->b, b, k); st->n = k; return (SIZE_T)-2; }
	st->n = 0;
	if (r < 0) { errno = EILSEQ; return (SIZE_T)-1; }
	if (c) *c = v;
	return v ? (SIZE_T)(r - have) : 0;
}
EXPORT SIZE_T __cdecl mbrtoc16(WCHAR *c, const char *s, SIZE_T n, struct mbstate *st)
{
	ULONG v = 0;
	if (!st) st = (struct mbstate *)ptd()->mbstate;
	if (st->n == 0xffff) { if (c) memcpy(c, st->b, 2); st->n = 0; return (SIZE_T)-3; }        /* second half of a pair */
	SIZE_T r = mbrtoc32(&v, s, n, st);
	if (r >= (SIZE_T)-3) return r;
	if (v >= 0x10000) {
		WCHAR low = 0xdc00 | (v & 0x3ff);
		v = 0xd800 | (v - 0x10000) >> 10;
		memcpy(st->b, &low, 2);
		st->n = 0xffff;
	}
	if (c) *c = (WCHAR)v;
	return r;
}
EXPORT SIZE_T __cdecl c32rtomb(char *b, ULONG c, struct mbstate *st)
{
	(void)st;
	if (!b || !c) { if (b) *b = 0; return 1; }
	if (c > 0x10ffff || (c >> 11) == 0x1b) { errno = EILSEQ; return (SIZE_T)-1; }
	if (c < 0x80) { *b = (char)c; return 1; }
	int n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
	for (int i = n - 1; i; i--, c >>= 6) b[i] = 0x80 | (c & 63);
	*b = (char)((0xf00 >> n) | c);
	return n;
}
EXPORT SIZE_T __cdecl c16rtomb(char *b, WCHAR c, struct mbstate *st)
{
	if (!st) st = (struct mbstate *)ptd()->mbstate;
	if (!b) { st->n = 0; return 1; }
	if ((c & 0xfc00) == 0xd800) { memcpy(st->b, &c, 2); st->n = 0xffff; return 0; }
	if ((c & 0xfc00) == 0xdc00) {
		WCHAR high;
		if (st->n != 0xffff) { errno = EILSEQ; return (SIZE_T)-1; }
		memcpy(&high, st->b, 2);
		st->n = 0;
		return c32rtomb(b, 0x10000 + ((ULONG)(high & 0x3ff) << 10) + (c & 0x3ff), NULL);
	}
	st->n = 0;
	return c32rtomb(b, c, NULL);
}

static SIZE_T mb_count(struct lcdata *l, const char *s, SIZE_T max)
{
	SIZE_T n = 0;
	for (SIZE_T i = 0; i < max && s[i]; n++) {
		WCHAR w;
		int r = mb_to_wide(l, &w, s + i, max - i < 4 ? max - i : 4);
		if (r < 0) { errno = EILSEQ; return (SIZE_T)-1; }
		i += r;
	}
	return n;
}
EXPORT SIZE_T __cdecl _mbstrlen(const char *s) { return mb_count(lc_now(), s, ~(SIZE_T)0); }
EXPORT SIZE_T __cdecl _mbstrlen_l(const char *s, locale_t_ l) { return mb_count(lc_of(l), s, ~(SIZE_T)0); }
EXPORT SIZE_T __cdecl _mbstrnlen(const char *s, SIZE_T n) { return mb_count(lc_now(), s, n); }
EXPORT SIZE_T __cdecl _mbstrnlen_l(const char *s, SIZE_T n, locale_t_ l) { return mb_count(lc_of(l), s, n); }

/* ---- comparing by language -------------------------------------------------------------------------------- */

static int collate_wide(struct lcdata *l, const WCHAR *a, const WCHAR *b, SIZE_T n, DWORD flags)
{
	const WCHAR *name = l->name[CAT_COLLATE];
	if (!name) return flags ? _wcsnicmp(a, b, n) : n == ~(SIZE_T)0 ? wcscmp(a, b) : wcsncmp(a, b, n);
	int x = n == ~(SIZE_T)0 ? -1 : (int)wcsnlen(a, n), y = n == ~(SIZE_T)0 ? -1 : (int)wcsnlen(b, n);
	int r = CompareStringEx(name, flags | SORT_STRINGSORT, a, x, b, y, NULL, NULL, 0);
	if (!r) { errno = EINVAL; return MAXLONG; }
	return r - CSTR_EQUAL;
}
static int collate(struct lcdata *l, const char *a, const char *b, SIZE_T n, DWORD flags)
{
	if (!l->name[CAT_COLLATE]) return flags ? _strnicmp(a, b, n) : n == ~(SIZE_T)0 ? strcmp(a, b) : strncmp(a, b, n);
	WCHAR ab[256], bb[256], *x = ab, *y = bb;
	int na = n == ~(SIZE_T)0 ? (int)strlen(a) : (int)strnlen(a, n), nb = n == ~(SIZE_T)0 ? (int)strlen(b) : (int)strnlen(b, n), r = MAXLONG;
	if (na >= 256) x = malloc((na + 1) * 2);
	if (nb >= 256) y = malloc((nb + 1) * 2);
	if (x && y) {
		x[MultiByteToWideChar(l->collate_cp, 0, a, na, x, na)] = 0;
		y[MultiByteToWideChar(l->collate_cp, 0, b, nb, y, nb)] = 0;
		r = collate_wide(l, x, y, ~(SIZE_T)0, flags);
	}
	if (x != ab) free(x);
	if (y != bb) free(y);
	return r;
}
#define CMP(name, C, PARAMS, args, PARAMS_L, fn, n, flags) \
	EXPORT int __cdecl name PARAMS { NEED(a && b, MAXLONG); return fn(lc_now(), a, b, n, flags); } \
	EXPORT int __cdecl args PARAMS_L { NEED(a && b, MAXLONG); return fn(lc_of(l), a, b, n, flags); }
#define ALL ~(SIZE_T)0
CMP(strcoll, char, (const char *a, const char *b), _strcoll_l, (const char *a, const char *b, locale_t_ l), collate, ALL, 0)
CMP(_stricoll, char, (const char *a, const char *b), _stricoll_l, (const char *a, const char *b, locale_t_ l), collate, ALL, NORM_IGNORECASE)
CMP(_strncoll, char, (const char *a, const char *b, SIZE_T n), _strncoll_l, (const char *a, const char *b, SIZE_T n, locale_t_ l), collate, n, 0)
CMP(_strnicoll, char, (const char *a, const char *b, SIZE_T n), _strnicoll_l, (const char *a, const char *b, SIZE_T n, locale_t_ l), collate, n, NORM_IGNORECASE)
CMP(wcscoll, WCHAR, (const WCHAR *a, const WCHAR *b), _wcscoll_l, (const WCHAR *a, const WCHAR *b, locale_t_ l), collate_wide, ALL, 0)
CMP(_wcsicoll, WCHAR, (const WCHAR *a, const WCHAR *b), _wcsicoll_l, (const WCHAR *a, const WCHAR *b, locale_t_ l), collate_wide, ALL, NORM_IGNORECASE)
CMP(_wcsncoll, WCHAR, (const WCHAR *a, const WCHAR *b, SIZE_T n), _wcsncoll_l, (const WCHAR *a, const WCHAR *b, SIZE_T n, locale_t_ l), collate_wide, n, 0)
CMP(_wcsnicoll, WCHAR, (const WCHAR *a, const WCHAR *b, SIZE_T n), _wcsnicoll_l, (const WCHAR *a, const WCHAR *b, SIZE_T n, locale_t_ l), collate_wide, n, NORM_IGNORECASE)

static SIZE_T xfrm(struct lcdata *l, char *d, const char *s, SIZE_T n)
{
	NEED(s && n <= INT_MAX && (d || !n), INT_MAX);
	if (!l->name[CAT_COLLATE]) { if (n) strncpy(d, s, n); return strlen(s); }
	WTMP(w, s);
	int k = w.s ? LCMapStringEx(l->name[CAT_COLLATE], LCMAP_SORTKEY, w.s, -1, NULL, 0, NULL, NULL, 0) : 0;
	if (!k) { errno = EILSEQ; return INT_MAX; }
	if ((SIZE_T)k <= n) LCMapStringEx(l->name[CAT_COLLATE], LCMAP_SORTKEY, w.s, -1, (WCHAR *)d, (int)n, NULL, NULL, 0);
	else if (n) { *d = 0; errno = ERANGE; }
	return k - 1;
}
static SIZE_T xfrm_wide(struct lcdata *l, WCHAR *d, const WCHAR *s, SIZE_T n)
{
	NEED(s && n <= INT_MAX && (d || !n), INT_MAX);
	if (!l->name[CAT_COLLATE]) { SIZE_T k = wcslen(s); if (n > k) wcscpy(d, s); else if (n) { memcpy(d, s, (n - 1) * 2); d[n - 1] = 0; } return k; }
	int k = LCMapStringEx(l->name[CAT_COLLATE], LCMAP_SORTKEY, s, -1, NULL, 0, NULL, NULL, 0);
	BYTE *b = k ? malloc(k) : NULL;
	if (!b) { errno = EILSEQ; return INT_MAX; }
	LCMapStringEx(l->name[CAT_COLLATE], LCMAP_SORTKEY, s, -1, (WCHAR *)b, k, NULL, NULL, 0);
	/* a byte in each character: wcscmp then compares like memcmp */
	if ((SIZE_T)k <= n) for (int i = 0; i < k; i++) d[i] = b[i];
	else if (n) { *d = 0; errno = ERANGE; }
	free(b);
	return k - 1;
}
EXPORT SIZE_T __cdecl strxfrm(char *d, const char *s, SIZE_T n) { return xfrm(lc_now(), d, s, n); }
EXPORT SIZE_T __cdecl _strxfrm_l(char *d, const char *s, SIZE_T n, locale_t_ l) { return xfrm(lc_of(l), d, s, n); }
EXPORT SIZE_T __cdecl wcsxfrm(WCHAR *d, const WCHAR *s, SIZE_T n) { return xfrm_wide(lc_now(), d, s, n); }
EXPORT SIZE_T __cdecl _wcsxfrm_l(WCHAR *d, const WCHAR *s, SIZE_T n, locale_t_ l) { return xfrm_wide(lc_of(l), d, s, n); }

/* ---- what the C++ library of the old runtime asks for --------------------------------------------------------- */

#ifdef MSVCRT
EXPORT int __cdecl __crtCompareStringW(LCID id, DWORD flags, const WCHAR *a, int n, const WCHAR *b, int m) { return CompareStringW(id, flags, a, n, b, m); }
EXPORT int __cdecl __crtLCMapStringW(LCID id, DWORD flags, const WCHAR *s, int n, WCHAR *d, int m) { return LCMapStringW(id, flags, s, n, d, m); }
EXPORT int __cdecl __crtGetLocaleInfoW(LCID id, LCTYPE t, WCHAR *d, int n) { return GetLocaleInfoW(id, t, d, n); }
EXPORT int __cdecl __crtGetStringTypeW(DWORD what, const WCHAR *s, int n, WORD *t) { return GetStringTypeW(what, s, n, t); }
EXPORT int __cdecl ___setlc_active_func(void) { return 0; }
EXPORT int *__cdecl ___unguarded_readlc_active_add_func(void) { return &__unguarded_readlc_active; }
#endif

void locale_init(void)
{
	WCHAR all[256];
	static WCHAR c[] = L"C";
	for (int i = 0; i < 256; i++) all[i] = i;
	GetStringTypeW(CT_CTYPE1, all, 256, g_wtypes + 1);
	for (int i = 1; i < 257; i++) g_wtypes[i] &= 0x1ff;
	g_wtypes['\t' + 1] &= ~T_BLANK;
	for (int i = 0; i < CATS; i++) { g_c_locale.text[i] = "C"; g_c_locale.wtext[i] = c; }
	bytes_fill(&g_c_locale);
	conv_fill(&g_c_locale);
	g_all[g_nall++] = &g_c_locale;
	global_set(&g_c_locale);
#ifdef MSVCRT
	memcpy(_ctype, g_c_locale.types, sizeof _ctype);
	memcpy(_wctype, g_wtypes, sizeof _wctype);
#endif
}

/* for the C++ runtime: several calls about the locale as one */
EXPORT void __cdecl _lock_locales(void) { lock(LOCK_LOCALE); }
EXPORT void __cdecl _unlock_locales(void) { unlock(LOCK_LOCALE); }
EXPORT SIZE_T __cdecl __strncnt(const char *s, SIZE_T n) { return strnlen(s, n); }
