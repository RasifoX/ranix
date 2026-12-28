/* SPDX-License-Identifier: EUPL-1.2 */
/* fiber32.S: fiber.S for 32-bit programs */
	.intel_syntax noprefix
	.text

/* fiber_switch(where to store the old esp, the new one) */
	.globl	_fiber_switch
_fiber_switch:
	mov	eax, [esp + 4]
	mov	edx, [esp + 8]
	push	ebp
	push	ebx
	push	esi
	push	edi
	push	fs:[0]                          /* each stack has its own handlers */
	sub	esp, 8
	stmxcsr	[esp]
	fnstcw	[esp + 4]
	mov	[eax], esp
	mov	esp, edx
	ldmxcsr	[esp]
	fldcw	[esp + 4]
	add	esp, 8
	pop	fs:[0]
	pop	edi
	pop	esi
	pop	ebx
	pop	ebp
	ret

	.globl	_fiber_entry
_fiber_entry:
	call	_fiber_main
	ud2
