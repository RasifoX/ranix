/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How an ioctl number is made (asm-generic/ioctl.h's encoding): direction in
 * bits 30-31, the argument's size in 16-29, the type letter in 8-15, the number
 * in 0-7. The direction is the program's: _IOR is what it reads. An arch that
 * numbers them otherwise maps its own first (arch_ioctl_cmd): drivers see these. */
#ifndef KERNEL_IOCTL_H
#define KERNEL_IOCTL_H

#define _IOC(dir, type, nr, size) \
	((uint32_t)(dir) << 30 | (uint32_t)(size) << 16 | (uint32_t)(type) << 8 | (uint32_t)(nr))
#define _IO(type, nr)         _IOC(0u, type, nr, 0)
#define _IOW(type, nr, arg)   _IOC(1u, type, nr, sizeof(arg))
#define _IOR(type, nr, arg)   _IOC(2u, type, nr, sizeof(arg))
#define _IOWR(type, nr, arg)  _IOC(3u, type, nr, sizeof(arg))

#endif
