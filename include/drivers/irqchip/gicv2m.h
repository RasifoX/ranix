/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef GICV2M_H
#define GICV2M_H

/* The device tree's MSI frame, if there is one: pci_msi_attach (kernel/irq.h)
 * then has interrupts to give. */
void gicv2m_init(void);

#endif
