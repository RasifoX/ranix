/* SPDX-License-Identifier: EUPL-1.2 */
/* fenv.h: the SSE state, inline */
#ifndef LIBM_FENV_H
#define LIBM_FENV_H
#define FE_INVALID 0x01
#define FE_DIVBYZERO 0x04
#define FE_OVERFLOW 0x08
#define FE_UNDERFLOW 0x10
#define FE_INEXACT 0x20
#define FE_ALL_EXCEPT 0x3d
#define FE_TONEAREST 0
static inline int fetestexcept(int e) { return __builtin_ia32_stmxcsr() & e; }
static inline int feclearexcept(int e) { __builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() & ~e); return 0; }
static inline int feraiseexcept(int e) { __builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() | e); return 0; }
static inline int fegetround(void) { return __builtin_ia32_stmxcsr() & 0x6000; }
#endif
