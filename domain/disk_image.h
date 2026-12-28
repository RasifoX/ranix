/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DOMAIN_DISK_IMAGE_H
#define DOMAIN_DISK_IMAGE_H

/* A disk driver in a domain: the driver is the source the kernel is built with
 * too, here is only what hands it its grants (drivers/block/disk.h). */
#include "rt.h"
#include <asm/domain.h>
#include <kernel/errno.h>
#include <drivers/block/disk.h>

static long disk_dma_on(void *cookie) { (void)cookie; return arch_dom_syscall(DOM_SYS_DMA_ON, 0, 0); }

/* dom_main of a driver that keeps its state in drv */
static inline long disk_image_main(void *drv, disk_driver_t *run, uint32_t op, uint64_t arg)
{
	static disk_env_t env;
	if (op == DOM_OP_INIT) {
		const dom_boot_t *b = (const dom_boot_t *)(uintptr_t)arg;
		const dom_grant_t *ask = dom_grant(b, DISK_TAG_ASK), *mem = dom_grant(b, DISK_TAG_MEM);
		if (b->abi != DOM_ABI || !ask || !mem) return -EINVAL;
		env.ask = (const volatile disk_ask_t *)(uintptr_t)ask->va;
		env.notify_mul = env.ask->notify_mul;
		env.pool_bus = env.ask->pool_bus;
		env.pool_len = env.ask->pool_len;
		env.mem = (uint8_t *)(uintptr_t)mem->va;
		env.mem_bus = mem->bus;
		env.mem_len = (uint32_t)mem->len;
		env.dma_on = disk_dma_on;
		for (uint32_t i = 0; i < DISK_REGS; i++) {
			const dom_grant_t *g = dom_grant(b, DISK_TAG_REG + i);
			env.reg[i] = g ? (volatile uint8_t *)(uintptr_t)g->va : NULL;
			env.reg_len[i] = g ? (uint32_t)g->len : 0;
		}
	}
	return run(drv, &env, op, arg);
}

#endif
