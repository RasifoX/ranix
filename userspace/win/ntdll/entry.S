/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * entry.S: the code the kernel jumps to, and the register work of exceptions:
 * capture, restore, calling handlers so that a fault inside them is seen as
 * nested. Offsets are those of CONTEXT (winnt.h).
 */
	.intel_syntax noprefix
	.text

	.set	CTX_Flags, 0x30
	.set	CTX_MxCsr, 0x34
	.set	CTX_SegCs, 0x38
	.set	CTX_EFlags, 0x44
	.set	CTX_Rax, 0x78
	.set	CTX_Rcx, 0x80
	.set	CTX_Rdx, 0x88
	.set	CTX_Rbx, 0x90
	.set	CTX_Rsp, 0x98
	.set	CTX_Rbp, 0xA0
	.set	CTX_Rsi, 0xA8
	.set	CTX_Rdi, 0xB0
	.set	CTX_R8, 0xB8
	.set	CTX_R9, 0xC0
	.set	CTX_R10, 0xC8
	.set	CTX_R11, 0xD0
	.set	CTX_R12, 0xD8
	.set	CTX_R13, 0xE0
	.set	CTX_R14, 0xE8
	.set	CTX_R15, 0xF0
	.set	CTX_Rip, 0xF8
	.set	CTX_Flt, 0x100
	.set	CTX_Xmm0, 0x1A0
	.set	MACH, 0x590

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

/* where a CONTEXT and a machine frame lie on the stack: how to go back to the interrupted code */
.macro CONTEXT_UNWIND size
	.seh_pushframe
	.seh_stackalloc \size
	.seh_savereg rbx, CTX_Rbx
	.seh_savereg rbp, CTX_Rbp
	.seh_savereg rsi, CTX_Rsi
	.seh_savereg rdi, CTX_Rdi
	.seh_savereg r12, CTX_R12
	.seh_savereg r13, CTX_R13
	.seh_savereg r14, CTX_R14
	.seh_savereg r15, CTX_R15
	.seh_savexmm xmm6, CTX_Xmm0 + 0x60
	.seh_savexmm xmm7, CTX_Xmm0 + 0x70
	.seh_savexmm xmm8, CTX_Xmm0 + 0x80
	.seh_savexmm xmm9, CTX_Xmm0 + 0x90
	.seh_savexmm xmm10, CTX_Xmm0 + 0xA0
	.seh_savexmm xmm11, CTX_Xmm0 + 0xB0
	.seh_savexmm xmm12, CTX_Xmm0 + 0xC0
	.seh_savexmm xmm13, CTX_Xmm0 + 0xD0
	.seh_savexmm xmm14, CTX_Xmm0 + 0xE0
	.seh_savexmm xmm15, CTX_Xmm0 + 0xF0
	.seh_endprologue
.endm

/* first code of every thread: rcx = context to go on with, rdx = ntdll, r8 = start block or 0 */
FUNC LdrInitializeThunk
	.seh_endprologue
	and	rsp, -16
	sub	rsp, 32
	call	thread_begin
	ud2
	.seh_endproc
EXPORTED LdrInitializeThunk

/* rcx = start address, rdx = argument: runs a thread, or the program itself. It is jumped to with
 * rsp 16-aligned; the qword there is 0, which ends every stack walk. */
FUNC RtlUserThreadStart
	sub	rsp, 0x20
	.seh_stackalloc 0x20
	.seh_handler last_handler, @except
	.seh_endprologue
	call	thread_run
	ud2
	.seh_endproc
EXPORTED RtlUserThreadStart

/* [rsp] = CONTEXT, [rsp+0x4F0] = EXCEPTION_RECORD, [rsp+0x590] = machine frame */
FUNC KiUserExceptionDispatcher
	CONTEXT_UNWIND MACH
	cld
	lea	rcx, [rsp + 0x4F0]
	mov	rdx, rsp
	call	exception_begin
	ud2
	.seh_endproc
EXPORTED KiUserExceptionDispatcher

/* [rsp] = CONTEXT with P1..P3Home = arguments, P4Home = routine; machine frame at [rsp+0x4D0] */
FUNC KiUserApcDispatcher
	CONTEXT_UNWIND 0x4D0
	cld
	mov	rcx, [rsp]
	mov	rdx, [rsp + 8]
	mov	r8, [rsp + 16]
	mov	rax, [rsp + 24]
	mov	r9, rsp
	call	rax
	mov	rcx, rsp
	mov	edx, 1
	call	NtContinue
	ud2
	.seh_endproc
EXPORTED KiUserApcDispatcher

/* the caller's registers as they are at the call; only rcx (the argument) and flags are touched */
FUNC RtlCaptureContext
	pushfq
	.seh_stackalloc 8
	.seh_endprologue
	mov	[rcx + CTX_Rax], rax
	mov	[rcx + CTX_Rcx], rcx
	mov	[rcx + CTX_Rdx], rdx
	mov	[rcx + CTX_Rbx], rbx
	mov	[rcx + CTX_Rbp], rbp
	mov	[rcx + CTX_Rsi], rsi
	mov	[rcx + CTX_Rdi], rdi
	mov	[rcx + CTX_R8], r8
	mov	[rcx + CTX_R9], r9
	mov	[rcx + CTX_R10], r10
	mov	[rcx + CTX_R11], r11
	mov	[rcx + CTX_R12], r12
	mov	[rcx + CTX_R13], r13
	mov	[rcx + CTX_R14], r14
	mov	[rcx + CTX_R15], r15
	fxsave	[rcx + CTX_Flt]
	stmxcsr	[rcx + CTX_MxCsr]
	mov	dword ptr [rcx + CTX_SegCs], 0x002b0033
	mov	dword ptr [rcx + CTX_SegCs + 4], 0x0053002b
	mov	dword ptr [rcx + CTX_SegCs + 8], 0x002b002b
	mov	rax, [rsp]
	mov	[rcx + CTX_EFlags], eax
	mov	rax, [rsp + 8]
	mov	[rcx + CTX_Rip], rax
	lea	rax, [rsp + 16]
	mov	[rcx + CTX_Rsp], rax
	mov	dword ptr [rcx + CTX_Flags], 0x0010000F
	mov	rax, [rcx + CTX_Rax]
	popfq
	ret
	.seh_endproc
EXPORTED RtlCaptureContext

/*
 * rcx = context: go there. Only Windows code is resumed this way, which has no
 * red zone: the return address may be written below its rsp. rdx = 1: also the
 * exact rax, rcx, rdx and flags (they are always loaded; no iretq is needed).
 */
FUNC context_jump
	.seh_endprologue
	test	byte ptr [rcx + CTX_Flags], 8
	jz	1f
	fxrstor	[rcx + CTX_Flt]
	ldmxcsr	[rcx + CTX_MxCsr]
1:	mov	rax, [rcx + CTX_Rsp]
	mov	rdx, [rcx + CTX_Rip]
	mov	[rax - 8], rdx
	mov	edx, [rcx + CTX_EFlags]
	and	edx, 0x8D5
	or	edx, 0x202
	mov	[rax - 16], rdx
	mov	rdx, [rcx + CTX_Rcx]
	mov	[rax - 24], rdx
	mov	rdx, [rcx + CTX_Rdx]
	mov	rbx, [rcx + CTX_Rbx]
	mov	rbp, [rcx + CTX_Rbp]
	mov	rsi, [rcx + CTX_Rsi]
	mov	rdi, [rcx + CTX_Rdi]
	mov	r8, [rcx + CTX_R8]
	mov	r9, [rcx + CTX_R9]
	mov	r10, [rcx + CTX_R10]
	mov	r11, [rcx + CTX_R11]
	mov	r12, [rcx + CTX_R12]
	mov	r13, [rcx + CTX_R13]
	mov	r14, [rcx + CTX_R14]
	mov	r15, [rcx + CTX_R15]
	lea	rsp, [rax - 24]
	mov	rax, [rcx + CTX_Rax]
	pop	rcx
	popfq
	ret
	.seh_endproc

/*
 * rcx = function, rdx = its argument, r8 = a CONTEXT with a machine frame
 * behind it, lying higher on this stack. The function runs with that context
 * as its caller for any unwinder, although the stack below it is still in use
 * (this is how a C++ catch block runs, "consolidated" frames). It returns the
 * address where the context goes on.
 */
FUNC call_consolidated
	mov	rsp, r8
	CONTEXT_UNWIND 0x4D0
	mov	rax, rcx
	mov	rcx, rdx
	call	rax
	mov	[rsp + CTX_Rip], rax
	mov	rcx, rsp
	call	context_jump
	ud2
	.seh_endproc

	.set	DC_LanguageHandler, 0x30

/*
 * rcx = record, rdx = frame, r8 = context, r9 = dispatcher context: call the
 * language handler. The two copies differ in the handler they have themselves:
 * a second exception finds it and learns which frame was being worked on.
 */
FUNC call_handler
	sub	rsp, 0x28
	.seh_stackalloc 0x28
	.seh_handler nested_handler, @except, @unwind
	.seh_endprologue
	mov	[rsp + 0x20], r9
	call	[r9 + DC_LanguageHandler]
	nop
	add	rsp, 0x28
	ret
	.seh_endproc

FUNC call_unwind_handler
	sub	rsp, 0x28
	.seh_stackalloc 0x28
	.seh_handler collided_handler, @except, @unwind
	.seh_endprologue
	mov	[rsp + 0x20], r9
	call	[r9 + DC_LanguageHandler]
	nop
	add	rsp, 0x28
	ret
	.seh_endproc

/* rcx = a filter, rdx = EXCEPTION_POINTERS, r8 = frame: filters and finally blocks of MSVC code get the frame in rdx */
FUNC call_filter
	mov	rax, rcx
	mov	rcx, rdx
	mov	rdx, r8
	jmp	rax
	.seh_endproc

/* rcx = function, rdx = argument, r8 = top of the stack to run on: used once per thread */
FUNC run_on_stack
	push	rbp
	.seh_pushreg rbp
	mov	rbp, rsp
	.seh_setframe rbp, 0
	.seh_endprologue
	lea	rsp, [r8 - 32]
	mov	rax, rcx
	mov	rcx, rdx
	call	rax
	mov	rsp, rbp
	pop	rbp
	ret
	.seh_endproc

/*
 * A thread made by glibc has two stacks: glibc's own, on which it starts and
 * ends, and the Windows one, on which everything else runs.
 * rcx = start address, rdx = argument, r8 = top of the Windows stack, r9 = where to save our rsp
 */
FUNC enter_thread
	.seh_endprologue
	push	r15
	push	r14
	push	r13
	push	r12
	push	rdi
	push	rsi
	push	rbx
	push	rbp
	mov	[r9], rsp
	lea	rsp, [r8 - 48]
	xor	ebp, ebp
	jmp	RtlUserThreadStart
	.seh_endproc

/* rcx = that saved rsp, edx = exit code: leave the Windows stack first, the call frees it */
FUNC leave_thread
	.seh_endprologue
	mov	rsp, rcx
	sub	rsp, 0x28
	mov	ecx, edx
	call	NtRtxDetachThread
	add	rsp, 0x28
	pop	rbp
	pop	rbx
	pop	rsi
	pop	rdi
	pop	r12
	pop	r13
	pop	r14
	pop	r15
	ret
	.seh_endproc

/*
 * rcx = entry of ld.so, rdx = a stack as execve makes it: start an ELF program.
 * Its main calls host_ready(table), in the convention of ELF code: that comes
 * back here, with the table as the result, and leaves the other stack as it is.
 */
FUNC host_enter
	.seh_endprologue
	push	r15
	push	r14
	push	r13
	push	r12
	push	rdi
	push	rsi
	push	rbx
	push	rbp
	sub	rsp, 0xA8
	movaps	[rsp + 0x00], xmm6
	movaps	[rsp + 0x10], xmm7
	movaps	[rsp + 0x20], xmm8
	movaps	[rsp + 0x30], xmm9
	movaps	[rsp + 0x40], xmm10
	movaps	[rsp + 0x50], xmm11
	movaps	[rsp + 0x60], xmm12
	movaps	[rsp + 0x70], xmm13
	movaps	[rsp + 0x80], xmm14
	movaps	[rsp + 0x90], xmm15
	mov	[rip + host_sp], rsp
	mov	rsp, rdx
	xor	edx, edx
	xor	ebp, ebp
	jmp	rcx
	.seh_endproc

FUNC host_ready
	.seh_endprologue
	mov	rsp, [rip + host_sp]
	movaps	xmm6, [rsp + 0x00]
	movaps	xmm7, [rsp + 0x10]
	movaps	xmm8, [rsp + 0x20]
	movaps	xmm9, [rsp + 0x30]
	movaps	xmm10, [rsp + 0x40]
	movaps	xmm11, [rsp + 0x50]
	movaps	xmm12, [rsp + 0x60]
	movaps	xmm13, [rsp + 0x70]
	movaps	xmm14, [rsp + 0x80]
	movaps	xmm15, [rsp + 0x90]
	mov	rax, rdi
	add	rsp, 0xA8
	pop	rbp
	pop	rbx
	pop	rsi
	pop	rdi
	pop	r12
	pop	r13
	pop	r14
	pop	r15
	ret
	.seh_endproc
	.lcomm	host_sp, 8

/* a call to a function nobody has: the import table points at one of these, made at run time */
FUNC missing_entry
	.seh_endprologue
	mov	rcx, rax
	sub	rsp, 0x28
	call	missing_import
	ud2
	.seh_endproc

/* RXWIN_TRACE=calls: r11 = trace record; log and go on to the function itself */
FUNC trace_entry
	push	rcx
	push	rdx
	push	r8
	push	r9
	push	rax
	push	r10
	push	r11
	sub	rsp, 0x60
	movaps	[rsp + 0x20], xmm0
	movaps	[rsp + 0x30], xmm1
	movaps	[rsp + 0x40], xmm2
	movaps	[rsp + 0x50], xmm3
	mov	rcx, r11
	lea	rdx, [rsp + 0x60]
	call	trace_call
	movaps	xmm0, [rsp + 0x20]
	movaps	xmm1, [rsp + 0x30]
	movaps	xmm2, [rsp + 0x40]
	movaps	xmm3, [rsp + 0x50]
	add	rsp, 0x60
	pop	r11
	pop	r10
	pop	rax
	pop	r9
	pop	r8
	pop	rdx
	pop	rcx
	jmp	[r11]
	.seh_endproc
