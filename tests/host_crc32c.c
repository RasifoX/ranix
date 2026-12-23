/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/crc32c.c: the standard check value, a split update equal to one
 * pass, and the raw (ext4_chksum) form against a bitwise reference. On x86_64
 * the crc32 instruction's version (arch/x86_64/crc32c.c) against the same, at
 * every alignment. "crc32c speed": what a 4 KB block takes each way. */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <kernel/lib/crc32c.h>

static int fails;
#define T(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); fails++; } } while (0)

static uint32_t ref(uint32_t crc, const unsigned char *p, size_t n)
{
	while (n--) {
		crc ^= *p++;
		for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
	}
	return crc;
}

static double block_ns(uint32_t (*f)(uint32_t, const void *, size_t), const void *buf)
{
	enum { BLOCKS = 20000 };
	struct timespec a, b;
	uint32_t c = ~0u;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int i = 0; i < BLOCKS; i++) c = f(c, buf, 4096);
	clock_gettime(CLOCK_MONOTONIC, &b);
	if (c == 0) puts("(the sum is 0)");   /* it is used */
	return ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / BLOCKS;
}

#ifdef __x86_64__
int arch_crc32c(uint32_t *crc, const void *buf, size_t len);

static uint32_t by_instruction(uint32_t crc, const void *buf, size_t len)
{
	arch_crc32c(&crc, buf, len);
	return crc;
}

/* 0: this CPU does not have it */
static int instruction(const unsigned char *buf)
{
	uint32_t c = 0;
	if (!arch_crc32c(&c, buf, 0)) return 0;
	for (size_t at = 0; at < 9; at++)
		for (size_t n = 0; n < 300; n++)
			T(by_instruction(0x9ABCDEF0u ^ (uint32_t)n, buf + at, n) == ref(0x9ABCDEF0u ^ (uint32_t)n, buf + at, n),
			  "by instruction, %zu bytes at %zu", n, at);
	return 1;
}
#else
static uint32_t by_instruction(uint32_t crc, const void *buf, size_t len) { (void)buf; (void)len; return crc; }
static int instruction(const unsigned char *buf) { (void)buf; return 0; }
#endif

int main(int argc, char **argv)
{
	const char *v = "123456789";
	uint32_t c = ~crc32c_update(~0u, v, 9);
	T(c == 0xE3069283u, "crc32c(\"123456789\") = %08x, want e3069283", c);

	/* RFC 3720 B.4: 32 bytes of zeros, of 0xff */
	unsigned char buf[4096];
	memset(buf, 0, 32);
	T(~crc32c_update(~0u, buf, 32) == 0x8A9136AAu, "32 zeros");
	memset(buf, 0xFF, 32);
	T(~crc32c_update(~0u, buf, 32) == 0x62A8AB43u, "32 x 0xff");

	for (size_t i = 0; i < sizeof buf; i++) buf[i] = (unsigned char)(i * 7 + (i >> 5));
	for (size_t n = 0; n <= sizeof buf; n += 97) {
		uint32_t seed = 0x12345678u ^ (uint32_t)n;
		uint32_t one = crc32c_update(seed, buf, n);
		T(one == ref(seed, buf, n), "raw update, %zu bytes", n);
		T(crc32c_update(crc32c_update(seed, buf, n / 3), buf + n / 3, n - n / 3) == one,
		  "split update, %zu bytes", n);
	}
	T(crc32c_update(0x5A5A5A5Au, buf, 0) == 0x5A5A5A5Au, "empty update");
	int has = instruction(buf);

	if (argc > 1 && !strcmp(argv[1], "speed")) {
		printf("4 KB by table: %.0f ns\n", block_ns(crc32c_update, buf));
		if (has) printf("4 KB by instruction: %.0f ns\n", block_ns(by_instruction, buf));
	}
	if (fails) { printf("crc32c: %d failures\n", fails); return 1; }
	printf("crc32c: OK%s\n", has ? "" : " (the table; no instruction here)");
	return 0;
}
