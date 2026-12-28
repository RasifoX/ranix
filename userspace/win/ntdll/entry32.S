/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * entry32.S: entry.S for 32-bit programs: the code winstart jumps to, and the
 * register work of exceptions. Offsets are those of CONTEXT (winnt.h).
 */
	.intel_syntax noprefix
	.text

.macro EXPORTED name, symbol
	.globl	\symbol
	.section .drectve, "yn"
	.ascii	" -export:\name"
	.text
.endm

/* on the stack: 0, context to go on with, ntdll, start block or 0 */
EXPORTED LdrInitializeThunk, _LdrInitializeThunk
_LdrInitializeThunk:
	jmp	_thread_begin

/* eax = start address, ebx = argument. The last handler lies above every frame of the thread */
EXPORTED RtlUserThreadStart, _RtlUserThreadStart
_RtlUserThreadStart:
	xor	ebp, ebp
	push	offset _last_handler
	push	-1
	mov	fs:[0], esp
	push	ebx
	push	eax
	call	_thread_run
	ud2

/* on the stack: EXCEPTION_RECORD *, CONTEXT * */
EXPORTED KiUserExceptionDispatcher, _KiUserExceptionDispatcher
_KiUserExceptionDispatcher:
	call	_exception_begin
	ud2

/* the caller's registers as they are after the return */
EXPORTED RtlCaptureContext@4, _RtlCaptureContext@4
_RtlCaptureContext@4:
	push	ebx
	mov	ebx, [esp + 8]
	mov	dword ptr [ebx], 0x10007
	mov	[ebx + 0x9C], edi
	mov	[ebx + 0xA0], esi
	mov	[ebx + 0xA8], edx
	mov	[ebx + 0xAC], ecx
	mov	[ebx + 0xB0], eax
	mov	[ebx + 0xB4], ebp
	mov	eax, [esp]
	mov	[ebx + 0xA4], eax
	mov	eax, [esp + 4]
	mov	[ebx + 0xB8], eax
	lea	eax, [esp + 12]
	mov	[ebx + 0xC4], eax
	pushfd
	pop	dword ptr [ebx + 0xC0]
	mov	word ptr [ebx + 0x8C], gs
	mov	word ptr [ebx + 0x90], fs
	mov	word ptr [ebx + 0x94], es
	mov	word ptr [ebx + 0x98], ds
	mov	word ptr [ebx + 0xBC], cs
	mov	word ptr [ebx + 0xC8], ss
	mov	eax, [ebx + 0xB0]
	pop	ebx
	ret	4

/* the caller goes on behind its call with every register it had, if a handler says so */
EXPORTED RtlRaiseException@4, _RtlRaiseException@4
_RtlRaiseException@4:
	push	ebp
	mov	ebp, esp
	lea	esp, [esp - 0x2D0]              /* lea and push leave the flags alone */
	push	esp
	call	_RtlCaptureContext@4
	mov	eax, [ebp]
	mov	[esp + 0xB4], eax
	mov	eax, [ebp + 4]
	mov	[esp + 0xB8], eax
	lea	eax, [ebp + 12]
	mov	[esp + 0xC4], eax
	mov	eax, esp
	push	eax
	push	[ebp + 8]
	call	_raise_from
	ud2

/* int call_handler32(rec, frame, ctx, dispatcher, handler, own): a fault in the handler finds `own` first */
	.globl	_call_handler32
_call_handler32:
	push	ebp
	mov	ebp, esp
	push	ebx
	push	esi
	push	edi
	push	[ebp + 12]                      /* the frame it works for: nested_handler32 tells it */
	push	[ebp + 28]
	push	fs:[0]
	mov	fs:[0], esp
	push	[ebp + 20]
	push	[ebp + 16]
	push	[ebp + 12]
	push	[ebp + 8]
	call	[ebp + 24]
	lea	esp, [ebp - 24]
	pop	fs:[0]
	add	esp, 8
	pop	edi
	pop	esi
	pop	ebx
	pop	ebp
	ret

/* declared void, but the value given is in eax when the caller goes on */
EXPORTED RtlUnwind@16, _RtlUnwind@16
_RtlUnwind@16:
	jmp	_unwind32@16

/* edx:eax shifted by cl, as compilers of 32-bit programs call it; 64 and more leave 0 */
	.att_syntax prefix
	.section .drectve,"yn"
	.ascii	" -export:\"_allshl\" -export:\"_aullshr\""
	.text
	.globl	__allshl, __aullshr
__allshl:
	cmpb	$64, %cl
	jae	2f
	cmpb	$32, %cl
	jae	1f
	shldl	%cl, %eax, %edx
	shll	%cl, %eax
	ret
1:	movl	%eax, %edx
	xorl	%eax, %eax
	andb	$31, %cl
	shll	%cl, %edx
	ret
__aullshr:
	cmpb	$64, %cl
	jae	2f
	cmpb	$32, %cl
	jae	1f
	shrdl	%cl, %edx, %eax
	shrl	%cl, %edx
	ret
1:	movl	%edx, %eax
	xorl	%edx, %edx
	andb	$31, %cl
	shrl	%cl, %eax
	ret
2:	xorl	%eax, %eax
	xorl	%edx, %edx
	ret
