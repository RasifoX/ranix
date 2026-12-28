/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What if_iwxreg.h, which is OpenBSD's file unchanged, expects from OpenBSD. */
#ifndef DRIVERS_NET_IWX_COMPAT_H
#define DRIVERS_NET_IWX_COMPAT_H

#include <uapi/types.h>
#include <kernel/lib/string.h>
#include <asm/arch.h>
#include <asm/io.h>

#ifndef __packed
#define __packed __attribute__((packed))
#endif
#ifndef nitems
#define nitems(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef howmany
#define howmany(x, y) (((x) + ((y) - 1)) / (y))
#endif
#ifndef roundup
#define roundup(x, y) (howmany(x, y) * (y))
#endif
#ifndef offsetof
#define offsetof(t, m) __builtin_offsetof(t, m)
#endif

/* the card is little endian, and so is every machine it is built for */
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "iwx: the byte swaps are missing");
#define htole16(x) ((uint16_t)(x))
#define htole32(x) ((uint32_t)(x))
#define htole64(x) ((uint64_t)(x))
#define le16toh(x) ((uint16_t)(x))
#define le32toh(x) ((uint32_t)(x))
#define le64toh(x) ((uint64_t)(x))

static inline uint32_t le32_to_cpup(const uint32_t *p) { return *p; }

#define fls(x)  ((x) ? 32 - __builtin_clz((unsigned)(x)) : 0)
#define flsl(x) ((x) ? 64 - __builtin_clzll((unsigned long long)(x)) : 0)

/* some of the functions in it are used in one file only */
#pragma clang diagnostic ignored "-Wunused-function"

#define ETHER_ADDR_LEN     6
#define IEEE80211_NWID_LEN 32

struct ieee80211_frame {
	uint8_t i_fc[2];
	uint8_t i_dur[2];
	uint8_t i_addr1[6];
	uint8_t i_addr2[6];
	uint8_t i_addr3[6];
	uint8_t i_seq[2];
} __packed;

/* sh is the mapped BAR; st, OpenBSD's bus tag, is not used */
#define bus_space_read_4(st, sh, reg)      mmio_read32((volatile uint32_t *)((sh) + (reg)))
#define bus_space_write_4(st, sh, reg, v)  mmio_write32((volatile uint32_t *)((sh) + (reg)), (v))
#define bus_space_write_1(st, sh, reg, v)  (*(volatile uint8_t *)((sh) + (reg)) = (uint8_t)(v))
#define BUS_SPACE_BARRIER_READ  1
#define BUS_SPACE_BARRIER_WRITE 2
#define bus_space_barrier(st, sh, off, len, how) __asm__ volatile("" ::: "memory")

#endif
