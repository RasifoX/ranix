/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DOMAIN_RT_H
#define DOMAIN_RT_H

/* The runtime every domain image is linked with (domain/rt.c). An image
 * provides dom_main(); everything else it needs is here. It is ordinary
 * freestanding code at user privilege: it may use its own memory, its stack
 * and its grants, and no kernel header but the ones that hold no kernel state. */

#include <uapi/domain.h>

/* Each time the kernel comes in: operation op with arg. The result goes back. */
long dom_main(uint32_t op, uint64_t arg);

/* A line in the kernel log. Bytes taken, or a negative errno. */
long dom_log(const char *s);
/* The grant called tag, or NULL */
const dom_grant_t *dom_grant(const dom_boot_t *b, uint32_t tag);

/* An image that is a driver in a file of its own: its name, DOM_DRIVER_*, the
 * regions it needs, then { vendor, device } of each card it drives */
#define DOMAIN_DRIVER(nm, knd, regions, ...) \
	static const struct { uint32_t namesz, descsz, type; char owner[8]; dom_driver_t d; } \
	dom_driver_note __attribute__((used, aligned(4), section(".note.ranix"))) = \
		{ sizeof DOM_NOTE_NAME, sizeof(dom_driver_t), DOM_NOTE_DRIVER, DOM_NOTE_NAME, \
		  { .abi = DOM_ABI, .kind = (knd), .bars = (regions), .name = nm, .id = { __VA_ARGS__ } } }

void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

#endif
