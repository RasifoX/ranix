/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The device mapper (drivers/block/dm.c): disks made of ranges of other disks,
 * which dmsetup, LVM, udev and multipathd set up through /dev/mapper/control. */
#ifndef KERNEL_DM_H
#define KERNEL_DM_H

#define DM_MAJOR 252   /* of the mapped disks: from the range left to be given out (devices.txt) */

void dm_init(void);

#endif
