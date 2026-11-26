/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SIGSET_H
#define KERNEL_SIGSET_H

#include <uapi/types.h>
#include <kernel/hal.h>
#include <asm/signal.h>

/* The ABI's sigset_t in bytes: what sigsetsize must say (Linux asks for exactly
 * this). 8 where there are 64 signals; mips has 128. */
#ifndef ARCH_SIGSET_BYTES
#define ARCH_SIGSET_BYTES 8
#endif
static inline int sigset_size_ok(unsigned long sz) { return sz == ARCH_SIGSET_BYTES; }

/* rt_sigprocmask's how, as the ABI numbers it (asm/signal.h: mips 1-3) */
#ifndef SIG_BLOCK_ABI
#define SIG_BLOCK_ABI   0
#define SIG_UNBLOCK_ABI 1
#define SIG_SETMASK_ABI 2
#endif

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

/* n bytes of the ABI's set (at most ARCH_SIGSET_BYTES): signals past the
 * kernel's 64 read as none (on mips the upper half of a 16-byte set was left as
 * the caller's buffer had it) */
static inline int sigset_to_user_n(void *u, uint64_t k, unsigned long n)
{
	unsigned long w[ARCH_SIGSET_BYTES / sizeof(unsigned long)] = { 0 };
	for (unsigned i = 0; i < 8 / sizeof(unsigned long); i++)
		w[i] = (unsigned long)(k >> (i * 8 * sizeof(unsigned long)));
	if (n > sizeof w) n = sizeof w;
	return copy_to_user(u, w, n) != 0 ? -1 : 0;
}
static inline int sigset_to_user(void *u, uint64_t k) { return sigset_to_user_n(u, k, 8); }

#endif
