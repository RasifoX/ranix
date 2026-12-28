/* SPDX-License-Identifier: EUPL-1.2 */
/* atomic32.S: the Interlocked functions, which 64-bit compilers make themselves and 32-bit programs import */
	.intel_syntax noprefix
	.text

.macro EXPORTED name
	.globl	_\name
	.section .drectve, "yn"
	.ascii	" -export:\name"
	.text
_\name:
.endm

EXPORTED InterlockedIncrement@4
	mov	ecx, [esp + 4]
	mov	eax, 1
	lock xadd [ecx], eax
	inc	eax
	ret	4
EXPORTED InterlockedDecrement@4
	mov	ecx, [esp + 4]
	or	eax, -1
	lock xadd [ecx], eax
	dec	eax
	ret	4
EXPORTED InterlockedExchange@8
	mov	ecx, [esp + 4]
	mov	eax, [esp + 8]
	xchg	[ecx], eax
	ret	8
EXPORTED InterlockedExchangeAdd@8
	mov	ecx, [esp + 4]
	mov	eax, [esp + 8]
	lock xadd [ecx], eax
	ret	8
/* address, new, expected */
EXPORTED InterlockedCompareExchange@12
	mov	ecx, [esp + 4]
	mov	edx, [esp + 8]
	mov	eax, [esp + 12]
	lock cmpxchg [ecx], edx
	ret	12
EXPORTED InterlockedCompareExchange64@20
	push	ebx
	push	esi
	mov	esi, [esp + 12]
	mov	ebx, [esp + 16]
	mov	ecx, [esp + 20]
	mov	eax, [esp + 24]
	mov	edx, [esp + 28]
	lock cmpxchg8b [esi]
	pop	esi
	pop	ebx
	ret	20
