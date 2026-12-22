/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_PCI_SETUP_H
#define DRIVERS_PCI_SETUP_H

#include <uapi/types.h>

/* The addresses a host bridge forwards, as PCI sees them, still free: [next, end). */
typedef struct { uint64_t next, end; } pci_window_t;

enum {
	PCI_WIN_IO,          /* ports */
	PCI_WIN_MEM,         /* below 4 GB: what every BAR and bridge can take */
	PCI_WIN_MEM64,       /* anywhere: 64-bit prefetchable BARs */
	PCI_NWIN
};

/* Number the buses below bus first and give every BAR and bridge its addresses,
 * from the windows. Returns the highest bus number given. For a machine whose
 * firmware left that to the kernel; before anything else looks at a device. */
int pci_setup_buses(uint8_t first, uint8_t last, pci_window_t win[PCI_NWIN]);

#endif
