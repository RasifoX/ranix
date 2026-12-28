/* SPDX-License-Identifier: EUPL-1.2 */
/* glue.S: setjmp and longjmp, and calls that need a handler or a frame of their own */
	.intel_syntax noprefix
	.text

	.set	JB_Frame, 0x00
	.set	JB_Rbx, 0x08
	.set	JB_Rsp, 0x10
	.set	JB_Rbp, 0x18
	.set	JB_Rsi, 0x20
	.set	JB_Rdi, 0x28
	.set	JB_R12, 0x30
	.set	JB_R13, 0x38
	.set	JB_R14, 0x40
	.set	JB_R15, 0x48
	.set	JB_Rip, 0x50
	.set	JB_MxCsr, 0x58
	.set	JB_FpCsr, 0x5C
	.set	JB_Xmm6, 0x60

.macro FUNC name
	.p2align 4
	.globl	\name
	.def	\name; .scl 2; .type 32; .endef
	.seh_proc \name
\name:
.endm

.macro EXPORTED name
	.section .drectve, "yn"
	.ascii	" -export:\name"
	.text
.endm

/* unsigned thread_call(fn, arg): the start of a thread, with the handler that turns exceptions into signals */
FUNC thread_call
	sub	rsp, 0x28
	.seh_stackalloc 0x28
	.seh_handler thread_handler, @except
	.seh_endprologue
	mov	rax, rcx
	mov	rcx, rdx
	call	rax
	nop
	add	rsp, 0x28
	ret
	.seh_endproc

/*
 * setjmp(buffer, frame): the compiler passes the frame longjmp has to unwind
 * to, and 0 when it wants a plain jump.
 */
FUNC _setjmp
	.seh_endprologue
	mov	[rcx + JB_Frame], rdx
	mov	[rcx + JB_Rbx], rbx
	mov	[rcx + JB_Rbp], rbp
	mov	[rcx + JB_Rsi], rsi
	mov	[rcx + JB_Rdi], rdi
	mov	[rcx + JB_R12], r12
	mov	[rcx + JB_R13], r13
	mov	[rcx + JB_R14], r14
	mov	[rcx + JB_R15], r15
	lea	rax, [rsp + 8]
	mov	[rcx + JB_Rsp], rax
	mov	rax, [rsp]
	mov	[rcx + JB_Rip], rax
	stmxcsr	[rcx + JB_MxCsr]
	fnstcw	[rcx + JB_FpCsr]
	movups	[rcx + JB_Xmm6 + 0x00], xmm6
	movups	[rcx + JB_Xmm6 + 0x10], xmm7
	movups	[rcx + JB_Xmm6 + 0x20], xmm8
	movups	[rcx + JB_Xmm6 + 0x30], xmm9
	movups	[rcx + JB_Xmm6 + 0x40], xmm10
	movups	[rcx + JB_Xmm6 + 0x50], xmm11
	movups	[rcx + JB_Xmm6 + 0x60], xmm12
	movups	[rcx + JB_Xmm6 + 0x70], xmm13
	movups	[rcx + JB_Xmm6 + 0x80], xmm14
	movups	[rcx + JB_Xmm6 + 0x90], xmm15
	xor	eax, eax
	ret
	.seh_endproc
EXPORTED _setjmp

/* jump_plain(buffer, value): no frame, nothing to unwind */
FUNC jump_plain
	.seh_endprologue
	mov	eax, edx
	mov	rbx, [rcx + JB_Rbx]
	mov	rbp, [rcx + JB_Rbp]
	mov	rsi, [rcx + JB_Rsi]
	mov	rdi, [rcx + JB_Rdi]
	mov	r12, [rcx + JB_R12]
	mov	r13, [rcx + JB_R13]
	mov	r14, [rcx + JB_R14]
	mov	r15, [rcx + JB_R15]
	ldmxcsr	[rcx + JB_MxCsr]
	fnclex
	fldcw	[rcx + JB_FpCsr]
	movups	xmm6, [rcx + JB_Xmm6 + 0x00]
	movups	xmm7, [rcx + JB_Xmm6 + 0x10]
	movups	xmm8, [rcx + JB_Xmm6 + 0x20]
	movups	xmm9, [rcx + JB_Xmm6 + 0x30]
	movups	xmm10, [rcx + JB_Xmm6 + 0x40]
	movups	xmm11, [rcx + JB_Xmm6 + 0x50]
	movups	xmm12, [rcx + JB_Xmm6 + 0x60]
	movups	xmm13, [rcx + JB_Xmm6 + 0x70]
	movups	xmm14, [rcx + JB_Xmm6 + 0x80]
	movups	xmm15, [rcx + JB_Xmm6 + 0x90]
	mov	rdx, [rcx + JB_Rip]
	mov	rsp, [rcx + JB_Rsp]
	jmp	rdx
	.seh_endproc

/*
 * void *funclet_call(fn, frame, handler data): a catch block or a destructor
 * of a C++ function; the compiler expects the frame of the function in rdx.
 * [rsp + 0x20] keeps the third argument for funclet_handler.
 */
FUNC funclet_call
	sub	rsp, 0x28
	.seh_stackalloc 0x28
	.seh_handler funclet_handler, @except, @unwind
	.seh_endprologue
	mov	[rsp + 0x20], r8
	mov	rax, rcx
	mov	rcx, rdx
	call	rax
	nop
	add	rsp, 0x28
	ret
	.seh_endproc
