/* SPDX-License-Identifier: EUPL-1.2 */
/* locale.c: languages and countries, dates, times, numbers and money as text */
#include "k32.h"
#include "locales.h"

#define TEXT_OF(l, f) (locale_pool + (l)->s[f])

/* ---- finding one ------------------------------------------------------------------------------- */

static const struct locale *by_name(const WCHAR *w)
{
	char n[LOCALE_NAME_MAX_LENGTH];
	int i = 0, lo = 0, hi = COUNT(locales) - 1;
	for (; w[i] && i < LOCALE_NAME_MAX_LENGTH - 1; i++) { if (w[i] > 127) return NULL; n[i] = w[i] == '_' ? '-' : w[i]; }
	n[i] = 0;
	while (lo <= hi) {
		int m = (lo + hi) / 2, r = _stricmp(n, TEXT_OF(&locales[m], L_NAME));
		if (!r) return &locales[m];
		if (r > 0) lo = m + 1; else hi = m - 1;
	}
	return NULL;
}
static const struct locale *by_id(LCID id)
{
	for (SIZE_T i = 0; i < COUNT(locales); i++) if (locales[i].lcid == LANGIDFROMLCID(id)) return &locales[i];
	return NULL;
}

/* the country a language is taken for when only the language is named: the first of its list with sublanguage 1 */
static const struct locale *specific(const struct locale *l)
{
	if (!l || !l->neutral) return l;
	const char *lang = TEXT_OF(l, L_LANG2), *land = TEXT_OF(l, L_LAND2);
	for (SIZE_T i = 0; i < COUNT(locales); i++) if (!locales[i].neutral && !strcmp(TEXT_OF(&locales[i], L_LANG2), lang) && !strcmp(TEXT_OF(&locales[i], L_LAND2), land)) return &locales[i];
	return l;
}

static const struct locale *user_locale(void)
{
	static const struct locale *u;
	if (!u) { const struct locale *l = by_id(RtxUserLang()); u = l ? specific(l) : by_id(0x409); }
	return u;
}

/* numbers and names, with the special ones; NULL = unknown */
static const struct locale *find_id(LCID id)
{
	switch (LANGIDFROMLCID(id)) {
	case 0: case 0x0400: case 0x0c00: case 0x1000: case 0x1400: return user_locale();
	case 0x0800: return user_locale();
	case 0x007f: return by_id(0x409);       /* the invariant one looks like US English, see get() */
	}
	return by_id(id);
}
static const struct locale *find_name(const WCHAR *n)
{
	if (!n) return user_locale();
	if (!*n) return by_id(0x409);
	if (!_wcsicmp(n, L"!x-sys-default-locale")) return user_locale();
	const struct locale *l = by_name(n);
	if (l) return l;
	/* "de-DE_phoneb": a sort order behind the name */
	WCHAR b[LOCALE_NAME_MAX_LENGTH];
	lstrcpynW(b, n, COUNT(b));
	WCHAR *p = wcschr(b, '_');
	if (p) { *p = 0; return by_name(b); }
	return NULL;
}

static LCID thread_lcid(void) { LCID l = rx_teb()->CurrentLocale; return l ? l : user_locale()->lcid; }
LCID lcid_fix(LCID l) { const struct locale *f = find_id(l); return f ? f->lcid : 0; }

/* the name for CompareString and friends: only the language matters there. Kept per locale. */
const WCHAR *lang_of(LCID id)
{
	static WCHAR names[COUNT(locales)][12];
	if (LANGIDFROMLCID(id) == 0x7f) return L"";
	const struct locale *l = find_id(id);
	if (!l) return L"";
	WCHAR *w = names[l - locales];
	if (!w[0]) { const char *s = TEXT_OF(l, L_NAME); int i = 0; for (; s[i] && i < 11; i++) w[i] = s[i]; }
	return w;
}

/* ---- the user's choice ------------------------------------------------------------------------------ */

EXPORT LCID WINAPI GetUserDefaultLCID(void) { return user_locale()->lcid; }
EXPORT LCID WINAPI GetSystemDefaultLCID(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI GetUserDefaultLangID(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI GetSystemDefaultLangID(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI GetUserDefaultUILanguage(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI GetSystemDefaultUILanguage(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI GetThreadUILanguage(void) { return user_locale()->lcid; }
EXPORT LANGID WINAPI SetThreadUILanguage(LANGID l) { return l ? l : user_locale()->lcid; }
EXPORT LCID WINAPI GetThreadLocale(void) { return thread_lcid(); }
EXPORT WINBOOL WINAPI SetThreadLocale(LCID l) { const struct locale *f = find_id(l); if (!f) return fail(ERROR_INVALID_PARAMETER); rx_teb()->CurrentLocale = f->lcid; return TRUE; }
EXPORT LCID WINAPI ConvertDefaultLocale(LCID l) { const struct locale *f = specific(find_id(l)); return f ? f->lcid : l; }
EXPORT WINBOOL WINAPI IsValidLocale(LCID l, DWORD flags) { (void)flags; return find_id(l) != NULL; }
EXPORT WINBOOL WINAPI IsValidLocaleName(LPCWSTR n) { return n && (!*n || by_name(n)); }

static int give_ascii(const char *s, WCHAR *out, int max)
{
	int n = strlen(s) + 1;
	if (!max) return n;
	if (max < n || !out) return fail(ERROR_INSUFFICIENT_BUFFER);
	for (int i = 0; i < n; i++) out[i] = s[i];
	return n;
}
EXPORT int WINAPI GetUserDefaultLocaleName(LPWSTR out, int max) { return give_ascii(TEXT_OF(user_locale(), L_NAME), out, max); }
EXPORT int WINAPI GetSystemDefaultLocaleName(LPWSTR out, int max) { return give_ascii(TEXT_OF(user_locale(), L_NAME), out, max); }
EXPORT int WINAPI LCIDToLocaleName(LCID l, LPWSTR out, int max, DWORD flags)
{
	const struct locale *f = find_id(l);
	(void)flags;
	if (LANGIDFROMLCID(l) == 0x7f) return give_ascii("", out, max);
	if (!f) return fail(ERROR_INVALID_PARAMETER);
	return give_ascii(TEXT_OF(f, L_NAME), out, max);
}
EXPORT LCID WINAPI LocaleNameToLCID(LPCWSTR n, DWORD flags)
{
	(void)flags;
	if (n && !*n) return 0x7f;
	const struct locale *l = find_name(n);
	if (!l) { set_error(ERROR_INVALID_PARAMETER); return 0; }
	return l->lcid ? l->lcid : 0x1000;
}
EXPORT int WINAPI ResolveLocaleName(LPCWSTR n, LPWSTR out, int max)
{
	WCHAR b[LOCALE_NAME_MAX_LENGTH], *p;
	if (!n) return GetUserDefaultLocaleName(out, max);
	lstrcpynW(b, n, COUNT(b));
	for (;;) {
		const struct locale *l = *b ? by_name(b) : NULL;
		if (l) return give_ascii(TEXT_OF(specific(l), L_NAME), out, max);
		p = wcsrchr(b, '-');
		if (!p) return give_ascii("", out, max);
		*p = 0;
	}
}

/* a list with one language, as names or as numbers in hex */
static BOOL languages(DWORD flags, PULONG n, PWSTR out, PULONG len)
{
	WCHAR b[LOCALE_NAME_MAX_LENGTH + 12];
	const struct locale *l = user_locale();
	ULONG k = 0;
	const char *names[2] = { TEXT_OF(l, L_NAME), "en-US" };
	int count = l->lcid == 0x409 ? 1 : 2;
	for (int i = 0; i < count; i++) {
		if (flags & MUI_LANGUAGE_ID) { WORD v = i ? 0x409 : l->lcid; for (int s = 12; s >= 0; s -= 4) b[k++] = "0123456789ABCDEF"[v >> s & 15]; }
		else for (const char *s = names[i]; *s; s++) b[k++] = *s;
		b[k++] = 0;
	}
	b[k++] = 0;
	*n = count;
	if (!out || !*len) { *len = k; return out ? fail(ERROR_INSUFFICIENT_BUFFER) : TRUE; }
	if (*len < k) { *len = k; return fail(ERROR_INSUFFICIENT_BUFFER); }
	memcpy(out, b, k * 2);
	*len = k;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetUserPreferredUILanguages(DWORD f, PULONG n, PZZWSTR out, PULONG len) { return languages(f, n, out, len); }
EXPORT WINBOOL WINAPI GetSystemPreferredUILanguages(DWORD f, PULONG n, PZZWSTR out, PULONG len) { return languages(f, n, out, len); }
EXPORT WINBOOL WINAPI GetThreadPreferredUILanguages(DWORD f, PULONG n, PZZWSTR out, PULONG len) { return languages(f, n, out, len); }
EXPORT WINBOOL WINAPI GetProcessPreferredUILanguages(DWORD f, PULONG n, PZZWSTR out, PULONG len) { (void)f; *n = 0; if (out && *len < 2) return fail(ERROR_INSUFFICIENT_BUFFER); if (out) out[0] = out[1] = 0; *len = 2; return TRUE; }
EXPORT WINBOOL WINAPI SetThreadPreferredUILanguages(DWORD f, PCZZWSTR l, PULONG n) { (void)f; (void)l; if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessPreferredUILanguages(DWORD f, PCZZWSTR l, PULONG n) { (void)f; (void)l; if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI GetFileMUIPath(DWORD f, PCWSTR p, PWSTR l, PULONG nl, PWSTR m, PULONG nm, PULONGLONG e) { (void)f; (void)p; (void)l; (void)nl; (void)m; (void)nm; (void)e; return fail(ERROR_FILE_NOT_FOUND); }

EXPORT GEOID WINAPI GetUserGeoID(GEOCLASS c) { return c == GEOCLASS_NATION ? user_locale()->geo : GEOID_NOT_AVAILABLE; }
EXPORT WINBOOL WINAPI SetUserGeoID(GEOID g) { (void)g; return TRUE; }
EXPORT int WINAPI GetUserDefaultGeoName(LPWSTR out, int max) { return give_ascii(TEXT_OF(user_locale(), L_LAND2), out, max); }
EXPORT int WINAPI GetGeoInfoW(GEOID g, GEOTYPE t, LPWSTR out, int max, LANGID lang)
{
	(void)lang;
	for (SIZE_T i = 0; i < COUNT(locales); i++) {
		const struct locale *l = &locales[i];
		char b[12];
		if (l->geo != g || l->neutral) continue;
		switch (t) {
		case GEO_NATION: case GEO_ID: _snprintf(b, sizeof b, "%u", l->geo); return give_ascii(b, out, max);
		case GEO_ISO2: return give_ascii(TEXT_OF(l, L_LAND2), out, max);
		case GEO_ISO3: return give_ascii(TEXT_OF(l, L_LAND3), out, max);
		case GEO_FRIENDLYNAME: case GEO_OFFICIALNAME: { const char *s = TEXT_OF(l, L_ENGLAND); SIZE_T n = RtxToWide(65001, s, strlen(s) + 1, max ? out : NULL, max, NULL); return n == ~(SIZE_T)0 ? fail(ERROR_INSUFFICIENT_BUFFER) : (int)n; }
		default: return fail(ERROR_INVALID_FLAGS);
		}
	}
	return fail(ERROR_INVALID_PARAMETER);
}

/* ---- one fact about a locale ----------------------------------------------------------------------------- */

/* part i of a list of names */
static const char *part(const char *s, int i, SIZE_T *n)
{
	while (i-- > 0) { while (*s && *s != 1) s++; if (!*s) break; s++; }
	const char *e = s;
	while (*e && *e != 1) e++;
	*n = e - s;
	return s;
}


/* The text of `type` as UTF-8, or its number in *num with NULL returned; *bad for an unknown type. b is for made-up text. */
static const char *fact(const struct locale *l, BOOL inv, LCTYPE type, SIZE_T *n, DWORD *num, BOOL *bad, char *b, SIZE_T max)
{
	const char *s = NULL;
	BOOL genitive = type & LOCALE_RETURN_GENITIVE_NAMES;
	*n = ~(SIZE_T)0;
	type &= 0x0fffffff;
	if (type >= LOCALE_SDAYNAME1 && type <= LOCALE_SDAYNAME7) return part(TEXT_OF(l, L_DAYS), (type - LOCALE_SDAYNAME1 + 1) % 7, n);
	if (type >= LOCALE_SABBREVDAYNAME1 && type <= LOCALE_SABBREVDAYNAME7) return part(TEXT_OF(l, L_ABBRDAYS), (type - LOCALE_SABBREVDAYNAME1 + 1) % 7, n);
	if (type >= LOCALE_SSHORTESTDAYNAME1 && type <= LOCALE_SSHORTESTDAYNAME7) return part(TEXT_OF(l, L_SHORTDAYS), (type - LOCALE_SSHORTESTDAYNAME1 + 1) % 7, n);
	if (type >= LOCALE_SMONTHNAME1 && type <= LOCALE_SMONTHNAME12) return part(TEXT_OF(l, genitive && *TEXT_OF(l, L_GENMONTHS) ? L_GENMONTHS : L_MONTHS), type - LOCALE_SMONTHNAME1, n);
	if (type >= LOCALE_SABBREVMONTHNAME1 && type <= LOCALE_SABBREVMONTHNAME12) return part(TEXT_OF(l, genitive && *TEXT_OF(l, L_ABBRGENMONTHS) ? L_ABBRGENMONTHS : L_ABBRMONTHS), type - LOCALE_SABBREVMONTHNAME1, n);
	switch (type) {
	case LOCALE_SMONTHNAME13: case LOCALE_SABBREVMONTHNAME13: return "";
	case LOCALE_ILANGUAGE: _snprintf(b, max, "%04x", inv ? 0x7f : l->lcid); *num = inv ? 0x7f : l->lcid; *n = strlen(b); return b;
	case LOCALE_SNAME: case LOCALE_SSORTNAME: return inv ? "" : TEXT_OF(l, L_NAME);
	case LOCALE_SPARENT: return inv ? "" : TEXT_OF(l, L_PARENT);
	case LOCALE_SISO639LANGNAME: return inv ? "iv" : TEXT_OF(l, L_LANG2);
	case LOCALE_SISO639LANGNAME2: return inv ? "ivl" : TEXT_OF(l, L_LANG3);
	case LOCALE_SISO3166CTRYNAME: return inv ? "IV" : TEXT_OF(l, L_LAND2);
	case LOCALE_SISO3166CTRYNAME2: return inv ? "ivc" : TEXT_OF(l, L_LAND3);
	case LOCALE_SENGLISHLANGUAGENAME: return inv ? "Invariant Language" : TEXT_OF(l, L_ENGLANG);
	case LOCALE_SNATIVELANGNAME: return inv ? "Invariant Language" : TEXT_OF(l, L_NATLANG);
	case LOCALE_SLOCALIZEDLANGUAGENAME: return inv ? "Invariant Language" : TEXT_OF(l, L_NATLANG);
	case LOCALE_SENGLISHCOUNTRYNAME: return inv ? "Invariant Country" : TEXT_OF(l, L_ENGLAND);
	case LOCALE_SNATIVECTRYNAME: case LOCALE_SLOCALIZEDCOUNTRYNAME: return inv ? "Invariant Country" : TEXT_OF(l, L_NATLAND);
	case LOCALE_SENGLISHDISPLAYNAME: case LOCALE_SLOCALIZEDDISPLAYNAME: case LOCALE_SNATIVEDISPLAYNAME: {
		BOOL eng = type != LOCALE_SNATIVEDISPLAYNAME;
		if (inv) return "Invariant Language (Invariant Country)";
		if (l->neutral) return TEXT_OF(l, eng ? L_ENGLANG : L_NATLANG);
		_snprintf(b, max, "%s (%s)", TEXT_OF(l, eng ? L_ENGLANG : L_NATLANG), TEXT_OF(l, eng ? L_ENGLAND : L_NATLAND));
		return b;
	}
	case LOCALE_SABBREVLANGNAME: {
		const char *t = TEXT_OF(l, L_LANG3);
		int i = 0;
		for (; t[i] && i < 3; i++) b[i] = t[i] >= 'a' && t[i] <= 'z' ? t[i] - 32 : t[i];
		if (l->lcid == 0x409) b[2] = 'U'; else if (l->lcid == 0x809) b[2] = 'G'; else if (l->lcid == 0x41f) b[2] = 'K';
		b[i] = 0;
		return b;
	}
	case LOCALE_SABBREVCTRYNAME: return TEXT_OF(l, L_LAND3);
	case LOCALE_ICOUNTRY: *num = l->phone; return NULL;
	case LOCALE_IGEOID: *num = l->geo; return NULL;
	case LOCALE_IDEFAULTLANGUAGE: _snprintf(b, max, "%04x", specific(l)->lcid); *num = specific(l)->lcid; return b;
	case LOCALE_IDEFAULTCOUNTRY: *num = l->phone; return NULL;
	case LOCALE_IDEFAULTANSICODEPAGE: *num = RtxCodePage(0) == 65001 && l == user_locale() ? 65001 : l->acp; return NULL;
	case LOCALE_IDEFAULTCODEPAGE: *num = RtxCodePage(1) == 65001 && l == user_locale() ? 65001 : l->oem; return NULL;
	case LOCALE_IDEFAULTMACCODEPAGE: *num = 10000; return NULL;
	case LOCALE_IDEFAULTEBCDICCODEPAGE: *num = 500; return NULL;
	case LOCALE_SDECIMAL: s = TEXT_OF(l, L_DECIMAL); break;
	case LOCALE_STHOUSAND: s = TEXT_OF(l, L_THOUSAND); break;
	case LOCALE_SGROUPING: s = TEXT_OF(l, L_GROUPING); break;
	case LOCALE_SLIST: s = TEXT_OF(l, L_LIST); break;
	case LOCALE_SCURRENCY: s = inv ? "\xc2\xa4" : TEXT_OF(l, L_CURRENCY); break;
	case LOCALE_SINTLSYMBOL: s = inv ? "XDR" : TEXT_OF(l, L_INTL); break;
	case LOCALE_SENGCURRNAME: s = TEXT_OF(l, L_ENGCURR); break;
	case LOCALE_SNATIVECURRNAME: s = TEXT_OF(l, L_NATCURR); break;
	case LOCALE_SMONDECIMALSEP: s = TEXT_OF(l, L_MONDEC); break;
	case LOCALE_SMONTHOUSANDSEP: s = TEXT_OF(l, L_MONTHOU); break;
	case LOCALE_SMONGROUPING: s = TEXT_OF(l, L_MONGROUP); break;
	case LOCALE_SDATE: case LOCALE_STIME: {         /* the first separator of the picture */
		const char *p = type == LOCALE_SDATE ? TEXT_OF(l, L_SHORTDATE) : TEXT_OF(l, L_LONGTIME);
		while (*p && ((*p | 32) >= 'a' && (*p | 32) <= 'z')) p++;
		int i = 0;
		while (*p && !((*p | 32) >= 'a' && (*p | 32) <= 'z') && i < 8) b[i++] = *p++;
		b[i] = 0;
		return b;
	}
	case LOCALE_SSHORTDATE: s = inv ? "MM/dd/yyyy" : TEXT_OF(l, L_SHORTDATE); break;
	case LOCALE_SLONGDATE: s = inv ? "dddd, dd MMMM yyyy" : TEXT_OF(l, L_LONGDATE); break;
	case LOCALE_SYEARMONTH: s = inv ? "yyyy MMMM" : TEXT_OF(l, L_YEARMONTH); break;
	case LOCALE_SMONTHDAY: s = inv ? "MMMM dd" : TEXT_OF(l, L_MONTHDAY); break;
	case LOCALE_SDURATION: s = "h:mm:ss"; break;
	case LOCALE_STIMEFORMAT: s = inv ? "HH:mm:ss" : TEXT_OF(l, L_LONGTIME); break;
	case LOCALE_SSHORTTIME: s = inv ? "HH:mm" : TEXT_OF(l, L_SHORTTIME); break;
	case LOCALE_S1159: s = TEXT_OF(l, L_AM); break;
	case LOCALE_S2359: s = TEXT_OF(l, L_PM); break;
	case LOCALE_SPOSITIVESIGN: s = TEXT_OF(l, L_PLUS); break;
	case LOCALE_SNEGATIVESIGN: s = TEXT_OF(l, L_MINUS); break;
	case LOCALE_SNATIVEDIGITS: s = TEXT_OF(l, L_DIGITS); break;
	case LOCALE_SPERCENT: s = TEXT_OF(l, L_PERCENT); break;
	case LOCALE_SPERMILLE: s = TEXT_OF(l, L_PERMILLE); break;
	case LOCALE_SNAN: s = TEXT_OF(l, L_NAN); break;
	case LOCALE_SPOSINFINITY: s = inv ? "Infinity" : TEXT_OF(l, L_INF); break;
	case LOCALE_SNEGINFINITY: if (inv) return "-Infinity"; _snprintf(b, max, "-%s", TEXT_OF(l, L_INF)); return b;
	case LOCALE_SSCRIPTS: s = TEXT_OF(l, L_SCRIPTS); break;
	case LOCALE_SKEYBOARDSTOINSTALL: _snprintf(b, max, "%04x:%08x", l->lcid, l->lcid); return b;
	case LOCALE_SOPENTYPELANGUAGETAG: return TEXT_OF(l, L_LANG3);
	case LOCALE_SCONSOLEFALLBACKNAME: return inv ? "" : TEXT_OF(l, L_NAME);
	case LOCALE_SRELATIVELONGDATE: return TEXT_OF(l, L_MONTHDAY);
	case LOCALE_SSHORTESTAM: return TEXT_OF(l, L_AM);
	case LOCALE_SSHORTESTPM: return TEXT_OF(l, L_PM);
	case LOCALE_IMEASURE: *num = l->measure; return NULL;
	case LOCALE_IDIGITS: *num = l->digits_after; return NULL;
	case LOCALE_ILZERO: *num = 1; return NULL;
	case LOCALE_INEGNUMBER: *num = 1; return NULL;
	case LOCALE_ICURRDIGITS: case LOCALE_IINTLCURRDIGITS: *num = l->curdigits; return NULL;
	case LOCALE_ICURRENCY: *num = l->poscur; return NULL;
	case LOCALE_INEGCURR: *num = inv ? 0 : l->negcur; return NULL;
	case LOCALE_IPOSITIVEPERCENT: *num = l->pospct; return NULL;
	case LOCALE_INEGATIVEPERCENT: *num = l->negpct; return NULL;
	case LOCALE_IPOSSIGNPOSN: case LOCALE_INEGSIGNPOSN: *num = 1; return NULL;
	case LOCALE_IPOSSYMPRECEDES: case LOCALE_INEGSYMPRECEDES: *num = !(l->poscur & 1); return NULL;
	case LOCALE_IPOSSEPBYSPACE: case LOCALE_INEGSEPBYSPACE: *num = l->poscur >= 2; return NULL;
	case LOCALE_IDATE: case LOCALE_ILDATE: { const char *p = type == LOCALE_IDATE ? TEXT_OF(l, L_SHORTDATE) : TEXT_OF(l, L_LONGDATE); while (*p && *p != 'M' && *p != 'y' && !(*p == 'd' && !(p[1] == 'd' && p[2] == 'd'))) { if (*p == 'd') while (p[1] == 'd') p++; p++; } *num = *p == 'M' ? 0 : *p == 'y' ? 2 : 1; return NULL; }
	case LOCALE_ITIME: *num = strchr(TEXT_OF(l, L_LONGTIME), 'H') != NULL; return NULL;
	case LOCALE_ITIMEMARKPOSN: *num = TEXT_OF(l, L_LONGTIME)[0] == 't'; return NULL;
	case LOCALE_ITLZERO: *num = strstr(TEXT_OF(l, L_LONGTIME), "HH") || strstr(TEXT_OF(l, L_LONGTIME), "hh"); return NULL;
	case LOCALE_ICENTURY: *num = strstr(TEXT_OF(l, L_SHORTDATE), "yyyy") != NULL; return NULL;
	case LOCALE_IDAYLZERO: *num = strstr(TEXT_OF(l, L_SHORTDATE), "dd") != NULL; return NULL;
	case LOCALE_IMONLZERO: *num = strstr(TEXT_OF(l, L_SHORTDATE), "MM") != NULL; return NULL;
	case LOCALE_ICALENDARTYPE: *num = 1; return NULL;
	case LOCALE_IOPTIONALCALENDAR: *num = 0; return NULL;
	case LOCALE_IFIRSTDAYOFWEEK: *num = inv ? 6 : l->firstday; return NULL;
	case LOCALE_IFIRSTWEEKOFYEAR: *num = l->firstweek; return NULL;
	case LOCALE_IPAPERSIZE: *num = l->measure ? 1 : 9; return NULL;
	case LOCALE_IREADINGLAYOUT: *num = l->rtl; return NULL;
	case LOCALE_INEUTRAL: *num = l->neutral; return NULL;
	case LOCALE_IDIGITSUBSTITUTION: *num = 1; return NULL;
	case LOCALE_FONTSIGNATURE: *n = 32; memset(b, 0, 32); b[0] = 1; b[16] = 1; b[24] = 1; b[28] = 1; return b;
	}
	if (!s) *bad = TRUE;
	return s;
}

static int info(const struct locale *l, BOOL inv, LCTYPE type, WCHAR *out, int max)
{
	char b[200];
	SIZE_T n;
	DWORD v = 0;
	BOOL bad = FALSE;
	if (max < 0 || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	const char *s = fact(l, inv, type, &n, &v, &bad, b, sizeof b);
	if (bad) return fail(ERROR_INVALID_FLAGS);
	if (type & LOCALE_RETURN_NUMBER) {
		if (s && !v && s != b) return fail(ERROR_INVALID_FLAGS);
		if (!max) return 2;
		if (max < 2) return fail(ERROR_INSUFFICIENT_BUFFER);
		memcpy(out, &v, 4);
		return 2;
	}
	if (!s) { _snprintf(b, sizeof b, "%u", (unsigned)v); s = b; n = ~(SIZE_T)0; }
	if (n == ~(SIZE_T)0) n = strlen(s);
	SIZE_T k = RtxToWide(65001, s, n, NULL, 0, NULL);
	if ((type & 0xffff) == LOCALE_FONTSIGNATURE) { if (!max) return 16; if (max < 16) return fail(ERROR_INSUFFICIENT_BUFFER); memcpy(out, s, 32); return 16; }
	if (!max) return k + 1;
	if (k + 1 > (SIZE_T)max) return fail(ERROR_INSUFFICIENT_BUFFER);
	RtxToWide(65001, s, n, out, k, NULL);
	out[k] = 0;
	return k + 1;
}
EXPORT int WINAPI GetLocaleInfoEx(LPCWSTR n, LCTYPE t, LPWSTR out, int max) { const struct locale *l = find_name(n); return l ? info(l, n && !*n, t, out, max) : fail(ERROR_INVALID_PARAMETER); }
EXPORT int WINAPI GetLocaleInfoW(LCID id, LCTYPE t, LPWSTR out, int max) { const struct locale *l = find_id(id); return l ? info(l, LANGIDFROMLCID(id) == 0x7f, t, out, max) : fail(ERROR_INVALID_PARAMETER); }
EXPORT int WINAPI GetLocaleInfoA(LCID id, LCTYPE t, LPSTR out, int max)
{
	WCHAR w[256];
	int n = GetLocaleInfoW(id, t, w, COUNT(w));
	if (!n) return 0;
	if (t & LOCALE_RETURN_NUMBER || (t & 0xffff) == LOCALE_FONTSIGNATURE) { n *= 2; if (!max) return n; if (max < n) return fail(ERROR_INSUFFICIENT_BUFFER); memcpy(out, w, n); return n; }
	SIZE_T k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL);
	if (!max) return k;
	if (k > (SIZE_T)max) return fail(ERROR_INSUFFICIENT_BUFFER);
	RtxFromWide(0, w, n, out, k, NULL, FALSE, NULL);
	return k;
}
EXPORT WINBOOL WINAPI SetLocaleInfoW(LCID l, LCTYPE t, LPCWSTR s) { (void)l; (void)t; (void)s; return TRUE; }
EXPORT WINBOOL WINAPI SetLocaleInfoA(LCID l, LCTYPE t, LPCSTR s) { (void)l; (void)t; (void)s; return TRUE; }

EXPORT int WINAPI GetCalendarInfoEx(LPCWSTR n, CALID cal, LPCWSTR r, CALTYPE t, LPWSTR out, int max, LPDWORD v)
{
	static const LCTYPE map[] = { 0, 0, 0, 0, 0, LOCALE_SSHORTDATE, LOCALE_SLONGDATE };
	(void)cal; (void)r;
	DWORD k = t & 0xffff;
	LCTYPE l = 0;
	if (k >= CAL_SDAYNAME1 && k <= CAL_SDAYNAME7) l = LOCALE_SDAYNAME1 + k - CAL_SDAYNAME1;
	else if (k >= CAL_SABBREVDAYNAME1 && k <= CAL_SABBREVDAYNAME7) l = LOCALE_SABBREVDAYNAME1 + k - CAL_SABBREVDAYNAME1;
	else if (k >= CAL_SMONTHNAME1 && k <= CAL_SMONTHNAME12) l = LOCALE_SMONTHNAME1 + k - CAL_SMONTHNAME1;
	else if (k >= CAL_SABBREVMONTHNAME1 && k <= CAL_SABBREVMONTHNAME12) l = LOCALE_SABBREVMONTHNAME1 + k - CAL_SABBREVMONTHNAME1;
	else if (k == CAL_SSHORTDATE || k == CAL_SLONGDATE) l = map[k];
	else if (k == CAL_SYEARMONTH) l = LOCALE_SYEARMONTH;
	else if (k == CAL_SMONTHDAY) l = LOCALE_SMONTHDAY;
	else if (k >= CAL_SSHORTESTDAYNAME1 && k <= CAL_SSHORTESTDAYNAME7) l = LOCALE_SSHORTESTDAYNAME1 + k - CAL_SSHORTESTDAYNAME1;
	if (l) return GetLocaleInfoEx(n, l | (t & 0xf0000000), out, max);
	if (k == CAL_ITWODIGITYEARMAX || k == CAL_ICALINTVALUE) {
		DWORD x = k == CAL_ICALINTVALUE ? 1 : 2049;
		if (t & CAL_RETURN_NUMBER) { if (v) *v = x; return 2; }
		char b[12];
		_snprintf(b, sizeof b, "%u", (unsigned)x);
		return give_ascii(b, out, max);
	}
	if (k == CAL_SCALNAME) return give_ascii("Gregorian Calendar", out, max);
	if (k == CAL_SERASTRING || k == CAL_SABBREVERASTRING) return give_ascii("AD", out, max);
	if (k == CAL_SMONTHNAME13 || k == CAL_SABBREVMONTHNAME13 || k == CAL_IYEAROFFSETRANGE) return give_ascii("", out, max);
	return fail(ERROR_INVALID_FLAGS);
}
EXPORT int WINAPI GetCalendarInfoW(LCID id, CALID cal, CALTYPE t, LPWSTR out, int max, LPDWORD v) { WCHAR n[LOCALE_NAME_MAX_LENGTH]; return LCIDToLocaleName(id, n, COUNT(n), 0) ? GetCalendarInfoEx(n, cal, NULL, t, out, max, v) : 0; }
EXPORT WINBOOL WINAPI EnumCalendarInfoExEx(CALINFO_ENUMPROCEXEX fn, LPCWSTR n, CALID cal, LPCWSTR r, CALTYPE t, LPARAM p) { WCHAR b[256]; (void)cal; (void)r; if (!GetCalendarInfoEx(n, 1, NULL, t & ~CAL_RETURN_NUMBER, b, COUNT(b), NULL)) return FALSE; fn(b, 1, NULL, p); return TRUE; }
/* one calendar, the Gregorian one: the callers get it once */
static BOOL calendar_text(LCID id, CALID cal, CALTYPE t, WCHAR *b, int n)
{
	if (cal != ENUM_ALL_CALENDARS && cal != CAL_GREGORIAN) return fail(ERROR_INVALID_PARAMETER);
	return GetCalendarInfoW(id, CAL_GREGORIAN, t & ~CAL_RETURN_NUMBER, b, n, NULL) != 0;
}
EXPORT WINBOOL WINAPI EnumCalendarInfoW(CALINFO_ENUMPROCW fn, LCID id, CALID cal, CALTYPE t) { WCHAR b[256]; if (!calendar_text(id, cal, t, b, COUNT(b))) return FALSE; fn(b); return TRUE; }
EXPORT WINBOOL WINAPI EnumCalendarInfoExW(CALINFO_ENUMPROCEXW fn, LCID id, CALID cal, CALTYPE t) { WCHAR b[256]; if (!calendar_text(id, cal, t, b, COUNT(b))) return FALSE; fn(b, CAL_GREGORIAN); return TRUE; }

/* ---- lists ---------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI EnumSystemLocalesEx(LOCALE_ENUMPROCEX fn, DWORD flags, LPARAM p, LPVOID r)
{
	(void)r;
	for (SIZE_T i = 0; i < COUNT(locales); i++) {
		WCHAR w[LOCALE_NAME_MAX_LENGTH];
		DWORD f = locales[i].neutral ? LOCALE_NEUTRALDATA : LOCALE_SPECIFICDATA;
		if (flags && flags != LOCALE_WINDOWS && !(flags & f)) continue;
		give_ascii(TEXT_OF(&locales[i], L_NAME), w, COUNT(w));
		if (!fn(w, f | LOCALE_WINDOWS, p)) break;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumSystemLocalesW(LOCALE_ENUMPROCW fn, DWORD flags)
{
	(void)flags;
	for (SIZE_T i = 0; i < COUNT(locales); i++) {
		char b[12];
		WCHAR w[12];
		if (locales[i].neutral || !locales[i].lcid) continue;
		_snprintf(b, sizeof b, "%08x", locales[i].lcid);
		give_ascii(b, w, 12);
		if (!fn(w)) break;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumSystemLocalesA(LOCALE_ENUMPROCA fn, DWORD flags)
{
	(void)flags;
	for (SIZE_T i = 0; i < COUNT(locales); i++) {
		char b[12];
		if (locales[i].neutral || !locales[i].lcid) continue;
		_snprintf(b, sizeof b, "%08x", locales[i].lcid);
		if (!fn(b)) break;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumDateFormatsExEx(DATEFMT_ENUMPROCEXEX fn, LPCWSTR n, DWORD flags, LPARAM p) { WCHAR b[100]; if (!GetLocaleInfoEx(n, flags & DATE_LONGDATE ? LOCALE_SLONGDATE : flags & DATE_YEARMONTH ? LOCALE_SYEARMONTH : flags & DATE_MONTHDAY ? LOCALE_SMONTHDAY : LOCALE_SSHORTDATE, b, COUNT(b))) return FALSE; fn(b, 1, p); return TRUE; }
EXPORT WINBOOL WINAPI EnumTimeFormatsEx(TIMEFMT_ENUMPROCEX fn, LPCWSTR n, DWORD flags, LPARAM p) { WCHAR b[100]; if (!GetLocaleInfoEx(n, flags & TIME_NOSECONDS ? LOCALE_SSHORTTIME : LOCALE_STIMEFORMAT, b, COUNT(b))) return FALSE; fn(b, p); return TRUE; }

EXPORT WINBOOL WINAPI GetNLSVersionEx(NLS_FUNCTION f, LPCWSTR n, LPNLSVERSIONINFOEX v) { (void)f; if (n && !find_name(n)) return fail(ERROR_INVALID_PARAMETER); v->dwNLSVersion = 0x00060305; v->dwDefinedVersion = 0x00060305; if (v->dwNLSVersionInfoSize >= sizeof *v) { v->dwEffectiveId = n ? LocaleNameToLCID(n, 0) : user_locale()->lcid; memset(&v->guidCustomVersion, 0, 16); } return TRUE; }
EXPORT WINBOOL WINAPI GetNLSVersion(NLS_FUNCTION f, LCID l, LPNLSVERSIONINFO v) { (void)f; (void)l; v->dwNLSVersion = v->dwDefinedVersion = 0x00060305; return TRUE; }
EXPORT DWORD WINAPI IsValidNLSVersion(NLS_FUNCTION f, LPCWSTR n, LPNLSVERSIONINFOEX v) { (void)f; (void)n; (void)v; return TRUE; }
EXPORT WINBOOL WINAPI IsNLSDefinedString(NLS_FUNCTION f, DWORD flags, LPNLSVERSIONINFO v, LPCWSTR s, int n)
{
	(void)f; (void)flags; (void)v;
	for (int i = 0; n < 0 ? s[i] != 0 : i < n; i++) { WORD t; GetStringTypeW(CT_CTYPE1, s + i, 1, &t); if (!t) return FALSE; }
	return TRUE;
}

/* ---- dates and times -------------------------------------------------------------------------------------------------- */

struct text { WCHAR *out; int max, n; };
static void put(struct text *t, const WCHAR *s, int n) { for (int i = 0; i < n; i++, t->n++) if (t->n < t->max) t->out[t->n] = s[i]; }
static void put_number(struct text *t, unsigned v, int digits) { WCHAR b[12]; int i = 12; do { b[--i] = '0' + v % 10; v /= 10; } while (v || 12 - i < digits); put(t, b + i, 12 - i); }
static void put_fact(struct text *t, const struct locale *l, BOOL inv, LCTYPE f) { WCHAR b[128]; int n = info(l, inv, f, b, COUNT(b)); if (n > 1) put(t, b, n - 1); }
static int put_done(struct text *t) { put(t, L"", 1); if (t->max && t->n > t->max) return fail(ERROR_INSUFFICIENT_BUFFER); return t->n; }

/* is there a day next to the month: then many languages use another form of the month */
static BOOL with_day(const WCHAR *f)
{
	for (; *f; f++) {
		if (*f == '\'') { do f++; while (*f && *f != '\''); if (!*f) return FALSE; continue; }
		if (*f == 'd') { int n = 1; while (f[1] == 'd') { f++; n++; } if (n <= 2) return TRUE; }
	}
	return FALSE;
}

static void picture(struct text *t, const struct locale *l, BOOL inv, const WCHAR *f, const SYSTEMTIME *s, BOOL date, DWORD flags)
{
	BOOL gen = date && with_day(f);
	while (*f) {
		WCHAR c = *f;
		int n = 0;
		if (c == '\'') {
			for (f++; *f; f++) { if (*f == '\'') { if (f[1] != '\'') break; f++; } put(t, f, 1); }
			if (*f) f++;
			continue;
		}
		while (f[n] == c) n++;
		if (date) switch (c) {
		case 'd': if (n >= 3) put_fact(t, l, inv, (n == 3 ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + (s->wDayOfWeek + 6) % 7); else put_number(t, s->wDay, n); break;
		case 'M': if (n >= 3) put_fact(t, l, inv, ((n == 3 ? LOCALE_SABBREVMONTHNAME1 : LOCALE_SMONTHNAME1) + s->wMonth - 1) | (gen ? LOCALE_RETURN_GENITIVE_NAMES : 0)); else put_number(t, s->wMonth, n); break;
		case 'y': if (n <= 2) put_number(t, s->wYear % 100, n); else put_number(t, s->wYear, n > 4 ? n : 4); break;
		case 'g': put(t, L"AD", 2); break;
		default: put(t, f, n);
		} else switch (c) {
		case 'h': put_number(t, s->wHour % 12 ? s->wHour % 12 : 12, n > 2 ? 2 : n); break;
		case 'H': put_number(t, s->wHour, n > 2 ? 2 : n); break;
		case 'm': if (!(flags & TIME_NOMINUTESORSECONDS)) put_number(t, s->wMinute, n > 2 ? 2 : n); break;
		case 's': if (!(flags & (TIME_NOSECONDS | TIME_NOMINUTESORSECONDS))) put_number(t, s->wSecond, n > 2 ? 2 : n); break;
		case 't': {
			WCHAR b[32];
			int k = flags & TIME_NOTIMEMARKER ? 0 : info(l, inv, s->wHour >= 12 ? LOCALE_S2359 : LOCALE_S1159, b, COUNT(b)) - 1;
			if (k > 0) put(t, b, n == 1 ? 1 : k);
			break;
		}
		default: {
			/* the separator before a part that is left out goes too */
			const WCHAR *z = f + n;
			if ((*z == 's' && flags & (TIME_NOSECONDS | TIME_NOMINUTESORSECONDS)) || (*z == 'm' && flags & TIME_NOMINUTESORSECONDS) || (*z == 't' && flags & TIME_NOTIMEMARKER)) break;
			put(t, f, n);
		}
		}
		f += n;
	}
}

static BOOL valid(const SYSTEMTIME *in, SYSTEMTIME *s, BOOL date)
{
	FILETIME ft;
	if (!in) { GetLocalTime(s); return TRUE; }
	*s = *in;
	if (!date) return in->wHour < 24 && in->wMinute < 60 && in->wSecond < 60 ? TRUE : fail(ERROR_INVALID_PARAMETER);
	s->wHour = s->wMinute = s->wSecond = s->wMilliseconds = 0;
	return SystemTimeToFileTime(s, &ft) && FileTimeToSystemTime(&ft, s);           /* the weekday is worked out */
}

static int date_text(const struct locale *l, BOOL inv, DWORD flags, const SYSTEMTIME *in, const WCHAR *f, WCHAR *out, int max)
{
	SYSTEMTIME s;
	WCHAR b[100];
	struct text t = { out, max, 0 };
	if (!l || max < 0 || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	if (!valid(in, &s, TRUE)) return 0;
	if (!f) { info(l, inv, flags & DATE_LONGDATE ? LOCALE_SLONGDATE : flags & DATE_YEARMONTH ? LOCALE_SYEARMONTH : flags & DATE_MONTHDAY ? LOCALE_SMONTHDAY : LOCALE_SSHORTDATE, b, COUNT(b)); f = b; }
	picture(&t, l, inv, f, &s, TRUE, flags);
	return put_done(&t);
}
static int time_text(const struct locale *l, BOOL inv, DWORD flags, const SYSTEMTIME *in, const WCHAR *f, WCHAR *out, int max)
{
	SYSTEMTIME s;
	WCHAR b[100];
	struct text t = { out, max, 0 };
	if (!l || max < 0 || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	if (!valid(in, &s, FALSE)) return 0;
	if (!f) { info(l, inv, LOCALE_STIMEFORMAT, b, COUNT(b)); f = b; }
	picture(&t, l, inv, f, &s, FALSE, flags);
	return put_done(&t);
}
#define INV(n) ((n) && !*(n))
EXPORT int WINAPI GetDateFormatEx(LPCWSTR n, DWORD flags, const SYSTEMTIME *s, LPCWSTR f, LPWSTR out, int max, LPCWSTR cal) { (void)cal; return date_text(find_name(n), INV(n), flags, s, f, out, max); }
EXPORT int WINAPI GetTimeFormatEx(LPCWSTR n, DWORD flags, const SYSTEMTIME *s, LPCWSTR f, LPWSTR out, int max) { return time_text(find_name(n), INV(n), flags, s, f, out, max); }
EXPORT int WINAPI GetDateFormatW(LCID l, DWORD flags, const SYSTEMTIME *s, LPCWSTR f, LPWSTR out, int max) { return date_text(find_id(l), LANGIDFROMLCID(l) == 0x7f, flags, s, f, out, max); }
EXPORT int WINAPI GetTimeFormatW(LCID l, DWORD flags, const SYSTEMTIME *s, LPCWSTR f, LPWSTR out, int max) { return time_text(find_id(l), LANGIDFROMLCID(l) == 0x7f, flags, s, f, out, max); }

static int back(const WCHAR *w, int n, char *out, int max)
{
	if (!n) return 0;
	SIZE_T k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL);
	if (!max) return k;
	if (k > (SIZE_T)max) return fail(ERROR_INSUFFICIENT_BUFFER);
	RtxFromWide(0, w, n, out, k, NULL, FALSE, NULL);
	return k;
}
EXPORT int WINAPI GetDateFormatA(LCID l, DWORD flags, const SYSTEMTIME *s, LPCSTR f, LPSTR out, int max) { WTMP(w, f); WCHAR b[512]; return back(b, GetDateFormatW(l, flags, s, w.s, b, COUNT(b)), out, max); }
EXPORT int WINAPI GetTimeFormatA(LCID l, DWORD flags, const SYSTEMTIME *s, LPCSTR f, LPSTR out, int max) { WTMP(w, f); WCHAR b[512]; return back(b, GetTimeFormatW(l, flags, s, w.s, b, COUNT(b)), out, max); }

/* ---- numbers ------------------------------------------------------------------------------------------------------------ */

/* "1234567.891" with `digits` places, grouped: into out, without a sign. Returns the length, 0 = not a number */
static int grouped(const WCHAR *v, UINT digits, UINT grouping, UINT lead0, const WCHAR *dec, const WCHAR *thou, BOOL *neg, WCHAR *out, int max)
{
	WCHAR w[200];
	int n = 0, point = -1;
	*neg = FALSE;
	if (*v == '-') { *neg = TRUE; v++; }
	for (; *v; v++) {
		if (*v == '.' && point < 0) { point = n; continue; }
		if (*v < '0' || *v > '9' || n > 150) return 0;
		w[n++] = *v;
	}
	if (point < 0) point = n;
	/* round half up */
	if (n > point + (int)digits) {
		BOOL up = w[point + digits] >= '5';
		n = point + digits;
		for (int i = n - 1; up && i >= 0; i--) { if (w[i] == '9') w[i] = '0'; else { w[i]++; up = FALSE; } }
		if (up) { memmove(w + 1, w, n * 2); w[0] = '1'; n++; point++; }
	}
	while (n < point + (int)digits) w[n++] = '0';
	int first = 0;
	while (first < point && w[first] == '0') first++;
	BOOL zero = TRUE;
	for (int i = 0; i < n; i++) if (w[i] != '0') zero = FALSE;
	if (zero) *neg = FALSE;
	struct text t = { out, max, 0 };
	if (first == point && lead0) put(&t, L"0", 1);
	for (int i = first; i < point; i++) {
		put(&t, w + i, 1);
		/* groups count from the right; 32 = 2 after 3 */
		int left = point - i - 1, g = grouping >= 10 ? grouping / 10 % 10 : grouping, g2 = grouping >= 10 ? grouping % 10 : grouping;
		if (grouping >= 10 && !g2) g2 = 0;
		if (!left || !g) continue;
		if (left == g || (left > g && g2 && !((left - g) % g2))) put(&t, thou, wcslen(thou));
	}
	if (digits) { put(&t, dec, wcslen(dec)); put(&t, w + point, digits); }
	put(&t, L"", 1);
	return t.n <= max ? t.n - 1 : 0;
}

static UINT grouping_of(const struct locale *l, LCTYPE f)
{
	WCHAR b[16];
	info(l, FALSE, f, b, COUNT(b));
	UINT g = 0;
	for (WCHAR *p = b; *p; p++) if (*p > '0' && *p <= '9') g = g * 10 + *p - '0';
	return g;
}

/* pictures: 1 = the number, - = the sign, $ = the currency */
static int around(const char *pic, const WCHAR *num, const WCHAR *cur, const WCHAR *minus, WCHAR *out, int max)
{
	struct text t = { out, max, 0 };
	for (; *pic; pic++) {
		if (*pic == '1') put(&t, num, wcslen(num));
		else if (*pic == '$') put(&t, cur, wcslen(cur));
		else if (*pic == '-') put(&t, minus, wcslen(minus));
		else { WCHAR c = *pic == ' ' ? (WCHAR)0xa0 : *pic; put(&t, &c, 1); }
	}
	return put_done(&t);
}

static int number_text(const struct locale *l, BOOL inv, DWORD flags, const WCHAR *v, const NUMBERFMTW *f, WCHAR *out, int max)
{
	static const char *const neg[] = { "(1)", "-1", "- 1", "1-", "1 -" };
	WCHAR dec[8], thou[8], minus[8], n[260];
	DWORD d, order;
	BOOL m;
	(void)flags;
	if (!l || !v || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	info(l, inv, LOCALE_SDECIMAL, dec, 8);
	info(l, inv, LOCALE_STHOUSAND, thou, 8);
	info(l, inv, LOCALE_SNEGATIVESIGN, minus, 8);
	info(l, inv, LOCALE_IDIGITS | LOCALE_RETURN_NUMBER, (WCHAR *)&d, 2);
	order = 1;
	int k = f ? grouped(v, f->NumDigits, f->Grouping, f->LeadingZero, f->lpDecimalSep, f->lpThousandSep, &m, n, COUNT(n)) : grouped(v, d, grouping_of(l, LOCALE_SGROUPING), 1, dec, thou, &m, n, COUNT(n));
	if (!k) return fail(ERROR_INVALID_PARAMETER);
	if (f) order = f->NegativeOrder > 4 ? 1 : f->NegativeOrder;
	return around(m ? neg[order] : "1", n, L"", minus, out, max);
}
static int money_text(const struct locale *l, BOOL inv, DWORD flags, const WCHAR *v, const CURRENCYFMTW *f, WCHAR *out, int max)
{
	static const char *const pos[] = { "$1", "1$", "$ 1", "1 $" };
	static const char *const neg[] = { "($1)", "-$1", "$-1", "$1-", "(1$)", "-1$", "1-$", "1$-", "-1 $", "-$ 1", "1 $-", "$ 1-", "$ -1", "1- $", "($ 1)", "(1 $)" };
	WCHAR dec[8], thou[8], minus[8], cur[16], n[260];
	DWORD d, p, q;
	BOOL m;
	(void)flags;
	if (!l || !v || (max && !out)) return fail(ERROR_INVALID_PARAMETER);
	info(l, inv, LOCALE_SMONDECIMALSEP, dec, 8);
	info(l, inv, LOCALE_SMONTHOUSANDSEP, thou, 8);
	info(l, inv, LOCALE_SNEGATIVESIGN, minus, 8);
	info(l, inv, LOCALE_SCURRENCY, cur, 16);
	info(l, inv, LOCALE_ICURRDIGITS | LOCALE_RETURN_NUMBER, (WCHAR *)&d, 2);
	info(l, inv, LOCALE_ICURRENCY | LOCALE_RETURN_NUMBER, (WCHAR *)&p, 2);
	info(l, inv, LOCALE_INEGCURR | LOCALE_RETURN_NUMBER, (WCHAR *)&q, 2);
	int k = f ? grouped(v, f->NumDigits, f->Grouping, f->LeadingZero, f->lpDecimalSep, f->lpThousandSep, &m, n, COUNT(n)) : grouped(v, d, grouping_of(l, LOCALE_SMONGROUPING), 1, dec, thou, &m, n, COUNT(n));
	if (!k) return fail(ERROR_INVALID_PARAMETER);
	if (f) { p = f->PositiveOrder; q = f->NegativeOrder; }
	return around(m ? neg[q & 15] : pos[p & 3], n, f ? f->lpCurrencySymbol : cur, minus, out, max);
}
EXPORT int WINAPI GetNumberFormatEx(LPCWSTR n, DWORD flags, LPCWSTR v, const NUMBERFMTW *f, LPWSTR out, int max) { return number_text(find_name(n), INV(n), flags, v, f, out, max); }
EXPORT int WINAPI GetNumberFormatW(LCID l, DWORD flags, LPCWSTR v, const NUMBERFMTW *f, LPWSTR out, int max) { return number_text(find_id(l), LANGIDFROMLCID(l) == 0x7f, flags, v, f, out, max); }
EXPORT int WINAPI GetCurrencyFormatEx(LPCWSTR n, DWORD flags, LPCWSTR v, const CURRENCYFMTW *f, LPWSTR out, int max) { return money_text(find_name(n), INV(n), flags, v, f, out, max); }
EXPORT int WINAPI GetCurrencyFormatW(LCID l, DWORD flags, LPCWSTR v, const CURRENCYFMTW *f, LPWSTR out, int max) { return money_text(find_id(l), LANGIDFROMLCID(l) == 0x7f, flags, v, f, out, max); }
EXPORT int WINAPI GetNumberFormatA(LCID l, DWORD flags, LPCSTR v, const NUMBERFMTA *f, LPSTR out, int max)
{
	WTMP(w, v);
	WTMP(d, f ? f->lpDecimalSep : NULL);
	WTMP(t, f ? f->lpThousandSep : NULL);
	WCHAR b[300];
	NUMBERFMTW g = { 0 };
	if (f) g = (NUMBERFMTW){ f->NumDigits, f->LeadingZero, f->Grouping, d.s, t.s, f->NegativeOrder };
	return back(b, GetNumberFormatW(l, flags, w.s, f ? &g : NULL, b, COUNT(b)), out, max);
}

/* ---- national domain names: plain ones only --------------------------------------------------------------------------------- */

EXPORT int WINAPI IdnToAscii(DWORD flags, LPCWSTR s, int n, LPWSTR out, int max)
{
	int k = n < 0 ? (int)wcslen(s) + 1 : n;
	(void)flags;
	for (int i = 0; i < k; i++) if (s[i] > 127) return fail(ERROR_INVALID_NAME);
	if (!max) return k;
	if (max < k) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, s, k * 2);
	return k;
}
EXPORT int WINAPI IdnToUnicode(DWORD flags, LPCWSTR s, int n, LPWSTR out, int max) { return IdnToAscii(flags, s, n, out, max); }

EXPORT DWORD WINAPI VerLanguageNameW(DWORD lang, LPWSTR out, DWORD n) { return (DWORD)GetLocaleInfoW(lang & 0xffff, LOCALE_SLANGUAGE, out, (int)n); }
EXPORT DWORD WINAPI VerLanguageNameA(DWORD lang, LPSTR out, DWORD n) { return (DWORD)GetLocaleInfoA(lang & 0xffff, LOCALE_SLANGUAGE, out, (int)n); }
