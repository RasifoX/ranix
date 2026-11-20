/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 exception entry and exit, and the TLB refill handler.
 *
 * Vectors (Status.BEV = 0): the refill handler and a jump to mips_trap_entry
 * are copied to 0x80000000 and 0x80000180 at boot (mips_vectors_install); the
 * BMIPS4350 has no EBase, so the fixed addresses serve every core.
 *
 * The trap frame is an arch_context_t on the kernel stack. A task switch
 * happens on the way out, as on the other archs: the frame the scheduler hands
 * back is the one restored. */
#include <asm/cp0.h>

	.set	noreorder
	.set	noat
	.text

#define TF_SIZE 168
#define R(n)    ((n) * 4)

/* ── TLB refill (copied to 0x80000000; at most 32 words) ──────────────────
 * Two-level table: mips_pgd_current[va >> 21] is a page of 512 64-bit PTEs
 * (an empty one where nothing is mapped). Each PTE's high word (offset 0,
 * big-endian) is the EntryLo the TLB takes, its low word Ranix's software
 * bits with bit 0 = present. An entry not present loads as EntryLo 0
 * (invalid): the access then faults to C. $at is the only spare register, so
 * it is parked in a word of its own. */
	.globl	mips_tlb_refill
	.globl	mips_tlb_refill_end
mips_tlb_refill:
	lui	$k1, %hi(mips_pgd_current)
	lw	$k1, %lo(mips_pgd_current)($k1)
	mfc0	$k0, $8
	srl	$k0, $k0, 21
	sll	$k0, $k0, 2
	addu	$k1, $k1, $k0
	lw	$k1, 0($k1)              /* the 2 MB slot's PTE page */
	mfc0	$k0, $8
	srl	$k0, $k0, 9
	andi	$k0, $k0, 0xff0          /* the even page of the pair, 16 bytes */
	addu	$k1, $k1, $k0
	lui	$k0, %hi(mips_refill_at)
	sw	$1, %lo(mips_refill_at)($k0)
	lw	$1, 4($k1)
	andi	$1, $1, 1
	subu	$1, $0, $1               /* present ? ~0 : 0 */
	lw	$k0, 0($k1)
	and	$k0, $k0, $1
	mtc0	$k0, $2                  /* EntryLo0 */
	lw	$1, 12($k1)
	andi	$1, $1, 1
	subu	$1, $0, $1
	lw	$k0, 8($k1)
	and	$k0, $k0, $1
	mtc0	$k0, $3                  /* EntryLo1 */
	lui	$k0, %hi(mips_refill_at)
	lw	$1, %lo(mips_refill_at)($k0)
	sll	$0, $0, 3                /* ehb */
	tlbwr
	eret
mips_tlb_refill_end:

/* ── general exception vector (copied to 0x80000180) ─────────────────── */
	.globl	mips_gen_vector
	.globl	mips_gen_vector_end
mips_gen_vector:
	lui	$k0, %hi(mips_trap_entry)
	addiu	$k0, $k0, %lo(mips_trap_entry)
	jr	$k0
	nop
mips_gen_vector_end:

/* ── trap entry ─────────────────────────────────────────────────────── */
	.globl	mips_trap_entry
mips_trap_entry:
	move	$k1, $sp
	mfc0	$k0, $12
	andi	$k0, $k0, ST_KSU_U
	beqz	$k0, 1f                  /* from the kernel: stay on this stack */
	nop
	lui	$k0, %hi(mips_kstack_slot)      /* &cpu_context.kstack_top: the scheduler */
	lw	$k0, %lo(mips_kstack_slot)($k0) /* sets it at every switch */
	lw	$sp, 0($k0)
1:	addiu	$sp, $sp, -TF_SIZE
	sw	$k1, R(29)($sp)
	sw	$0,  R(0)($sp)
	sw	$1,  R(1)($sp)
	sw	$2,  R(2)($sp)
	sw	$3,  R(3)($sp)
	sw	$4,  R(4)($sp)
	sw	$5,  R(5)($sp)
	sw	$6,  R(6)($sp)
	sw	$7,  R(7)($sp)
	sw	$8,  R(8)($sp)
	sw	$9,  R(9)($sp)
	sw	$10, R(10)($sp)
	sw	$11, R(11)($sp)
	sw	$12, R(12)($sp)
	sw	$13, R(13)($sp)
	sw	$14, R(14)($sp)
	sw	$15, R(15)($sp)
	sw	$16, R(16)($sp)
	sw	$17, R(17)($sp)
	sw	$18, R(18)($sp)
	sw	$19, R(19)($sp)
	sw	$20, R(20)($sp)
	sw	$21, R(21)($sp)
	sw	$22, R(22)($sp)
	sw	$23, R(23)($sp)
	sw	$24, R(24)($sp)
	sw	$25, R(25)($sp)
	sw	$28, R(28)($sp)
	sw	$30, R(30)($sp)
	sw	$31, R(31)($sp)
	mfhi	$k0
	sw	$k0, 128($sp)
	mflo	$k0
	sw	$k0, 132($sp)
	mfc0	$k0, $14
	sw	$k0, 136($sp)
	mfc0	$k0, $12
	sw	$k0, 140($sp)
	mfc0	$k0, $13
	sw	$k0, 144($sp)
	mfc0	$k0, $8
	sw	$k0, 148($sp)
	/* leave exception level: kernel mode, interrupts off */
	mfc0	$k0, $12
	li	$k1, ~(ST_EXL | ST_ERL | ST_KSU_U | ST_IE)
	and	$k0, $k0, $k1
	mtc0	$k0, $12
	sll	$0, $0, 3                /* ehb */

	move	$a0, $sp
	addiu	$sp, $sp, -16            /* o32: the callee's argument save area */
	jal	mips_trap
	nop
	addiu	$sp, $sp, 16
	li	$t0, 2
	beq	$v0, $t0, mips_trap_restore   /* a kernel path interrupted: back as it was */
	nop
	beqz	$v0, 2f
	nop
	/* switch task: the frame the scheduler picks becomes the stack */
	addiu	$sp, $sp, -16
	jal	schedule
	nop
	jal	vm_activate
	nop
	jal	sched_get_current_ctx
	nop
	move	$sp, $v0
	addiu	$sp, $sp, -16
	jal	sched_requeue_prev
	nop
	jal	sched_free_dying_kstack
	nop
	addiu	$sp, $sp, 16
2:	move	$a0, $sp
	addiu	$sp, $sp, -16
	jal	mips_trap_exit           /* signals; returns the frame to restore */
	nop
	move	$sp, $v0

	.globl	mips_trap_restore
mips_trap_restore:
	/* interrupts off before EPC is loaded: C on the way out (signal
	 * delivery) may have turned them on, and an interrupt taken between
	 * loading EPC and eret would overwrite it with an address in here */
	mfc0	$k0, $12
	ori	$k0, $k0, ST_IE
	xori	$k0, $k0, ST_IE
	mtc0	$k0, $12
	sll	$0, $0, 3                /* ehb */
	lw	$k0, 128($sp)
	mthi	$k0
	lw	$k0, 132($sp)
	mtlo	$k0
	lw	$k0, 136($sp)
	mtc0	$k0, $14
	lw	$1,  R(1)($sp)
	lw	$2,  R(2)($sp)
	lw	$3,  R(3)($sp)
	lw	$4,  R(4)($sp)
	lw	$5,  R(5)($sp)
	lw	$6,  R(6)($sp)
	lw	$7,  R(7)($sp)
	lw	$8,  R(8)($sp)
	lw	$9,  R(9)($sp)
	lw	$10, R(10)($sp)
	lw	$11, R(11)($sp)
	lw	$12, R(12)($sp)
	lw	$13, R(13)($sp)
	lw	$14, R(14)($sp)
	lw	$15, R(15)($sp)
	lw	$16, R(16)($sp)
	lw	$17, R(17)($sp)
	lw	$18, R(18)($sp)
	lw	$19, R(19)($sp)
	lw	$20, R(20)($sp)
	lw	$21, R(21)($sp)
	lw	$22, R(22)($sp)
	lw	$23, R(23)($sp)
	lw	$24, R(24)($sp)
	lw	$25, R(25)($sp)
	lw	$28, R(28)($sp)
	lw	$30, R(30)($sp)
	lw	$31, R(31)($sp)
	/* the saved Status, with the interrupt mask as it is now (a line masked
	 * while this frame was out stays masked) and EXL set: kernel mode until eret */
	lw	$k0, 140($sp)
	ori	$k0, $k0, ST_IM
	xori	$k0, $k0, ST_IM
	mfc0	$k1, $12
	andi	$k1, $k1, ST_IM
	or	$k0, $k0, $k1
	ori	$k0, $k0, ST_EXL
	mtc0	$k0, $12
	sll	$0, $0, 3                /* ehb */
	lw	$sp, R(29)($sp)
	eret

	.data
	.balign	4
	.globl	mips_refill_at
mips_refill_at:	.word 0
