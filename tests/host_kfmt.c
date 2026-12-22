/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of the kernel's printf into a buffer:
 *   cc -I. -Iinclude tests/host_kfmt.c kernel/lib/kfmt.c kernel/lib/kout.c && ./a.out
 * Every conversion it has, against the C library's, in buffers of every size: the
 * text is the same as far as it fits, ends in a NUL, and nothing is written past
 * the end. The length is what was written, not what would have been. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
/* kernel/lib/kfmt.h and kernel/kout.h, without uapi/types.h (whose off_t is not the host's) */
int ksnprintf(char *buf, size_t cap, const char *fmt, ...);
typedef struct { char *buf; size_t cap, len; } kout_t;
void kout_f(kout_t *o, const char *fmt, ...);

static int fails, passes;

static void same(const char *fmt, const char *want, const char *got, int r, size_t cap)
{
	size_t l = strlen(want), fits = cap ? (l < cap ? l : cap - 1) : 0;
	int ok = (size_t)r == fits && (!cap || (memcmp(want, got, fits) == 0 && got[fits] == 0));
	for (size_t i = cap; i < cap + 8; i++) ok &= got[i] == 0x5a;
	if (ok) { passes++; return; }
	fails++;
	printf("FAIL: \"%s\" in %zu bytes: %d \"%.*s\", not \"%s\"\n", fmt, cap, r, r, got, want);
}

#define T(...) do { \
	char want[256], got[264]; \
	snprintf(want, sizeof want, __VA_ARGS__); \
	for (size_t cap = 0; cap <= strlen(want) + 2; cap++) { \
		memset(got, 0x5a, sizeof got); \
		same(#__VA_ARGS__, want, got, ksnprintf(got, cap, __VA_ARGS__), cap); \
	} } while (0)

int main(void)
{
	T("%s", "");
	T("plain text, 100%%");
	T("%d %i %d", 0, -1, INT_MAX);
	T("%d", INT_MIN);
	T("%5d|%-5d|%05d", 42, 42, 42);
	T("%5d|%-5d|%05d", -42, -42, -42);
	T("%2d|%02d", 12345, -12345);
	T("%u %x %X", UINT_MAX, 0xdeadbeefu, 0xdeadbeefu);
	T("%02x:%02x.%x", 0, 0x1f, 7);
	T("%08x|%8x|%-8x|", 0xabcu, 0xabcu, 0xabcu);
	T("%ld %lld %lu", LONG_MIN, LLONG_MAX, ULONG_MAX);
	T("%lx %llX", ULONG_MAX, 0x123456789abcdefull);
	T("%zu", (size_t)-1);
	T("%hu %hx", 65535, 0xffff);
	T("%c%c%c", 'a', '%', 'z');
	T("%s and %s", "one", "another");
	T("%10s|%-10s|%3s", "right", "left", "longer");
	T("%.3s|%.0s|%.9s", "cut here", "none", "short");
	T("%-8.3s|%8.3s", "abcdef", "abcdef");
	T("%.*s|%*d", 2, "xyz", 6, 77);
	T("%p", (void *)0x7f001234);

	char b[24];
	memset(b, 0x5a, sizeof b);
	kout_t o = { b, 16, 0 };
	kout_f(&o, "card %d", 0);
	kout_f(&o, " [%s]: %s", "Intel", "HDA Intel");
	kout_f(&o, "%d", 5);
	if (o.len == 15 && strcmp(b, "card 0 [Intel]:") == 0 && b[16] == 0x5a) passes++;
	else { fails++; printf("FAIL: a full kout: %zu \"%.16s\"\n", o.len, b); }
	printf("kfmt: %d passed, %d failed\n", passes, fails);
	return fails != 0;
}
