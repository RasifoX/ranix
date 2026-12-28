/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * nls.c: code pages, the counted strings (UNICODE_STRING, ANSI_STRING) and the
 * language of the user.
 *
 * The ANSI and OEM code page is UTF-8, as it is for the rest of a Ranix system.
 * RXWIN_ACP=1252 (or a program whose manifest asks for "Legacy") changes it.
 */
#include "ntdll.h"

struct page {
	USHORT cp;
	const WCHAR *high;              /* single byte: 0x80..0xff */
	const WCHAR *single;            /* double byte: what one byte alone means, 0 = none */
	const BYTE *lead;               /* row + 1 of pair[], 0 = no lead byte */
	const WCHAR (*pair)[192];       /* second byte 0x40..0xff */
	USHORT *back;                   /* WCHAR -> byte or two bytes, made at first use */
};
#include "codepages.h"                  /* made by tools/gencp.py */

static ULONG acp = 65001, oemcp = 65001, langid = 0x409;
static BOOLEAN ready;

/* ---- language: LANG=tr_TR.UTF-8 -> 0x041f ------------------------------------------------- */

static const struct { char name[6]; USHORT id, acp, oem; } langs[] = {
	{ "en_US", 0x409, 1252, 437 }, { "en_GB", 0x809, 1252, 850 }, { "tr_TR", 0x41f, 1254, 857 }, { "de_DE", 0x407, 1252, 850 }, { "de_AT", 0xc07, 1252, 850 },
	{ "de_CH", 0x807, 1252, 850 }, { "fr_FR", 0x40c, 1252, 850 }, { "fr_CA", 0xc0c, 1252, 850 }, { "es_ES", 0xc0a, 1252, 850 }, { "es_MX", 0x80a, 1252, 850 },
	{ "it_IT", 0x410, 1252, 850 }, { "pt_BR", 0x416, 1252, 850 }, { "pt_PT", 0x816, 1252, 850 }, { "nl_NL", 0x413, 1252, 850 }, { "sv_SE", 0x41d, 1252, 850 },
	{ "da_DK", 0x406, 1252, 850 }, { "nb_NO", 0x414, 1252, 850 }, { "fi_FI", 0x40b, 1252, 850 }, { "pl_PL", 0x415, 1250, 852 }, { "cs_CZ", 0x405, 1250, 852 },
	{ "sk_SK", 0x41b, 1250, 852 }, { "hu_HU", 0x40e, 1250, 852 }, { "ro_RO", 0x418, 1250, 852 }, { "hr_HR", 0x41a, 1250, 852 }, { "ru_RU", 0x419, 1251, 866 },
	{ "uk_UA", 0x422, 1251, 866 }, { "bg_BG", 0x402, 1251, 866 }, { "el_GR", 0x408, 1253, 737 }, { "he_IL", 0x40d, 1255, 862 }, { "ar_SA", 0x401, 1256, 864 },
	{ "ja_JP", 0x411, 932, 932 }, { "ko_KR", 0x412, 949, 949 }, { "zh_CN", 0x804, 936, 936 }, { "zh_TW", 0x404, 950, 950 }, { "vi_VN", 0x42a, 1258, 1258 },
	{ "th_TH", 0x41e, 874, 874 }, { "az_AZ", 0x42c, 1254, 857 },
};

static void nls_ready(void)
{
	if (ready) return;
	const char *l = unix_env("LC_ALL"), *cp = unix_env("RXWIN_ACP");
	if (!l || !*l) l = unix_env("LANG");
	ULONG a = 1252, o = 437;
	if (l) for (ULONG i = 0; i < COUNT(langs); i++) if (!strncmp(l, langs[i].name, 5)) { langid = langs[i].id; a = langs[i].acp; o = langs[i].oem; break; }
	if (cp && *cp) {
		ULONG v = 0;
		for (const char *p = cp; *p >= '0' && *p <= '9'; p++) v = v * 10 + *p - '0';
		acp = v ? v : a;                /* RXWIN_ACP=legacy: what Windows has for this language */
		oemcp = v ? v : o;
	}
	ready = TRUE;
}

ULONG user_lang(void) { nls_ready(); return langid; }
EXPORT ULONG NTAPI RtxUserLang(void) { return user_lang(); }

/* what 0 = ACP, 1 = OEM; set by kernel32 when the manifest of the program names a code page */
EXPORT ULONG NTAPI RtxCodePage(ULONG which) { nls_ready(); return which ? oemcp : acp; }
EXPORT VOID NTAPI RtxSetCodePage(ULONG a, ULONG o) { nls_ready(); acp = a; oemcp = o; }

static struct page *page(ULONG cp)
{
	nls_ready();
	if (cp == 0 || cp == 3) cp = acp;
	else if (cp == 1) cp = oemcp;
	for (ULONG i = 0; i < COUNT(pages); i++) if (pages[i].cp == cp) return &pages[i];
	return NULL;
}

static const USHORT *back(struct page *p)
{
	if (p->back) return p->back;
	SIZE_T n = 65536 * 2;
	void *m = NULL;
	if (!NT_SUCCESS(NtAllocateVirtualMemory(NtCurrentProcess(), &m, 0, &n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) return NULL;
	USHORT *t = m;
	if (p->high) { for (int i = 255; i > 0; i--) t[i < 128 ? i : p->high[i - 128]] = i; }
	else {
		for (int l = 255; l >= 0; l--) if (p->lead[l]) for (int k = 191; k >= 0; k--) { WCHAR c = p->pair[p->lead[l] - 1][k]; if (c) t[c] = l << 8 | (k + 0x40); }
		for (int i = 255; i > 0; i--) if (p->single[i]) t[p->single[i]] = i;
	}
	if (InterlockedCompareExchangePointer((void **)&p->back, t, NULL)) { n = 0; NtFreeVirtualMemory(NtCurrentProcess(), &m, &n, MEM_RELEASE); }
	return p->back;
}

/* nearest character for those a code page lacks (WideCharToMultiByte without WC_NO_BEST_FIT_CHARS) */
static WCHAR fit(WCHAR c)
{
	static const WCHAR map[][2] = { { 0x2018, '\'' }, { 0x2019, '\'' }, { 0x201c, '"' }, { 0x201d, '"' }, { 0x2013, '-' }, { 0x2014, '-' }, { 0x2026, '.' }, { 0x2022, '*' },
		{ 0x11f, 'g' }, { 0x11e, 'G' }, { 0x131, 'i' }, { 0x130, 'I' }, { 0x15f, 's' }, { 0x15e, 'S' }, { 0x107, 'c' }, { 0x10d, 'c' }, { 0x161, 's' }, { 0x17e, 'z' }, { 0xa0, ' ' } };
	for (ULONG i = 0; i < COUNT(map); i++) if (map[i][0] == c) return map[i][1];
	if (c >= 0xff01 && c <= 0xff5e) return c - 0xff01 + '!';
	return 0;
}

/*
 * The two conversions everything uses. Return the number of units written (or
 * needed, when d is NULL); *bad counts what could not be converted. A full
 * buffer ends with ~0.
 */
EXPORT SIZE_T NTAPI RtxToWide(ULONG cp, const char *s, SIZE_T n, WCHAR *d, SIZE_T max, ULONG *bad)
{
	const BYTE *b = (const BYTE *)s;
	struct page *p = NULL;
	SIZE_T o = 0;
	ULONG wrong = 0;
	nls_ready();
	if (cp == 0 || cp == 3) cp = acp; else if (cp == 1) cp = oemcp;
	if (cp == 65001) {
		/* plain text first */
		SIZE_T i = 0;
		if (d) { while (i < n && i < max && b[i] < 128) { d[i] = b[i]; i++; } } else while (i < n && b[i] < 128) i++;
		if (i == n) { if (bad) *bad = 0; return i; }
		SIZE_T need = utf8_to_16(s + i, n - i, NULL, 0) + i;
		if (bad) { for (SIZE_T k = i; k < n; ) {
			ULONG c = b[k];
			int m = c < 0x80 ? 1 : c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c < 0xf5 ? 4 : 0;
			if (!m || k + m > n || (m > 2 && ((c == 0xe0 && b[k + 1] < 0xa0) || (c == 0xed && b[k + 1] > 0x9f) || (c == 0xf0 && b[k + 1] < 0x90) || (c == 0xf4 && b[k + 1] > 0x8f)))) { wrong++; k++; continue; }
			int j = 1;
			while (j < m && (b[k + j] & 0xc0) == 0x80) j++;
			if (j < m) wrong++;
			k += j;
		} *bad = wrong; }
		if (!d) return need;
		if (need > max) return ~(SIZE_T)0;
		return utf8_to_16(s + i, n - i, d + i, max - i) + i;
	}
	if (cp == 65000 || !(p = page(cp))) { if (bad) *bad = ~0u; return 0; }
	for (SIZE_T i = 0; i < n; i++, o++) {
		WCHAR c;
		if (p->high) c = b[i] < 128 ? b[i] : p->high[b[i] - 128];
		else if (p->lead[b[i]] && i + 1 < n) {
			c = b[i + 1] >= 0x40 ? p->pair[p->lead[b[i]] - 1][b[i + 1] - 0x40] : 0;
			i++;
			if (!c) { c = 0x30fb; wrong++; }
		} else { c = p->single[b[i]]; if (!c && b[i]) { c = '?'; wrong++; } }
		if (d) { if (o >= max) return ~(SIZE_T)0; d[o] = c; }
	}
	if (bad) *bad = wrong;
	return o;
}

/* def: the character for what cannot be converted (NULL = '?'); strict: no near matches */
EXPORT SIZE_T NTAPI RtxFromWide(ULONG cp, const WCHAR *s, SIZE_T n, char *d, SIZE_T max, const char *def, BOOL strict, ULONG *bad)
{
	SIZE_T o = 0;
	ULONG wrong = 0;
	struct page *p;
	nls_ready();
	if (cp == 0 || cp == 3) cp = acp; else if (cp == 1) cp = oemcp;
	if (cp == 65001) {
		SIZE_T i = 0;
		if (d) { while (i < n && i < max && s[i] < 128) { d[i] = s[i]; i++; } } else while (i < n && s[i] < 128) i++;
		if (bad) { for (SIZE_T k = i; k < n; k++) if (s[k] >= 0xd800 && s[k] < 0xe000) { if (s[k] < 0xdc00 && k + 1 < n && s[k + 1] >= 0xdc00 && s[k + 1] < 0xe000) k++; else wrong++; } *bad = wrong; }
		if (i == n) return i;
		SIZE_T need = utf16_to_8(s + i, n - i, NULL, 0) + i;
		if (!d) return need;
		if (need > max) return ~(SIZE_T)0;
		return utf16_to_8(s + i, n - i, d + i, max - i) + i;
	}
	const USHORT *t;
	if (!(p = page(cp)) || !(t = back(p))) { if (bad) *bad = ~0u; return 0; }
	for (SIZE_T i = 0; i < n; i++) {
		ULONG v = t[s[i]];
		if (!v && s[i]) {
			WCHAR f = strict ? 0 : fit(s[i]);
			v = f ? t[f] : 0;
			if (!v) { v = (BYTE)(def ? def[0] : '?'); wrong++; if (s[i] >= 0xd800 && s[i] < 0xdc00 && i + 1 < n) i++; }
		}
		if (v > 255) { if (d) { if (o + 2 > max) return ~(SIZE_T)0; d[o] = v >> 8; d[o + 1] = v; } o += 2; }
		else { if (d) { if (o >= max) return ~(SIZE_T)0; d[o] = v; } o++; }
	}
	if (bad) *bad = wrong;
	return o;
}

/* 0 = unknown, 1..4 = longest character; lead (32 bytes) gets a bit for every lead byte */
EXPORT ULONG NTAPI RtxCodePageInfo(ULONG cp, ULONG *real, BYTE *lead)
{
	nls_ready();
	if (cp == 0 || cp == 3) cp = acp; else if (cp == 1) cp = oemcp;
	if (real) *real = cp;
	if (lead) memset(lead, 0, 32);
	if (cp == 65001) return 4;
	if (cp == 65000) return 5;
	struct page *p = page(cp);
	if (!p) return 0;
	if (p->high) return 1;
	if (lead) for (int i = 0; i < 256; i++) if (p->lead[i]) lead[i / 8] |= 1 << (i & 7);
	return 2;
}

/* ---- Rtl conversions (sizes in bytes) ------------------------------------------------------------ */

static NTSTATUS to_wide(ULONG cp, PWSTR d, ULONG max, PULONG got, PCCH s, ULONG n)
{
	SIZE_T need = RtxToWide(cp, s, n, NULL, 0, NULL), k = need;
	if (!d) { if (got) *got = need * 2; return STATUS_SUCCESS; }
	if (need * 2 > max) {
		WCHAR *t = rx_alloc(need * 2 + 2);
		RtxToWide(cp, s, n, t, need, NULL);
		k = max / 2;
		memcpy(d, t, k * 2);
		rx_free(t);
	} else RtxToWide(cp, s, n, d, max / 2, NULL);
	if (got) *got = k * 2;
	return k < need ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

static NTSTATUS from_wide(ULONG cp, PCHAR d, ULONG max, PULONG got, PCWCH s, ULONG bytes)
{
	SIZE_T need = RtxFromWide(cp, s, bytes / 2, NULL, 0, NULL, FALSE, NULL), k = need;
	if (!d) { if (got) *got = need; return STATUS_SUCCESS; }
	if (need > max) {
		char *t = rx_alloc(need + 1);
		RtxFromWide(cp, s, bytes / 2, t, need, NULL, FALSE, NULL);
		k = max;
		memcpy(d, t, k);
		rx_free(t);
	} else RtxFromWide(cp, s, bytes / 2, d, max, NULL, FALSE, NULL);
	if (got) *got = k;
	return k < need ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlMultiByteToUnicodeN(PWSTR d, ULONG max, PULONG got, PCCH s, ULONG n) { NTSTATUS st = to_wide(0, d, max, got, s, n); return st == STATUS_BUFFER_TOO_SMALL ? STATUS_SUCCESS : st; }
EXPORT NTSTATUS NTAPI RtlUnicodeToMultiByteN(PCHAR d, ULONG max, PULONG got, PCWCH s, ULONG n) { NTSTATUS st = from_wide(0, d, max, got, s, n); return st == STATUS_BUFFER_TOO_SMALL ? STATUS_SUCCESS : st; }
EXPORT NTSTATUS NTAPI RtlOemToUnicodeN(PWSTR d, ULONG max, PULONG got, PCCH s, ULONG n) { to_wide(1, d, max, got, s, n); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlUnicodeToOemN(PCHAR d, ULONG max, PULONG got, PCWCH s, ULONG n) { from_wide(1, d, max, got, s, n); return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI RtlUTF8ToUnicodeN(PWSTR d, ULONG max, PULONG got, PCCH s, ULONG n) { return to_wide(65001, d, max, got, s, n); }
EXPORT NTSTATUS NTAPI RtlUnicodeToUTF8N(PCHAR d, ULONG max, PULONG got, PCWCH s, ULONG n) { return from_wide(65001, d, max, got, s, n); }
EXPORT NTSTATUS NTAPI RtlMultiByteToUnicodeSize(PULONG got, PCCH s, ULONG n) { return to_wide(0, NULL, 0, got, s, n); }
EXPORT NTSTATUS NTAPI RtlUnicodeToMultiByteSize(PULONG got, PCWCH s, ULONG n) { return from_wide(0, NULL, 0, got, s, n); }

EXPORT VOID NTAPI RtlInitUnicodeString(PUNICODE_STRING u, PCWSTR s)
{
	SIZE_T n = s ? wlen(s) * 2 : 0;
	if (n > 0xfffc) n = 0xfffc;
	*u = (UNICODE_STRING){ n, s ? n + 2 : 0, (WCHAR *)s };
}
EXPORT NTSTATUS NTAPI RtlInitUnicodeStringEx(PUNICODE_STRING u, PCWSTR s) { if (s && wlen(s) > 0x7ffe) return STATUS_NAME_TOO_LONG; RtlInitUnicodeString(u, s); return STATUS_SUCCESS; }
EXPORT VOID NTAPI RtlInitAnsiString(PANSI_STRING a, PCSTR s) { SIZE_T n = s ? strlen(s) : 0; if (n > 0xfffe) n = 0xfffe; *a = (ANSI_STRING){ n, s ? n + 1 : 0, (char *)s }; }
EXPORT VOID NTAPI RtlInitString(PANSI_STRING a, PCSTR s) { RtlInitAnsiString(a, s); }
EXPORT NTSTATUS NTAPI RtlInitAnsiStringEx(PANSI_STRING a, PCSTR s) { if (s && strlen(s) > 0xfffe) return STATUS_NAME_TOO_LONG; RtlInitAnsiString(a, s); return STATUS_SUCCESS; }

EXPORT NTSTATUS NTAPI RtlAnsiStringToUnicodeString(PUNICODE_STRING u, PCANSI_STRING a, BOOLEAN make)
{
	SIZE_T n = RtxToWide(0, a->Buffer, a->Length, NULL, 0, NULL);
	if (n > 0x7ffe) return STATUS_INVALID_PARAMETER_2;
	if (make) { if (!(u->Buffer = rx_alloc(n * 2 + 2))) return STATUS_NO_MEMORY; u->MaximumLength = n * 2 + 2; }
	else if (n * 2 + 2 > u->MaximumLength) return STATUS_BUFFER_OVERFLOW;
	RtxToWide(0, a->Buffer, a->Length, u->Buffer, n, NULL);
	u->Buffer[n] = 0;
	u->Length = n * 2;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlUnicodeStringToAnsiString(PANSI_STRING a, PCUNICODE_STRING u, BOOLEAN make)
{
	SIZE_T n = RtxFromWide(0, u->Buffer, u->Length / 2, NULL, 0, NULL, FALSE, NULL);
	if (n > 0xfffe) return STATUS_INVALID_PARAMETER_2;
	if (make) { if (!(a->Buffer = rx_alloc(n + 1))) return STATUS_NO_MEMORY; a->MaximumLength = n + 1; }
	else if (n + 1 > a->MaximumLength) return STATUS_BUFFER_OVERFLOW;
	RtxFromWide(0, u->Buffer, u->Length / 2, a->Buffer, n, NULL, FALSE, NULL);
	a->Buffer[n] = 0;
	a->Length = n;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlOemStringToUnicodeString(PUNICODE_STRING u, PCANSI_STRING a, BOOLEAN make) { return RtlAnsiStringToUnicodeString(u, a, make); }
EXPORT NTSTATUS NTAPI RtlUnicodeStringToOemString(PANSI_STRING a, PCUNICODE_STRING u, BOOLEAN make) { return RtlUnicodeStringToAnsiString(a, u, make); }
EXPORT VOID NTAPI RtlFreeUnicodeString(PUNICODE_STRING u) { rx_free(u->Buffer); memset(u, 0, sizeof *u); }
EXPORT VOID NTAPI RtlFreeAnsiString(PANSI_STRING a) { rx_free(a->Buffer); memset(a, 0, sizeof *a); }
EXPORT VOID NTAPI RtlFreeOemString(PANSI_STRING a) { RtlFreeAnsiString(a); }
EXPORT BOOLEAN NTAPI RtlCreateUnicodeString(PUNICODE_STRING u, PCWSTR s) { WCHAR *d = wdup(s, wlen(s)); RtlInitUnicodeString(u, d); return d != NULL; }
EXPORT BOOLEAN NTAPI RtlCreateUnicodeStringFromAsciiz(PUNICODE_STRING u, PCSTR s) { ANSI_STRING a; RtlInitAnsiString(&a, s); return NT_SUCCESS(RtlAnsiStringToUnicodeString(u, &a, TRUE)); }

EXPORT LONG NTAPI RtlCompareUnicodeStrings(PCWCH a, SIZE_T n, PCWCH b, SIZE_T m, BOOLEAN nocase)
{
	SIZE_T k = n < m ? n : m;
	for (SIZE_T i = 0; i < k; i++) {
		int d = nocase ? (int)upc(a[i]) - (int)upc(b[i]) : (int)a[i] - (int)b[i];
		if (d) return d;
	}
	return (LONG)(n - m);
}
EXPORT LONG NTAPI RtlCompareUnicodeString(PCUNICODE_STRING a, PCUNICODE_STRING b, BOOLEAN nocase) { return RtlCompareUnicodeStrings(a->Buffer, a->Length / 2, b->Buffer, b->Length / 2, nocase); }
EXPORT BOOLEAN NTAPI RtlEqualUnicodeString(PCUNICODE_STRING a, PCUNICODE_STRING b, BOOLEAN nocase) { return a->Length == b->Length && !RtlCompareUnicodeString(a, b, nocase); }
EXPORT BOOLEAN NTAPI RtlPrefixUnicodeString(PCUNICODE_STRING a, PCUNICODE_STRING b, BOOLEAN nocase) { return a->Length <= b->Length && !RtlCompareUnicodeStrings(a->Buffer, a->Length / 2, b->Buffer, a->Length / 2, nocase); }
EXPORT BOOLEAN NTAPI RtlEqualString(PCANSI_STRING a, PCANSI_STRING b, BOOLEAN nocase) { return a->Length == b->Length && !(nocase ? _strnicmp(a->Buffer, b->Buffer, a->Length) : strncmp(a->Buffer, b->Buffer, a->Length)); }

EXPORT VOID NTAPI RtlCopyUnicodeString(PUNICODE_STRING d, PCUNICODE_STRING s)
{
	USHORT n = s ? s->Length < d->MaximumLength ? s->Length : d->MaximumLength : 0;
	if (n) memcpy(d->Buffer, s->Buffer, n);
	d->Length = n;
	if (n + 2 <= d->MaximumLength) d->Buffer[n / 2] = 0;
}

EXPORT NTSTATUS NTAPI RtlAppendUnicodeToString(PUNICODE_STRING d, PCWSTR s)
{
	SIZE_T n = s ? wlen(s) * 2 : 0;
	if (d->Length + n > d->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
	memcpy((BYTE *)d->Buffer + d->Length, s, n);
	d->Length += n;
	if (d->Length + 2 <= d->MaximumLength) d->Buffer[d->Length / 2] = 0;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlAppendUnicodeStringToString(PUNICODE_STRING d, PCUNICODE_STRING s)
{
	if (d->Length + s->Length > d->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
	memcpy((BYTE *)d->Buffer + d->Length, s->Buffer, s->Length);
	d->Length += s->Length;
	if (d->Length + 2 <= d->MaximumLength) d->Buffer[d->Length / 2] = 0;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlDuplicateUnicodeString(ULONG flags, PCUNICODE_STRING s, PUNICODE_STRING d)
{
	(void)flags;
	d->Buffer = wdup(s->Buffer, s->Length / 2);
	d->Length = s->Length;
	d->MaximumLength = s->Length + 2;
	return d->Buffer ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

EXPORT NTSTATUS NTAPI RtlUpcaseUnicodeString(PUNICODE_STRING d, PCUNICODE_STRING s, BOOLEAN make)
{
	if (make) { d->Buffer = rx_alloc(s->Length + 2); d->MaximumLength = s->Length + 2; }
	else if (d->MaximumLength < s->Length) return STATUS_BUFFER_OVERFLOW;
	for (ULONG i = 0; i < s->Length / 2u; i++) d->Buffer[i] = upc(s->Buffer[i]);
	d->Length = s->Length;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlDowncaseUnicodeString(PUNICODE_STRING d, PCUNICODE_STRING s, BOOLEAN make)
{
	if (make) { d->Buffer = rx_alloc(s->Length + 2); d->MaximumLength = s->Length + 2; }
	else if (d->MaximumLength < s->Length) return STATUS_BUFFER_OVERFLOW;
	for (ULONG i = 0; i < s->Length / 2u; i++) d->Buffer[i] = lowc(s->Buffer[i]);
	d->Length = s->Length;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlHashUnicodeString(PCUNICODE_STRING s, BOOLEAN nocase, ULONG alg, PULONG h)
{
	ULONG v = 0;
	if (alg > 1) return STATUS_INVALID_PARAMETER;
	for (ULONG i = 0; i < s->Length / 2u; i++) v = v * 65599 + (nocase ? upc(s->Buffer[i]) : s->Buffer[i]);
	*h = v;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlUnicodeStringToInteger(PCUNICODE_STRING s, ULONG base, PULONG out)
{
	const WCHAR *p = s->Buffer, *e = p + s->Length / 2;
	BOOL neg = FALSE;
	ULONG v = 0;
	while (p < e && *p <= ' ') p++;
	if (p < e && (*p == '-' || *p == '+')) neg = *p++ == '-';
	if (!base) {
		base = 10;
		if (p + 1 < e && *p == '0') { WCHAR c = p[1] | 32; if (c == 'x') base = 16; else if (c == 'o') base = 8; else if (c == 'b') base = 2; if (base != 10) p += 2; }
	}
	for (; p < e; p++) {
		ULONG d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	*out = neg ? -v : v;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlIntegerToUnicodeString(ULONG v, ULONG base, PUNICODE_STRING s)
{
	WCHAR t[34];
	int n = 34;
	if (!base) base = 10;
	t[--n] = 0;
	do { ULONG d = v % base; t[--n] = d < 10 ? '0' + d : 'A' + d - 10; v /= base; } while (v);
	SIZE_T l = (33 - n) * 2;
	if (l + 2 > s->MaximumLength) return STATUS_BUFFER_OVERFLOW;
	memcpy(s->Buffer, t + n, l + 2);
	s->Length = l;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlGUIDFromString(PCUNICODE_STRING s, GUID *g)
{
	const WCHAR *p = s->Buffer;
	ULONG64 v[11] = { 0 };
	static const BYTE len[11] = { 8, 4, 4, 2, 2, 2, 2, 2, 2, 2, 2 };
	if (s->Length != 76 || p[0] != '{' || p[37] != '}') return STATUS_INVALID_PARAMETER;
	p++;
	for (int i = 0; i < 11; i++) {
		for (int k = 0; k < len[i]; k++, p++) {
			ULONG c = *p, d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 99;
			if (d > 15) return STATUS_INVALID_PARAMETER;
			v[i] = v[i] << 4 | d;
		}
		if (i < 3 || i == 4) if (*p++ != '-') return STATUS_INVALID_PARAMETER;
	}
	g->Data1 = v[0]; g->Data2 = v[1]; g->Data3 = v[2];
	for (int i = 0; i < 8; i++) g->Data4[i] = v[3 + i];
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlStringFromGUID(const GUID *g, PUNICODE_STRING s)
{
	char t[48];
	int n = rx_snprintf(t, sizeof t, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
	s->Buffer = rx_alloc(n * 2 + 2);
	for (int i = 0; i <= n; i++) s->Buffer[i] = t[i];
	s->Length = n * 2;
	s->MaximumLength = n * 2 + 2;
	return STATUS_SUCCESS;
}
