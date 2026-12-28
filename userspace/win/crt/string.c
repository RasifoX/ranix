/* SPDX-License-Identifier: EUPL-1.2 */
/* string.c: strings and memory; the plain ones (strlen, memcpy ...) are ntdll's */
#include "crt.h"

#define STRUNCATE_ 80
#define EACH(name, wname, ret, wret, PARAMS, WPARAMS, call) \
	EXPORT ret __cdecl name PARAMS { const BOOL w = FALSE; return (ret)call; } \
	EXPORT wret __cdecl wname WPARAMS { const BOOL w = TRUE; return (wret)call; }

/* ---- with the size of the target ------------------------------------------------------------ */

/* s (at most n characters of it) to d[at..max); TRUNCATE_: as many as fit */
INLINE int put_s(void *d, SIZE_T at, SIZE_T max, const void *s, SIZE_T n, BOOL all, BOOL w)
{
	SIZE_T i = at, k = 0;
	for (; i < max && (all || n == TRUNCATE_ || k < n); i++, k++) {
		unsigned c = chr_at(s, k, w);
		chr_set(d, i, c, w);
		if (!c) return 0;
	}
	if (i < max) { chr_set(d, i, 0, w); return 0; }
	if (!all && n == TRUNCATE_) { chr_set(d, max - 1, 0, w); return STRUNCATE_; }
	chr_set(d, 0, 0, w);
	errno = ERANGE;
	bad_param();
	return ERANGE;
}
INLINE int copy_s(void *d, SIZE_T max, const void *s, SIZE_T n, BOOL all, BOOL w)
{
	if (!all && !n && !d && !max) return 0;
	NEED(d && max, EINVAL);
	if (!all && !n) { chr_set(d, 0, 0, w); return 0; }
	if (!s) chr_set(d, 0, 0, w);
	NEED(s, EINVAL);
	return put_s(d, 0, max, s, n, all, w);
}
INLINE int cat_s(void *d, SIZE_T max, const void *s, SIZE_T n, BOOL all, BOOL w)
{
	SIZE_T at = 0;
	if (!all && !n && !d && !max) return 0;
	NEED(d && max, EINVAL);
	if (!s && (all || n)) chr_set(d, 0, 0, w);
	NEED(s || (!all && !n), EINVAL);
	while (at < max && chr_at(d, at, w)) at++;
	if (at == max) chr_set(d, 0, 0, w);
	NEED(at < max, EINVAL);
	return !all && !n ? 0 : put_s(d, at, max, s, n, all, w);
}
EACH(strcpy_s, wcscpy_s, int, int, (char *d, SIZE_T max, const char *s), (WCHAR *d, SIZE_T max, const WCHAR *s), copy_s(d, max, s, 0, TRUE, w))
EACH(strncpy_s, wcsncpy_s, int, int, (char *d, SIZE_T max, const char *s, SIZE_T n), (WCHAR *d, SIZE_T max, const WCHAR *s, SIZE_T n), copy_s(d, max, s, n, FALSE, w))
EACH(strcat_s, wcscat_s, int, int, (char *d, SIZE_T max, const char *s), (WCHAR *d, SIZE_T max, const WCHAR *s), cat_s(d, max, s, 0, TRUE, w))
EACH(strncat_s, wcsncat_s, int, int, (char *d, SIZE_T max, const char *s, SIZE_T n), (WCHAR *d, SIZE_T max, const WCHAR *s, SIZE_T n), cat_s(d, max, s, n, FALSE, w))

INLINE int mem_s(void *d, SIZE_T max, const void *s, SIZE_T n)
{
	if (!n) return 0;
	NEED(d, EINVAL);
	if (!s || max < n) memset(d, 0, max);
	NEED(s, EINVAL);
	if (max < n) { errno = ERANGE; bad_param(); return ERANGE; }
	memmove(d, s, n);
	return 0;
}
EXPORT int __cdecl memcpy_s(void *d, SIZE_T max, const void *s, SIZE_T n) { return mem_s(d, max, s, n); }
EXPORT int __cdecl memmove_s(void *d, SIZE_T max, const void *s, SIZE_T n) { return mem_s(d, max, s, n); }
EXPORT int __cdecl wmemcpy_s(WCHAR *d, SIZE_T max, const WCHAR *s, SIZE_T n) { return mem_s(d, max * 2, s, n * 2); }
EXPORT int __cdecl wmemmove_s(WCHAR *d, SIZE_T max, const WCHAR *s, SIZE_T n) { return mem_s(d, max * 2, s, n * 2); }

/* ---- looking for characters --------------------------------------------------------------------- */

INLINE BOOL has(const void *set, unsigned c, BOOL w) { for (SIZE_T i = 0; chr_at(set, i, w); i++) if (chr_at(set, i, w) == c) return TRUE; return FALSE; }
/* how many characters at the start are in the set (or not) */
INLINE SIZE_T span(const void *s, const void *set, BOOL in, BOOL w)
{
	SIZE_T i = 0;
	if (w) { while (chr_at(s, i, w) && has(set, chr_at(s, i, w), w) == in) i++; return i; }
	BYTE bits[32] = { 0 };
	for (const BYTE *p = set; *p; p++) bits[*p >> 3] |= 1 << (*p & 7);
	for (const BYTE *p = s; p[i] && (bits[p[i] >> 3] >> (p[i] & 7) & 1) == in; ) i++;
	return i;
}
INLINE void *brk(const void *s, const void *set, BOOL w) { SIZE_T i = span(s, set, FALSE, w); return chr_at(s, i, w) ? chr_ptr(s, i, w) : NULL; }
EACH(strspn, wcsspn, SIZE_T, SIZE_T, (const char *s, const char *set), (const WCHAR *s, const WCHAR *set), span(s, set, TRUE, w))
EACH(strcspn, wcscspn, SIZE_T, SIZE_T, (const char *s, const char *set), (const WCHAR *s, const WCHAR *set), span(s, set, FALSE, w))
EACH(strpbrk, wcspbrk, char *, WCHAR *, (const char *s, const char *set), (const WCHAR *s, const WCHAR *set), brk(s, set, w))

INLINE void *token(void *s, const void *set, void **at, BOOL w)
{
	if (!s && !(s = *at)) return NULL;
	s = chr_ptr(s, span(s, set, TRUE, w), w);
	if (!chr_at(s, 0, w)) { *at = s; return NULL; }
	SIZE_T n = span(s, set, FALSE, w);
	*at = chr_ptr(s, n, w);
	if (chr_at(s, n, w)) { chr_set(s, n, 0, w); *at = chr_ptr(s, n + 1, w); }
	return s;
}
EXPORT char *__cdecl strtok(char *s, const char *set) { return token(s, set, (void **)&ptd()->tok, FALSE); }
EXPORT char *__cdecl strtok_s(char *s, const char *set, char **at) { NEED(at && set && (s || *at), NULL); return token(s, set, (void **)at, FALSE); }
EXPORT WCHAR *__cdecl wcstok_s(WCHAR *s, const WCHAR *set, WCHAR **at) { NEED(at && set && (s || *at), NULL); return token(s, set, (void **)at, TRUE); }
#ifdef MSVCRT
EXPORT WCHAR *__cdecl wcstok(WCHAR *s, const WCHAR *set) { return token(s, set, (void **)&ptd()->wtok, TRUE); }
#else
EXPORT WCHAR *__cdecl wcstok(WCHAR *s, const WCHAR *set, WCHAR **at) { return token(s, set, (void **)(at ? at : &ptd()->wtok), TRUE); }
#endif

/* ---- whole strings changed in place ------------------------------------------------------------------- */

INLINE void *cat_n(void *d, const void *s, SIZE_T n, BOOL w)
{
	SIZE_T at = chr_len(d, w), i = 0;
	for (; i < n && chr_at(s, i, w); i++) chr_set(d, at + i, chr_at(s, i, w), w);
	chr_set(d, at + i, 0, w);
	return d;
}
INLINE void *reverse(void *s, BOOL w)
{
	SIZE_T n = chr_len(s, w);
	for (SIZE_T i = 0; i < n / 2; i++) { unsigned c = chr_at(s, i, w); chr_set(s, i, chr_at(s, n - 1 - i, w), w); chr_set(s, n - 1 - i, c, w); }
	return s;
}
INLINE void *fill(void *s, unsigned c, SIZE_T n, BOOL w) { for (SIZE_T i = 0; i < n && chr_at(s, i, w); i++) chr_set(s, i, c, w); return s; }
INLINE int fill_s(void *s, SIZE_T max, unsigned c, SIZE_T n, BOOL w)
{
	NEED(s && max, EINVAL);
	SIZE_T len = w ? wcsnlen(s, max) : strnlen(s, max);
	if (len == max) chr_set(s, 0, 0, w);
	NEED(len < max, EINVAL);
	fill(s, c, n, w);
	return 0;
}
EACH(strncat, wcsncat, char *, WCHAR *, (char *d, const char *s, SIZE_T n), (WCHAR *d, const WCHAR *s, SIZE_T n), cat_n(d, s, n, w))
EACH(_strrev, _wcsrev, char *, WCHAR *, (char *s), (WCHAR *s), reverse(s, w))
EACH(_strset, _wcsset, char *, WCHAR *, (char *s, int c), (WCHAR *s, WCHAR c), fill(s, c, ~(SIZE_T)0, w))
EACH(_strnset, _wcsnset, char *, WCHAR *, (char *s, int c, SIZE_T n), (WCHAR *s, WCHAR c, SIZE_T n), fill(s, c, n, w))
EACH(_strset_s, _wcsset_s, int, int, (char *s, SIZE_T max, int c), (WCHAR *s, SIZE_T max, WCHAR c), fill_s(s, max, c, ~(SIZE_T)0, w))
EACH(_strnset_s, _wcsnset_s, int, int, (char *s, SIZE_T max, int c, SIZE_T n), (WCHAR *s, SIZE_T max, WCHAR c, SIZE_T n), fill_s(s, max, c, n, w))

INLINE void *recase(void *s, BOOL up, struct lcdata *l, BOOL w)
{
	for (SIZE_T i = 0; chr_at(s, i, w); i++) {
		unsigned c = chr_at(s, i, w);
		chr_set(s, i, w ? (up ? up_wide(l, c) : low_wide(l, c)) : (up ? l->up[c] : l->low[c]), w);
	}
	return s;
}
INLINE int recase_s(void *s, SIZE_T max, BOOL up, struct lcdata *l, BOOL w)
{
	NEED(s && max, EINVAL);
	SIZE_T len = w ? wcsnlen(s, max) : strnlen(s, max);
	if (len == max) chr_set(s, 0, 0, w);
	NEED(len < max, EINVAL);
	recase(s, up, l, w);
	return 0;
}
EACH(_strlwr, _wcslwr, char *, WCHAR *, (char *s), (WCHAR *s), recase(s, FALSE, lc_now(), w))
EACH(_strupr, _wcsupr, char *, WCHAR *, (char *s), (WCHAR *s), recase(s, TRUE, lc_now(), w))
EACH(_strlwr_l, _wcslwr_l, char *, WCHAR *, (char *s, locale_t_ l), (WCHAR *s, locale_t_ l), recase(s, FALSE, lc_of(l), w))
EACH(_strupr_l, _wcsupr_l, char *, WCHAR *, (char *s, locale_t_ l), (WCHAR *s, locale_t_ l), recase(s, TRUE, lc_of(l), w))
EACH(_strlwr_s, _wcslwr_s, int, int, (char *s, SIZE_T n), (WCHAR *s, SIZE_T n), recase_s(s, n, FALSE, lc_now(), w))
EACH(_strupr_s, _wcsupr_s, int, int, (char *s, SIZE_T n), (WCHAR *s, SIZE_T n), recase_s(s, n, TRUE, lc_now(), w))
EACH(_strlwr_s_l, _wcslwr_s_l, int, int, (char *s, SIZE_T n, locale_t_ l), (WCHAR *s, SIZE_T n, locale_t_ l), recase_s(s, n, FALSE, lc_of(l), w))
EACH(_strupr_s_l, _wcsupr_s_l, int, int, (char *s, SIZE_T n, locale_t_ l), (WCHAR *s, SIZE_T n, locale_t_ l), recase_s(s, n, TRUE, lc_of(l), w))

/* ---- without regard to case --------------------------------------------------------------------------------- */

INLINE int icmp(const void *a, const void *b, SIZE_T n, struct lcdata *l, BOOL text, BOOL w)
{
	for (SIZE_T i = 0; i < n; i++) {
		unsigned x = chr_at(a, i, w), y = chr_at(b, i, w);
		if (x != y) {
			x = w ? low_wide(l, x) : l->low[x];
			y = w ? low_wide(l, y) : l->low[y];
			if (x != y) return (int)x - (int)y;
		}
		if (text && !x) break;
	}
	return 0;
}
#define MOST 0x7fffffff         /* what the parameter check returns: _NLSCMPERROR */
#define ICMP(l, n) (a && b ? icmp(a, b, n, l, TRUE, w) : (errno = EINVAL, bad_param(), MOST))
EACH(_stricmp, _wcsicmp, int, int, (const char *a, const char *b), (const WCHAR *a, const WCHAR *b), ICMP(lc_now(), ~(SIZE_T)0))
EACH(_strnicmp, _wcsnicmp, int, int, (const char *a, const char *b, size_t n), (const WCHAR *a, const WCHAR *b, size_t n), ICMP(lc_now(), n))
EACH(_stricmp_l, _wcsicmp_l, int, int, (const char *a, const char *b, locale_t_ l), (const WCHAR *a, const WCHAR *b, locale_t_ l), ICMP(lc_of(l), ~(SIZE_T)0))
EACH(_strnicmp_l, _wcsnicmp_l, int, int, (const char *a, const char *b, SIZE_T n, locale_t_ l), (const WCHAR *a, const WCHAR *b, SIZE_T n, locale_t_ l), ICMP(lc_of(l), n))
EXPORT int __cdecl _strcmpi(const char *a, const char *b) { return _stricmp(a, b); }
EXPORT int __cdecl _memicmp(const void *a, const void *b, SIZE_T n) { return icmp(a, b, n, lc_now(), FALSE, FALSE); }
EXPORT int __cdecl _memicmp_l(const void *a, const void *b, SIZE_T n, locale_t_ l) { return icmp(a, b, n, lc_of(l), FALSE, FALSE); }

EXPORT void *__cdecl _memccpy(void *d, const void *s, int c, SIZE_T n)
{
	const BYTE *p = memchr(s, c, n);
	SIZE_T k = p ? (SIZE_T)(p - (const BYTE *)s) + 1 : n;
	memcpy(d, s, k);
	return p ? (char *)d + k : NULL;
}
EXPORT void __cdecl _swab(char *a, char *b, int n) { for (; n > 1; n -= 2, a += 2, b += 2) { char x = a[0], y = a[1]; b[0] = y; b[1] = x; } }

/* ---- the words for errno ------------------------------------------------------------------------------------------ */

static char *const messages[] = {
	"No error", "Operation not permitted", "No such file or directory", "No such process", "Interrupted function call", "Input/output error",
	"No such device or address", "Arg list too long", "Exec format error", "Bad file descriptor", "No child processes", "Resource temporarily unavailable",
	"Not enough space", "Permission denied", "Bad address", "Unknown error", "Resource device", "File exists", "Improper link", "No such device",
	"Not a directory", "Is a directory", "Invalid argument", "Too many open files in system", "Too many open files", "Inappropriate I/O control operation",
	"Unknown error", "File too large", "No space left on device", "Invalid seek", "Read-only file system", "Too many links", "Broken pipe", "Domain error",
	"Result too large", "Unknown error", "Resource deadlock avoided", "Unknown error", "Filename too long", "No locks available", "Function not implemented",
	"Directory not empty", "Illegal byte sequence", "Unknown error",
};
static const char *const more[] = {             /* from 100 on */
	"address in use", "address not available", "address family not supported", "connection already in progress", "bad message", "operation canceled",
	"connection aborted", "connection refused", "connection reset", "destination address required", "host unreachable", "identifier removed",
	"operation in progress", "already connected", "too many symbolic link levels", "message size", "network down", "network reset", "network unreachable",
	"no buffer space", "no message available", "no link", "no message", "no protocol option", "no stream resources", "not a stream", "not connected",
	"state not recoverable", "not a socket", "not supported", "operation not supported", "Unknown error", "value too large", "owner dead", "protocol error",
	"protocol not supported", "wrong protocol type", "stream timeout", "timed out", "text file busy", "operation would block",
};
#ifdef MSVCRT
EXPORT int _sys_nerr = COUNT(messages) - 1;
EXPORT char *_sys_errlist[COUNT(messages)];
void errlist_init(void) { memcpy(_sys_errlist, messages, sizeof messages); }
#else
static int g_nerr = COUNT(messages) - 1;
void errlist_init(void) { }
EXPORT int *__cdecl __sys_nerr(void) { return &g_nerr; }
EXPORT char **__cdecl __sys_errlist(void) { return (char **)messages; }
#endif

static const char *message(int e)
{
	if (UCRT_ && e >= 100 && e < 100 + (int)COUNT(more)) return more[e - 100];
	return (unsigned)e < COUNT(messages) ? messages[e] : "Unknown error";
}
static const char *message_wide(int e, WCHAR *b, SIZE_T n)
{
	const char *s = message(e);
	SIZE_T i = 0;
	for (; s[i] && i + 1 < n; i++) b[i] = (BYTE)s[i];
	b[i] = 0;
	return s;
}
EXPORT char *__cdecl strerror(int e) { struct ptd *p = ptd(); strcpy(p->text, message(e)); return p->text; }
EXPORT WCHAR *__cdecl _wcserror(int e) { struct ptd *p = ptd(); message_wide(e, p->wtext, COUNT(p->wtext)); return p->wtext; }
EXPORT int __cdecl strerror_s(char *b, SIZE_T n, int e) { NEED(b && n, EINVAL); int r = strncpy_s(b, n, message(e), TRUNCATE_); return r == STRUNCATE_ ? 0 : r; }
EXPORT int __cdecl _wcserror_s(WCHAR *b, SIZE_T n, int e) { NEED(b && n, EINVAL); message_wide(e, b, n); return 0; }

/* "TEXT: message\n", or the message alone */
EXPORT int __cdecl _strerror_s(char *b, SIZE_T n, const char *text)
{
	int e = errno;
	NEED(b && n, EINVAL);
	*b = 0;
	if (text && *text) { strncat_s(b, n, text, TRUNCATE_); strncat_s(b, n, ": ", TRUNCATE_); }
	strncat_s(b, n, message(e), TRUNCATE_);
	strncat_s(b, n, "\n", TRUNCATE_);
	return 0;
}
EXPORT char *__cdecl _strerror(const char *text) { struct ptd *p = ptd(); _strerror_s(p->text, sizeof p->text, text); return p->text; }
EXPORT int __cdecl __wcserror_s(WCHAR *b, SIZE_T n, const WCHAR *text)
{
	WCHAR m[64];
	int e = errno;
	NEED(b && n, EINVAL);
	*b = 0;
	if (text && *text) { wcsncat_s(b, n, text, TRUNCATE_); wcsncat_s(b, n, L": ", TRUNCATE_); }
	message_wide(e, m, COUNT(m));
	wcsncat_s(b, n, m, TRUNCATE_);
	wcsncat_s(b, n, L"\n", TRUNCATE_);
	return 0;
}
EXPORT WCHAR *__cdecl __wcserror(const WCHAR *text) { struct ptd *p = ptd(); __wcserror_s(p->wtext, COUNT(p->wtext), text); return p->wtext; }

EXPORT void __cdecl perror(const char *text)
{
	const char *m = message(errno);
	FILE_ *f = std_stream(2);
	SIZE_T n = text ? strlen(text) : 0, k = strlen(m);
	char *b = malloc(n + k + 4), *p = b;
	if (!b) return;
	if (n) { memcpy(p, text, n); p += n; *p++ = ':'; *p++ = ' '; }
	memcpy(p, m, k);
	p += k;
	*p++ = '\n';
	stream_lock(f);
	put_bytes(b, p - b, f);
	stream_unlock(f);
	free(b);
}
EXPORT void __cdecl _wperror(const WCHAR *text) { char *s = text ? narrow(text) : NULL; perror(s); free(s); }
