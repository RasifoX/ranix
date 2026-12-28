/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* NVMe in a domain: the driver is drivers/block/nvmeq.c */
#include "disk_image.h"
#include <drivers/block/nvmeq.h>
#include "../drivers/block/nvmeq.c"

long dom_main(uint32_t op, uint64_t arg)
{
	static nvmeq_t drv;
	return disk_image_main(&drv, nvmeq_run, op, arg);
}
