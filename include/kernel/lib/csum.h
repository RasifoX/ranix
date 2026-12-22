/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_CSUM_H
#define KERNEL_LIB_CSUM_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* The Internet checksum (RFC 1071), as IP, TCP, UDP and ICMP have it. */

/* The ones' complement sum of data's 16-bit words, added to sum: for data that
 * comes in parts, each but the last of an even length. Not folded, but small
 * enough to add tens of thousands more words to it. Words are read as they lie in
 * memory, so the sum is in memory order on any CPU. */
uint32_t inet_csum_add(uint32_t sum, const void *data, size_t len);
/* The checksum a sum comes to, in memory order: it goes into a header as it is. */
uint16_t inet_csum_fold(uint32_t sum);
uint16_t inet_cksum(const void *data, size_t len);
/* The same over more data, from a checksum there is already */
uint16_t inet_cksum_buf(uint16_t seed, const void *data, size_t len);

#endif
