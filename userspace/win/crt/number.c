/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * number.c: text and numbers. Both directions of double are exact: a product
 * with a 128-bit power of ten decides nearly always, and when the answer lies
 * within its error, arithmetic with all digits does.
 */
#include "crt.h"
#include "pow10.h"              /* made by tools/genpow.py */

#include "u128.h"

INLINE ULONG64 bits_of(double v) { union { double d; ULONG64 u; } x = { v }; return x.u; }
INLINE double of_bits(ULONG64 u) { union { ULONG64 u; double d; } x = { u }; return x.d; }

/* m (highest bit set) * 10^q: the upper 128 of 192 bits in *hi, *mid, the rest in *lo; the true product is less than 1 in *mid larger */
INLINE void mul_pow10(ULONG64 m, int q, ULONG64 *hi, ULONG64 *mid, ULONG64 *lo)
{
	ULONG64 up;
	*lo = mul64(m, pow10_tab[q - POW10_LOW].lo, &up);
	*mid = mul64(m, pow10_tab[q - POW10_LOW].hi, hi);
	*mid += up;
	*hi += *mid < up;
}
#define POW10_EXACT(q) ((q) >= 0 && (q) <= 55)          /* 5^55 has 128 bits */

/* ---- large numbers: words of 32 bits, the lowest first ------------------------------------------- */

#define BIG 192
struct big { int n; ULONG w[BIG]; };

static void big_mul(struct big *b, ULONG f, ULONG add)
{
	ULONG64 c = add;
	for (int i = 0; i < b->n; i++) { c += (ULONG64)b->w[i] * f; b->w[i] = (ULONG)c; c >>= 32; }
	if (c && b->n < BIG) b->w[b->n++] = (ULONG)c;
}
static void big_pow10(struct big *b, int q) { for (; q >= 9; q -= 9) big_mul(b, 1000000000, 0); for (; q; q--) big_mul(b, 10, 0); }
static void big_shift(struct big *b, int s)
{
	int k = s / 32;
	s &= 31;
	if (s) big_mul(b, 1u << s, 0);
	if (!k || !b->n) return;
	memmove(b->w + k, b->w, b->n * 4);
	memset(b->w, 0, k * 4);
	b->n += k;
}
static int big_cmp(const struct big *a, const struct big *b)
{
	if (a->n != b->n) return a->n < b->n ? -1 : 1;
	for (int i = a->n - 1; i >= 0; i--) if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
	return 0;
}

/* ---- digits to double -------------------------------------------------------------------------------- */

struct shape { int bits, low, high; };          /* bits of the mantissa, exponent of the smallest bit, and of what is too large */
static const struct shape as_double = { 53, -1074, 1024 }, as_float = { 24, -149, 128 };

/* d[0..n) * 10^e10 against (2m + 1) * 2^(e - 1), the middle between two numbers */
static int against_middle(const char *d, int n, int e10, ULONG64 m, int e)
{
	struct big a = { .n = 0 }, b = { .n = 2 };
	m = 2 * m + 1;
	e--;
	b.w[0] = (ULONG)m;
	b.w[1] = m >> 32;
	if (!b.w[1]) b.n = 1;
	for (int i = 0; i < n; ) {
		ULONG v = 0, p = 1;
		for (; i < n && p < 1000000000; i++, p *= 10) v = v * 10 + (d[i] - '0');
		if (a.n || v) { if (a.n) big_mul(&a, p, v); else { a.w[0] = v; a.n = 1; } }
	}
	if (e10 > 0) big_pow10(&a, e10); else big_pow10(&b, -e10);
	if (e > 0) big_shift(&b, e); else big_shift(&a, -e);
	return big_cmp(&a, &b);
}

/* m * 10^q rounded, m has its highest bit set and is worth m * 2^x. *sure: whether the error of the product matters */
static ULONG64 scale(ULONG64 m, int x, int q, const struct shape *s, int *e, BOOL *sure, BOOL *up)
{
	ULONG64 hi, mid, lo;
	mul_pow10(m, q, &hi, &mid, &lo);
	x += POW10_EXP(q) - 127 + 64;                   /* the value is hi:mid * 2^x now */
	int top = 127 - __builtin_clzll(hi) + x + 1;    /* 2^(top-1) <= value */
	int drop = top - s->bits - x;                   /* bits below the last one that stays */
	*e = top - s->bits;
	if (*e < s->low) { drop += s->low - *e; *e = s->low; }
	*sure = TRUE;
	*up = FALSE;
	if (drop > 128) return 0;
	/* hi:mid = keep << drop + rest; half is half of the last bit that stays */
	ULONG64 keep, rh = 0, rl = mid, hh = 0, hl = 0;
	if (drop <= 64) {
		keep = drop == 64 ? hi : hi << (64 - drop) | mid >> drop;
		if (drop < 64) rl = mid & ((1ull << drop) - 1);
		hl = 1ull << (drop - 1);
	} else {
		keep = drop == 128 ? 0 : hi >> (drop - 64);
		rh = drop == 128 ? hi : hi & ((1ull << (drop - 64)) - 1);
		hh = 1ull << (drop - 65);
	}
	int side = rh != hh ? (rh > hh ? 1 : -1) : rl != hl ? (rl > hl ? 1 : -1) : 0;
	if (side > 0 || (!side && lo)) *up = TRUE;
	else if (!side) { if (POW10_EXACT(q)) *up = keep & 1; else *sure = FALSE; }
	else if (rl + 1 == hl && rh + !(rl + 1) == hh && !POW10_EXACT(q)) *sure = FALSE;
	return keep;
}

static double pack(ULONG64 m, int e, const struct shape *s, int *range)
{
	if (m >> s->bits) { m >>= 1; e++; }
	if (!m) { if (range) *range = -1; return 0; }
	if (64 - __builtin_clzll(m) + e > s->high) { if (range) *range = 1; return __builtin_inf(); }
	/* every number of both shapes is a double */
	int z = __builtin_clzll(m) - 11, exp = e - z + 1075;
	if (exp > 0) return of_bits(((m << z) & 0xfffffffffffffull) | (ULONG64)exp << 52);
	return of_bits(m << (e + 1074));
}

static double decimal(const char *d, int n, int e10, const struct shape *s, int *range)
{
	while (n && *d == '0') d++, n--;
	while (n && d[n - 1] == '0') n--, e10++;
	if (!n) return 0;
	if (n + e10 > 310) { if (range) *range = 1; return __builtin_inf(); }
	if (n + e10 < -325) { if (range) *range = -1; return 0; }

	ULONG64 w = 0;
	int k = n > 19 ? 19 : n, e;
	BOOL sure, up, sure2 = TRUE, up2;
	for (int i = 0; i < k; i++) w = w * 10 + (d[i] - '0');
	/* small ones: both sides are exact, one operation rounds */
	static const double tens[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
	if (n <= 19 && w <= 1ull << 53 && e10 >= -22 && e10 <= 22 && s->bits == 53) return e10 < 0 ? (double)w / tens[-e10] : (double)w * tens[e10];

	int q = e10 + n - k, z = __builtin_clzll(w);
	ULONG64 m = scale(w << z, -z, q, s, &e, &sure, &up);
	if (n > k) {                    /* digits that did not fit: the next larger number must give the same */
		int e2, z2;
		w++;
		z2 = __builtin_clzll(w);
		ULONG64 m2 = scale(w << z2, -z2, q, s, &e2, &sure2, &up2);
		if (e2 != e || m2 + up2 != m + up) sure = FALSE;
	}
	if (!sure || !sure2) {
		int c = against_middle(d, n, e10, m, e);
		/* the product was a little too small: the number may already lie in the next interval */
		if (c > 0 && n > k && against_middle(d, n, e10, m + 1, e) >= 0) { m++; c = against_middle(d, n, e10, m, e); }
		up = c > 0 || (!c && (m & 1));
	}
	return pack(m + up, e, s, range);
}

double digits_to_double(const char *d, int n, int e10, int *range) { return decimal(d, n, e10, &as_double, range); }

INLINE int hexval(unsigned c) { return c - '0' < 10 ? (int)(c - '0') : (c | 32) - 'a' < 6 ? (int)((c | 32) - 'a' + 10) : -1; }
INLINE BOOL is_gap(unsigned c, BOOL w) { return c == ' ' || (c >= 9 && c <= 13) || (w && c > 127 && wide_type(c, T_SPACE)); }
INLINE BOOL same_word(const void *s, SIZE_T i, const char *word, BOOL w)
{
	for (; *word; word++, i++) if ((chr_at(s, i, w) | 32) != (BYTE)*word) return FALSE;
	return TRUE;
}

#define KEEP 800                /* more digits than any middle between two doubles has */

INLINE double scan_float(const void *s, const void **end, BOOL w, unsigned point, int *range, const struct shape *shape)
{
	SIZE_T i = 0;
	double v = 0;
	char d[KEEP + 1];
	int n = 0, e10 = 0;
	BOOL any = FALSE, neg = FALSE;
	*range = 0;
	while (is_gap(chr_at(s, i, w), w)) i++;
	if (chr_at(s, i, w) == '-' || chr_at(s, i, w) == '+') neg = chr_at(s, i++, w) == '-';
	if (UCRT_ && same_word(s, i, "inf", w)) {
		i += same_word(s, i, "infinity", w) ? 8 : 3;
		v = __builtin_inf();
		goto out;
	}
	if (UCRT_ && same_word(s, i, "nan", w)) {
		i += 3;
		if (chr_at(s, i, w) == '(') {
			SIZE_T j = i + 1;
			unsigned c;
			while ((c = chr_at(s, j, w)) && c != ')' && (c == '_' || c - '0' < 10 || (c | 32) - 'a' < 26)) j++;
			if (c == ')') i = j + 1;
		}
		v = __builtin_nan("");
		goto out;
	}
	if (UCRT_ && chr_at(s, i, w) == '0' && (chr_at(s, i + 1, w) | 32) == 'x') {
		SIZE_T j = i + 2;
		ULONG64 m = 0;
		int e = 0, h;
		BOOL dot = FALSE, rest = FALSE;
		for (;; j++) {
			unsigned c = chr_at(s, j, w);
			if (c == point && !dot) { dot = TRUE; continue; }
			if ((h = hexval(c)) < 0) break;
			any = TRUE;
			if (m >> 60) { if (h) rest = TRUE; if (!dot) e += 4; }
			else { m = m << 4 | h; if (dot) e -= 4; }
		}
		if (!any) { i++; goto out; }            /* just the zero */
		i = j;
		if ((chr_at(s, i, w) | 32) == 'p') {
			BOOL minus = FALSE;
			j = i + 1;
			if (chr_at(s, j, w) == '-' || chr_at(s, j, w) == '+') minus = chr_at(s, j++, w) == '-';
			if (chr_at(s, j, w) - '0' < 10) {
				int x = 0;
				for (; chr_at(s, j, w) - '0' < 10; j++) if (x < 100000) x = x * 10 + (chr_at(s, j, w) - '0');
				e += minus ? -x : x;
				i = j;
			}
		}
		if (!m) goto out;
		/* m * 2^e: round to the shape */
		int z = __builtin_clzll(m), top = 64 - z + e, x = top - shape->bits;
		if (x < shape->low) x = shape->low;
		int drop = x - e;
		if (drop <= 0) v = pack(m << -drop, x, shape, range);
		else if (drop > 64) v = pack(0, x, shape, range);
		else {
			ULONG64 keep = drop == 64 ? 0 : m >> drop, r = drop == 64 ? m : m & ((1ull << drop) - 1), half = 1ull << (drop - 1);
			v = pack(keep + (r > half || (r == half && (rest || (keep & 1)))), x, shape, range);
		}
		goto out;
	}
	{
		BOOL dot = FALSE;
		SIZE_T j = i;
		for (;; j++) {
			unsigned c = chr_at(s, j, w);
			if (c == point && !dot) { dot = TRUE; continue; }
			if (c - '0' >= 10) break;
			any = TRUE;
			if (dot) e10--;
			if (n || c != '0') {
				if (n < KEEP) d[n++] = c;
				else { if (c != '0') d[KEEP - 1] |= 1; e10++; }       /* that there is more is all that matters */
			}
		}
		if (!any) { i = 0; goto none; }
		i = j;
		unsigned c = chr_at(s, i, w) | 32;
		if (c == 'e' || c == 'd') {
			BOOL minus = FALSE;
			j = i + 1;
			if (chr_at(s, j, w) == '-' || chr_at(s, j, w) == '+') minus = chr_at(s, j++, w) == '-';
			if (chr_at(s, j, w) - '0' < 10) {
				int x = 0;
				for (; chr_at(s, j, w) - '0' < 10; j++) if (x < 100000) x = x * 10 + (chr_at(s, j, w) - '0');
				e10 += minus ? -x : x;
				i = j;
			}
		}
		v = decimal(d, n, e10, shape, range);
	}
out:
	if (end) *end = chr_ptr(s, i, w);
	return neg ? -v : v;
none:
	if (end) *end = s;
	return 0;
}

double float_scan(const void *s, const void **end, BOOL wide, unsigned point, int *range)
{
	return wide ? scan_float(s, end, TRUE, point, range, &as_double) : scan_float(s, end, FALSE, point, range, &as_double);
}
float double_scan_float(const void *s, const void **end, BOOL wide, unsigned point, int *range)
{
	return (float)(wide ? scan_float(s, end, TRUE, point, range, &as_float) : scan_float(s, end, FALSE, point, range, &as_float));
}

static double to_double(const void *s, void **end, BOOL w, struct lcdata *l)
{
	int range;
	NEED(s, 0);
	double v = float_scan(s, (const void **)end, w, l->point, &range);
	if (range) errno = ERANGE;
	return v;
}
static float to_float(const void *s, void **end, BOOL w, struct lcdata *l)
{
	int range;
	NEED(s, 0);
	float v = double_scan_float(s, (const void **)end, w, l->point, &range);
	if (range) errno = ERANGE;
	return v;
}
EXPORT double __cdecl strtod(const char *s, char **end) { return to_double(s, (void **)end, FALSE, lc_now()); }
EXPORT double __cdecl _strtod_l(const char *s, char **end, locale_t_ l) { return to_double(s, (void **)end, FALSE, lc_of(l)); }
EXPORT double __cdecl wcstod(const WCHAR *s, WCHAR **end) { return to_double(s, (void **)end, TRUE, lc_now()); }
EXPORT double __cdecl _wcstod_l(const WCHAR *s, WCHAR **end, locale_t_ l) { return to_double(s, (void **)end, TRUE, lc_of(l)); }
EXPORT float __cdecl strtof(const char *s, char **end) { return to_float(s, (void **)end, FALSE, lc_now()); }
EXPORT float __cdecl _strtof_l(const char *s, char **end, locale_t_ l) { return to_float(s, (void **)end, FALSE, lc_of(l)); }
EXPORT float __cdecl wcstof(const WCHAR *s, WCHAR **end) { return to_float(s, (void **)end, TRUE, lc_now()); }
EXPORT float __cdecl _wcstof_l(const WCHAR *s, WCHAR **end, locale_t_ l) { return to_float(s, (void **)end, TRUE, lc_of(l)); }
EXPORT double __cdecl atof(const char *s) { return strtod(s, NULL); }
EXPORT double __cdecl _atof_l(const char *s, locale_t_ l) { return _strtod_l(s, NULL, l); }
EXPORT double __cdecl _wtof(const WCHAR *s) { return wcstod(s, NULL); }
EXPORT double __cdecl _wtof_l(const WCHAR *s, locale_t_ l) { return _wcstod_l(s, NULL, l); }
/* 0, 3 overflow, 4 underflow */
EXPORT int __cdecl _atodbl(double *v, char *s) { int r; *v = float_scan(s, NULL, FALSE, lc_now()->point, &r); return r > 0 ? 3 : r < 0 ? 4 : 0; }
EXPORT int __cdecl _atodbl_l(double *v, char *s, locale_t_ l) { int r; *v = float_scan(s, NULL, FALSE, lc_of(l)->point, &r); return r > 0 ? 3 : r < 0 ? 4 : 0; }
EXPORT int __cdecl _atoflt(float *v, const char *s) { int r; *v = double_scan_float(s, NULL, FALSE, lc_now()->point, &r); return r > 0 ? 3 : r < 0 ? 4 : 0; }
EXPORT int __cdecl _atoflt_l(float *v, const char *s, locale_t_ l) { int r; *v = double_scan_float(s, NULL, FALSE, lc_of(l)->point, &r); return r > 0 ? 3 : r < 0 ? 4 : 0; }

/* ---- double to digits ------------------------------------------------------------------------------------ */

static int put9(char *o, ULONG v) { for (int i = 8; i >= 0; i--) { o[i] = '0' + v % 10; v /= 10; } return 9; }

/* the digits of v without its leading zeros; at least one */
static int put_u64(char *o, ULONG64 v)
{
	char t[20];
	int n = 0;
	do t[n++] = '0' + v % 10; while (v /= 10);
	for (int i = 0; i < n; i++) o[i] = t[n - 1 - i];
	return n;
}

static const ULONG64 tens64[20] = { 1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull, 10000000ull, 100000000ull, 1000000000ull, 10000000000ull,
	100000000000ull, 1000000000000ull, 10000000000000ull, 100000000000000ull, 1000000000000000ull, 10000000000000000ull, 100000000000000000ull,
	1000000000000000000ull, 10000000000000000000ull };

/*
 * The digits of v >= 0 from its bits, rounded to n significant ones, or to n
 * behind the point (then all digits behind it are there, and those in front
 * without leading zeros). *point: how many digits stand in front of the point.
 */
int float_digits(double v, BOOL fixed, int n, BOOL half_even, char *out, int *point)
{
	ULONG64 u = bits_of(v) & ~(1ull << 63), m = u & 0xfffffffffffffull;
	int e = u >> 52, len = 0, cut;
	if (!u) { memset(out, '0', n); *point = fixed ? 0 : 1; return n; }
	if (e) m |= 1ull << 52; else e = 1;
	e -= 1075;                      /* v = m * 2^e */

	/* fixed, and the fraction fits into 64 bits: two multiplications, exact */
	if (fixed && n <= 19 && e >= -64 && e < 0) {
		ULONG64 whole = e > -64 ? m >> -e : 0, frac = m << (64 + e);
		ULONG64 f, r = mul64(frac, tens64[n], &f);
		/* without digits behind the point it is the whole number that is odd or even */
		if (r > 1ull << 63 || (r == 1ull << 63 && (!half_even || ((n ? f : whole) & 1)))) if (++f >= tens64[n] || !n) { if (n) f = 0; whole++; }
		len = whole ? put_u64(out, whole) : 0;
		*point = len;
		for (int i = n - 1; i >= 0; i--) { out[len + i] = '0' + f % 10; f /= 10; }
		return len + n;
	}
	/* n digits in front: v * 10^k, whose fraction decides unless it is too close to one half */
	if (!fixed && n <= 18 && n > 0) {
		int z = __builtin_clzll(m), k = n - 1 - (int)(((LONG64)(63 - z + e) * 78913) >> 18);     /* log10(2) */
		for (int tries = 0; tries < 2 && k >= POW10_LOW && k <= POW10_HIGH; tries++) {
			ULONG64 hi, mid, lo;
			mul_pow10(m << z, k, &hi, &mid, &lo);
			int sh = -(e - z + POW10_EXP(k) - 127 + 128);   /* hi is worth hi * 2^-sh */
			if (sh <= 0 || sh >= 64) break;
			ULONG64 w = hi >> sh, f = hi << (64 - sh) | mid >> sh;
			if (w >= tens64[n]) { k--; continue; }          /* the estimate was one too small */
			if (w < tens64[n - 1]) { k++; continue; }
			ULONG64 half = 1ull << 63;
			if (f >= half - 2 && f <= half + 1) break;      /* a tie, or too close to tell */
			if (f >= ~1ull) break;
			if (f > half && ++w == tens64[n]) { w = tens64[n - 1]; k--; }
			put_u64(out, w);
			*point = n - k;
			return n;
		}
	}

	/* all digits: the whole part as groups of nine, then the fraction nine by nine */
	ULONG64 whole = e >= 0 ? m : e > -53 ? m >> -e : 0;
	ULONG g[40], f[36];
	int gn = 0, fn = 0;
	if (e >= 0) {
		for (; whole; whole /= 1000000000) g[gn++] = whole % 1000000000;
		for (int s = e; s > 0; s -= 29) {
			ULONG64 c = 0;
			int k = s > 29 ? 29 : s;
			for (int i = 0; i < gn; i++) { c += (ULONG64)g[i] << k; g[i] = c % 1000000000; c /= 1000000000; }
			if (c) g[gn++] = (ULONG)c;
		}
		char t[9];
		for (int i = gn - 1; i >= 0; i--) {
			if (i == gn - 1) len = put_u64(out, g[i]);
			else { put9(t, g[i]); memcpy(out + len, t, 9); len += 9; }
		}
	} else {
		/* f[0] is the word behind the point: m * 2^e = 0.f[0]f[1]... */
		ULONG64 frac = e > -64 ? m & ((1ull << -e) - 1) : m;
		if (whole) len = put_u64(out, whole);
		fn = (-e + 31) / 32;
		memset(f, 0, sizeof f);
		int s = fn * 32 + e;            /* 0 .. 31: the fraction moves up by it */
		ULONG64 low = frac << s, high = s ? frac >> (64 - s) : 0;
		for (int i = fn - 1; i >= 0 && (low | high); i--, low = low >> 32 | high << 32, high >>= 32) f[i] = (ULONG)low;
	}
	*point = len;
	cut = fixed ? len + n : n;              /* digits that stay */
	int lead = 0;                           /* zeros behind the point that do not count */
	while (len - lead <= cut) {             /* one more than is needed, for rounding */
		ULONG64 c = 0;
		while (fn && !f[fn - 1]) fn--;
		if (!fn) break;
		for (int i = fn - 1; i >= 0; i--) { c += (ULONG64)f[i] * 1000000000; f[i] = (ULONG)c; c >>= 32; }
		if (!fixed && !len && !c) { *point -= 9; continue; }
		put9(out + len, (ULONG)c);
		if (!fixed && !len) {
			while (out[lead] == '0') lead++;
			*point -= lead;
			memmove(out, out + lead, 9 - lead);
			len = 9 - lead;
			lead = 0;
		} else len += 9;
	}
	if (len <= cut) { memset(out + len, '0', cut - len); return cut; }
	BOOL rest = fn && f[0];
	for (int i = 0; i < fn && !rest; i++) rest = f[i] != 0;
	for (int i = cut + 1; i < len && !rest; i++) rest = out[i] != '0';
	BOOL odd = cut ? (out[cut - 1] - '0') & 1 : 0;
	if (out[cut] < '5' || (out[cut] == '5' && !rest && half_even && !odd)) return cut;
	int i = cut;
	while (i && out[i - 1] == '9') out[--i] = '0';
	if (i) { out[i - 1]++; return cut; }
	/* 99.9 became 100: one digit more in front */
	memmove(out + 1, out, cut);
	*out = '1';
	++*point;
	return fixed ? cut + 1 : cut;
}

/* ---- whole numbers --------------------------------------------------------------------------------------------- */

INLINE unsigned digit_of(unsigned c) { return c - '0' < 10 ? c - '0' : (c | 32) - 'a' < 26 ? (c | 32) - 'a' + 10 : 99; }

INLINE ULONG64 scan_int(const void *s, const void **end, BOOL w, int base, BOOL *neg, BOOL *over)
{
	SIZE_T i = 0;
	ULONG64 v = 0;
	*neg = *over = FALSE;
	if (end) *end = s;
	while (is_gap(chr_at(s, i, w), w)) i++;
	if (chr_at(s, i, w) == '-' || chr_at(s, i, w) == '+') *neg = chr_at(s, i++, w) == '-';
	if ((base == 0 || base == 16) && chr_at(s, i, w) == '0' && (chr_at(s, i + 1, w) | 32) == 'x' && digit_of(chr_at(s, i + 2, w)) < 16) { i += 2; base = 16; }
	else if (base == 0) base = chr_at(s, i, w) == '0' ? 8 : 10;
	if (digit_of(chr_at(s, i, w)) >= (unsigned)base) return 0;
	for (unsigned d; (d = digit_of(chr_at(s, i, w))) < (unsigned)base; i++)
		if (__builtin_mul_overflow(v, (ULONG64)base, &v) || __builtin_add_overflow(v, (ULONG64)d, &v)) *over = TRUE;
	if (end) *end = chr_ptr(s, i, w);
	return v;
}
ULONG64 int_scan(const void *s, const void **end, BOOL wide, int base, BOOL *neg, BOOL *over)
{
	return wide ? scan_int(s, end, TRUE, base, neg, over) : scan_int(s, end, FALSE, base, neg, over);
}

/* signed: max is the largest value; unsigned: a minus sign negates, as C says */
INLINE LONG64 to_signed(const void *s, void **end, BOOL w, int base, LONG64 max)
{
	BOOL neg, over;
	NEED(s && (!base || (base >= 2 && base <= 36)), 0);
	ULONG64 v = scan_int(s, (const void **)end, w, base, &neg, &over);
	if (over || v > (ULONG64)max + neg) { errno = ERANGE; return neg ? -max - 1 : max; }
	return neg ? (LONG64)(0 - v) : (LONG64)v;
}
INLINE ULONG64 to_unsigned(const void *s, void **end, BOOL w, int base, ULONG64 max)
{
	BOOL neg, over;
	NEED(s && (!base || (base >= 2 && base <= 36)), 0);
	ULONG64 v = scan_int(s, (const void **)end, w, base, &neg, &over);
	if (over || v > max) { errno = ERANGE; return max; }
	return neg ? 0 - v : v;
}
#define STRTO(name, wname, type, call, max) \
	EXPORT type __cdecl name(const char *s, char **end, int base) { return (type)call(s, (void **)end, FALSE, base, max); } \
	EXPORT type __cdecl wname(const WCHAR *s, WCHAR **end, int base) { return (type)call(s, (void **)end, TRUE, base, max); }
#define STRTO_L(name, wname, type, call, max) \
	EXPORT type __cdecl name(const char *s, char **end, int base, locale_t_ l) { (void)l; return (type)call(s, (void **)end, FALSE, base, max); } \
	EXPORT type __cdecl wname(const WCHAR *s, WCHAR **end, int base, locale_t_ l) { (void)l; return (type)call(s, (void **)end, TRUE, base, max); }
STRTO(strtol, wcstol, LONG, to_signed, LONG_MAX)
STRTO(strtoul, wcstoul, ULONG, to_unsigned, ULONG_MAX)
STRTO(_strtoi64, _wcstoi64, LONG64, to_signed, LLONG_MAX)
STRTO(_strtoui64, _wcstoui64, ULONG64, to_unsigned, ULLONG_MAX)
STRTO_L(_strtol_l, _wcstol_l, LONG, to_signed, LONG_MAX)
STRTO_L(_strtoul_l, _wcstoul_l, ULONG, to_unsigned, ULONG_MAX)
STRTO_L(_strtoi64_l, _wcstoi64_l, LONG64, to_signed, LLONG_MAX)
STRTO_L(_strtoui64_l, _wcstoui64_l, ULONG64, to_unsigned, ULLONG_MAX)

EXPORT int __cdecl atoi(const char *s) { return strtol(s, NULL, 10); }
EXPORT LONG __cdecl atol(const char *s) { return strtol(s, NULL, 10); }
EXPORT LONG64 __cdecl _atoi64(const char *s) { return _strtoi64(s, NULL, 10); }
EXPORT int __cdecl _atoi_l(const char *s, locale_t_ l) { (void)l; return atoi(s); }
EXPORT LONG __cdecl _atol_l(const char *s, locale_t_ l) { (void)l; return atol(s); }
EXPORT LONG64 __cdecl _atoi64_l(const char *s, locale_t_ l) { (void)l; return _atoi64(s); }
EXPORT int __cdecl _wtoi(const WCHAR *s) { return wcstol(s, NULL, 10); }
EXPORT LONG __cdecl _wtol(const WCHAR *s) { return wcstol(s, NULL, 10); }
EXPORT LONG64 __cdecl _wtoi64(const WCHAR *s) { return _wcstoi64(s, NULL, 10); }
EXPORT int __cdecl _wtoi_l(const WCHAR *s, locale_t_ l) { (void)l; return _wtoi(s); }
EXPORT LONG __cdecl _wtol_l(const WCHAR *s, locale_t_ l) { (void)l; return _wtol(s); }
EXPORT LONG64 __cdecl _wtoi64_l(const WCHAR *s, locale_t_ l) { (void)l; return _wtoi64(s); }

/* v in `base` to b, 0 or an errno value; neg: with a minus sign */
INLINE int from_int(ULONG64 v, BOOL neg, void *b, SIZE_T max, unsigned base, BOOL w)
{
	char t[66];
	int n = 0;
	NEED(b && max, EINVAL);
	chr_set(b, 0, 0, w);
	NEED(base >= 2 && base <= 36, EINVAL);
	do { unsigned d = v % base; t[n++] = d < 10 ? '0' + d : 'a' + d - 10; } while (v /= base);
	if (neg) t[n++] = '-';
	if ((SIZE_T)n >= max) { errno = ERANGE; bad_param(); return ERANGE; }
	for (int i = 0; i < n; i++) chr_set(b, i, t[n - 1 - i], w);
	chr_set(b, n, 0, w);
	return 0;
}
/* only decimal numbers have a sign, the others show their bits */
#define TOA(name, type, value, neg) \
	EXPORT int __cdecl name##toa_s(type v, char *b, SIZE_T n, int base) { return from_int(value, neg, b, n, base, FALSE); } \
	EXPORT int __cdecl name##tow_s(type v, WCHAR *b, SIZE_T n, int base) { return from_int(value, neg, b, n, base, TRUE); } \
	EXPORT char *__cdecl name##toa(type v, char *b, int base) { from_int(value, neg, b, 67, base, FALSE); return b; } \
	EXPORT WCHAR *__cdecl name##tow(type v, WCHAR *b, int base) { from_int(value, neg, b, 67, base, TRUE); return b; }
#define MINUS (base == 10 && v < 0)
TOA(_i, int, MINUS ? 0 - (ULONG)v : (ULONG)v, MINUS)
TOA(_l, LONG, MINUS ? 0 - (ULONG)v : (ULONG)v, MINUS)
TOA(_ul, ULONG, v, FALSE)
TOA(_i64, LONG64, MINUS ? 0 - (ULONG64)v : (ULONG64)v, MINUS)
TOA(_ui64, ULONG64, v, FALSE)

/* ---- the old way to print a double --------------------------------------------------------------------------------- */

/* digits only; point and sign apart. fixed: n behind the point */
static int cvt(char *b, SIZE_T max, double v, int n, int *point, int *sign, BOOL fixed)
{
	char d[DIGITS_MAX];
	int k;
	NEED(b && max && point && sign, EINVAL);
	*b = 0;
	*sign = bits_of(v) >> 63;
	*point = 0;
	if (v != v || v - v != 0) { if (max > 4) strcpy(b, v != v ? "nan" : "inf"); *point = 1; return 0; }
	if (n < 0) n = 0;
	if (n > 700) n = 700;
	if (!fixed && !n) return 0;
	k = float_digits(v, fixed, n, TRUE, d, point);
	/* fixed: zeros behind the point are told by *point, not written */
	int lead = 0;
	if (fixed && !*point && v != 0) while (lead < k && d[lead] == '0') lead++;
	*point -= lead;
	if ((SIZE_T)(k - lead) >= max) return errno = ERANGE;
	memcpy(b, d + lead, k - lead);
	b[k - lead] = 0;
	return 0;
}
static char g_cvt[DIGITS_MAX];
EXPORT int __cdecl _ecvt_s(char *b, SIZE_T max, double v, int n, int *point, int *sign) { return cvt(b, max, v, n, point, sign, FALSE); }
EXPORT int __cdecl _fcvt_s(char *b, SIZE_T max, double v, int n, int *point, int *sign) { return cvt(b, max, v, n, point, sign, TRUE); }
EXPORT char *__cdecl _ecvt(double v, int n, int *point, int *sign) { return cvt(g_cvt, sizeof g_cvt, v, n, point, sign, FALSE) ? NULL : g_cvt; }
EXPORT char *__cdecl _fcvt(double v, int n, int *point, int *sign) { return cvt(g_cvt, sizeof g_cvt, v, n, point, sign, TRUE) ? NULL : g_cvt; }

static int print(char *b, SIZE_T max, const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	int n = format_narrow(b, max, NULL, PF_STANDARD | PF_DEFAULT, fmt, lc_now(), a);
	va_end(a);
	return n;
}
EXPORT int __cdecl _gcvt_s(char *b, SIZE_T max, double v, int n)
{
	NEED(b && max, EINVAL);
	*b = 0;
	NEED(n >= 0 && (SIZE_T)n < max, ERANGE);
	int k = print(b, max, "%.*g", n, v);
	if (k < 0 || (SIZE_T)k >= max) { *b = 0; return errno = ERANGE; }
	/* "10." and "1.e+20": this one always writes the point */
	char *e = strchr(b, 'e'), point = (char)lc_now()->point;
	if (!strchr(b, point) && !strstr(b, "n") && (SIZE_T)k + 1 < max) {
		if (!e) { b[k] = point; b[k + 1] = 0; }
		else { memmove(e + 1, e, strlen(e) + 1); *e = point; }
	}
	return 0;
}
EXPORT char *__cdecl _gcvt(double v, int n, char *b) { return _gcvt_s(b, 512, v, n) ? NULL : b; }
