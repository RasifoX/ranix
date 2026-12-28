/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_BLOCK_NVME_H
#define DRIVERS_BLOCK_NVME_H

#include <kernel/block.h>

/* A disk that nvme.c drives, for another that would (drivers/block/disk.c) */
typedef struct {
	int               where;        /* the PCI function, bus << 8 | dev << 3 | fn */
	uint32_t          unit;         /* the namespace's id */
	uint32_t          shift;        /* log2 of its blocks' bytes */
	uint32_t          max_bytes;    /* in one request */
	uint64_t          regs_phys;
	volatile uint8_t *regs;         /* NVMEQ_REGS_LEN of them; they stay mapped */
} nvme_disk_t;

/* 0, or -1: it is none of its, or not alone behind its controller, which starts again for all of them */
int  nvme_pci_disk(const block_device_t *dev, nvme_disk_t *out);
/* Give it up. Under the device's lock: nothing is under way. */
void nvme_pci_release(block_device_t *dev);

#endif
