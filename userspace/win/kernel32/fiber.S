/* SPDX-License-Identifier: EUPL-1.2 */
/* fiber.S: switch between two stacks (a call keeps only the registers saved here); the end of signal handlers */
	.intel_syntax noprefix
	.text

/* rcx = where to store the old rsp, rdx = the new one */
	.globl	fiber_switch
	.def	fiber_switch; .scl 2; .type 32; .endef
	.p2align 4
	.seh_proc fiber_switch
fiber_switch:
	push	rbp
	.seh_pushreg rbp
	push	rbx
	.seh_pushreg rbx
	push	rsi
	.seh_pushreg rsi
	push	rdi
	.seh_pushreg rdi
	push	r12
	.seh_pushreg r12
	push	r13
	.seh_pushreg r13
	push	r14
	.seh_pushreg r14
	push	r15
	.seh_pushreg r15
	sub	rsp, 176
	.seh_stackalloc 176
	.seh_endprologue
	movups	[rsp], xmm6
	movups	[rsp + 16], xmm7
	movups	[rsp + 32], xmm8
	movups	[rsp + 48], xmm9
	movups	[rsp + 64], xmm10
	movups	[rsp + 80], xmm11
	movups	[rsp + 96], xmm12
	movups	[rsp + 112], xmm13
	movups	[rsp + 128], xmm14
	movups	[rsp + 144], xmm15
	stmxcsr	[rsp + 168]
	fnstcw	[rsp + 172]
	mov	[rcx], rsp
	mov	rsp, rdx
	movups	xmm6, [rsp]
	movups	xmm7, [rsp + 16]
	movups	xmm8, [rsp + 32]
	movups	xmm9, [rsp + 48]
	movups	xmm10, [rsp + 64]
	movups	xmm11, [rsp + 80]
	movups	xmm12, [rsp + 96]
	movups	xmm13, [rsp + 112]
	movups	xmm14, [rsp + 128]
	movups	xmm15, [rsp + 144]
	ldmxcsr	[rsp + 168]
	fldcw	[rsp + 172]
	add	rsp, 176
	pop	r15
	pop	r14
	pop	r13
	pop	r12
	pop	rdi
	pop	rsi
	pop	rbx
	pop	rbp
	ret
	.seh_endproc

/* first code of a fiber: the 0 above it ends a stack walk */
	.globl	fiber_entry
	.def	fiber_entry; .scl 2; .type 32; .endef
	.p2align 4
	.seh_proc fiber_entry
fiber_entry:
	sub	rsp, 40
	.seh_stackalloc 40
	.seh_endprologue
	and	rsp, -16
	call	fiber_main
	ud2
	.seh_endproc

/* where a signal handler returns to */
	.globl	sig_restorer
	.p2align 4
sig_restorer:
	mov	eax, 15
	syscall
