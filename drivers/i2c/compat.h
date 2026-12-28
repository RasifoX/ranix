/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the OpenBSD files of this directory expect around them, on the kernel and,
 * with TP_HOST, in tests/host_i2c_touchpad.c. */
#ifndef I2C_COMPAT_H
#define I2C_COMPAT_H

#ifdef TP_HOST
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
void *tp_zalloc(size_t n);
#define tp_free(p)  free(p)
#else
#include <uapi/types.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#ifndef INT_MAX
#define INT_MAX 2147483647
#endif
static inline void *tp_zalloc(size_t n)
{
	void *p = kmalloc(n);
	if (p) memset(p, 0, n);
	return p;
}
#define tp_free(p)  kfree(p)
#endif

#define u_int8_t   uint8_t
#define u_int32_t  uint32_t
#ifndef nitems
#define nitems(a)  ((int)(sizeof(a) / sizeof((a)[0])))
#endif

#endif
