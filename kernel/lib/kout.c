/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/kout.h>
#include <kernel/lib/kfmt.h>

void kout_f(kout_t *o, const char *fmt, ...)
{
	__builtin_va_list ap;
	if (o->len + 1 >= o->cap) return;
	__builtin_va_start(ap, fmt);
	o->len += (size_t)kvsnprintf(o->buf + o->len, o->cap - o->len, fmt, ap);
	__builtin_va_end(ap);
}
