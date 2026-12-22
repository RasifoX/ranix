/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef IRQCHIP_H
#define IRQCHIP_H
#include <uapi/types.h>

void irqchip_init(uint64_t dist_base, uint64_t cpu_base);
void irqchip_enable_irq(uint32_t irq);
void irqchip_mask_unhandled(uint32_t irq);        /* kernel/irq.c: nobody handles irq, or nobody any more */
void irqchip_set_edge(uint32_t irq, int edge);    /* before it is enabled: a pulse, or a level that stays */
/* An interrupt as a device tree writes it for this controller (cells big-endian
 * words): kernel/irq.c's number for it, its trigger set; -1: not one of its */
int  irqchip_dt_irq(const void *spec, uint32_t cells);
void irqchip_secondary_init(uint64_t cpu_base);   /* GIC CPU interface of a secondary CPU */
void irqchip_ipi(int cpu_id);                     /* interrupt 0 on that CPU */

#endif
