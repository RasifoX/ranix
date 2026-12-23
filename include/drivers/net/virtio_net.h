/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_NET_VIRTIO_NET_H
#define DRIVERS_NET_VIRTIO_NET_H

#include <kernel/net/net.h>

/* The built-in driver's PCI devices, for the driver that can take one over
 * (drivers/net/nic.c) */
int  virtio_net_pci_owns(const netdev_t *dev);
void virtio_net_pci_release(netdev_t *dev);

#endif
