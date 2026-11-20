/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 entry: the loader (QEMU -kernel/YAMON, CFE, a serial loader) jumps
 * here in kseg0 with interrupts off and a0..a3 its arguments. Clear .bss, take
 * the boot stack, keep the loader's arguments and enter kernel_main. */
	.set	noreorder
	.section .text.boot, "ax"
	.globl	_start
_start:
	mtc0	$zero, $12               /* Status: kernel, interrupts off, BEV clear */
	sll	$0, $0, 3
	la	$t0, __bss_start
	la	$t1, __bss_end
1:	beq	$t0, $t1, 2f
	nop
	sw	$zero, 0($t0)
	b	1b
	addiu	$t0, $t0, 4
2:	la	$sp, boot_stack_top
	addiu	$sp, $sp, -16
	la	$t0, mips_boot_args
	sw	$a0, 0($t0)
	sw	$a1, 4($t0)
	sw	$a2, 8($t0)
	sw	$a3, 12($t0)
	la	$t9, kernel_main
	jalr	$t9
	nop
3:	b	3b
	nop

	.section .bss
	.balign	16
	.space	16384
	.globl	boot_stack_top
boot_stack_top:
	.globl	mips_boot_args
mips_boot_args:
	.space	16
