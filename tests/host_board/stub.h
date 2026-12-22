/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The few kernel interfaces the board code under test uses (kernel/fdt.c,
 * drivers/pci/setup.c), on the host's C library. */
#ifndef HOST_BOARD_STUB_H
#define HOST_BOARD_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define KERN_ERR
#define KERN_WARN
#define KERN_INFO
#define KERN_DEBUG
#define kprintf(...) ((void)snprintf((char[256]){ 0 }, 256, __VA_ARGS__))

#define PHYS_TO_VIRT(p) (p)
extern uint64_t boot_initrd_start, boot_initrd_size;

#endif
