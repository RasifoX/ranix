/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

PHYS_BASE   = 0x100000;
VIRT_BASE   = 0xFFFFFFFF80100000;
VIRT_OFFSET = 0xFFFFFFFF80000000;

SECTIONS
{
    . = PHYS_BASE;
    __kernel_phys_start = .;   /* /proc/iomem Kernel code, rodata, data, bss */

    .multiboot2 : {
        KEEP(*(.multiboot2))
    }

    /* the PVH entry (boot.S), found through a PT_NOTE program header */
    .note.pvh : {
        KEEP(*(.note.pvh))
    }

    .text.boot : {
        *(.text.boot)
    }

    /* AP trampoline — kept in low physical memory so APs can jump to it */
    .trampoline : {
        KEEP(*(.trampoline))
    }

    .data.boot : {
        . = ALIGN(8);
        *(.data.boot)
    }

    .bss.boot (NOLOAD) : {
        . = ALIGN(4096);
        __bss_boot_start = .;
        *(.bss.boot)
        . = ALIGN(4096);
        __bss_boot_end = .;
    }

    . = ALIGN(16);
    __kernel_phys_end_boot = .;

    . = VIRT_BASE + (__kernel_phys_end_boot - PHYS_BASE);

    .text : AT(ADDR(.text) - VIRT_OFFSET) {
        *(.text*)
    }

    __kernel_rodata_phys = ADDR(.rodata) - VIRT_OFFSET;
    .rodata : AT(ADDR(.rodata) - VIRT_OFFSET) {
        *(.rodata*)
        . = ALIGN(8);
        __start_ranix_export = .;      /* kernel/export.h */
        KEEP(*(.ranix_export))
        __stop_ranix_export = .;
    }
    __kernel_rodata_phys_end = . - VIRT_OFFSET;

    . = ALIGN(8);
    __ex_table : AT(ADDR(__ex_table) - VIRT_OFFSET) {
        __start___ex_table = .;
        KEEP(*(.__ex_table))
        __stop___ex_table = .;
    }

    .data : AT(ADDR(.data) - VIRT_OFFSET) {
        *(.data*)
    }

    . = ALIGN(4096);
    __bss_start = .;
    /* The stack stays inside the section: GRUB places modules right after the
     * last PT_LOAD byte, so anything past it lands on the initramfs. */
    .bss (NOLOAD) : {
        /* the boot CPU's per-CPU data (kernel/percpu.h): page aligned, as
         * the other CPUs' copies are */
        __percpu_start = .;
        *(.bss.percpu)
        __percpu_end = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
        . = ALIGN(16);
        . += 16384;
        __stack_top = .;
    }

    __kernel_bss_phys = __bss_start - VIRT_OFFSET;
    __kernel_phys_end = __stack_top - VIRT_OFFSET;
}
