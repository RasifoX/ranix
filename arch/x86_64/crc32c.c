/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* CRC-32C by the crc32 instruction of SSE4.2, in general registers only. In a file
 * of its own: tests/host_crc32c.c runs it on the build machine. */
#include <asm/cpuid.h>

int arch_crc32c(uint32_t *crc, const void *buf, size_t len);

/* Eight bytes a step, 3 cycles each: a 4 KB block in half a microsecond, where
 * the byte table takes four. */
static int has_crc32c = -1;

int arch_crc32c(uint32_t *crc, const void *buf, size_t len)
{
	if (has_crc32c < 0) {
		uint32_t r[4];
		x86_cpuid(1, 0, r);
		has_crc32c = (r[2] >> 20) & 1;
	}
	if (!has_crc32c) return 0;
	const uint8_t *p = buf;
	uint64_t c = *crc;
	for (; len >= 8; len -= 8, p += 8)
		__asm__("crc32q %1, %0" : "+r"(c) : "m"(*(const uint64_t *)p));
	uint32_t c4 = (uint32_t)c;
	for (; len; len--, p++)
		__asm__("crc32b %1, %0" : "+r"(c4) : "m"(*p));
	*crc = c4;
	return 1;
}
