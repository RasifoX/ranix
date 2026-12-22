/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef IRQCHIP_GIC_H
#define IRQCHIP_GIC_H

#include <uapi/types.h>

/* What irqchip.h's calls do depends on the GIC's version, which is known at boot.
 * gic400.c has version 2 and the calls themselves. */
typedef struct {
	void (*enable)(uint32_t irq);
	void (*mask)(uint32_t irq);
	void (*set_edge)(uint32_t irq, int edge);
	void (*ipi)(int cpu_id);
	void (*cpu_init)(void);           /* on the CPU itself */
	void (*dispatch)(void);
} gic_ops_t;

extern const gic_ops_t *gic;

int gicv3_init(void);                     /* the device tree's GICv3; -1: it has none */

#endif
