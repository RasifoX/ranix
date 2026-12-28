/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_num.c: numbers as text and back. Reads lines from stdin, answers one line
 * each; check_num.py makes them and knows the right answers.
 *   d TEXT          strtod: bits, characters used, errno
 *   f TEXT          strtof
 *   p BITS FORMAT   printf of a double
 *   i BASE TEXT     strtol, strtoul, _strtoi64, _strtoui64
 * Built against ucrtbase.dll and, with MSVCRT defined, against msvcrt.dll.
 */
#define WIN32_LEAN_AND_MEAN
#define _INC_STDLIB             /* the functions as the DLL has them, not as the toolchain wraps them */
#define _INC_STRING
#define _MALLOC_H_
#define _MM_MALLOC_H_INCLUDED
#define _errno other_errno
#include <windows.h>
#include <stdarg.h>
#undef _errno

double strtod(const char *, char **);
float strtof(const char *, char **);
long strtol(const char *, char **, int);
unsigned long strtoul(const char *, char **, int);
long long _strtoi64(const char *, char **, int);
unsigned long long _strtoui64(const char *, char **, int);
int *_errno(void);
int _vsnprintf(char *, size_t, const char *, va_list);
int __stdio_common_vsprintf(unsigned long long, char *, size_t, const char *, void *, va_list);
void *memchr(const void *, int, size_t);

static int print(char *b, size_t n, const char *f, ...)
{
	va_list a;
	va_start(a, f);
#ifdef MSVCRT
	int r = _vsnprintf(b, n, f, a);
#else
	int r = __stdio_common_vsprintf(0x22, b, n, f, NULL, a);     /* what printf of the C99 headers passes */
#endif
	va_end(a);
	return r;
}

static char in[1 << 20], out[1 << 20], line[70000];
static DWORD nout;
static void flush(void) { DWORD n; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), out, nout, &n, NULL); nout = 0; }

static void one(char *s)
{
	char *e = s;
	if (nout > sizeof out - sizeof line - 200) flush();
	char *o = out + nout;
	*_errno() = 0;
	if (s[0] == 'd') {
		union { double d; unsigned long long i; } v = { strtod(s + 2, &e) };
		nout += print(o, 200, "%016I64x %d %d\n", v.i, (int)(e - s - 2), *_errno());
	} else if (s[0] == 'f') {
#ifndef MSVCRT
		union { float f; unsigned i; } v = { strtof(s + 2, &e) };
		nout += print(o, 200, "%08x %d %d\n", v.i, (int)(e - s - 2), *_errno());
#else
		nout += print(o, 200, "-\n");
#endif
	} else if (s[0] == 'p') {
		union { unsigned long long i; double d; } v = { _strtoui64(s + 2, &e, 16) };
		int n = print(o, sizeof line, e + 1, v.d);
		o[n] = '\n';
		nout += n + 1;
	} else if (s[0] == 'i') {
		int base = strtol(s + 2, &e, 10), er[4];
		char *t = e + 1, *x[4];
		*_errno() = 0; long a = strtol(t, &x[0], base); er[0] = *_errno();
		*_errno() = 0; unsigned long b = strtoul(t, &x[1], base); er[1] = *_errno();
		*_errno() = 0; long long c = _strtoi64(t, &x[2], base); er[2] = *_errno();
		*_errno() = 0; unsigned long long d = _strtoui64(t, &x[3], base); er[3] = *_errno();
		nout += print(o, 400, "%ld %d %lu %d %I64d %d %I64u %d %d\n", a, er[0], b, er[1], c, er[2], d, er[3], (int)(x[0] - t));
	}
}

void start(void)
{
	DWORD have = 0, n;
	while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), in + have, sizeof in - have, &n, NULL) && n) {
		char *p = in, *e;
		have += n;
		while ((e = memchr(p, '\n', in + have - p))) { *e = 0; one(p); p = e + 1; }
		have -= p - in;
		RtlMoveMemory(in, p, have);
	}
	flush();
	ExitProcess(0);
}
