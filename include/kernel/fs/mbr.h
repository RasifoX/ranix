/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef MBR_H
#define MBR_H

#include <kernel/block.h>

/* Parse MBR of dev, register partitions as sda1, sda2, ... (nvme0n1p0 for a disk name ending in a digit) */
int mbr_probe(block_device_t *dev);

#endif
