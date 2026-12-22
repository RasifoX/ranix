/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_CSPRNG_H
#define KERNEL_CSPRNG_H

#include <uapi/types.h>

/* The kernel's random numbers (kernel/lib/csprng.c), seeded from the best entropy
 * there is (RDSEED or RDRAND on x86, the jitter of a counter otherwise) and stirred
 * every few seconds. */
void csprng_init(void);
/* from any context */
void csprng_bytes(void *out, size_t len);
/* For read(2) of /dev/urandom and for getrandom(2): how many of len bytes got to
 * buf (its kind as fop_copy_to's). Fewer when a signal came, after whole pages, or
 * where the memory ends; -EFAULT when none did. */
long csprng_read(void *buf, size_t len);
/* mix external entropy (e.g. interrupt timing) into the pool */
void csprng_add_entropy(const void *data, size_t len);

#endif
