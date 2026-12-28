/* SPDX-License-Identifier: EUPL-1.2 */
/* glue32.S: glue.S for 32-bit programs. Offsets are those of _JUMP_BUFFER (setjmp.h) */
	.intel_syntax noprefix
	.text

.macro EXPORTED name
	.globl	_\name
	.section .drectve, "yn"
	.ascii	" -export:\name"
	.text
.endm

/* unsigned thread_call(fn, arg): the start of a thread, with the handler that turns exceptions into signals */
	.globl	_thread_call
_thread_call:
	push	ebp
	mov	ebp, esp
	push	offset _thread_handler
	push	fs:[0]
	mov	fs:[0], esp
	push	[ebp + 12]
	call	[ebp + 8]
	mov	ecx, [ebp - 8]
	mov	fs:[0], ecx
	leave
	ret

/* _setjmp(buffer), _setjmp3(buffer, count, how to undo what this function has begun, its state, ...) */
EXPORTED _setjmp
__setjmp:
	mov	edx, [esp + 4]
	call	registers
	mov	dword ptr [edx + 32], 0         /* nothing behind the registers is valid */
	xor	eax, eax
	ret
EXPORTED _setjmp3
__setjmp3:
	mov	edx, [esp + 4]
	call	registers
	lea	eax, [esp + 12]
	push	eax
	push	[esp + 12]
	push	edx
	call	_jump_note
	add	esp, 12
	xor	eax, eax
	ret
/* edx = buffer; called by the two above, whose return address is above ours */
registers:
	mov	[edx], ebp
	mov	[edx + 4], ebx
	mov	[edx + 8], edi
	mov	[edx + 12], esi
	lea	eax, [esp + 4]
	mov	[edx + 16], eax
	mov	eax, [eax]
	mov	[edx + 20], eax
	mov	eax, fs:[0]
	mov	[edx + 24], eax
	ret

/* longjmp(buffer, value) */
EXPORTED longjmp
_longjmp:
	mov	ebx, [esp + 4]
	mov	esi, [esp + 8]
	push	ebx
	call	_jump_unwind
	mov	edx, ebx
	mov	eax, esi
	test	eax, eax
	jnz	2f
	inc	eax
2:	mov	ebp, [edx]
	mov	ebx, [edx + 4]
	mov	edi, [edx + 8]
	mov	esi, [edx + 12]
	mov	esp, [edx + 16]
	mov	ecx, [edx + 20]
	add	esp, 4
	jmp	ecx

/* eax = table of the function; the rest as any handler */
EXPORTED __CxxFrameHandler3
___CxxFrameHandler3:
	push	[esp + 12]
	push	[esp + 12]
	push	[esp + 12]
	push	eax
	cld
	call	_cxx_frame_handler
	add	esp, 16
	ret

/* int frame_call(code, ebp, handler, data): with a registration { next, handler, data }; the code may use every register */
	.globl	_frame_call
_frame_call:
	push	ebp
	push	ebx
	push	esi
	push	edi
	push	[esp + 32]
	push	[esp + 32]
	push	fs:[0]
	mov	fs:[0], esp
	mov	eax, [esp + 32]
	mov	ebp, [esp + 36]
	call	eax
	pop	fs:[0]
	add	esp, 8
	pop	edi
	pop	esi
	pop	ebx
	pop	ebp
	ret

/* frame_go(to, ebp, frame, esp) */
	.globl	_frame_go
_frame_go:
	mov	eax, [esp + 4]
	mov	ebp, [esp + 8]
	mov	ecx, [esp + 12]
	mov	esp, [esp + 16]
	mov	fs:[0], ecx
	jmp	eax

/* frame_go_seh(to, ebp) */
	.globl	_frame_go_seh
_frame_go_seh:
	mov	eax, [esp + 4]
	mov	ebp, [esp + 8]
	jmp	eax

/* what the compilers call to make an integer of st(0): towards 0, 64 bits */
EXPORTED _ftol
__ftol:
	sub	esp, 12
	fnstcw	[esp + 8]
	movzx	eax, word ptr [esp + 8]
	or	eax, 0xC00
	mov	[esp + 10], ax
	fldcw	[esp + 10]
	fistp	qword ptr [esp]
	fldcw	[esp + 8]
	pop	eax
	pop	edx
	add	esp, 4
	ret
