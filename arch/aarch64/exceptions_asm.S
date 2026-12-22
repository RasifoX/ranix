/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The ways into the kernel and out of it, and from one task to another.
 *
 * An exception saves the registers it interrupted in an arch_context_t: at the top of
 * the task's kernel stack when it comes from user mode, below what is on the stack when
 * it comes from the kernel. A task leaves the CPU in two places. On the way back to
 * user mode its frame there is all there is to come back to. In the middle of kernel
 * code arch_switch_out makes a frame of what a C function's caller expects to keep.
 * Either way task->ctx is that frame, and whoever has the CPU next finds its own.
 *
 * Interrupts are off throughout, but for the system calls themselves. The FP/SIMD
 * registers are not touched: they change hands in schedule() (arch/aarch64/fpsimd.c).
 */
#include <generated/autoconf.h>
#include <asm/esr.h>
#include <asm/offsets.h>

/* el: the exception level that was interrupted */
.macro save_frame el
	sub	sp, sp, #FRAME_SIZE
	stp	x0,  x1,  [sp, #0]
	stp	x2,  x3,  [sp, #16]
	stp	x4,  x5,  [sp, #32]
	stp	x6,  x7,  [sp, #48]
	stp	x8,  x9,  [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	mrs	x22, elr_el1
	mrs	x23, spsr_el1
	/* A frame record, so that a walk up the stack goes from the handler to the code
	 * it interrupted. In user mode it ends. */
	.if \el == 0
	mrs	x21, sp_el0
	stp	xzr, xzr, [sp, #FRAME_LINK]
	.else
	add	x21, sp, #FRAME_SIZE
	stp	x29, x22, [sp, #FRAME_LINK]
	.endif
	stp	x30, x21, [sp, #FRAME_LR]
	stp	x22, x23, [sp, #FRAME_PC]
	add	x29, sp, #FRAME_LINK
.endm

/* back to where the frame at sp came from */
.macro restore_frame el
	ldp	x21, x22, [sp, #FRAME_PC]
	msr	elr_el1, x21
	msr	spsr_el1, x22
	.if \el == 0
	ldr	x23, [sp, #FRAME_SP]
	msr	sp_el0, x23
	.endif
	ldp	x0,  x1,  [sp, #0]
	ldp	x2,  x3,  [sp, #16]
	ldp	x4,  x5,  [sp, #32]
	ldp	x6,  x7,  [sp, #48]
	ldp	x8,  x9,  [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	ldr	x30,      [sp, #FRAME_LR]
	add	sp, sp, #FRAME_SIZE
	eret
	dsb	nsh		/* never reached, and a CPU that guesses ahead stops here */
	isb
.endm

.macro vector to
	.balign	128
	b	\to
.endm

.section ".vectors", "ax"
.balign 2048
.global exception_vectors
exception_vectors:
	/* from the kernel on sp_el0, which it never runs on */
	vector	el1_bad
	vector	el1_bad
	vector	el1_bad
	vector	el1_bad
	/* from the kernel: synchronous, IRQ, FIQ, SError */
	vector	el1_sync
	vector	el1_irq
	vector	el1_irq
	vector	el1_bad
	/* from user mode */
	vector	el0_sync
	vector	el0_irq
	vector	el0_irq
	vector	el0_bad
	/* from 32-bit code in user mode, which no program is given */
	vector	el0_bad
	vector	el0_bad
	vector	el0_bad
	vector	el0_bad

.text

.type el0_sync, %function
el0_sync:
	save_frame 0
	mrs	x20, tpidr_el1
	ldr	x19, [x20, #CPU_CURRENT]	/* the task, for as long as this stack is in use */
	mov	x0, sp
	mrs	x1, esr_el1
	lsr	x1, x1, #ESR_EC_SHIFT
	cmp	x1, #EC_SVC64
	b.ne	1f
	msr	daifclr, #3
	bl	syscall_handle
	msr	daifset, #3
	b	to_user
1:	bl	sync_dispatch
	b	to_user
.size el0_sync, . - el0_sync

.type el0_irq, %function
el0_irq:
	save_frame 0
	mrs	x20, tpidr_el1
	ldr	x19, [x20, #CPU_CURRENT]
	mov	x0, sp
	bl	irq_entry			/* on the task's stack: it holds nothing but the frame */
	/* falls through */
.size el0_irq, . - el0_irq

/* Back to user mode with the frame at sp, which is the task x19's. Not before it had
 * its signals, and nobody waits for the CPU. */
.type to_user, %function
to_user:
	mrs	x20, tpidr_el1
	ldr	w1, [x20, #CPU_NEED_RESCHED]
	cbnz	w1, 1f
	mov	x0, sp
	bl	signal_dispatch
	mrs	x20, tpidr_el1			/* a stop in there slept: another CPU, perhaps, */
	ldr	w1, [x20, #CPU_NEED_RESCHED]	/* or somebody waiting for this one by now */
	cbnz	w1, 1f
	restore_frame 0
1:	str	wzr, [x20, #CPU_NEED_RESCHED]
	mov	x0, sp
	str	x0, [x19, #TASK_CTX]
	b	switch_task
.size to_user, . - to_user

/* void arch_switch_out(void): the CPU goes to another task in the middle of kernel
 * code. The call returns when this one has it back, on whichever CPU that is, with
 * interrupts masked or not as they were. */
.global arch_switch_out
.type arch_switch_out, %function
arch_switch_out:
	mrs	x9, daif
	msr	daifset, #3
	mov	x10, sp
	sub	sp, sp, #FRAME_SIZE
	stp	x19, x20, [sp, #FRAME_X19]
	stp	x21, x22, [sp, #FRAME_X19 + 16]
	stp	x23, x24, [sp, #FRAME_X19 + 32]
	stp	x25, x26, [sp, #FRAME_X19 + 48]
	stp	x27, x28, [sp, #FRAME_X19 + 64]
	stp	x29, x30, [sp, #FRAME_X19 + 80]
	stp	x10, x30, [sp, #FRAME_SP]	/* and the pc: the caller's */
	add	x9, x9, #5			/* PSTATE: EL1h, with the mask of the caller */
	str	x9, [sp, #FRAME_PSTATE]
	mrs	x20, tpidr_el1
	ldr	x19, [x20, #CPU_CURRENT]
	mov	x0, sp
	str	x0, [x19, #TASK_CTX]
	/* falls through */
.size arch_switch_out, . - arch_switch_out

/* The CPU to the task schedule() picks, this one again if it is the best; the one that
 * leaves has put its frame in task->ctx */
.type switch_task, %function
switch_task:
	bl	schedule
	bl	vm_activate
	mrs	x20, tpidr_el1
	ldr	x19, [x20, #CPU_CURRENT]
	ldr	x0, [x19, #TASK_CTX]
	mov	sp, x0
	bl	sched_requeue_prev		/* its stack is free now, for it or for good */
	bl	sched_free_dying_kstack
	ldr	x1, [sp, #FRAME_PSTATE]
	tst	x1, #0xf			/* the mode: 0 is user mode */
	b.eq	to_user
	/* in the kernel: the caller of arch_switch_out, or a kernel thread's first function */
	ldp	x9,  x10, [sp, #FRAME_SP]
	ldp	x19, x20, [sp, #FRAME_X19]
	ldp	x21, x22, [sp, #FRAME_X19 + 16]
	ldp	x23, x24, [sp, #FRAME_X19 + 32]
	ldp	x25, x26, [sp, #FRAME_X19 + 48]
	ldp	x27, x28, [sp, #FRAME_X19 + 64]
	ldp	x29, x30, [sp, #FRAME_X19 + 80]
	mov	sp, x9
	and	x1, x1, #0x3c0			/* the mask bits, in both at one place */
	msr	daif, x1
	ret	x10
.size switch_task, . - switch_task

/* The kernel's own faults: a page of user memory that has to be brought in first, an
 * address a copy may not touch, or a bug */
.type el1_sync, %function
el1_sync:
	save_frame 1
	mov	x0, sp
	bl	sync_dispatch
	restore_frame 1
.size el1_sync, . - el1_sync

/* An interrupt in the middle of kernel code goes back to it: no other task gets the CPU
 * here. The task's stack may be deep in use already, so the handlers have one of their
 * own, unless this interrupt came while they ran on it. */
.type el1_irq, %function
el1_irq:
	save_frame 1
	mov	x19, sp
	mrs	x20, tpidr_el1
	ldr	x1, [x20, #CPU_IRQ_STACK]	/* its top */
	sub	x2, x1, x19
	cmp	x2, #CONFIG_KSTACK_SIZE
	b.ls	1f
	mov	sp, x1
1:	mov	x0, x19
	bl	irq_entry
	mov	sp, x19
	restore_frame 1
.size el1_irq, . - el1_irq

/* an SError, or 32-bit code: nothing to go back to, say so */
.type el0_bad, %function
el0_bad:
	save_frame 0
	b	1f
el1_bad:
	save_frame 1
1:	mov	x0, sp
	bl	bad_vector
	b	.
.size el0_bad, . - el0_bad
