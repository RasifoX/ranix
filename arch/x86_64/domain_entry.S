/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Into a domain and back (kernel/domain.c), as one function call.
 *
 * long x86_domain_run(dom_port_t *pt, uint64_t op, uint64_t arg)
 *
 * Called with interrupts off. The stack pointer goes to pt->ksp before
 * vm_activate switches to the domain's address space; vm_activate also makes it
 * the stack a trap from ring 3 starts on, so what happens inside (interrupts,
 * the domain's system calls, its faults) builds its frames below this one and
 * leaves the caller's alone. Then an iretq to ring 3 with interrupts on.
 *
 * The way back is arch_domain_leave, called from one of those traps: the frames
 * below ksp are dropped and this function returns. The kernel's GS is in place
 * then (the trap swapped it in) and interrupts are off. */

#include <asm/gdt.h>

	.text
	.global x86_domain_run
x86_domain_run:
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	subq  $8, %rsp              /* a trap frame's place is 16-byte aligned */
	movq  %rsp, 0(%rdi)         /* pt->ksp */
	movq  %rdi, %rbx
	movq  %rsi, %r12
	movq  %rdx, %r13
	call  vm_activate
	movq  16(%rbx), %rax        /* pt->sp, less what a call would have pushed */
	subq  $8, %rax
	pushq $GDT_USER_DS          /* ss */
	pushq %rax                  /* rsp */
	pushq $0x202                /* rflags: interrupts on */
	pushq $GDT_USER_CS          /* cs */
	pushq 8(%rbx)               /* rip: pt->pc */
	movq  %r12, %rdi
	movq  %r13, %rsi
	xorl  %eax, %eax            /* nothing of the kernel's goes along */
	xorl  %ebx, %ebx
	xorl  %ecx, %ecx
	xorl  %edx, %edx
	xorl  %ebp, %ebp
	xorl  %r8d, %r8d
	xorl  %r9d, %r9d
	xorl  %r10d, %r10d
	xorl  %r11d, %r11d
	xorl  %r12d, %r12d
	xorl  %r13d, %r13d
	xorl  %r14d, %r14d
	xorl  %r15d, %r15d
	jmp   to_user               /* what the CPU refuses there is the domain's fault, as any other */

/* void arch_domain_leave(uint64_t ksp, long ret) */
	.global arch_domain_leave
arch_domain_leave:
	movq  %rdi, %rsp
	movq  %rsi, %rax
	addq  $8, %rsp
	popq  %r15
	popq  %r14
	popq  %r13
	popq  %r12
	popq  %rbx
	popq  %rbp
	ret
