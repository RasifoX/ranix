/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* virtio-blk in a domain: the driver is drivers/block/vblk.c */
#include "disk_image.h"
#include <drivers/block/vblk.h>
#include "../drivers/block/vblk.c"

long dom_main(uint32_t op, uint64_t arg)
{
	static vblk_t drv;
	return disk_image_main(&drv, vblk_run, op, arg);
}
