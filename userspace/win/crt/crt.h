/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * crt.h: what the files of the C runtime share. The sources are built twice,
 * as ucrtbase.dll (UCRT: Visual C++ 2015 and later, new mingw programs) and as
 * msvcrt.dll (MSVCRT: the old runtime of the system, most mingw programs).
 */
#ifndef RANIX_WIN_CRT_H
#define RANIX_WIN_CRT_H

#define _NORMALIZE_
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
/* the C headers of the toolchain describe what is written here: keep them out of the Windows headers */
#define _INC_STDLIB
#define _INC_STRING
#define _INC_CTYPE
#define _MALLOC_H_
#define _MM_MALLOC_H_INCLUDED
/* declared before the intrinsics: gcc would not inline anything into these */
#define _errno toolchain_errno
#define _set_errno toolchain_set_errno
#define _get_errno toolchain_get_errno
#include "nt.h"
#include "rxabi.h"
#include <errno.h>
#undef _errno
#undef _set_errno
#undef _get_errno
#include <limits.h>
#include <stdarg.h>

#ifdef MSVCRT
#define UCRT_ 0
#define SLOT RXTLS_MSVCRT
#else
#define UCRT_ 1
#define SLOT RXTLS_UCRT
#endif

#define EXPORT __declspec(dllexport)
#define INLINE static __inline __attribute__((always_inline))
#define COUNT(a) (sizeof(a) / sizeof *(a))
#define EOF_ (-1)
#define WEOF_ ((WCHAR)0xffff)
#define SIG_DFL ((sigfn)0)
#define SIG_IGN ((sigfn)1)
#define SIG_ERR ((sigfn)-1)
#define TRUNCATE_ ((SIZE_T)-1)

typedef LONG64 time64;
typedef LONG time32;

/* ---- from ntdll ------------------------------------------------------------ */

#define NTDLL __declspec(dllimport)
NTDLL void *memcpy(void *, const void *, size_t);
NTDLL void *memmove(void *, const void *, size_t);
NTDLL void *memset(void *, int, size_t);
NTDLL int memcmp(const void *, const void *, size_t);
NTDLL void *memchr(const void *, int, size_t);
NTDLL size_t strlen(const char *);
NTDLL int strcmp(const char *, const char *);
NTDLL int strncmp(const char *, const char *, size_t);
NTDLL char *strcpy(char *, const char *);
NTDLL char *strcat(char *, const char *);
NTDLL char *strncpy(char *, const char *, size_t);
NTDLL char *strchr(const char *, int);
NTDLL char *strrchr(const char *, int);
NTDLL char *strstr(const char *, const char *);
NTDLL size_t strnlen(const char *, size_t);
NTDLL size_t wcslen(const WCHAR *);
NTDLL size_t wcsnlen(const WCHAR *, size_t);
NTDLL int wcscmp(const WCHAR *, const WCHAR *);
NTDLL int wcsncmp(const WCHAR *, const WCHAR *, size_t);
NTDLL WCHAR *wcscpy(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcscat(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcschr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsrchr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsstr(const WCHAR *, const WCHAR *);
NTDLL WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR);
NTDLL WCHAR NTAPI RtlDowncaseUnicodeChar(WCHAR);
NTDLL void RtxLog(const char *, ...);
NTDLL ULONG NTAPI RtxTrace(void);
NTDLL SIZE_T NTAPI RtxToWide(ULONG, const char *, SIZE_T, WCHAR *, SIZE_T, ULONG *);
NTDLL SIZE_T NTAPI RtxFromWide(ULONG, const WCHAR *, SIZE_T, char *, SIZE_T, const char *, BOOL, ULONG *);
NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);
NTDLL BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);
NTDLL LONG NTAPI RtxZoneOffset(LONG64, BOOL *, const char **, LONG64 *);
#define TRACE_CALLS 2

/* ---- one thread's data ------------------------------------------------------ */

struct lcdata;
struct tm_ { int sec, min, hour, mday, mon, year, wday, yday, isdst; };

typedef void (__cdecl *vfn)(void);
typedef int (__cdecl *ifn)(void);
typedef void (__cdecl *sigfn)(int);
typedef void (__cdecl *badparam)(const WCHAR *, const WCHAR *, const WCHAR *, unsigned, uintptr_t);

struct ptd {
	int err;                                /* errno */
	ULONG doserr;
	ULONG seed;
	char *tok;
	WCHAR *wtok;
	BYTE *mbtok;
	struct lcdata *lc;                      /* own locale of the thread, NULL = the global one */
	int lc_own;                             /* _configthreadlocale */
	struct tm_ tm;
	char text[128];                         /* strerror, asctime, tmpnam, ... */
	WCHAR wtext[128];
	ULONG mbstate[4];
	badparam bad;
	sigfn act[3];                           /* SIGFPE, SIGILL, SIGSEGV */
	EXCEPTION_POINTERS *info;               /* while one of them runs */
	int fpecode;
	/* C++ exceptions, eh.c */
	vfn terminate, unexpected;
	void (__cdecl *translator)(unsigned, EXCEPTION_POINTERS *);
	EXCEPTION_RECORD *exc;                  /* being handled, for `throw;` */
	CONTEXT *ctx;
	void *frames;                           /* objects in catch blocks now */
	int uncaught;
	/* the thread itself */
	HANDLE close;                           /* _beginthread: closed at the end */
	HMODULE module;
};

struct ptd *ptd_new(void);
INLINE struct ptd *ptd(void) { struct ptd *p = rx_teb()->RxTls[SLOT]; return __builtin_expect(p != NULL, 1) ? p : ptd_new(); }
#undef errno
#define errno (ptd()->err)

void dos_error(DWORD);                          /* errno from a Win32 error */
INLINE int fail(int e) { errno = e; return -1; }
void bad_param(void);                           /* the invalid parameter handler */
#define NEED(ok, ret) do { if (__builtin_expect(!(ok), 0)) { errno = EINVAL; bad_param(); return ret; } } while (0)

/* ---- locks -------------------------------------------------------------------- */

enum { LOCK_SIGNAL, LOCK_EXIT, LOCK_ENV, LOCK_LOCALE, LOCK_TIME, LOCK_FDS, LOCK_STREAMS, LOCK_CONIO, LOCK_POPEN,
	LOCK_STREAM0 = 16 /* msvcrt: the lock of _iob[i] is lock 16 + i, mingw programs count on it */, LOCKS = 48 };
extern RTL_CRITICAL_SECTION g_lock[LOCKS];
#define lock(n) EnterCriticalSection(&g_lock[n])
#define unlock(n) LeaveCriticalSection(&g_lock[n])

/* ---- memory ------------------------------------------------------------------------ */

void *__cdecl malloc(SIZE_T);
void *__cdecl calloc(SIZE_T, SIZE_T);
void *__cdecl realloc(void *, SIZE_T);
void __cdecl free(void *);
WCHAR *wdup(const WCHAR *);
char *cdup(const char *);

/* a narrow argument as UTF-16, freed at the end of the block: WTMP(w, s); w.s is NULL for NULL */
struct wtmp { WCHAR *s, b[264]; };
void wtmp_set(struct wtmp *, const char *);
static inline void wtmp_free(struct wtmp *t) { if (t->s != t->b) free(t->s); }
#define WTMP(name, narrow) struct wtmp name __attribute__((cleanup(wtmp_free))); wtmp_set(&name, narrow)
UINT file_cp(void);                             /* code page of narrow file names */
char *narrow(const WCHAR *);                    /* malloc'd, in that code page */
int narrow_to(char *, SIZE_T, const WCHAR *);   /* 0, or an errno value */

/* ---- both widths in one function: w is a constant, the unused branch disappears --------- */

INLINE unsigned chr_at(const void *s, SIZE_T i, BOOL w) { return w ? ((const WCHAR *)s)[i] : ((const BYTE *)s)[i]; }
INLINE void chr_set(void *s, SIZE_T i, unsigned c, BOOL w) { if (w) ((WCHAR *)s)[i] = c; else ((char *)s)[i] = c; }
INLINE void *chr_ptr(const void *s, SIZE_T i, BOOL w) { return w ? (void *)((const WCHAR *)s + i) : (void *)((const char *)s + i); }
INLINE SIZE_T chr_len(const void *s, BOOL w) { return w ? wcslen(s) : strlen(s); }

/* ---- character types, locale.c ------------------------------------------------------------ */

#define T_UPPER  0x001
#define T_LOWER  0x002
#define T_DIGIT  0x004
#define T_SPACE  0x008
#define T_PUNCT  0x010
#define T_CONTROL 0x020
#define T_BLANK  0x040
#define T_HEX    0x080
#define T_LEAD   0x8000
#define T_ALPHA  0x103
#define T_ALNUM  0x107

struct lconv_ {
	char *decimal_point, *thousands_sep, *grouping, *int_curr_symbol, *currency_symbol, *mon_decimal_point, *mon_thousands_sep, *mon_grouping,
		*positive_sign, *negative_sign;
	char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space, n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
	WCHAR *w_decimal_point, *w_thousands_sep, *w_int_curr_symbol, *w_currency_symbol, *w_mon_decimal_point, *w_mon_thousands_sep,
		*w_positive_sign, *w_negative_sign;
};

enum { CAT_ALL, CAT_COLLATE, CAT_CTYPE, CAT_MONETARY, CAT_NUMERIC, CAT_TIME, CATS };

struct lcdata {
	/* inline functions of the UCRT headers read these three */
	const USHORT *pctype;                   /* [-1 .. 255] */
	int mb_max;
	UINT cp;
	/* ours */
	LONG refs;
	UINT collate_cp;
	WCHAR *name[CATS];                      /* "tr-TR"; NULL = the C locale */
	char *text[CATS];                       /* what setlocale returns */
	WCHAR *wtext[CATS];
	struct lconv_ conv;
	WCHAR point, wsep;
	USHORT types[257];
	BYTE up[256], low[256];
	BYTE lead[256];
};
typedef struct locale { struct lcdata *lc; void *mb; } *locale_t_;

extern struct lcdata g_c_locale, *g_lc;
extern BOOL g_lc_set;                           /* somebody left the C locale */
INLINE struct lcdata *lc_now(void)
{
	if (__builtin_expect(!g_lc_set, 1)) return &g_c_locale;
	struct lcdata *l = ptd()->lc;
	return l ? l : g_lc;
}
INLINE struct lcdata *lc_of(locale_t_ l) { return l && l->lc ? l->lc : lc_now(); }
int __cdecl isalnum(int);
int __cdecl isspace(int);
char *__cdecl getenv(const char *);
WCHAR *__cdecl _wgetenv(const WCHAR *);
INLINE unsigned ctype_of(int c, unsigned mask) { return lc_now()->pctype[c] & mask; }

int wide_type(WCHAR, unsigned mask);
int mb_to_wide(struct lcdata *, WCHAR *, const char *, SIZE_T n);       /* bytes used, 0 for a 0, -1 bad, -2 cut off */
int wide_to_mb(struct lcdata *, char *, WCHAR);                         /* bytes, or -1 */
WCHAR up_wide(struct lcdata *, WCHAR);
WCHAR low_wide(struct lcdata *, WCHAR);

/* ---- numbers, number.c ----------------------------------------------------------------------- */

#define DIGITS_MAX 1500         /* 309 in front of the point, 1100 behind it, one group more */
/*
 * The decimal digits of |v|, exactly rounded: n significant ones (fixed 0) or
 * n behind the point (fixed 1). *point = where the decimal point is, counted
 * from the first digit. half_even: ties go to the even digit, otherwise up.
 */
int float_digits(double v, BOOL fixed, int n, BOOL half_even, char *out, int *point);
double float_scan(const void *s, const void **end, BOOL wide, unsigned point, int *range);      /* *range: 1 overflow, -1 underflow */
double digits_to_double(const char *d, int n, int exp10, int *range);
float double_scan_float(const void *s, const void **end, BOOL wide, unsigned point, int *range);
ULONG64 int_scan(const void *s, const void **end, BOOL wide, int base, BOOL *neg, BOOL *over);

/* ---- low level files, lowio.c ------------------------------------------------------------------ */

#define FD_OPEN      0x01
#define FD_EOF       0x02
#define FD_CRLF      0x04
#define FD_PIPE      0x08
#define FD_NOINHERIT 0x10
#define FD_APPEND    0x20
#define FD_DEV       0x40
#define FD_TEXT      0x80
int __cdecl _stricmp(const char *, const char *);
int __cdecl _strnicmp(const char *, const char *, size_t);
int __cdecl _wcsicmp(const WCHAR *, const WCHAR *);
int __cdecl _wcsnicmp(const WCHAR *, const WCHAR *, size_t);
enum { TEXT_ANSI, TEXT_UTF8, TEXT_UTF16 };

struct fd {
	HANDLE h;
	BYTE flags, mode;               /* FD_*, TEXT_* */
	BYTE nahead;                    /* bytes read ahead behind a CR or inside a character */
	char ahead[5];
	LONG raw;                       /* bytes of the file the last text mode read used up */
	RTL_CRITICAL_SECTION lock;
};
#define FDS_MAX 8192
#define FDS_BLOCK 64
extern struct fd *g_fds[FDS_MAX / FDS_BLOCK];
INLINE struct fd *fd_at(int i) { return (unsigned)i < FDS_MAX && g_fds[i / FDS_BLOCK] ? &g_fds[i / FDS_BLOCK][i % FDS_BLOCK] : NULL; }
struct fd *fd_get(int);                         /* locked; NULL and EBADF when it is not open */
INLINE void fd_put(struct fd *f) { LeaveCriticalSection(&f->lock); }

#define O_RDONLY_ 0x0000
#define O_WRONLY_ 0x0001
#define O_RDWR_   0x0002
#define O_APPEND_ 0x0008
#define O_RANDOM_ 0x0010
#define O_SEQUENTIAL_ 0x0020
#define O_TEMPORARY_ 0x0040
#define O_NOINHERIT_ 0x0080
#define O_CREAT_  0x0100
#define O_TRUNC_  0x0200
#define O_EXCL_   0x0400
#define O_SHORT_LIVED_ 0x1000
#define O_OBTAIN_DIR_ 0x2000
#define O_TEXT_   0x4000
#define O_BINARY_ 0x8000
#define O_WTEXT_  0x10000
#define O_U16TEXT_ 0x20000
#define O_U8TEXT_ 0x40000

int fd_open(const WCHAR *, int flags, int share, int mode);             /* fd, or -1 */
int __cdecl _close(int);
int __cdecl _read(int, void *, unsigned);
int __cdecl _write(int, const void *, unsigned);
LONG64 __cdecl _lseeki64(int, LONG64, int);
int __cdecl _isatty(int);
intptr_t __cdecl _get_osfhandle(int);
int __cdecl _open_osfhandle(intptr_t, int);
int fd_dup_child(BYTE **block, USHORT *size);   /* the table for a child, STARTUPINFO.lpReserved2 */
int __cdecl _dup2(int, int);
int __cdecl _commit(int);
LONG64 __cdecl _filelengthi64(int);
int __cdecl _set_new_mode(int);
void lowio_init(void);

/* ---- streams, stdio.c ----------------------------------------------------------------------------- */

#define S_READ   0x0001
#define S_WRITE  0x0002
#define S_NOBUF  0x0004
#define S_MYBUF  0x0008                 /* buffer from malloc */
#define S_EOF    0x0010
#define S_ERR    0x0020
#define S_STR    0x0040
#define S_RW     0x0080
#define S_USERBUF 0x0100
#define S_SETVBUF 0x0400
#define S_CTRLZ  0x2000
#define S_COMMIT 0x4000
#define S_USED   0x10000                /* this slot is a stream */

/* the layout of msvcrt's FILE: old programs read and write ptr and cnt themselves */
typedef struct stream {
	char *ptr;
	int cnt;                        /* bytes left to read, or room left to write */
	char *base;
	int flag, file, charbuf, bufsiz;
	char *tmpname;
} FILE_;
_Static_assert(sizeof(FILE_) == (sizeof(PVOID) == 8 ? 48 : 32), "FILE");

FILE_ *std_stream(int);
void stream_lock(FILE_ *);
void stream_unlock(FILE_ *);
int get_byte(FILE_ *);                          /* these want the lock held */
int put_byte(int, FILE_ *);
int unget_byte(int, FILE_ *);
SIZE_T get_bytes(void *, SIZE_T, FILE_ *);
SIZE_T put_bytes(const void *, SIZE_T, FILE_ *);
WCHAR get_wide(FILE_ *);
WCHAR put_wide(WCHAR, FILE_ *);
WCHAR unget_wide(WCHAR, FILE_ *);
int stream_flush(FILE_ *);
BOOL put_wides(const WCHAR *, SIZE_T, FILE_ *);
FILE_ *stream_new(int fd, int flag);
int __cdecl fclose(FILE_ *);
int __cdecl _flushall(void);
void stdio_init(void);
void stdio_end(void);
INLINE int stream_mode(FILE_ *f) { struct fd *d = fd_at(f->file); return d && !(f->flag & S_STR) ? d->mode : TEXT_ANSI; }

/* ---- formatted output and input, printf.c, scanf.c ---------------------------------------------------- */

/* option bits of the UCRT entry points */
#define PF_NULL_TERM   0x01             /* _vsnprintf: always end with a 0? no: legacy result */
#define PF_STANDARD    0x02             /* snprintf: returns the length needed */
#define PF_LEGACY_WIDE 0x04             /* %s of the wide functions takes a wide string */
#define PF_LEGACY_MSVCRT 0x08
#define PF_EXP3        0x10             /* three digits in exponents */
#define PF_HALF_EVEN   0x20
#define PF_POSITIONAL  0x100            /* ours: the _p functions */
#define SF_SECURE      0x01
#define SF_LEGACY_WIDE 0x02
#ifdef MSVCRT
#define PF_DEFAULT (PF_LEGACY_WIDE | PF_LEGACY_MSVCRT | PF_EXP3)
#else
#define PF_DEFAULT (PF_LEGACY_WIDE | PF_HALF_EVEN)
#endif

int format_narrow(char *, SIZE_T room, FILE_ *, ULONG64 opt, const char *fmt, struct lcdata *, va_list);        /* characters produced, or -1 */
int format_wide(WCHAR *, SIZE_T room, FILE_ *, ULONG64 opt, const WCHAR *fmt, struct lcdata *, va_list);
int scan_narrow(const char *, SIZE_T n, FILE_ *, ULONG64 opt, const char *fmt, struct lcdata *, va_list);
int scan_wide(const WCHAR *, SIZE_T n, FILE_ *, ULONG64 opt, const WCHAR *fmt, struct lcdata *, va_list);
void err_text(const char *fmt, ...);            /* to stderr */

/* ---- the rest ------------------------------------------------------------------------------------------- */

void env_init(void);
int env_put(const WCHAR *name, SIZE_T n, const WCHAR *value);
DECLSPEC_NORETURN void __cdecl exit(int);
DECLSPEC_NORETURN void __cdecl _exit(int);
DECLSPEC_NORETURN void __cdecl abort(void);
DECLSPEC_NORETURN void __cdecl terminate_now(void);
DECLSPEC_NORETURN void __cdecl _endthreadex(unsigned);
int run_filter(ULONG code, EXCEPTION_POINTERS *);       /* _XcptFilter */
int file_time(time64, time64 at[2], HANDLE, BOOL set);
time64 time_of(const FILETIME *);
extern int g_umask, g_fmode, g_commode, g_app;
void math_init(void);
void time_init(void);
void eh_init(void);
void mbs_init(void);
void errlist_init(void);

#endif
