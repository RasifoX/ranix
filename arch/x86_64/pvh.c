/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Direct boot, no boot loader: `qemu -kernel ranix.elf -initrd I -append "..."`,
 * Cloud Hypervisor, Firecracker and Xen. They find the entry in an ELF note
 * (boot.S) and pass a start info: command line, modules, memory map and the ACPI
 * root pointer (Xen's docs/misc/pvh and public/arch-x86/hvm/start_info.h). It
 * is read once, here, before the memory it lies in is given to the allocator. */
#include <asm/bootinfo.h>
#include <asm/mmu.h>
#include <kernel/cmdline.h>
#include <kernel/init.h>
#include <kernel/kprintf.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/lib/string.h>

#define PVH_CMDLINE_MAX 65536

static const uint8_t *at(uint64_t phys) { return (const uint8_t *)PHYS_TO_VIRT(phys); }

void pvh_parse(uint64_t info, uint64_t *mem_size)
{
	fw_pvh_t p;
	if (!fw_pvh_info(at(info), &p)) {
		kprintf(KERN_ERR "boot: no PVH start info at 0x%llx\n", (unsigned long long)info);
		return;
	}
	if (p.cmdline && fw_mb2_string_ok(at(p.cmdline), PVH_CMDLINE_MAX)) {
		cmdline_init((const char *)at(p.cmdline));
		klog_setup();      /* "quiet" from the very first line, as on Linux */
	}
	uint64_t top = 0;
	for (uint32_t i = 0; i < p.nmap; i++) {
		struct { uint64_t addr, size; uint32_t type, zero; } e;
		memcpy(&e, at(p.map + (uint64_t)i * sizeof e), sizeof e);
		boot_map_add(e.addr, e.size, e.type);
		if (e.type == 1) boot_ram_add(e.addr, e.size, &top);
	}
	if (top) *mem_size = top;
	else kprintf(KERN_WARN "boot: no memory map from the monitor, %llu MB assumed\n", (unsigned long long)(*mem_size >> 20));
	if (p.nmod) {                 /* the first module is the initramfs */
		uint64_t m[2];        /* address, size */
		memcpy(m, at(p.mod), sizeof m);
		if (m[0] && m[0] + m[1] >= m[0]) {
			boot_initrd_start = m[0];
			boot_initrd_size  = m[1];
		}
	}
	smbios_read(0, 0);
	if (p.rsdp) {
		boot_rsdp_set(p.rsdp, 36);
		boot_reserved_set(p.rsdp, 36);
	}
}
