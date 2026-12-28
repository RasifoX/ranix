/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* A domain image (domain/): code to run, constants to read, data to write, each
 * on pages of its own so each has exactly those rights. The kernel's loader
 * maps it at these addresses (ARCH_USER_CODE_BASE). */
ENTRY(dom_start)
PHDRS
{
	text   PT_LOAD FLAGS(5);
	rodata PT_LOAD FLAGS(4);
	data   PT_LOAD FLAGS(6);
	note   PT_NOTE FLAGS(4);
}
SECTIONS
{
	. = 0x400000;
	.text   : { *(.text.start) *(.text .text.*) } :text
	. = ALIGN(0x1000);
	.note   : { KEEP(*(.note.ranix)) } :rodata :note
	.rodata : { *(.rodata .rodata.*) } :rodata
	. = ALIGN(0x1000);
	.data   : { *(.data .data.*) } :data
	.bss    : { *(.bss .bss.*) *(COMMON) } :data
	/DISCARD/ : { *(.comment) *(.note .note.gnu.*) *(.eh_frame .eh_frame_hdr) }
}
