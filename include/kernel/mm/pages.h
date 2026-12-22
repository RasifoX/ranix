/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_MM_PAGES_H
#define KERNEL_MM_PAGES_H

#include <uapi/types.h>

/* Memory in whole pages, for tables made once and sized by what is there: a
 * CPU, a device, the RAM. The buddy allocator hands out powers of two, and
 * kmalloc adds its header first: a table of 68 KB took 128 KB. Here the pages
 * past the end go back at once. The memory is zeroed, physically contiguous
 * and in the direct map (VIRT_TO_PHYS holds: a device may be given it). Free
 * it with the size it was taken with. */
void *pages_zalloc(size_t bytes);
void  pages_free(void *va, size_t bytes);

#endif
