/* SPDX-License-Identifier: EUPL-1.2 */
/* scanf.c: formatted input */
#include "crt.h"

enum { Z_NONE, Z_CHAR, Z_SHORT, Z_LONG, Z_64, Z_WIDE };
#define IS_DIGIT(c) ((unsigned)(c) - '0' < 10)
#define IS_HEX(c) (IS_DIGIT(c) || ((unsigned)(c) | 32) - 'a' < 6)

#define T char
#define WIDE 0
#define F(name) n_##name
#include "scan.h"
#undef T
#undef WIDE
#undef F
#define T WCHAR
#define WIDE 1
#define F(name) w_##name
#include "scan.h"
#undef T
#undef WIDE
#undef F

int scan_narrow(const char *s, SIZE_T n, FILE_ *f, ULONG64 opt, const char *fmt, struct lcdata *l, va_list a)
{
	struct n_in i = { s, n > INT_MAX ? NULL : s + n, f, 0 };
	NEED(fmt && (s || f), -1);
	if (f) stream_lock(f);
	int r = n_scan(&i, opt, fmt, l, a);
	if (f) stream_unlock(f);
	return r;
}
int scan_wide(const WCHAR *s, SIZE_T n, FILE_ *f, ULONG64 opt, const WCHAR *fmt, struct lcdata *l, va_list a)
{
	struct w_in i = { s, n > INT_MAX ? NULL : s + n, f, 0 };
	NEED(fmt && (s || f), -1);
	if (f) stream_lock(f);
	int r = w_scan(&i, opt, fmt, l, a);
	if (f) stream_unlock(f);
	return r;
}

#define ALL ((SIZE_T)-1)

#ifndef MSVCRT

EXPORT int __cdecl __stdio_common_vfscanf(ULONG64 o, FILE_ *f, const char *fmt, locale_t_ l, va_list a) { return scan_narrow(NULL, 0, f, o, fmt, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfwscanf(ULONG64 o, FILE_ *f, const WCHAR *fmt, locale_t_ l, va_list a) { return scan_wide(NULL, 0, f, o, fmt, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsscanf(ULONG64 o, const char *s, SIZE_T n, const char *fmt, locale_t_ l, va_list a) { return scan_narrow(s, n, NULL, o, fmt, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vswscanf(ULONG64 o, const WCHAR *s, SIZE_T n, const WCHAR *fmt, locale_t_ l, va_list a) { return scan_wide(s, n, NULL, o, fmt, lc_of(l), a); }

#else

#define FAMILY(name, lname, sname, slname, ARGS, C, call) \
	EXPORT int __cdecl name(ARGS() const C *fmt, ...) { struct lcdata *l = lc_now(); ULONG64 o = SF_LEGACY_WIDE; va_list a; va_start(a, fmt); int r = call; va_end(a); return r; } \
	EXPORT int __cdecl lname(ARGS() const C *fmt, locale_t_ loc, ...) { struct lcdata *l = lc_of(loc); ULONG64 o = SF_LEGACY_WIDE; va_list a; va_start(a, loc); int r = call; va_end(a); return r; } \
	EXPORT int __cdecl sname(ARGS() const C *fmt, ...) { struct lcdata *l = lc_now(); ULONG64 o = SF_LEGACY_WIDE | SF_SECURE; va_list a; va_start(a, fmt); int r = call; va_end(a); return r; } \
	EXPORT int __cdecl slname(ARGS() const C *fmt, locale_t_ loc, ...) { struct lcdata *l = lc_of(loc); ULONG64 o = SF_LEGACY_WIDE | SF_SECURE; va_list a; va_start(a, loc); int r = call; va_end(a); return r; }
#define NONE()
#define FILE_ARG() FILE_ *f,
#define STR() const char *s,
#define WSTR() const WCHAR *s,
#define STR_N() const char *s, SIZE_T n,
#define WSTR_N() const WCHAR *s, SIZE_T n,

FAMILY(scanf, _scanf_l, scanf_s, _scanf_s_l, NONE, char, scan_narrow(NULL, 0, std_stream(0), o, fmt, l, a))
FAMILY(wscanf, _wscanf_l, wscanf_s, _wscanf_s_l, NONE, WCHAR, scan_wide(NULL, 0, std_stream(0), o, fmt, l, a))
FAMILY(fscanf, _fscanf_l, fscanf_s, _fscanf_s_l, FILE_ARG, char, scan_narrow(NULL, 0, f, o, fmt, l, a))
FAMILY(fwscanf, _fwscanf_l, fwscanf_s, _fwscanf_s_l, FILE_ARG, WCHAR, scan_wide(NULL, 0, f, o, fmt, l, a))
FAMILY(sscanf, _sscanf_l, sscanf_s, _sscanf_s_l, STR, char, scan_narrow(s, ALL, NULL, o, fmt, l, a))
FAMILY(swscanf, _swscanf_l, swscanf_s, _swscanf_s_l, WSTR, WCHAR, scan_wide(s, ALL, NULL, o, fmt, l, a))
FAMILY(_snscanf, _snscanf_l, _snscanf_s, _snscanf_s_l, STR_N, char, scan_narrow(s, n, NULL, o, fmt, l, a))
FAMILY(_snwscanf, _snwscanf_l, _snwscanf_s, _snwscanf_s_l, WSTR_N, WCHAR, scan_wide(s, n, NULL, o, fmt, l, a))

#endif
