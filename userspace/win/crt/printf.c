/* SPDX-License-Identifier: EUPL-1.2 */
/* printf.c: formatted output */
#include "crt.h"

#define F_LEFT  1
#define F_PLUS  2
#define F_SPACE 4
#define F_ALT   8
#define F_ZERO  16
enum { Z_NONE, Z_CHAR, Z_SHORT, Z_LONG, Z_64, Z_WIDE };
enum { K_INT = 1, K_I64, K_DBL, K_PTR };
#define MAX_ARGS 100

struct spec { int flags, width, prec, size, arg; };
union arg { LONG64 i; double d; void *p; };
struct args {
	va_list ap;
	BYTE *list;             /* positional: not NULL */
	union arg *v;           /* and their values, once they are known */
	BOOL bad, plain;
};
static int g_count_output;
EXPORT int __cdecl _set_printf_count_output(int on) { int o = g_count_output; g_count_output = on != 0; return o; }
EXPORT int __cdecl _get_printf_count_output(void) { return g_count_output; }

static union arg next_arg(struct args *a, int kind, int at)
{
	union arg v = { 0 };
	if (a->list) {
		if (a->v) return a->v[at > MAX_ARGS ? 0 : at];
		if (!at) a->plain = TRUE;
		else if (at > MAX_ARGS) a->bad = TRUE;
		else a->list[at] = kind;
		return v;
	}
	switch (kind) {
	case K_INT: v.i = va_arg(a->ap, int); break;
	case K_I64: v.i = va_arg(a->ap, LONG64); break;
	case K_DBL: v.d = va_arg(a->ap, double); break;
	default: v.p = va_arg(a->ap, void *);
	}
	return v;
}

static ULONG64 bits_of(double v) { union { double d; ULONG64 u; } x = { v }; return x.u; }
static BOOL signbit_of(double v) { return bits_of(v) >> 63; }

/* [e|p] sign digits */
static int put_exp(char *o, char letter, int e, int digits)
{
	char t[8];
	int n = 0, k = 0;
	o[n++] = letter;
	o[n++] = e < 0 ? '-' : '+';
	if (e < 0) e = -e;
	do t[k++] = '0' + e % 10; while (e /= 10);
	while (k < digits) t[k++] = '0';
	while (k) o[n++] = t[--k];
	return n;
}

/* infinity and what is not a number, in the words of each runtime */
static int special_text(ULONG64 u, unsigned conv, struct spec *s, char *o, int *dot)
{
	BOOL inf = !(u << 12), quiet = u >> 51 & 1, ind = u == 0xfff8000000000000ull;
	s->flags &= UCRT_ ? ~F_ZERO : ~0;
	if (UCRT_) {
		strcpy(o, inf ? "inf" : ind ? "nan(ind)" : quiet ? "nan" : "nan(snan)");
		if (conv < 'a') for (char *p = o; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;
		return (int)strlen(o);
	}
	int n = s->prec < 0 ? 6 : s->prec;
	strcpy(o, inf ? "1.#INF" : ind ? "1.#IND" : quiet ? "1.#QNAN" : "1.#SNAN");
	int k = (int)strlen(o);
	if ((conv | 32) == 'g') n = k - 2;
	if (n > 100) n = 100;
	while (k < n + 2) o[k++] = '0';
	*dot = n ? 1 : -1;
	return n ? n + 2 : 1;
}

/*
 * The text of |v| without sign and 0x. *dot: where the point stands (the
 * locale's one replaces it); *zeros more zeros belong in front of o[*at].
 */
static int float_text(double v, unsigned conv, struct spec *s, ULONG64 opt, char *o, int *dot, int *at, LONG64 *zeros)
{
	char d[DIGITS_MAX];
	ULONG64 u = bits_of(v) & ~(1ull << 63);
	unsigned c = conv | 32;
	int prec = s->prec, point, n = 0, nd;
	char letter = conv < 'a' ? 'E' : 'e';
	if (u >> 52 == 0x7ff) return special_text(bits_of(v), conv, s, o, dot);

	if (c == 'a') {
		int e = u >> 52;
		ULONG64 m = u & 0xfffffffffffffull;
		const char *hex = conv == 'a' ? "0123456789abcdef" : "0123456789ABCDEF";
		if (e) m |= 1ull << 52; else e = m ? 1 : 1023;
		e -= 1023;
		if (prec < 0) prec = 13;
		if (prec < 13) {                /* round to even */
			int drop = 52 - 4 * prec;
			ULONG64 rest = m & ((1ull << drop) - 1), half = 1ull << (drop - 1);
			m >>= drop;
			if (rest > half || (rest == half && (m & 1))) m++;
			m <<= drop;
		}
		o[n++] = hex[m >> 52];
		if (prec || (s->flags & F_ALT)) { *dot = n; o[n++] = '.'; }
		for (int i = 0; i < prec && i < 13; i++) o[n++] = hex[m >> (48 - 4 * i) & 15];
		if (prec > 13) { *zeros = prec - 13; *at = n; }
		return n + put_exp(o + n, conv == 'a' ? 'p' : 'P', e, 1);
	}

	int want = prec < 0 ? 6 : prec, keep = want > 1090 ? 1090 : want;
	BOOL even = (opt & PF_HALF_EVEN) != 0;
	int exp_digits = opt & PF_EXP3 ? 3 : 2;
	if (c == 'g') {
		if (!want) want = keep = 1;
		nd = float_digits(v, FALSE, keep, even, d, &point);
		int x = point - 1;
		if (!(s->flags & F_ALT)) { while (nd > 1 && d[nd - 1] == '0') nd--; want = keep = nd; }
		if (x < -4 || x >= (s->prec < 0 ? 6 : s->prec ? s->prec : 1)) goto exponent;
		/* without one: the digits around the point */
		if (point <= 0) {
			o[n++] = '0';
			*dot = n;
			o[n++] = '.';
			for (int i = point; i < 0; i++) o[n++] = '0';
			memcpy(o + n, d, nd);
			n += nd;
		} else {
			for (int i = 0; i < point; i++) o[n++] = i < nd ? d[i] : '0';
			if (nd > point || (s->flags & F_ALT)) { *dot = n; o[n++] = '.'; }
			if (nd > point) { memcpy(o + n, d + point, nd - point); n += nd - point; }
		}
		*zeros = want - keep;
		*at = n;
		return n;
	}
	if (c == 'f') {
		nd = float_digits(v, TRUE, keep, even, d, &point);
		if (!point) o[n++] = '0';
		memcpy(o + n, d, point);
		n += point;
		if (want || (s->flags & F_ALT)) { *dot = n; o[n++] = '.'; }
		memcpy(o + n, d + point, nd - point);
		n += nd - point;
		*zeros = want - keep;
		*at = n;
		return n;
	}
	want++;
	keep++;
	nd = float_digits(v, FALSE, keep, even, d, &point);
exponent:
	o[n++] = d[0];
	if (nd > 1 || (s->flags & F_ALT)) { *dot = n; o[n++] = '.'; }
	memcpy(o + n, d + 1, nd - 1);
	n += nd - 1;
	*zeros = want - keep;
	*at = n;
	return n + put_exp(o + n, letter, u ? point - 1 : 0, exp_digits);
}

#define T char
#define WIDE 0
#define F(name) n_##name
#include "format.h"
#undef T
#undef WIDE
#undef F
#define T WCHAR
#define WIDE 1
#define F(name) w_##name
#include "format.h"
#undef T
#undef WIDE
#undef F

int format_narrow(char *b, SIZE_T room, FILE_ *f, ULONG64 opt, const char *fmt, struct lcdata *l, va_list ap)
{
	struct n_out o;
	o.total = 0;
	o.f = f;
	o.bad = FALSE;
	if (!f) {
		o.p = b;
		o.end = b + (b ? room > (SIZE_T)(~(ULONG_PTR)0 - (ULONG_PTR)b) ? ~(ULONG_PTR)0 - (ULONG_PTR)b : room : 0);
		int r = n_run(&o, opt, fmt, l, ap);
		if (r < 0 && b && room) *(o.p < o.end ? o.p : o.end - 1) = 0;
		return r;
	}
	o.p = o.buf;
	o.end = o.buf + COUNT(o.buf);
	stream_lock(f);
	int r = n_run(&o, opt, fmt, l, ap);
	n_flush(&o);
	stream_unlock(f);
	return o.bad ? -1 : r;
}

int format_wide(WCHAR *b, SIZE_T room, FILE_ *f, ULONG64 opt, const WCHAR *fmt, struct lcdata *l, va_list ap)
{
	struct w_out o;
	o.total = 0;
	o.f = f;
	o.bad = FALSE;
	if (!f) {
		SIZE_T most = (~(ULONG_PTR)0 - (ULONG_PTR)b) / 2;
		o.p = b;
		o.end = b + (b ? room > most ? most : room : 0);
		int r = w_run(&o, opt, fmt, l, ap);
		if (r < 0 && b && room) *(o.p < o.end ? o.p : o.end - 1) = 0;
		return r;
	}
	o.p = o.buf;
	o.end = o.buf + COUNT(o.buf);
	stream_lock(f);
	int r = w_run(&o, opt, fmt, l, ap);
	w_flush(&o);
	stream_unlock(f);
	return o.bad ? -1 : r;
}

/* ---- into strings: who gets a final 0 and what the answer is when the room was short ------------------ */

/* room characters at b, n were made */
INLINE int finish(void *b, SIZE_T room, int n, ULONG64 opt, BOOL w)
{
	if (n < 0 || !b) return n;
	if ((SIZE_T)n < room) { chr_set(b, n, 0, w); return n; }
	if (opt & PF_NULL_TERM) return (SIZE_T)n == room ? n : -1;
	if (room) chr_set(b, room - 1, 0, w);
	return opt & PF_STANDARD ? n : -1;
}
static int to_narrow(ULONG64 opt, char *b, SIZE_T room, const char *f, struct lcdata *l, va_list a)
{
	NEED(f && (b || !room), -1);
	return finish(b, room, format_narrow(b, room, NULL, opt, f, l, a), opt, FALSE);
}
static int to_wide(ULONG64 opt, WCHAR *b, SIZE_T room, const WCHAR *f, struct lcdata *l, va_list a)
{
	NEED(f && (b || !room), -1);
	return finish(b, room, format_wide(b, room, NULL, opt, f, l, a), opt, TRUE);
}

/* the _s functions: not enough room is a bad parameter; max: at most so many characters, TRUNCATE_ as many as fit */
INLINE int secure(void *b, SIZE_T room, SIZE_T max, int n, BOOL w)
{
	if (n < 0) { chr_set(b, 0, 0, w); return n; }
	if ((SIZE_T)n < room && (max == TRUNCATE_ || (SIZE_T)n <= max)) { chr_set(b, n, 0, w); return n; }
	if (max == TRUNCATE_) { chr_set(b, room - 1, 0, w); return -1; }
	if (max < room) { chr_set(b, max, 0, w); return -1; }
	chr_set(b, 0, 0, w);
	errno = ERANGE;
	bad_param();
	return -1;
}
static int to_narrow_s(ULONG64 opt, char *b, SIZE_T room, SIZE_T max, const char *f, struct lcdata *l, va_list a)
{
	NEED(f, -1);
	if (!max && !b && !room) return 0;
	NEED(b && room, -1);
	return secure(b, room, max, format_narrow(b, room, NULL, opt, f, l, a), FALSE);
}
static int to_wide_s(ULONG64 opt, WCHAR *b, SIZE_T room, SIZE_T max, const WCHAR *f, struct lcdata *l, va_list a)
{
	NEED(f, -1);
	if (!max && !b && !room) return 0;
	NEED(b && room, -1);
	return secure(b, room, max, format_wide(b, room, NULL, opt, f, l, a), TRUE);
}
static int to_file(ULONG64 opt, FILE_ *s, const char *f, struct lcdata *l, va_list a) { NEED(s && f, -1); return format_narrow(NULL, 0, s, opt, f, l, a); }
static int to_wfile(ULONG64 opt, FILE_ *s, const WCHAR *f, struct lcdata *l, va_list a) { NEED(s && f, -1); return format_wide(NULL, 0, s, opt, f, l, a); }
#define FULL ((SIZE_T)INT_MAX)          /* the _s functions without a count of their own: everything or nothing */

#ifndef MSVCRT

EXPORT int __cdecl __stdio_common_vfprintf(ULONG64 o, FILE_ *s, const char *f, locale_t_ l, va_list a) { return to_file(o, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfprintf_s(ULONG64 o, FILE_ *s, const char *f, locale_t_ l, va_list a) { return to_file(o, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfprintf_p(ULONG64 o, FILE_ *s, const char *f, locale_t_ l, va_list a) { return to_file(o | PF_POSITIONAL, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfwprintf(ULONG64 o, FILE_ *s, const WCHAR *f, locale_t_ l, va_list a) { return to_wfile(o, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfwprintf_s(ULONG64 o, FILE_ *s, const WCHAR *f, locale_t_ l, va_list a) { return to_wfile(o, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vfwprintf_p(ULONG64 o, FILE_ *s, const WCHAR *f, locale_t_ l, va_list a) { return to_wfile(o | PF_POSITIONAL, s, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsprintf(ULONG64 o, char *b, SIZE_T n, const char *f, locale_t_ l, va_list a) { return to_narrow(o, b, n, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsprintf_s(ULONG64 o, char *b, SIZE_T n, const char *f, locale_t_ l, va_list a) { return to_narrow_s(o, b, n, FULL, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsprintf_p(ULONG64 o, char *b, SIZE_T n, const char *f, locale_t_ l, va_list a) { return to_narrow_s(o | PF_POSITIONAL, b, n, FULL, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsnprintf_s(ULONG64 o, char *b, SIZE_T n, SIZE_T max, const char *f, locale_t_ l, va_list a) { return to_narrow_s(o, b, n, max, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vswprintf(ULONG64 o, WCHAR *b, SIZE_T n, const WCHAR *f, locale_t_ l, va_list a) { return to_wide(o, b, n, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vswprintf_s(ULONG64 o, WCHAR *b, SIZE_T n, const WCHAR *f, locale_t_ l, va_list a) { return to_wide_s(o, b, n, FULL, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vswprintf_p(ULONG64 o, WCHAR *b, SIZE_T n, const WCHAR *f, locale_t_ l, va_list a) { return to_wide_s(o | PF_POSITIONAL, b, n, FULL, f, lc_of(l), a); }
EXPORT int __cdecl __stdio_common_vsnwprintf_s(ULONG64 o, WCHAR *b, SIZE_T n, SIZE_T max, const WCHAR *f, locale_t_ l, va_list a) { return to_wide_s(o, b, n, max, f, lc_of(l), a); }

#else

/*
 * The old runtime has a function for every combination: each line makes the
 * variadic one, the one with a va_list, and both with a locale.
 */
#define O PF_DEFAULT
#define STD &g_iob_[1]
#define FAMILY(name, vname, lname, vlname, ARGS, C, call) \
	EXPORT int __cdecl vname(ARGS() const C *f, va_list a) { struct lcdata *l = lc_now(); return call; } \
	EXPORT int __cdecl name(ARGS() const C *f, ...) { struct lcdata *l = lc_now(); va_list a; va_start(a, f); int r = call; va_end(a); return r; } \
	FAMILY_L(lname, vlname, ARGS, C, call)
#define FAMILY_L(lname, vlname, ARGS, C, call) \
	EXPORT int __cdecl vlname(ARGS() const C *f, locale_t_ loc, va_list a) { struct lcdata *l = lc_of(loc); return call; } \
	EXPORT int __cdecl lname(ARGS() const C *f, locale_t_ loc, ...) { struct lcdata *l = lc_of(loc); va_list a; va_start(a, loc); int r = call; va_end(a); return r; }
#define NONE()
#define FILE_ARG() FILE_ *s,
#define STR() char *b,
#define WSTR() WCHAR *b,
#define STR_N() char *b, SIZE_T n,
#define WSTR_N() WCHAR *b, SIZE_T n,
#define STR_NM() char *b, SIZE_T n, SIZE_T max,
#define WSTR_NM() WCHAR *b, SIZE_T n, SIZE_T max,
#define OUT_ std_stream(1)

FAMILY(printf, vprintf, _printf_l, _vprintf_l, NONE, char, to_file(O, OUT_, f, l, a))
FAMILY(printf_s, vprintf_s, _printf_s_l, _vprintf_s_l, NONE, char, to_file(O, OUT_, f, l, a))
FAMILY(_printf_p, _vprintf_p, _printf_p_l, _vprintf_p_l, NONE, char, to_file(O | PF_POSITIONAL, OUT_, f, l, a))
FAMILY(wprintf, vwprintf, _wprintf_l, _vwprintf_l, NONE, WCHAR, to_wfile(O, OUT_, f, l, a))
FAMILY(wprintf_s, vwprintf_s, _wprintf_s_l, _vwprintf_s_l, NONE, WCHAR, to_wfile(O, OUT_, f, l, a))
FAMILY(_wprintf_p, _vwprintf_p, _wprintf_p_l, _vwprintf_p_l, NONE, WCHAR, to_wfile(O | PF_POSITIONAL, OUT_, f, l, a))
FAMILY(fprintf, vfprintf, _fprintf_l, _vfprintf_l, FILE_ARG, char, to_file(O, s, f, l, a))
FAMILY(fprintf_s, vfprintf_s, _fprintf_s_l, _vfprintf_s_l, FILE_ARG, char, to_file(O, s, f, l, a))
FAMILY(_fprintf_p, _vfprintf_p, _fprintf_p_l, _vfprintf_p_l, FILE_ARG, char, to_file(O | PF_POSITIONAL, s, f, l, a))
FAMILY(fwprintf, vfwprintf, _fwprintf_l, _vfwprintf_l, FILE_ARG, WCHAR, to_wfile(O, s, f, l, a))
FAMILY(fwprintf_s, vfwprintf_s, _fwprintf_s_l, _vfwprintf_s_l, FILE_ARG, WCHAR, to_wfile(O, s, f, l, a))
FAMILY(_fwprintf_p, _vfwprintf_p, _fwprintf_p_l, _vfwprintf_p_l, FILE_ARG, WCHAR, to_wfile(O | PF_POSITIONAL, s, f, l, a))

FAMILY(sprintf, vsprintf, _sprintf_l, _vsprintf_l, STR, char, to_narrow(O | PF_NULL_TERM, b, ~(SIZE_T)0, f, l, a))
FAMILY(_snprintf, _vsnprintf, _snprintf_l, _vsnprintf_l, STR_N, char, to_narrow(O | PF_NULL_TERM, b, n, f, l, a))
FAMILY(_snprintf_c, _vsnprintf_c, _snprintf_c_l, _vsnprintf_c_l, STR_N, char, to_narrow(O, b, n, f, l, a))
FAMILY(sprintf_s, vsprintf_s, _sprintf_s_l, _vsprintf_s_l, STR_N, char, to_narrow_s(O, b, n, FULL, f, l, a))
FAMILY(_snprintf_s, _vsnprintf_s, _snprintf_s_l, _vsnprintf_s_l, STR_NM, char, to_narrow_s(O, b, n, max, f, l, a))
FAMILY(_sprintf_p, _vsprintf_p, _sprintf_p_l, _vsprintf_p_l, STR_N, char, to_narrow_s(O | PF_POSITIONAL, b, n, FULL, f, l, a))
FAMILY(_scprintf, _vscprintf, _scprintf_l, _vscprintf_l, NONE, char, to_narrow(O | PF_STANDARD, NULL, 0, f, l, a))
FAMILY(_scprintf_p, _vscprintf_p, _scprintf_p_l, _vscprintf_p_l, NONE, char, to_narrow(O | PF_STANDARD | PF_POSITIONAL, NULL, 0, f, l, a))

/* swprintf of this runtime has no size */
FAMILY(swprintf, vswprintf, __swprintf_l, __vswprintf_l, WSTR, WCHAR, to_wide(O | PF_NULL_TERM, b, ~(SIZE_T)0, f, l, a))
FAMILY(_swprintf, _vswprintf, _swprintf_l, _vswprintf_l, WSTR, WCHAR, to_wide(O | PF_NULL_TERM, b, ~(SIZE_T)0, f, l, a))
FAMILY(_snwprintf, _vsnwprintf, _snwprintf_l, _vsnwprintf_l, WSTR_N, WCHAR, to_wide(O | PF_NULL_TERM, b, n, f, l, a))
FAMILY(_swprintf_c, _vswprintf_c, _swprintf_c_l, _vswprintf_c_l, WSTR_N, WCHAR, to_wide(O, b, n, f, l, a))
FAMILY(swprintf_s, vswprintf_s, _swprintf_s_l, _vswprintf_s_l, WSTR_N, WCHAR, to_wide_s(O, b, n, FULL, f, l, a))
FAMILY(_snwprintf_s, _vsnwprintf_s, _snwprintf_s_l, _vsnwprintf_s_l, WSTR_NM, WCHAR, to_wide_s(O, b, n, max, f, l, a))
FAMILY(_swprintf_p, _vswprintf_p, _swprintf_p_l, _vswprintf_p_l, WSTR_N, WCHAR, to_wide_s(O | PF_POSITIONAL, b, n, FULL, f, l, a))
FAMILY(_scwprintf, _vscwprintf, _scwprintf_l, _vscwprintf_l, NONE, WCHAR, to_wide(O | PF_STANDARD, NULL, 0, f, l, a))
FAMILY(_scwprintf_p, _vscwprintf_p, _scwprintf_p_l, _vscwprintf_p_l, NONE, WCHAR, to_wide(O | PF_STANDARD | PF_POSITIONAL, NULL, 0, f, l, a))

#endif
