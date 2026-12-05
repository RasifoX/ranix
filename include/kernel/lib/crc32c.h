/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_CRC32C_H
#define KERNEL_LIB_CRC32C_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* CRC-32C (Castagnoli, reflected, polynomial 0x82F63B78). crc32c_update is the
 * raw register update, no inversion on either side: Linux's crc32c_le() and so
 * ext4_chksum(). The standard checksum is ~crc32c_update(~0u, buf, len). */
uint32_t crc32c_update(uint32_t crc, const void *buf, size_t len);

#endif
