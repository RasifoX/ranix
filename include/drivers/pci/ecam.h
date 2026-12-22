/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_PCI_ECAM_H
#define DRIVERS_PCI_ECAM_H

/* The device tree's PCI host bridge, ready for drivers: buses numbered, BARs and
 * bridges set, ports and interrupt lines reachable. -1 when there is none. */
int pci_ecam_init(void);

#endif
