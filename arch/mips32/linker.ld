/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32: the kernel runs in kseg0 (cached, unmapped), linked 1 MB above the
 * start of RAM, past the exception vectors and what loaders keep low. */
OUTPUT_ARCH(mips)
ENTRY(_start)

VIRT_OFFSET = 0x80000000;

SECTIONS {
    . = 0x80100000;

    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }
    .rodata : { *(.rodata .rodata.*) }

    . = ALIGN(4);
    __ex_table : {
        __start___ex_table = .;
        *(.__ex_table)
        __stop___ex_table = .;
    }

    .data : { *(.data .data.*) *(.sdata .sdata.*) *(.data.boot) }

    . = ALIGN(16);
    __bss_start = .;
    .bss (NOLOAD) : {
        *(.bss.boot)
        *(.sbss .sbss.*) *(.scommon)
        *(.bss .bss.*) *(COMMON)
    }
    . = ALIGN(16);
    __bss_end = .;

    __kernel_phys_end = __bss_end - VIRT_OFFSET;

    /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.gnu.attributes) }
}
