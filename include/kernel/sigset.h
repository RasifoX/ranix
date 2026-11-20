/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SIGSET_H
#define KERNEL_SIGSET_H

#include <uapi/types.h>
#include <kernel/hal.h>

/* A user sigset_t is an array of the ABI's longs, signal n at bit (n-1) % W of
 * word (n-1) / W. Read as one 64-bit value it is right only where a long is
 * 64 bits or the CPU little-endian; word by word it is right everywhere. The
 * kernel keeps the first 64 signals. 0, or -1 on a bad address. */
static inline int sigset_from_user(uint64_t *k, const void *u)
{
	unsigned long w[8 / sizeof(unsigned long)];
	if (copy_from_user(w, u, sizeof w) != 0) return -1;
	uint64_t v = 0;
	for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++)
		v |= (uint64_t)w[i] << (i * 8 * sizeof(unsigned long));
	*k = v;
	return 0;
}

static inline int sigset_to_user(void *u, uint64_t k)
{
	unsigned long w[8 / sizeof(unsigned long)];
	for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++)
		w[i] = (unsigned long)(k >> (i * 8 * sizeof(unsigned long)));
	return copy_to_user(u, w, sizeof w) != 0 ? -1 : 0;
}

#endif
