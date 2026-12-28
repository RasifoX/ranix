/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * math.c: floating point. The transcendental functions are those of libm/,
 * compiled for every processor and for those with FMA; rounding, comparing and
 * the control word are here. errno is only touched when something went wrong.
 */
#include "crt.h"

#define INF __builtin_inf()
#define NAN_ __builtin_nan("")
INLINE ULONG64 bits(double x) { ULONG64 v; memcpy(&v, &x, 8); return v; }
INLINE double from_bits(ULONG64 v) { double x; memcpy(&x, &v, 8); return x; }
INLINE ULONG bitsf(float x) { ULONG v; memcpy(&v, &x, 4); return v; }
INLINE float from_bitsf(ULONG v) { float x; memcpy(&x, &v, 4); return x; }
#define ISNAN(x) __builtin_isnan(x)
#define FINITE(x) __builtin_isfinite(x)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

/* ---- the two sets --------------------------------------------------------------------------------- */

#define ONES(X) X(acos) X(acosh) X(asin) X(asinh) X(atan) X(atanh) X(cbrt) X(cos) X(cosh) X(erf) X(erfc) X(exp) X(exp2) X(expm1) \
	X(j0) X(j1) X(y0) X(y1) X(log) X(log10) X(log1p) X(log2) X(logb) X(sin) X(sinh) X(tan) X(tanh) X(tgamma)
#define TWOS(X) X(atan2) X(fdim) X(hypot) X(nextafter) X(pow)
#define D1(n) double sse2_##n(double), avx2_##n(double); float sse2_##n##f(float), avx2_##n##f(float);
#define D2(n) double sse2_##n(double, double), avx2_##n(double, double); float sse2_##n##f(float, float), avx2_##n##f(float, float);
ONES(D1) TWOS(D2)
double sse2_jn(int, double), avx2_jn(int, double), sse2_yn(int, double), avx2_yn(int, double);
double sse2_lgamma_r(double, int *), avx2_lgamma_r(double, int *);
float sse2_lgammaf_r(float, int *), avx2_lgammaf_r(float, int *);
double sse2_fma(double, double, double);
float sse2_fmaf(float, float, float);
double sse2_frexp(double, int *), sse2_scalbn(double, int);
float sse2_frexpf(float, int *), sse2_scalbnf(float, int);

#define M1(n) double (*n)(double); float (*n##f)(float);
#define M2(n) double (*n)(double, double); float (*n##f)(float, float);
static struct { ONES(M1) TWOS(M2) } fn = {
#define S1(n) sse2_##n, sse2_##n##f,
	ONES(S1) TWOS(S1)
};
static const typeof(fn) with_fma = {
#define F1(n) avx2_##n, avx2_##n##f,
	ONES(F1) TWOS(F1)
};
static BOOL g_sse41, g_fma, g_fma_on;

#undef __cpuidex
#define __cpuidex(r, leaf, sub) __asm__("cpuid" : "=a"((r)[0]), "=b"((r)[1]), "=c"((r)[2]), "=d"((r)[3]) : "0"(leaf), "2"(sub))
#undef __cpuid
#define __cpuid(r, leaf) __cpuidex(r, leaf, 0)
static BOOL has_fma(void)
{
	int a[4], b[4];
	__cpuid(a, 0);
	if (a[0] < 7) return FALSE;
	__cpuid(a, 1);
	__cpuidex(b, 7, 0);
	if ((a[2] & (1 << 12 | 1 << 27 | 1 << 28)) != (1 << 12 | 1 << 27 | 1 << 28) || (b[1] & (1 << 3 | 1 << 5 | 1 << 8)) != (1 << 3 | 1 << 5 | 1 << 8)) return FALSE;
	ULONG lo, hi;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	return (lo & 6) == 6;                   /* and the kernel saves the wide registers */
}
void math_init(void)
{
	int a[4];
	__cpuid(a, 1);
	g_sse41 = a[2] >> 19 & 1;
	g_fma = g_fma_on = has_fma();
	if (g_fma) fn = with_fma;
}
EXPORT int __cdecl _set_FMA3_enable(int on)
{
	static const typeof(fn) plain = { ONES(S1) TWOS(S1) };
	g_fma_on = on && g_fma;
	fn = g_fma_on ? with_fma : plain;
	return g_fma_on;
}
EXPORT int __cdecl _get_FMA3_enable(void) { return g_fma_on; }

/* ---- errors: errno, and the function an old program may have set for them --------------------------------- */

enum { DOMAIN_ = 1, SING_, OVERFLOW_, UNDERFLOW_, TLOSS_, PLOSS_ };
struct error { int type; char *name; double arg1, arg2, retval; };
static int (__cdecl *g_user)(struct error *);
EXPORT void __cdecl __setusermatherr(int (__cdecl *f)(struct error *)) { g_user = f; }

static __declspec(noinline) double trouble(const char *name, double a, double b, double r)
{
	struct error e = { 0, (char *)name, a, b, r };
	if (ISNAN(r)) { if (ISNAN(a) || ISNAN(b)) return r; e.type = DOMAIN_; }
	else if (FINITE(r)) { if (r != 0) return r; e.type = UNDERFLOW_; }
	else { if (!FINITE(a) || !FINITE(b)) return r; e.type = a == 0 || !strncmp(name, "log", 3) || name[0] == 'y' || !strcmp(name, "atanh") ? SING_ : OVERFLOW_; }
	if (g_user && g_user(&e)) return e.retval;
	errno = e.type == DOMAIN_ ? EDOM : ERANGE;
	return e.retval;
}
#define ODD(r) UNLIKELY(!FINITE(r))
#define ONE_(name) \
	EXPORT double __cdecl name(double x) { double r = fn.name(x); return ODD(r) ? trouble(#name, x, x, r) : r; } \
	EXPORT float __cdecl name##f(float x) { float r = fn.name##f(x); return ODD(r) ? (float)trouble(#name, x, x, r) : r; }
/* these can also come out as 0 because the result is too small */
#define SMALL(name, exact) \
	EXPORT double __cdecl name(double x) { double r = fn.name(x); return ODD(r) || UNLIKELY(r == 0 && !(exact)) ? trouble(#name, x, x, r) : r; } \
	EXPORT float __cdecl name##f(float x) { float r = fn.name##f(x); return ODD(r) || UNLIKELY(r == 0 && !(exact)) ? (float)trouble(#name, x, x, r) : r; }
ONE_(acos) ONE_(acosh) ONE_(asin) ONE_(asinh) ONE_(atan) ONE_(atanh) ONE_(cbrt) ONE_(cos) ONE_(cosh) ONE_(erf) SMALL(erfc, x > 0 && !FINITE(x)) SMALL(exp, !FINITE(x)) SMALL(exp2, !FINITE(x))
ONE_(expm1) ONE_(log) ONE_(log10) ONE_(log1p) ONE_(log2) ONE_(logb) ONE_(sin) ONE_(sinh) ONE_(tan) ONE_(tanh) ONE_(tgamma)
EXPORT double __cdecl pow(double x, double y) { double r = fn.pow(x, y); return ODD(r) || UNLIKELY(r == 0 && x != 0 && FINITE(x) && FINITE(y)) ? trouble("pow", x, y, r) : r; }
EXPORT float __cdecl powf(float x, float y) { float r = fn.powf(x, y); return ODD(r) || UNLIKELY(r == 0 && x != 0 && FINITE(x) && FINITE(y)) ? (float)trouble("pow", x, y, r) : r; }
#define TWO_(name) \
	EXPORT double __cdecl name(double x, double y) { double r = fn.name(x, y); return ODD(r) ? trouble(#name, x, y, r) : r; } \
	EXPORT float __cdecl name##f(float x, float y) { float r = fn.name##f(x, y); return ODD(r) ? (float)trouble(#name, x, y, r) : r; }
TWO_(atan2) TWO_(fdim) TWO_(hypot) TWO_(nextafter)
EXPORT double __cdecl _j0(double x) { double r = fn.j0(x); return ODD(r) ? trouble("_j0", x, x, r) : r; }
EXPORT double __cdecl _j1(double x) { double r = fn.j1(x); return ODD(r) ? trouble("_j1", x, x, r) : r; }
EXPORT double __cdecl _y0(double x) { double r = fn.y0(x); return ODD(r) ? trouble("y0", x, x, r) : r; }
EXPORT double __cdecl _y1(double x) { double r = fn.y1(x); return ODD(r) ? trouble("y1", x, x, r) : r; }
EXPORT double __cdecl _jn(int n, double x) { return g_fma_on ? avx2_jn(n, x) : sse2_jn(n, x); }
EXPORT double __cdecl _yn(int n, double x) { double r = g_fma_on ? avx2_yn(n, x) : sse2_yn(n, x); return ODD(r) ? trouble("yn", x, x, r) : r; }
EXPORT double __cdecl lgamma(double x) { int s; double r = g_fma_on ? avx2_lgamma_r(x, &s) : sse2_lgamma_r(x, &s); return ODD(r) ? trouble("lgamma", x, x, r) : r; }
EXPORT float __cdecl lgammaf(float x) { int s; float r = g_fma_on ? avx2_lgammaf_r(x, &s) : sse2_lgammaf_r(x, &s); return ODD(r) ? (float)trouble("lgamma", x, x, r) : r; }

__attribute__((target("fma"))) static double fma_hard(double x, double y, double z) { return __builtin_fma(x, y, z); }
__attribute__((target("fma"))) static float fma_hardf(float x, float y, float z) { return __builtin_fmaf(x, y, z); }
EXPORT double __cdecl fma(double x, double y, double z) { return g_fma ? fma_hard(x, y, z) : sse2_fma(x, y, z); }
EXPORT float __cdecl fmaf(float x, float y, float z) { return g_fma ? fma_hardf(x, y, z) : sse2_fmaf(x, y, z); }

/* ---- square root, rests, exponents --------------------------------------------------------------------------- */

INLINE double root(double x) { __asm__("sqrtsd %0, %0" : "+x"(x)); return x; }
INLINE float rootf(float x) { __asm__("sqrtss %0, %0" : "+x"(x)); return x; }
EXPORT double __cdecl sqrt(double x) { double r = root(x); return UNLIKELY(x < 0) ? trouble("sqrt", x, x, r) : r; }
EXPORT float __cdecl sqrtf(float x) { float r = rootf(x); return UNLIKELY(x < 0) ? (float)trouble("sqrt", x, x, r) : r; }

/* the processor's own remainder is exact; it takes away up to 63 bits of the quotient in one step */
static double rest(double x, double y)
{
	double r;
	__asm__ volatile("fldl %2\n\tfldl %1\n1:\tfprem\n\tfnstsw %%ax\n\ttestb $4, %%ah\n\tjnz 1b\n\tfstpl %0\n\tfstp %%st(0)" : "=m"(r) : "m"(x), "m"(y) : "ax", "cc", "st", "st(1)");
	return r;
}
static double rest_near(double x, double y, int *quo)
{
	double r;
	USHORT s;
	__asm__ volatile("fldl %3\n\tfldl %2\n1:\tfprem1\n\tfnstsw %%ax\n\ttestb $4, %%ah\n\tjnz 1b\n\tfstpl %0\n\tfstp %%st(0)\n\tmovw %%ax, %1" : "=m"(r), "=m"(s) : "m"(x), "m"(y) : "ax", "cc", "st", "st(1)");
	int q = (s >> 8 & 1) << 2 | (s >> 14 & 1) << 1 | (s >> 9 & 1);
	if (quo) *quo = (bits(x) ^ bits(y)) >> 63 ? -q : q;
	return r;
}
EXPORT double __cdecl fmod(double x, double y)
{
	double ax = __builtin_fabs(x), ay = __builtin_fabs(y);
	if (ax < ay && ax < INF) return x;
	double r = rest(x, y);
	return ODD(r) ? trouble("fmod", x, y, r) : r;
}
EXPORT float __cdecl fmodf(float x, float y)
{
	if (__builtin_fabsf(x) < __builtin_fabsf(y) && FINITE(x)) return x;
	double r = rest(x, y);
	return ODD(r) ? (float)trouble("fmod", x, y, r) : (float)r;
}
EXPORT double __cdecl remquo(double x, double y, int *q) { double r = rest_near(x, y, q); return ODD(r) ? trouble("remquo", x, y, r) : r; }
EXPORT float __cdecl remquof(float x, float y, int *q) { double r = rest_near(x, y, q); return (float)(ODD(r) ? trouble("remquo", x, y, r) : r); }
EXPORT double __cdecl remainder(double x, double y) { double r = rest_near(x, y, NULL); return ODD(r) ? trouble("remainder", x, y, r) : r; }
EXPORT float __cdecl remainderf(float x, float y) { double r = rest_near(x, y, NULL); return (float)(ODD(r) ? trouble("remainder", x, y, r) : r); }

EXPORT double __cdecl ldexp(double x, int n) { double r = sse2_scalbn(x, n); return UNLIKELY((ODD(r) || r == 0) && x != 0) ? trouble("ldexp", x, n, r) : r; }
EXPORT float __cdecl ldexpf(float x, int n) { float r = sse2_scalbnf(x, n); return UNLIKELY((ODD(r) || r == 0) && x != 0) ? (float)trouble("ldexp", x, n, r) : r; }
EXPORT double __cdecl scalbn(double x, int n) { return ldexp(x, n); }
EXPORT float __cdecl scalbnf(float x, int n) { return ldexpf(x, n); }
EXPORT double __cdecl scalbln(double x, LONG n) { return ldexp(x, n); }
EXPORT float __cdecl scalblnf(float x, LONG n) { return ldexpf(x, n); }
EXPORT double __cdecl _scalb(double x, LONG n) { return ldexp(x, n); }
EXPORT float __cdecl _scalbf(float x, LONG n) { return ldexpf(x, n); }
EXPORT double __cdecl frexp(double x, int *e) { if (UNLIKELY(!FINITE(x))) { *e = -1; return ISNAN(x) ? x : trouble("frexp", x, x, x); } return sse2_frexp(x, e); }
EXPORT float __cdecl frexpf(float x, int *e) { if (UNLIKELY(!FINITE(x))) { *e = -1; return x; } return sse2_frexpf(x, e); }
EXPORT int __cdecl ilogb(double x)
{
	int e;
	if (x == 0 || ISNAN(x)) { errno = EDOM; return x == 0 ? -INT_MAX : INT_MAX; }
	if (!FINITE(x)) return INT_MAX;
	sse2_frexp(x, &e);
	return e - 1;
}
EXPORT int __cdecl ilogbf(float x) { return ilogb(x); }

/* ---- rounding to whole numbers ------------------------------------------------------------------------------------ */

enum { NEAR_, DOWN_, UP_, CHOP_, CURRENT_ };
INLINE double by_unit(double x, int how)        /* SSE 4.1 */
{
	switch (how) {
	case DOWN_: __asm__("roundsd $9, %0, %0" : "+x"(x)); break;
	case UP_: __asm__("roundsd $10, %0, %0" : "+x"(x)); break;
	case CHOP_: __asm__("roundsd $11, %0, %0" : "+x"(x)); break;
	case CURRENT_: __asm__("roundsd $4, %0, %0" : "+x"(x)); break;
	default: __asm__("roundsd $8, %0, %0" : "+x"(x)); break;
	}
	return x;
}
INLINE float by_unitf(float x, int how)
{
	switch (how) {
	case DOWN_: __asm__("roundss $9, %0, %0" : "+x"(x)); break;
	case UP_: __asm__("roundss $10, %0, %0" : "+x"(x)); break;
	case CHOP_: __asm__("roundss $11, %0, %0" : "+x"(x)); break;
	case CURRENT_: __asm__("roundss $4, %0, %0" : "+x"(x)); break;
	default: __asm__("roundss $8, %0, %0" : "+x"(x)); break;
	}
	return x;
}
static double by_hand(double x, int how)        /* the first processors */
{
	ULONG64 v = bits(x), sign = v & 1ull << 63;
	double a = from_bits(v ^ sign), r;
	if (!(a < 4503599627370496.0)) return x;        /* 2^52: whole already, or no number */
	LONG64 i = (LONG64)a;
	r = (double)i;
	switch (how) {
	case DOWN_: if (sign && r != a) r += 1; break;
	case UP_: if (!sign && r != a) r += 1; break;
	case CHOP_: break;
	default: { volatile double t = sign ? x - 4503599627370496.0 : x + 4503599627370496.0; r = sign ? -(t + 4503599627370496.0) : t - 4503599627370496.0; }
	}
	return from_bits(bits(r) | sign);
}
#define ROUNDER(name, how) \
	EXPORT double __cdecl name(double x) { return __builtin_expect(g_sse41, 1) ? by_unit(x, how) : by_hand(x, how); } \
	EXPORT float __cdecl name##f(float x) { return __builtin_expect(g_sse41, 1) ? by_unitf(x, how) : (float)by_hand(x, how); }
ROUNDER(floor, DOWN_)
ROUNDER(ceil, UP_)
ROUNDER(trunc, CHOP_)
ROUNDER(rint, CURRENT_)
ROUNDER(nearbyint, CURRENT_)
/* halves away from 0: add a little less than a half, so that 0.49999999999999994 stays 0 */
EXPORT double __cdecl round(double x) { if (!(__builtin_fabs(x) < 4503599627370496.0)) return x; ULONG64 s = bits(x) & 1ull << 63; return from_bits(bits((double)(LONG64)(x + from_bits(0x3fdfffffffffffffull | s))) | s); }
EXPORT float __cdecl roundf(float x) { if (!(__builtin_fabsf(x) < 8388608.0f)) return x; ULONG s = bitsf(x) & 1u << 31; return from_bitsf(bitsf((float)(LONG)(x + from_bitsf(0x3effffffu | s))) | s); }

#define TO_INT(name, T, min, conv) \
	EXPORT T __cdecl name(double x) { double r = conv; if (!(r >= -(min) && r < (min))) { errno = EDOM; return (T)(-(min)); } return (T)r; } \
	EXPORT T __cdecl name##f(float f) { double x = f, r = conv; if (!(r >= -(min) && r < (min))) { errno = EDOM; return (T)(-(min)); } return (T)r; }
TO_INT(lrint, LONG, 2147483648.0, rint(x))
TO_INT(llrint, LONG64, 9223372036854775808.0, rint(x))
TO_INT(lround, LONG, 2147483648.0, round(x))
TO_INT(llround, LONG64, 9223372036854775808.0, round(x))

EXPORT double __cdecl modf(double x, double *whole) { double w = trunc(x); *whole = w; return FINITE(x) ? from_bits(bits(x - w) | (bits(x) & 1ull << 63)) : ISNAN(x) ? x : from_bits(bits(x) & 1ull << 63); }
EXPORT float __cdecl modff(float x, float *whole) { float w = truncf(x); *whole = w; return FINITE(x) ? from_bitsf(bitsf(x - w) | (bitsf(x) & 1u << 31)) : ISNAN(x) ? x : from_bitsf(bitsf(x) & 1u << 31); }

/* ---- signs, kinds, comparing --------------------------------------------------------------------------------------------- */

EXPORT double __cdecl fabs(double x) { return __builtin_fabs(x); }
EXPORT float __cdecl fabsf(float x) { return __builtin_fabsf(x); }
EXPORT double __cdecl _copysign(double x, double y) { return __builtin_copysign(x, y); }
EXPORT float __cdecl _copysignf(float x, float y) { return __builtin_copysignf(x, y); }
EXPORT double __cdecl _chgsign(double x) { return from_bits(bits(x) ^ 1ull << 63); }
EXPORT float __cdecl _chgsignf(float x) { return from_bitsf(bitsf(x) ^ 1u << 31); }
EXPORT double __cdecl fmax(double x, double y) { return ISNAN(x) ? y : ISNAN(y) || x > y || (x == y && !(bits(x) >> 63)) ? x : y; }
EXPORT float __cdecl fmaxf(float x, float y) { return ISNAN(x) ? y : ISNAN(y) || x > y || (x == y && !(bitsf(x) >> 31)) ? x : y; }
EXPORT double __cdecl fmin(double x, double y) { return ISNAN(x) ? y : ISNAN(y) || x < y || (x == y && bits(x) >> 63) ? x : y; }
EXPORT float __cdecl fminf(float x, float y) { return ISNAN(x) ? y : ISNAN(y) || x < y || (x == y && bitsf(x) >> 31) ? x : y; }
EXPORT double __cdecl nan(const char *s) { (void)s; return NAN_; }
EXPORT float __cdecl nanf(const char *s) { (void)s; return __builtin_nanf(""); }
EXPORT double __cdecl nexttoward(double x, double y) { return nextafter(x, y); }
EXPORT float __cdecl nexttowardf(float x, double y) { return x == y ? (float)y : ISNAN(y) ? (float)y : nextafterf(x, y > x ? __builtin_inff() : -__builtin_inff()); }

EXPORT int __cdecl _isnan(double x) { return ISNAN(x); }
EXPORT int __cdecl _isnanf(float x) { return ISNAN(x); }
EXPORT int __cdecl _finite(double x) { return FINITE(x); }
EXPORT int __cdecl _finitef(float x) { return FINITE(x); }
enum { K_SUBNORMAL = -2, K_NORMAL = -1, K_ZERO = 0, K_INFINITE = 1, K_NAN = 2 };
EXPORT short __cdecl _dclass(double x) { ULONG64 v = bits(x) << 1; return v >= 0x7ffull << 53 ? (v << 11 ? K_NAN : K_INFINITE) : v >> 53 ? K_NORMAL : v ? K_SUBNORMAL : K_ZERO; }
EXPORT short __cdecl _fdclass(float x) { ULONG v = bitsf(x) << 1; return v >= 0xffu << 24 ? (v << 8 ? K_NAN : K_INFINITE) : v >> 24 ? K_NORMAL : v ? K_SUBNORMAL : K_ZERO; }
EXPORT int __cdecl _dsign(double x) { return bits(x) >> 63 ? 0x8000 : 0; }
EXPORT int __cdecl _fdsign(float x) { return bitsf(x) >> 31 ? 0x8000 : 0; }
EXPORT short __cdecl _dtest(double *x) { return _dclass(*x); }
EXPORT short __cdecl _fdtest(float *x) { return _fdclass(*x); }
EXPORT int __cdecl _dpcomp(double x, double y) { return ISNAN(x) || ISNAN(y) ? 0 : x < y ? 1 : x == y ? 2 : 4; }
EXPORT int __cdecl _fdpcomp(float x, float y) { return _dpcomp(x, y); }
EXPORT int __cdecl _fpclass(double x)
{
	BOOL neg = bits(x) >> 63;
	switch (_dclass(x)) {
	case K_NAN: return bits(x) >> 51 & 1 ? 0x0002 : 0x0001;
	case K_INFINITE: return neg ? 0x0004 : 0x0200;
	case K_NORMAL: return neg ? 0x0008 : 0x0100;
	case K_SUBNORMAL: return neg ? 0x0010 : 0x0080;
	}
	return neg ? 0x0020 : 0x0040;
}
EXPORT int __cdecl _fpclassf(float x) { return _fdclass(x) == K_SUBNORMAL ? (bitsf(x) >> 31 ? 0x0010 : 0x0080) : _fpclass(x); }
#ifdef MSVCRT
EXPORT double _HUGE = INF;
#endif
struct complex_ { double x, y; };
EXPORT double __cdecl _cabs(struct complex_ z) { return hypot(z.x, z.y); }
EXPORT LONG64 __cdecl _abs64(LONG64 v) { return v < 0 ? -v : v; }

/* ---- the control word: rounding, exceptions, tiny numbers ------------------------------------------------------------------- */

INLINE unsigned mxcsr(void) { return __builtin_ia32_stmxcsr(); }
INLINE void set_mxcsr(unsigned v) { __builtin_ia32_ldmxcsr(v); }
#define EM_ALL 0x0008001fu
#define MCW_RC 0x00000300u
#define MCW_DN 0x03000000u

static unsigned flags_out(unsigned m)           /* six bits of the processor, in its order, to those of the C library */
{
	return (m & 1) << 4 | (m & 2) << 18 | (m & 4) << 1 | (m & 8) >> 1 | (m & 16) >> 3 | (m & 32) >> 5;
}
static unsigned flags_in(unsigned v)
{
	return (v >> 4 & 1) | (v >> 18 & 2) | (v >> 1 & 4) | (v << 1 & 8) | (v << 3 & 16) | (v << 5 & 32);
}
static unsigned word(unsigned m)
{
	unsigned ftz = m >> 15 & 1, daz = m >> 6 & 1;
	return flags_out(m >> 7 & 63) | (m >> 13 & 3) << 8 | (ftz && daz ? 0x01000000 : daz ? 0x02000000 : ftz ? 0x03000000 : 0);
}
EXPORT unsigned __cdecl _control87(unsigned v, unsigned mask)
{
	unsigned m = mxcsr(), w = word(m), n = (w & ~mask) | (v & mask);
	if ((n ^ w) & (EM_ALL | MCW_RC | MCW_DN)) {
		unsigned dn = n & MCW_DN;
		m = (m & 63) | flags_in(n) << 7 | (n >> 8 & 3) << 13 | (dn == 0x01000000 || dn == 0x03000000 ? 1u << 15 : 0) | (dn == 0x01000000 || dn == 0x02000000 ? 1u << 6 : 0);
		set_mxcsr(m);
		w = word(m);
	}
	return w;
}
EXPORT unsigned __cdecl _controlfp(unsigned v, unsigned mask) { return _control87(v, mask & ~0x00080000u); }
EXPORT int __cdecl _controlfp_s(unsigned *out, unsigned v, unsigned mask)
{
	if (v & mask & ~(EM_ALL | MCW_RC | MCW_DN | 0x00070000u)) { if (out) *out = _controlfp(0, 0); errno = EINVAL; bad_param(); return EINVAL; }
	unsigned w = _controlfp(v, mask);
	if (out) *out = w;
	return 0;
}
EXPORT void __cdecl _set_controlfp(unsigned v, unsigned mask) { _controlfp(v, mask); }
EXPORT unsigned __cdecl _statusfp(void) { return flags_out(mxcsr() & 63); }
EXPORT unsigned __cdecl _clearfp(void) { unsigned m = mxcsr(); set_mxcsr(m & ~63u); return flags_out(m & 63); }
EXPORT void __cdecl _fpreset(void)
{
	USHORT cw = 0x27f;
	__asm__ volatile("fninit\n\tfldcw %0" : : "m"(cw));
	set_mxcsr(0x1f80);
	/* called by a handler of SIGFPE: the interrupted code goes on with the same state */
	EXCEPTION_POINTERS *p = ptd()->info;
	if (p && p->ContextRecord) {
#ifdef _WIN64
		p->ContextRecord->MxCsr = 0x1f80;
		BYTE *fx = (BYTE *)&p->ContextRecord->FltSave;
#else
		p->ContextRecord->FloatSave.ControlWord = cw;
		BYTE *fx = p->ContextRecord->ExtendedRegisters;
#endif
		*(ULONG *)(fx + 24) = 0x1f80;           /* of the fxsave form */
		*(USHORT *)fx = cw;
	}
}
EXPORT int __cdecl __fpe_flt_rounds(void) { static const BYTE r[4] = { 1, 3, 2, 0 }; return r[mxcsr() >> 13 & 3]; }

/* <fenv.h>: the same words in two halves */
struct fenv { ULONG ctl, stat; };
EXPORT int __cdecl fegetround(void) { return (mxcsr() >> 13 & 3) << 8; }
EXPORT int __cdecl fesetround(int r) { if (r & ~0x300) return 1; _controlfp(r, MCW_RC); return 0; }
EXPORT int __cdecl fegetenv(struct fenv *e) { e->ctl = word(mxcsr()); e->stat = _statusfp(); return 0; }
EXPORT int __cdecl fesetenv(const struct fenv *e) { _control87(e->ctl, ~0u); set_mxcsr((mxcsr() & ~63u) | flags_in(e->stat)); return 0; }
EXPORT int __cdecl feholdexcept(struct fenv *e) { fegetenv(e); _control87(EM_ALL, EM_ALL); _clearfp(); return 0; }
EXPORT int __cdecl fetestexcept(int x) { return _statusfp() & x & 0x1f; }
EXPORT int __cdecl feclearexcept(int x) { set_mxcsr(mxcsr() & ~flags_in(x & 0x1f)); return 0; }
EXPORT int __cdecl feraiseexcept(int x)
{
	/* a trap comes if it is wanted: do the operations that raise them */
	volatile double a = 0, b = 1, t;
	if (x & 0x10) t = a / a;
	if (x & 0x08) t = b / a;
	if (x & 0x04) { a = 1.7976931348623157e308; t = a * a; }
	if (x & 0x02) { a = 2.2250738585072014e-308; t = a * a; }
	if (x & 0x01) { a = 3; t = b / a; }
	(void)t;
	return 0;
}
EXPORT int __cdecl feupdateenv(const struct fenv *e) { int x = fetestexcept(0x1f); fesetenv(e); return feraiseexcept(x); }
EXPORT int __cdecl fegetexceptflag(ULONG *f, int x) { *f = fetestexcept(x); return 0; }
EXPORT int __cdecl fesetexceptflag(const ULONG *f, int x) { set_mxcsr((mxcsr() & ~flags_in(x & 0x1f)) | flags_in(*f & x & 0x1f)); return 0; }
