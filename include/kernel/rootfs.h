/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* root= on the command line: the root file system from a disk (kernel/rootfs.c) */
#ifndef KERNEL_ROOTFS_H
#define KERNEL_ROOTFS_H

int  rootfs_wanted(void);   /* root= was given */
void rootfs_mount(void);    /* mount it on /, or stop the boot saying why */

#endif
