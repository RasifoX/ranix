/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Arm Generic Interrupt Controller, versions 3 and 4 (Arm IHI 0069): a distributor for
 * the shared interrupts, a redistributor for each CPU with the CPU's own, and the CPU
 * interface in system registers (asm/arch_gicv3.h). Every interrupt is in group 1. */
#include <drivers/irqchip/gic.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/smp.h>
#include <asm/arch_gicv3.h>

/* the distributor; GICR_* below: the same registers for a CPU's own interrupts, at the
 * same offsets in the redistributor's second page */
#define GICD_CTLR        0x0000
#define   CTLR_GROUP1    (1u << 1)
#define   CTLR_AFFINITY  (1u << 4)       /* CPUs by affinity, not by an 8-bit list */
#define   CTLR_BUSY      (1u << 31)      /* a write has not taken effect yet */
#define GICD_TYPER       0x0004
#define GIC_IGROUPR      0x0080
#define GIC_ISENABLER    0x0100
#define GIC_ICENABLER    0x0180
#define GIC_ICPENDR      0x0280
#define GIC_IPRIORITYR   0x0400
#define GIC_ICFGR        0x0C00
#define GICD_IROUTER     0x6000

#define GICR_CTLR        0x0000
#define   RCTLR_BUSY     (1u << 3)
#define GICR_TYPER       0x0008
#define   RTYPER_VLPIS   (1u << 1)       /* version 4: two more pages */
#define   RTYPER_LAST    (1u << 4)       /* of its range */
#define GICR_WAKER       0x0014
#define   WAKER_SLEEP    (1u << 1)
#define   WAKER_ASLEEP   (1u << 2)
#define GICR_PAGE        0x10000

#define PRIORITIES       0xA0A0A0A0u     /* four at once: all alike */
#define SPURIOUS         1020            /* from here on: not an interrupt */
#define REGIONS          8

static uintptr_t dist;
static struct { uintptr_t va; uint64_t size; } region[REGIONS];     /* of redistributors */
static uint32_t nregions, stride;
static uintptr_t redist[MAX_CPUS];
static uint32_t private_on = 1;          /* a CPU's own interrupts that are in use: the IPI */

static void settle(uintptr_t ctlr, uint32_t busy)
{
	for (int i = 0; i < 1000000 && (reg_read32(ctlr) & busy); i++) arch_yield();
}

/* This CPU's redistributor: the one that has its affinity */
static uintptr_t find_redist(void)
{
	uint64_t a = arch_cpu_affinity_self();
	uint32_t me = (uint32_t)(a >> 32) << 24 | (uint32_t)(a & 0xFFFFFF);
	for (uint32_t r = 0; r < nregions; r++) {
		uint64_t step;
		for (uint64_t off = 0; off + 2 * GICR_PAGE <= region[r].size; off += step) {
			uint64_t type = reg_read64(region[r].va + off + GICR_TYPER);
			if (type >> 32 == me) return region[r].va + off;
			if (type & RTYPER_LAST) break;
			step = stride ? stride : (type & RTYPER_VLPIS ? 4 : 2) * GICR_PAGE;
		}
	}
	return 0;
}

static void v3_cpu_init(void)
{
	int cpu = (int)arch_get_cpu_ctx()->cpu_id;
	uintptr_t rd = find_redist(), own = rd + GICR_PAGE;
	if (!rd || gic_cpu_enable() != 0) {
		kprintf(KERN_ERR "irq: cpu %d gets no interrupts: %s\n", cpu, rd ? "no access to its GIC registers" : "no redistributor");
		return;
	}
	redist[cpu] = rd;
	reg_write32(rd + GICR_WAKER, reg_read32(rd + GICR_WAKER) & ~WAKER_SLEEP);
	settle(rd + GICR_WAKER, WAKER_ASLEEP);
	reg_write32(own + GIC_IGROUPR, ~0u);
	reg_write32(own + GIC_ICENABLER, ~0u);
	reg_write32(own + GIC_ICPENDR, ~0u);
	for (int i = 0; i < 32; i += 4) reg_write32(own + GIC_IPRIORITYR + i, PRIORITIES);
	settle(rd + GICR_CTLR, RCTLR_BUSY);
	reg_write32(own + GIC_ISENABLER, __atomic_load_n(&private_on, __ATOMIC_RELAXED));
}

/* A CPU's own interrupts are enabled on this CPU, and on others as they start. */
static void v3_enable(uint32_t irq)
{
	uintptr_t at = dist;
	if (irq < 32) {
		__atomic_fetch_or(&private_on, 1u << irq, __ATOMIC_RELAXED);
		at = redist[arch_get_cpu_ctx()->cpu_id] + GICR_PAGE;
	}
	reg_write32(at + GIC_ISENABLER + irq / 32 * 4, 1u << irq % 32);
}

static void v3_mask(uint32_t irq)
{
	uintptr_t at = irq < 32 ? redist[arch_get_cpu_ctx()->cpu_id] + GICR_PAGE : dist;
	reg_write32(at + GIC_ICENABLER + irq / 32 * 4, 1u << irq % 32);
}

/* Two bits for each interrupt, the upper one says edge */
static void v3_set_edge(uint32_t irq, int edge)
{
	uintptr_t at = dist + GIC_ICFGR + irq / 16 * 4;
	uint32_t bit = 2u << (irq % 16 * 2);
	if (irq < 32) return;
	reg_write32(at, edge ? reg_read32(at) | bit : reg_read32(at) & ~bit);
}

static void v3_ipi(int cpu_id) { gic_cpu_send(arch_cpu_affinity(cpu_id), 0); }

static void v3_dispatch(void)
{
	uint32_t irq = gic_cpu_ack();
	if (irq >= SPURIOUS) return;
	irq_handle(irq);
	gic_cpu_end(irq);
}

static const gic_ops_t v3 = {
	.enable = v3_enable, .mask = v3_mask, .set_edge = v3_set_edge,
	.ipi = v3_ipi, .cpu_init = v3_cpu_init, .dispatch = v3_dispatch,
};

/* The shared interrupts off, in group 1 and all for this CPU */
static uint32_t dist_init(void)
{
	uint32_t lines = ((reg_read32(dist + GICD_TYPER) & 31) + 1) * 32;
	if (lines > SPURIOUS) lines = SPURIOUS;
	reg_write32(dist + GICD_CTLR, 0);
	settle(dist + GICD_CTLR, CTLR_BUSY);
	for (uint32_t i = 32; i < lines; i += 32) {
		reg_write32(dist + GIC_IGROUPR + i / 8, ~0u);
		reg_write32(dist + GIC_ICENABLER + i / 8, ~0u);
		reg_write32(dist + GIC_ICPENDR + i / 8, ~0u);
	}
	for (uint32_t i = 32; i < lines; i += 4) reg_write32(dist + GIC_IPRIORITYR + i, PRIORITIES);
	settle(dist + GICD_CTLR, CTLR_BUSY);
	reg_write32(dist + GICD_CTLR, CTLR_AFFINITY);      /* first, by itself: it changes what the rest means */
	settle(dist + GICD_CTLR, CTLR_BUSY);
	for (uint32_t i = 32; i < lines; i++) reg_write64(dist + GICD_IROUTER + i * 8, arch_cpu_affinity_self());
	reg_write32(dist + GICD_CTLR, CTLR_AFFINITY | CTLR_GROUP1);
	settle(dist + GICD_CTLR, CTLR_BUSY);
	return lines;
}

int gicv3_init(void)
{
	const uint32_t flags = VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE;
	uint64_t pa, size;
	uint32_t len;
	int node = fdt_find_compatible(-1, "arm,gic-v3");
	if (node < 0 || fdt_reg(node, 0, &pa, &size) != 0) return -1;
	dist = (uintptr_t)ioremap(pa, size, flags);
	uint32_t n = fdt_u32(node, "#redistributor-regions", 1);
	for (uint32_t i = 0; i < n && nregions < REGIONS && fdt_reg(node, 1 + i, &pa, &size) == 0; i++) {
		region[nregions].size = size;
		if ((region[nregions].va = (uintptr_t)ioremap(pa, size, flags))) nregions++;
	}
	const void *s = fdt_prop(node, "redistributor-stride", &len);
	stride = s && (len == 4 || len == 8) ? (uint32_t)fdt_cells(s, len / 4) : 0;
	if (!dist || !nregions) {
		kprintf(KERN_ERR "irq: gic v3: the device tree's addresses do not work\n");
		return -1;
	}
	exceptions_init();
	gic = &v3;
	uint32_t lines = dist_init();
	v3_cpu_init();
	kprintf(KERN_INFO "irq: gic v3, %u lines\n", lines);
	return 0;
}
