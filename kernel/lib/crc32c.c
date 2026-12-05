/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/crc32c.h>

/* The byte table, built by the compiler: one entry is a byte shifted through
 * the polynomial eight times. Constant, so no first-use race to guard. */
#define C1(c) (((c) >> 1) ^ (0x82F63B78u & (0u - ((c) & 1u))))
#define C8(c) C1(C1(C1(C1(C1(C1(C1(C1((uint32_t)(c)))))))))
#define R4(i) C8(i), C8((i) + 1), C8((i) + 2), C8((i) + 3)
#define R16(i) R4(i), R4((i) + 4), R4((i) + 8), R4((i) + 12)
#define R64(i) R16(i), R16((i) + 16), R16((i) + 32), R16((i) + 48)

static const uint32_t crc32c_tab[256] = { R64(0), R64(64), R64(128), R64(192) };

_Static_assert(C8(1) == 0xF26B8303u && C8(128) == 0x82F63B78u && C8(255) == 0xAD7D5351u,
               "crc32c table");

uint32_t crc32c_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len--) crc = crc32c_tab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return crc;
}
