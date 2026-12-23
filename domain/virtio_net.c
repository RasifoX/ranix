/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* virtio-net in a domain: the driver is drivers/net/vnet.c, the one the kernel
 * is built with too; here is only what hands it its grants. */
#include "rt.h"
#include <asm/domain.h>
#include <drivers/net/vnet.h>
#include "../drivers/net/vnet.c"

static vnet_t    drv;
static nic_env_t env;

static long dma_on(void *cookie) { (void)cookie; return arch_dom_syscall(DOM_SYS_DMA_ON, 0, 0); }

static long start(const dom_boot_t *b)
{
	const dom_grant_t *ring = dom_grant(b, NIC_TAG_RING), *pool = dom_grant(b, NIC_TAG_POOL), *mem = dom_grant(b, NIC_TAG_MEM);
	if (b->abi != DOM_ABI || !ring || !pool || !mem) return -EINVAL;
	env.ring = (nic_ring_t *)(uintptr_t)ring->va;
	env.ntx = env.ring->ntx;
	env.nrx = env.ring->nrx;
	env.notify_mul = env.ring->notify_mul;
	env.pool = (uint8_t *)(uintptr_t)pool->va;
	env.pool_bus = pool->bus;
	env.mem = (uint8_t *)(uintptr_t)mem->va;
	env.mem_bus = mem->bus;
	env.mem_len = (uint32_t)mem->len;
	env.dma_on = dma_on;
	for (uint32_t i = 0; i < NIC_REGS; i++) {
		const dom_grant_t *g = dom_grant(b, NIC_TAG_REG + i);
		if (!g) return -EINVAL;
		env.reg[i] = (volatile uint8_t *)(uintptr_t)g->va;
		env.reg_len[i] = (uint32_t)g->len;
	}
	return vnet_start(&drv, &env);
}

long dom_main(uint32_t op, uint64_t arg)
{
	switch (op) {
	case DOM_OP_INIT: return start((const dom_boot_t *)(uintptr_t)arg);
	case NIC_OP_RUN:  return vnet_run(&drv, (uint32_t)arg);
	case DOM_OP_LIE:  return vnet_lie(&drv, (uint32_t)arg);
	}
	return -ENOSYS;
}
