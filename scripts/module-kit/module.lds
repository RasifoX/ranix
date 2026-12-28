/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* One section of each kind, so that the offset in a panic is the one nm shows.
 * What is not named here keeps its own section, and the loader looks at it. */
SECTIONS
{
	.text 0 : { *(.text .text.*) }
	.rodata 0 : { *(.rodata .rodata.*) }
	.ranix_module 0 : { *(.ranix_module) }
	.data 0 : { *(.data .data.*) }
	.bss 0 : { *(.bss) *(COMMON) }
	/DISCARD/ : { *(.comment) *(.note.*) *(.eh_frame) *(.llvm_addrsig) }
}
