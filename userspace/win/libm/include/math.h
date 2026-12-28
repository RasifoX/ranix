/* SPDX-License-Identifier: EUPL-1.2 */
/* math.h: what the files of libm/ need of it */
#ifndef LIBM_MATH_H
#define LIBM_MATH_H

typedef float float_t;
typedef double double_t;

#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define HUGE_VAL __builtin_inf()
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923

#define ONE(name) double name(double); float name##f(float);
#define TWO(name) double name(double, double); float name##f(float, float);
ONE(acos) ONE(acosh) ONE(asin) ONE(asinh) ONE(atan) ONE(atanh) ONE(cbrt) ONE(cos) ONE(cosh) ONE(erf) ONE(erfc) ONE(exp) ONE(exp2) ONE(expm1)
ONE(j0) ONE(j1) ONE(y0) ONE(y1) ONE(log) ONE(log10) ONE(log1p) ONE(log2) ONE(logb) ONE(sin) ONE(sinh) ONE(tan) ONE(tanh) ONE(tgamma)
ONE(fabs) ONE(sqrt) ONE(floor) ONE(rint)
TWO(atan2) TWO(fdim) TWO(hypot) TWO(nextafter) TWO(pow) TWO(copysign) TWO(fmod)
double fma(double, double, double);
float fmaf(float, float, float);
double frexp(double, int *);
float frexpf(float, int *);
#define FP_ILOGB0 (-1 - 0x7fffffff)
#define FP_ILOGBNAN 0x7fffffff
int ilogb(double), ilogbf(float);
double scalbn(double, int);
float scalbnf(float, int);
double jn(int, double), yn(int, double);
float jnf(int, float), ynf(int, float);
#endif
