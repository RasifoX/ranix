/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_MM_BOOTMEM_H
#define KERNEL_MM_BOOTMEM_H

#include <uapi/types.h>
#include <kernel/board.h>

/* Memory before the page allocator runs: the RAM the board reports, minus what
 * is in use. A table that has to exist before the allocator, or whose size
 * follows the RAM, is cut from it, so the image carries no table made for the
 * largest machine. setup_physical_memory gives what is left to the allocator;
 * from then on bootmem_alloc has nothing. One CPU, no lock. */

void  bootmem_add(uint64_t base, uint64_t size);       /* RAM; ranges may touch or overlap */
void  bootmem_reserve(uint64_t base, uint64_t size);   /* in use: never handed out */
/* Whole pages that the direct map already reaches, contiguous, from the top of
 * the RAM down: low memory stays for devices that need it. bootmem_alloc
 * zeroes them and gives their direct-map address, NULL when there is no room;
 * bootmem_take gives the physical address (0: no room) of pages as they are. */
void    *bootmem_alloc(uint64_t bytes);
uint64_t bootmem_take(uint64_t bytes);
uint64_t bootmem_left(void);                           /* bytes still free */

/* From the board's RAM to a running page allocator: what is in use taken out
 * (the kernel, the framebuffer, the initramfs, the boot loader's tables, the
 * 1 GB page pool, the persistent log), all RAM mapped, the page array placed. */
void setup_physical_memory(uint64_t fb_phys, uint64_t fb_size, board_config_t *cfg);

/* What an architecture may say, with defaults in kernel/mm/bootmem.c.
 * arch_bootmem_reach: physical memory the boot code's direct map covers, before
 * arch_map_high_memory (default: all of it). arch_bootmem_low: give back, with
 * bootmem_add, RAM below the kernel image that is safe to use on a machine with
 * ram bytes (default: none). */
uint64_t arch_bootmem_reach(void);
void     arch_bootmem_low(uint64_t ram);

#endif
