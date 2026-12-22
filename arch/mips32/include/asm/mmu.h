/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_MMU_H
#define ASM_MMU_H

#include <uapi/types.h>

/* kseg0: the first 512 MB of physical memory, cached, unmapped (no TLB). The
 * kernel and its direct map live there; kseg1 is the same, uncached, for MMIO.
 * User space is kuseg (0..2 GB), through the TLB the kernel refills. */
#define VIRT_OFFSET     0x80000000UL
#define PHYS_TO_VIRT(p) ((uint64_t)(p) + VIRT_OFFSET)
#define VIRT_TO_PHYS(v) ((uint64_t)(v) - VIRT_OFFSET)
#define MMIO_TO_VIRT(p) ((uint64_t)(p) + 0xA0000000UL)
#define ARCH_DIRECT_MAP_MAX   0x20000000UL   /* kseg0 reaches 512 MB */

#define ARCH_USER_CODE_BASE   0x400000UL
#define ARCH_USER_STACK_TOP   0x7FFF0000UL
#define ARCH_USER_STACK_PAGES 64
#define ARCH_VVAR_BASE        0x7FFF8000UL   /* the vDSO and its page below it, above the stack */
#define ARCH_USER_MMAP_BASE   0x40000000UL
#define ARCH_USER_MMAP_END    0x7E000000UL   /* kernel-chosen maps end here: 32 MB under the stack top for it to grow */
#define ARCH_USER_VA_END      0x80000000UL   /* kuseg */

/* EntryLo bits (R4K TLB): PFN << 6 | cache attribute << 3 | D | V | G */
#define PTE_G        (1UL << 0)
#define PTE_V        (1UL << 1)
#define PTE_D        (1UL << 2)    /* dirty = writable */
#define PTE_C_UNC    (2UL << 3)
#define PTE_C_CACHED (3UL << 3)
#define PTE_SW_USER  (1UL << 30)   /* software bits above the PFN field */
#define PTE_SW_NOFREE (1UL << 31)

#endif
