/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_BLOCK_VBLK_H
#define DRIVERS_BLOCK_VBLK_H

#include <drivers/block/disk.h>

typedef struct {
	const disk_env_t  *env;
	uint32_t           asked;       /* the request the device has, 0: none */
	uint32_t           lies;        /* for a test: its answers are none */
	uint32_t           flushes;     /* it takes a flush */
	uint32_t           size;        /* of its queue, a power of two */
	uint16_t           given, seen;
	uint16_t           zero;        /* the queue's index, which is what its doorbell is told */
	volatile uint16_t *doorbell;
} vblk_t;

/* Reset the device and set it going. 0, or a negative errno. */
int vblk_start(vblk_t *v, const disk_env_t *env);
int vblk_ask(vblk_t *v, uint32_t seq);
int vblk_look(vblk_t *v, uint32_t seq);
long vblk_run(void *v, const disk_env_t *env, uint32_t op, uint64_t arg);

#endif
