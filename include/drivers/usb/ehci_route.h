/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_USB_EHCI_ROUTE_H
#define DRIVERS_USB_EHCI_ROUTE_H

/* every EHCI controller: from the BIOS, reset, ports to the companions */
void ehci_route_init(void);

#endif
