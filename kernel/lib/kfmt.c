/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* printf into a buffer: the names, sysfs files and uevent keys of devices that
 * come and go are built from many small numbers and strings. */
#include <kernel/export.h>
#include <kernel/lib/kfmt.h>

typedef struct { char *b; size_t cap, n; } out_t;

static void put(out_t *o, char c)
{
	if (o->n + 1 < o->cap) o->b[o->n++] = c;
}

/* text of len bytes in a field of width */
static void field(out_t *o, const char *s, int len, int width, int left, char pad)
{
	if (!left) for (int i = len; i < width; i++) put(o, pad);
	for (int i = 0; i < len; i++) put(o, s[i]);
	if (left) for (int i = len; i < width; i++) put(o, ' ');
}

static void number(out_t *o, uint64_t v, int neg, unsigned base, int upper, int width, int left, int zero)
{
	const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char t[24];
	int n = 0;
	do { t[n++] = dig[v % base]; v /= base; } while (v);
	if (neg && !zero) t[n++] = '-';
	if (neg && zero) { put(o, '-'); width--; }
	char r[24];
	for (int i = 0; i < n; i++) r[i] = t[n - 1 - i];
	field(o, r, n, width, left, zero && !left ? '0' : ' ');
}

int kvsnprintf(char *buf, size_t cap, const char *fmt, __builtin_va_list ap)
{
	out_t o = { buf, cap, 0 };
	for (; *fmt; fmt++) {
		if (*fmt != '%') { put(&o, *fmt); continue; }
		int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
		for (fmt++; *fmt == '-' || *fmt == '0'; fmt++) {
			if (*fmt == '-') left = 1; else zero = 1;
		}
		if (*fmt == '*') { width = __builtin_va_arg(ap, int); fmt++; }
		else while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
		if (*fmt == '.') {
			prec = 0;
			if (*++fmt == '*') { prec = __builtin_va_arg(ap, int); fmt++; }
			else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
		}
		for (; *fmt == 'l' || *fmt == 'h' || *fmt == 'z'; fmt++) lng += *fmt == 'l' || *fmt == 'z';
		switch (*fmt) {
		case 'd': case 'i': {
			int64_t v = lng ? (int64_t)__builtin_va_arg(ap, long long) : (int64_t)__builtin_va_arg(ap, int);
			number(&o, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, v < 0, 10, 0, width, left, zero);
			break;
		}
		case 'u': case 'x': case 'X': {
			uint64_t v = lng ? (uint64_t)__builtin_va_arg(ap, unsigned long long) : __builtin_va_arg(ap, unsigned);
			number(&o, v, 0, *fmt == 'u' ? 10 : 16, *fmt == 'X', width, left, zero);
			break;
		}
		case 'p':
			put(&o, '0'); put(&o, 'x');
			number(&o, (uint64_t)(uintptr_t)__builtin_va_arg(ap, void *), 0, 16, 0, 0, 0, 0);
			break;
		case 'c': put(&o, (char)__builtin_va_arg(ap, int)); break;
		case 's': {
			const char *s = __builtin_va_arg(ap, const char *);
			if (!s) s = "(null)";
			int l = 0;
			while ((prec < 0 || l < prec) && s[l]) l++;
			field(&o, s, l, width, left, ' ');
			break;
		}
		case '%': put(&o, '%'); break;
		case 0: fmt--; break;
		default: put(&o, *fmt);
		}
	}
	if (cap) buf[o.n] = 0;
	return (int)o.n;
}
EXPORT(kvsnprintf);

int ksnprintf(char *buf, size_t cap, const char *fmt, ...)
{
	__builtin_va_list ap;
	__builtin_va_start(ap, fmt);
	int n = kvsnprintf(buf, cap, fmt, ap);
	__builtin_va_end(ap);
	return n;
}
EXPORT(ksnprintf);
