/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_BOOTINFO_H
#define ASM_BOOTINFO_H

#include <uapi/types.h>
#include <kernel/fb.h>

/* What started the kernel, and what it told: a multiboot2 loader such as GRUB
 * (multiboot2.c), or a virtual machine monitor through the PVH entry (pvh.c).
 * Both fill the same few facts; the rest of the kernel asks here and does not
 * know which it was. */

/* boot.S: the physical address of what came, 0 for the other one. Not to be read
 * there: the identity map of the start ends at 1 GB, and a loader puts it higher. */
extern uint64_t _mb2_info;
extern uint64_t _pvh_info;

void multiboot2_parse(uint64_t ptr, uint64_t *mem_size);
void pvh_parse(uint64_t info, uint64_t *mem_size);

/* one range of usable RAM; *top follows the highest end */
void boot_ram_add(uint64_t addr, uint64_t len, uint64_t *top);
void boot_ram_foreach(void (*cb)(uint64_t, uint64_t, void *), void *ud);
/* one entry of the firmware's map, of any type (E820's numbers) */
void boot_map_add(uint64_t base, uint64_t len, uint32_t type);
/* the ACPI root pointer, len bytes of it readable (0: nobody told) */
void     boot_rsdp_set(uint64_t phys, uint32_t len);
uint64_t mb2_get_rsdp(void);
uint32_t mb2_get_rsdp_len(void);
/* what must stay as it is for the whole run (the loader's information) */
void boot_reserved_get(uint64_t *base, uint32_t *size);
void boot_reserved_set(uint64_t base, uint32_t size);
int  mb2_get_fb(fb_info_t *out);

#endif
