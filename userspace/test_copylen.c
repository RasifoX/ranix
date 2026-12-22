/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's copies to and from user memory, whatever their length and however
 * the two ends are aligned: a file read and written at every length to 300, at
 * all offsets within 16 bytes, with the bytes on both sides left alone. A copy
 * that runs into an unmapped page ends there, wherever in its stride that page
 * begins: with EFAULT, or with the number of bytes before it and those bytes
 * right. Fresh memory is zero. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE 4096
#define GUARD 0xEE

static unsigned char data[3 * PAGE], buf[3 * PAGE], back[3 * PAGE];

static int fail(const char *what, size_t n, int at, int from)
{
	printf("FAIL %s: %zu bytes, buffer +%d, file +%d, errno %d\n", what, n, at, from, errno);
	return 1;
}

/* b holds n bytes of data[from..] at `at`, and GUARD on both sides */
static int holds(const unsigned char *b, size_t n, int at, int from)
{
	for (int i = 1; i <= 16; i++)
		if ((at >= i && b[at - i] != GUARD) || b[at + n + i - 1] != GUARD) return 0;
	return memcmp(b + at, data + from, n) == 0;
}

static int one(int in, int out, size_t n, int at, int from)
{
	memset(buf, GUARD, n + 64);
	if (pread(in, buf + at, n, from) != (ssize_t)n || !holds(buf, n, at, from)) return fail("read", n, at, from);
	/* data + from has the alignment to test on the way in; the file starts as GUARD */
	memset(back, GUARD, n + 64);
	if (pwrite(out, back, n + 64, 0) != (ssize_t)n + 64) return fail("write guards", n, at, from);
	if (pwrite(out, data + from, n, at) != (ssize_t)n) return fail("write", n, at, from);
	if (pread(out, back, n + 64, 0) != (ssize_t)n + 64 || !holds(back, n, at, from)) return fail("written", n, at, from);
	return 0;
}

/* r bytes moved up to a hole that begins k bytes on, or EFAULT for all of it */
static int ended_right(ssize_t r, int k) { return (r == -1 && errno == EFAULT) || (r > 0 && r <= k); }

/* k bytes are mapped, and 200 more are asked for */
static int into_a_hole(int in, int out, unsigned char *end, int k)
{
	memset(end - PAGE, GUARD, PAGE);
	ssize_t r = pread(in, end - k, (size_t)k + 200, 5);
	if (!ended_right(r, k) || (r > 0 && memcmp(end - k, data + 5, (size_t)r))) return fail("read into a hole", (size_t)k, (int)r, 5);
	memcpy(end - k, data + 7, (size_t)k);
	r = pwrite(out, end - k, (size_t)k + 200, 0);
	if (!ended_right(r, k) || (r > 0 && (pread(out, back, (size_t)r, 0) != r || memcmp(back, data + 7, (size_t)r))))
		return fail("write from a hole", (size_t)k, (int)r, 0);
	return 0;
}

static int fresh_is_zero(void)
{
	enum { LEN = 64 * PAGE };
	for (int round = 0; round < 20; round++) {
		unsigned char *p = mmap(0, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) return 0;
		for (int i = 0; i < LEN; i++) if (p[i]) return 0;
		memset(p, 0xA5, LEN);
		munmap(p, LEN);
	}
	return 1;
}

int main(void)
{
	unsigned x = 1;
	for (size_t i = 0; i < sizeof data; i++) { x = x * 1103515245u + 12345u; data[i] = (unsigned char)(x >> 16); }
	int in = memfd_create("in", 0), out = memfd_create("out", 0);
	if (in < 0 || out < 0 || write(in, data, sizeof data) != (ssize_t)sizeof data) { puts("FAIL setup"); return 0; }

	for (size_t n = 0; n <= 300; n++)
		for (int at = 0; at < 16; at += n > 80 ? 5 : 1)
			for (int from = 0; from < 16; from += n > 20 ? 5 : 1)
				if (one(in, out, n, at, from)) return 0;
	static const size_t more[] = { 511, 512, 1023, 4000, 4095, 4096, 4097, 8000 };
	for (unsigned k = 0; k < sizeof more / sizeof more[0]; k++)
		for (int at = 0; at < 16; at += 3)
			for (int from = 0; from < 16; from += 5)
				if (one(in, out, more[k], at, from)) return 0;

	unsigned char *m = mmap(0, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED || munmap(m + PAGE, PAGE)) { puts("FAIL hole"); return 0; }
	for (int k = 1; k <= 300; k++) if (into_a_hole(in, out, m + PAGE, k)) return 0;

	puts(fresh_is_zero() ? "OK" : "FAIL fresh memory is not zero");
	return 0;
}
