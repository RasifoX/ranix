/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_KFMT_H
#define KERNEL_LIB_KFMT_H

#include <uapi/types.h>

/* printf into a buffer, always NUL-ended; the length written (never cap or
 * more: a text that does not fit is cut, not counted). %d %i %u %x %X %c %s %p
 * %%, the flags 0 and -, a width, a precision for %s, and h, l, ll, z. */
int ksnprintf(char *buf, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int kvsnprintf(char *buf, size_t cap, const char *fmt, __builtin_va_list ap);

#endif
