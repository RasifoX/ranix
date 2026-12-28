/* SPDX-License-Identifier: EUPL-1.2 */
/* string.c: memory and string functions; the C ones are exported too, all our DLLs use them */
#include "ntdll.h"
#include <emmintrin.h>
#include "case.h"               /* made by tools/gencase.py */

#define V(p) _mm_loadu_si128((const __m128i *)(p))
#define S(p, v) _mm_storeu_si128((__m128i *)(p), v)

EXPORT void *memmove(void *to, const void *from, size_t n)
{
	BYTE *d = to;
	const BYTE *s = from;
	if (n <= 16) {
		if (n >= 8) { ULONG64 a = *(const UNALIGNED ULONG64 *)s, b = *(const UNALIGNED ULONG64 *)(s + n - 8); *(UNALIGNED ULONG64 *)d = a; *(UNALIGNED ULONG64 *)(d + n - 8) = b; }
		else if (n >= 4) { ULONG a = *(const UNALIGNED ULONG *)s, b = *(const UNALIGNED ULONG *)(s + n - 4); *(UNALIGNED ULONG *)d = a; *(UNALIGNED ULONG *)(d + n - 4) = b; }
		else if (n) { BYTE a = s[0], b = s[n / 2], c = s[n - 1]; d[0] = a; d[n / 2] = b; d[n - 1] = c; }
		return to;
	}
	if (n <= 32) { __m128i a = V(s), b = V(s + n - 16); S(d, a); S(d + n - 16, b); return to; }
	if (n <= 64) { __m128i a = V(s), b = V(s + 16), c = V(s + n - 32), e = V(s + n - 16); S(d, a); S(d + 16, b); S(d + n - 32, c); S(d + n - 16, e); return to; }
	if ((SIZE_T)(d - s) >= n) {
		/* forward; rep movsb is the fastest there is for long runs on every CPU since 2013 */
		if (n >= 1024) {
			void *di = d;
			const void *si = s;
			__asm__ volatile("rep movsb" : "+D"(di), "+S"(si), "+c"(n) : : "memory");
			return to;
		}
		__m128i tail = V(s + n - 16), tail2 = V(s + n - 32);
		BYTE *end = d + n;
		for (; d < end - 32; d += 32, s += 32) { __m128i a = V(s), b = V(s + 16); S(d, a); S(d + 16, b); }
		S(end - 32, tail2);
		S(end - 16, tail);
		return to;
	}
	__m128i first = V(s), first2 = V(s + 16);
	for (; n > 32; n -= 32) { __m128i a = V(s + n - 16), b = V(s + n - 32); S(d + n - 16, a); S(d + n - 32, b); }
	S(d, first);
	S(d + 16, first2);
	return to;
}

EXPORT void *memcpy(void *to, const void *from, size_t n) { return memmove(to, from, n); }

EXPORT void *memset(void *to, int c, size_t n)
{
	BYTE *d = to;
	ULONG64 v = (BYTE)c * 0x0101010101010101ull;
	if (n < 16) {
		if (n >= 8) { *(UNALIGNED ULONG64 *)d = v; *(UNALIGNED ULONG64 *)(d + n - 8) = v; }
		else if (n >= 4) { *(UNALIGNED ULONG *)d = v; *(UNALIGNED ULONG *)(d + n - 4) = v; }
		else if (n) { d[0] = d[n / 2] = d[n - 1] = c; }
		return to;
	}
	if (n >= 1024) {
		void *di = d;
		__asm__ volatile("rep stosb" : "+D"(di), "+c"(n) : "a"(c) : "memory");
		return to;
	}
	__m128i x = _mm_set1_epi8(c);
	for (SIZE_T i = 0; i + 16 <= n; i += 16) S(d + i, x);
	S(d + n - 16, x);
	return to;
}

EXPORT int memcmp(const void *a, const void *b, size_t n)
{
	const BYTE *x = a, *y = b;
	for (; n >= 16; n -= 16, x += 16, y += 16) {
		int m = _mm_movemask_epi8(_mm_cmpeq_epi8(V(x), V(y))) ^ 0xffff;
		if (m) { m = __builtin_ctz(m); return x[m] - y[m]; }
	}
	for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
	return 0;
}

EXPORT void *memchr(const void *p, int c, size_t n)
{
	const BYTE *s = p;
	for (; n; n--, s++) if (*s == (BYTE)c) return (void *)s;
	return NULL;
}

EXPORT size_t strlen(const char *s)
{
	/* aligned loads never cross into a page the string is not in */
	const char *p = (const char *)((ULONG_PTR)s & ~15ull);
	__m128i z = _mm_setzero_si128();
	ULONG m = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), z)) >> (s - p);
	if (m) return __builtin_ctz(m);
	do { p += 16; m = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), z)); } while (!m);
	return p + __builtin_ctz(m) - s;
}

SIZE_T wlen(const WCHAR *s)
{
	const WCHAR *p = s;
	while (*p) p++;
	return p - s;
}

EXPORT size_t wcslen(const WCHAR *s) { return wlen(s); }
EXPORT int strcmp(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (*(BYTE *)a > *(BYTE *)b) - (*(BYTE *)a < *(BYTE *)b); }
EXPORT int strncmp(const char *a, const char *b, size_t n) { for (; n; n--, a++, b++) { if (*a != *b) return *(BYTE *)a < *(BYTE *)b ? -1 : 1; if (!*a) break; } return 0; }
EXPORT char *strcpy(char *d, const char *s) { memcpy(d, s, strlen(s) + 1); return d; }
EXPORT char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }
EXPORT char *strncpy(char *d, const char *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
EXPORT char *strchr(const char *s, int c) { for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return NULL; } }
EXPORT char *strrchr(const char *s, int c) { const char *r = NULL; for (;; s++) { if (*s == (char)c) r = s; if (!*s) return (char *)r; } }
EXPORT char *strstr(const char *s, const char *f)
{
	SIZE_T n = strlen(f);
	if (!n) return (char *)s;
	for (; (s = strchr(s, *f)); s++) if (!strncmp(s, f, n)) return (char *)s;
	return NULL;
}
EXPORT size_t strnlen(const char *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
EXPORT size_t wcsnlen(const WCHAR *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
EXPORT int wcscmp(const WCHAR *a, const WCHAR *b) { while (*a && *a == *b) a++, b++; return (*a > *b) - (*a < *b); }
EXPORT int wcsncmp(const WCHAR *a, const WCHAR *b, size_t n) { for (; n; n--, a++, b++) { if (*a != *b) return *a < *b ? -1 : 1; if (!*a) break; } return 0; }
EXPORT WCHAR *wcscpy(WCHAR *d, const WCHAR *s) { memcpy(d, s, wlen(s) * 2 + 2); return d; }
EXPORT WCHAR *wcsncpy(WCHAR *d, const WCHAR *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
EXPORT WCHAR *wcscat(WCHAR *d, const WCHAR *s) { wcscpy(d + wlen(d), s); return d; }
EXPORT WCHAR *wcschr(const WCHAR *s, WCHAR c) { for (;; s++) { if (*s == c) return (WCHAR *)s; if (!*s) return NULL; } }
EXPORT WCHAR *wcsrchr(const WCHAR *s, WCHAR c) { const WCHAR *r = NULL; for (;; s++) { if (*s == c) r = s; if (!*s) return (WCHAR *)r; } }
EXPORT WCHAR *wcsstr(const WCHAR *s, const WCHAR *f)
{
	SIZE_T n = wlen(f);
	if (!n) return (WCHAR *)s;
	for (; (s = wcschr(s, *f)); s++) if (!wcsncmp(s, f, n)) return (WCHAR *)s;
	return NULL;
}

/* ---- case: two-level tables of differences, one block for 256 characters ---- */

WCHAR upc(WCHAR c) { return c < 128 ? (c >= 'a' && c <= 'z' ? c - 32 : c) : c + upper_delta[upper_index[c >> 8]][c & 255]; }
WCHAR lowc(WCHAR c) { return c < 128 ? (c >= 'A' && c <= 'Z' ? c + 32 : c) : c + lower_delta[lower_index[c >> 8]][c & 255]; }
EXPORT WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR c) { return upc(c); }
EXPORT WCHAR NTAPI RtlDowncaseUnicodeChar(WCHAR c) { return lowc(c); }
EXPORT WCHAR towupper(WCHAR c) { return upc(c); }
EXPORT WCHAR towlower(WCHAR c) { return lowc(c); }
EXPORT int toupper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
EXPORT int tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int wicmp(const WCHAR *a, const WCHAR *b)
{
	for (;; a++, b++) {
		WCHAR x = *a == *b ? *a : upc(*a), y = *a == *b ? *a : upc(*b);
		if (x != y) return x - y;
		if (!x) return 0;
	}
}

int wnicmp(const WCHAR *a, const WCHAR *b, SIZE_T n)
{
	for (; n; n--, a++, b++) {
		WCHAR x = upc(*a), y = upc(*b);
		if (x != y) return x - y;
		if (!x) return 0;
	}
	return 0;
}

int aicmp(const char *a, const char *b)
{
	for (;; a++, b++) {
		int x = toupper(*(BYTE *)a), y = toupper(*(BYTE *)b);
		if (x != y) return x - y;
		if (!x) return 0;
	}
}

EXPORT int _wcsicmp(const WCHAR *a, const WCHAR *b) { return wicmp(a, b); }
EXPORT int _wcsnicmp(const WCHAR *a, const WCHAR *b, size_t n) { return wnicmp(a, b, n); }
EXPORT int _stricmp(const char *a, const char *b) { return aicmp(a, b); }
EXPORT int _strnicmp(const char *a, const char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		int x = toupper(*(BYTE *)a), y = toupper(*(BYTE *)b);
		if (x != y || !x) return x - y;
	}
	return 0;
}

WCHAR *wdup(const WCHAR *s, SIZE_T n)
{
	WCHAR *d = rx_alloc((n + 1) * sizeof *d);
	if (d) memcpy(d, s, n * sizeof *d);
	return d;
}

/* ---- UTF-8 -------------------------------------------------------------------- */

/* returns the number of WCHARs (without a final 0, which is added when it fits); d = 0 counts */
SIZE_T utf8_to_16(const char *in, SIZE_T n, WCHAR *d, SIZE_T max)
{
	const BYTE *s = (const BYTE *)in, *end = s + n;
	SIZE_T o = 0;
#define PUT(c) do { if (d) { if (o >= max) return o; d[o] = (c); } o++; } while (0)
	while (s < end) {
		ULONG c = *s++;
		int more = c < 0x80 ? 0 : c < 0xc2 ? -1 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : c < 0xf5 ? 3 : -1;
		if (more <= 0) { PUT(more ? 0xfffd : c); continue; }
		ULONG v = c & (0x3f >> more), min = more == 1 ? 0x80 : more == 2 ? 0x800 : 0x10000;
		int i = 0;
		while (i < more && s < end && (*s & 0xc0) == 0x80) { v = v << 6 | (*s++ & 0x3f); i++; }
		if (i < more || v < min || v > 0x10ffff || (v >= 0xd800 && v < 0xe000)) { PUT(0xfffd); continue; }
		if (v >= 0x10000) { v -= 0x10000; PUT(0xd800 | v >> 10); PUT(0xdc00 | (v & 0x3ff)); }
		else PUT(v);
	}
	if (d && o < max) d[o] = 0;
	return o;
#undef PUT
}

SIZE_T utf16_to_8(const WCHAR *s, SIZE_T n, char *d, SIZE_T max)
{
	SIZE_T o = 0;
	for (SIZE_T i = 0; i < n; i++) {
		ULONG c = s[i];
		if (c >= 0xd800 && c < 0xe000) {
			if (c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00);
			else c = 0xfffd;
		}
		int l = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
		if (d) {
			if (o + l > max) return o;
			ULONG v = c;
			for (int k = l - 1; k > 0; k--) { d[o + k] = 0x80 | (v & 63); v >>= 6; }
			d[o] = l == 1 ? c : (0xf00 >> l) | v;
		}
		o += l;
	}
	if (d && o < max) d[o] = 0;
	return o;
}
