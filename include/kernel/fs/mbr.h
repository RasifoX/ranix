/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef MBR_H
#define MBR_H

#include <kernel/block.h>

/* Parse MBR of dev, register partitions as sata0p0, sata0p1, ... (vda1, vda2 for a Linux-named disk) */
int mbr_probe(block_device_t *dev);

#endif
