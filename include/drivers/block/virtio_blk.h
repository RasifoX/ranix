/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_BLOCK_VIRTIO_BLK_H
#define DRIVERS_BLOCK_VIRTIO_BLK_H

#include <kernel/block.h>

/* The PCI function of a disk that virtio_blk.c drives, bus << 8 | dev << 3 | fn, or -1: it is none of its */
int  virtio_blk_pci_where(const block_device_t *dev);
/* Give it up for another driver (drivers/block/disk.c). Under the device's lock: nothing is under way. */
void virtio_blk_pci_release(block_device_t *dev);


#endif
