/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What every domain image starts with: the place the kernel comes in, the way
 * back, a log line, and the memory functions the compiler calls by itself. */
#include "rt.h"
#include <asm/domain.h>

/* The kernel enters here each time, on an empty stack, with the operation and
 * its argument where a function's first two arguments are. */
__attribute__((noreturn, used, section(".text.start")))
void dom_start(uint64_t op, uint64_t arg)
{
	if (op == DOM_OP_BREAK) *(volatile int *)(uintptr_t)(arg & 4095) = 0;
	arch_dom_syscall(DOM_SYS_RETURN, dom_main((uint32_t)op, arg), 0);
	__builtin_trap();   /* that call does not come back */
}

long dom_log(const char *s)
{
	size_t n = 0;
	while (s[n]) n++;
	return arch_dom_syscall(DOM_SYS_LOG, (long)(uintptr_t)s, (long)n);
}

const dom_grant_t *dom_grant(const dom_boot_t *b, uint32_t tag)
{
	for (uint32_t i = 0; i < b->ngrants; i++)
		if (b->grant[i].tag == tag) return &b->grant[i];
	return NULL;
}

/* volatile, or the compiler sees a memset in memset and calls it */
void *memset(void *d, int c, size_t n)
{
	volatile unsigned char *p = d;
	while (n--) *p++ = (unsigned char)c;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	volatile unsigned char *p = d;
	const unsigned char *q = s;
	while (n--) *p++ = *q++;
	return d;
}
