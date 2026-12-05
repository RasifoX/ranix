/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/crc32c.c: the standard check value, a split update equal to one
 * pass, and the raw (ext4_chksum) form against a bitwise reference. */
#include <stdio.h>
#include <string.h>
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

int main(void)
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

	if (fails) { printf("crc32c: %d failures\n", fails); return 1; }
	printf("crc32c: OK\n");
	return 0;
}
