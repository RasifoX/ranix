/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef CRC32_H
#define CRC32_H

#include <uapi/types.h>

/* CRC-32 (IEEE 802.3, reflected), the variant GPT, gzip and xz use. */
uint32_t crc32(const void *data, size_t len);
/* In pieces: crc is 0 for the first, then what the last call gave. */
uint32_t crc32_update(uint32_t crc, const void *data, size_t len);

#endif
