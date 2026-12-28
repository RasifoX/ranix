/* SPDX-License-Identifier: EUPL-1.2 */
/* names32.c: variables of msvcrt.dll that 32-bit programs reach through functions */
#include "crt.h"

#ifdef MSVCRT
extern FILE_ g_iob[];
extern int __mb_cur_max, _daylight;
extern LONG _timezone, _dstbias;
extern char **g_env0;
extern WCHAR **g_wenv0;

EXPORT int _adjust_fdiv;                        /* 1: the processor divides wrongly (the Pentium of 1994) */
EXPORT FILE_ *__cdecl __p__iob(void) { return g_iob; }
EXPORT int *__cdecl __p___mb_cur_max(void) { return &__mb_cur_max; }
EXPORT LONG *__cdecl __p__timezone(void) { return &_timezone; }
EXPORT LONG *__cdecl __p__dstbias(void) { return &_dstbias; }
EXPORT int *__cdecl __p__daylight(void) { return &_daylight; }
EXPORT char ***__cdecl __p___initenv(void) { return &g_env0; }       /* as it was at the start */
EXPORT WCHAR ***__cdecl __p___winitenv(void) { return &g_wenv0; }
#endif
