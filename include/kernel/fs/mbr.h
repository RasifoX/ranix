/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef MBR_H
#define MBR_H

#include <kernel/block.h>

/* Parse MBR of dev, register its partitions under Linux's names: sda1 to sda4 by table
 * slot, the logical ones from sda5 (nvme0n1p5 for a disk name ending in a digit) */
int mbr_probe(block_device_t *dev);

#endif
