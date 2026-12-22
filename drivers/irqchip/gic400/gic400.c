/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <drivers/irqchip/gic.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/board.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <asm/cpu.h>

static uint64_t gicd_base;
static uint64_t gicc_base;
static uint64_t local_irq_src0_addr;   /* BCM2711's per-core controller; 0: the board has none */

static uint32_t gicd(uint32_t off) { return reg_read32(gicd_base + off); }
static uint32_t gicc(uint32_t off) { return reg_read32(gicc_base + off); }
static void gicd_set(uint32_t off, uint32_t v) { reg_write32(gicd_base + off, v); }
static void gicc_set(uint32_t off, uint32_t v) { reg_write32(gicc_base + off, v); }

#define GIC_CPUS 8                     /* what version 2 has room for */
static uint8_t cpu_bit[GIC_CPUS];      /* each CPU's place in the lists of targets */

/* The first eight target registers are each CPU's own and say which one it is; a GIC
 * for a single CPU has zeros there. */
static uint8_t own_bit(void) {
    uint32_t v = gicd(0x800);
    return v & 0xFF ? (uint8_t)v : 1;
}

void irqchip_init(uint64_t dist_base, uint64_t cpu_base) {
    gicd_base = dist_base;
    gicc_base = cpu_base;
    uint64_t local = board_get_config()->local_base;
    local_irq_src0_addr = local ? local + 0x60 : 0;

    exceptions_init();

    gicd_set(0x000, 0);

    for (int i = 1; i < 4; i++)
        gicd_set(0x180 + i * 4, 0xFFFFFFFF);

    gicd_set(0x180, 0xFFFF0000);
    gicd_set(0x280, 0xFFFFFFFF);
    cpu_bit[0] = own_bit();

    for (int i = 0; i < 32; i++)
        gicd_set(0x400 + i * 4, 0xA0A0A0A0);

    for (int i = 8; i < 32; i++)
        gicd_set(0x800 + i * 4, 0x01010101u * cpu_bit[0]);

    gicd_set(0x000, 1);

    gicc_set(0x004, 0xF0);
    gicc_set(0x000, 1);

    kprintf(KERN_INFO "irq: gic v2\n");
}

static void v2_enable(uint32_t irq) {
    uint32_t reg = 0x400 + (irq / 4) * 4;
    uint32_t shift = (irq % 4) * 8;
    uint32_t val = gicd(reg);
    val &= ~(0xFF << shift);
    val |= (0x80 << shift);
    gicd_set(reg, val);
    gicd_set(0x100 + (irq / 32) * 4, 1u << (irq % 32));     /* zeros change nothing there */
}

static void v2_dispatch(void) {
    /* Try GIC first — covers PPIs (e.g. virtual timer on virt) and SPIs */
    uint32_t iar = gicc(0x00C);
    uint32_t irq = iar & 0x3FF;
    if (irq < 1020) {
        irq_handle(irq);
        gicc_set(0x010, iar);
        return;
    }

    /* BCM2711: per-core timer IRQs come via local controller, not GIC.
     * Each core has its own IRQ-source register (local_base + 0x60 + 4*core). */
    if (!local_irq_src0_addr) return;
    uint32_t cpu = arch_get_cpu_ctx()->cpu_id;
    uint32_t src = reg_read32(local_irq_src0_addr + 4 * cpu);
    if (src & (1 << 3))
        irq_handle(27);
}

static void v2_cpu_init(void) {
    gicc_set(0x004, 0xF0);  /* GICC_PMR */
    gicc_set(0x000, 1);     /* GICC_CTRL: enable */
    uint64_t cpu = arch_get_cpu_ctx()->cpu_id;
    if (cpu < GIC_CPUS) cpu_bit[cpu] = own_bit();
    /* Enable PPI 27 (virtual timer) and SGI 0 — banked per-CPU in ISENABLER0 */
    gicd_set(0x100, (1u << 27) | (1u << 0));
}

/* a level nobody lowers would interrupt forever */
static void v2_mask(uint32_t irq) {
    gicd_set(0x180 + (irq / 32) * 4, 1u << (irq % 32));
}

/* GICD_ICFGR: two bits for each interrupt, the upper one says edge. The first 32
 * are fixed in hardware or shared between the CPUs. */
static void v2_set_edge(uint32_t irq, int edge) {
    uint32_t reg = 0xC00 + (irq / 16) * 4, bit = 2u << (irq % 16 * 2);
    if (irq < 32) return;
    gicd_set(reg, edge ? gicd(reg) | bit : gicd(reg) & ~bit);
}

/* GICD_SGIR: interrupt 0 to the CPUs in the list */
static void v2_ipi(int cpu_id) {
    if (cpu_id >= 0 && cpu_id < GIC_CPUS) gicd_set(0xF00, (uint32_t)cpu_bit[cpu_id] << 16);
}

static const gic_ops_t v2 = {
    .enable = v2_enable, .mask = v2_mask, .set_edge = v2_set_edge,
    .ipi = v2_ipi, .cpu_init = v2_cpu_init, .dispatch = v2_dispatch,
};

/* ── whichever version the machine has ──────────────────── */

const gic_ops_t *gic = &v2;

void irqchip_enable_irq(uint32_t irq) { gic->enable(irq); }
void irqchip_mask_unhandled(uint32_t irq) { gic->mask(irq); }
void irqchip_set_edge(uint32_t irq, int edge) { gic->set_edge(irq, edge); }
void irqchip_ipi(int cpu_id) { gic->ipi(cpu_id); }
void irqchip_secondary_init(uint64_t cpu_base) { (void)cpu_base; gic->cpu_init(); }
void irq_dispatch(uint32_t hint) { (void)hint; gic->dispatch(); }

/* The GIC's binding: kind (0 shared, 1 private to a CPU), number within its
 * kind, then the trigger (1 and 2 edges, 4 and 8 levels) */
int irqchip_dt_irq(const void *spec, uint32_t cells) {
    if (cells < 3) return -1;
    uint32_t kind = (uint32_t)fdt_cells(spec, 1), n = (uint32_t)fdt_cells((const uint8_t *)spec + 4, 1);
    uint32_t trigger = (uint32_t)fdt_cells((const uint8_t *)spec + 8, 1);
    if (kind > 1 || n >= (kind ? 16 : 988)) return -1;
    uint32_t irq = n + (kind ? 16 : 32);
    gic->set_edge(irq, (trigger & 3) != 0);
    return (int)irq;
}
