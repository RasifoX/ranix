/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The last code of the old kernel: copied to a page no segment lands on, run
 * from there with IRQs off. It moves every page of the new kernel to its
 * place, writes the data cache back and empties the instruction cache, and
 * jumps to the entry with a0..a3. No stack, no memory of its own but the plan.
 *
 * a0 = the plan (kseg0), words:
 *   0 pages   1 dcache size   2 dcache line   3 icache size   4 icache line
 *   5 entry   6..9 a0..a3 for the new kernel
 *   10..: pages x { destination (kseg0), source (kseg0) }, 4 KiB each */
	.set	noreorder
	.set	noat
	.text
	.globl	kexec_stub
	.globl	kexec_stub_end
kexec_stub:
	move	$t0, $a0
	lw	$t1, 0($t0)                 /* pages left */
	addiu	$t2, $t0, 40                /* the first pair */
1:	beqz	$t1, 3f
	nop
	lw	$t3, 0($t2)                 /* destination */
	lw	$t4, 4($t2)                 /* source */
	li	$t5, 1024                   /* words in a page */
2:	lw	$t6, 0($t4)
	sw	$t6, 0($t3)
	addiu	$t4, $t4, 4
	addiu	$t5, $t5, -1
	bnez	$t5, 2b
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, 8
	b	1b
	addiu	$t1, $t1, -1
3:	/* every data line written back and dropped, by index */
	lui	$t3, 0x8000
	lw	$t4, 4($t0)
	addu	$t4, $t3, $t4
	lw	$t5, 8($t0)
4:	cache	0x01, 0($t3)                /* Index_Writeback_Inv_D */
	addu	$t3, $t3, $t5
	sltu	$t6, $t3, $t4
	bnez	$t6, 4b
	nop
	sync
	/* every instruction line dropped */
	lui	$t3, 0x8000
	lw	$t4, 12($t0)
	addu	$t4, $t3, $t4
	lw	$t5, 16($t0)
5:	cache	0x00, 0($t3)                /* Index_Invalidate_I */
	addu	$t3, $t3, $t5
	sltu	$t6, $t3, $t4
	bnez	$t6, 5b
	nop
	sync
	lw	$t9, 20($t0)
	lw	$a0, 24($t0)
	lw	$a1, 28($t0)
	lw	$a2, 32($t0)
	lw	$a3, 36($t0)
	jr	$t9
	nop
kexec_stub_end:
