/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Copying and filling memory, 64 bytes at a time through general registers: the
 * kernel does not use the vector ones, which hold the program's values. Unaligned
 * accesses are fine on Normal memory; the destination is aligned to 16 first
 * where the length pays for it. Not for device memory. */

/* One instruction that may fault on a user address, and where it goes on then. */
.macro user_op fixup, insn:vararg
.Luser_\@:
	\insn
	.pushsection .__ex_table, "a"
	.balign 8
	.quad .Luser_\@, \fixup
	.popsection
.endm
.macro kernel_op fixup, insn:vararg
	\insn
.endm

/* Copy x2 bytes from x1 to x0. x0, x1 and x2 move on together, and only after a
 * step's last access: after a fault they say exactly what is left. Loads of a
 * step come before its stores. Uses x3-x10. */
.macro copy_body op, fixup
	cmp	x2, #256
	b.lo	2f
	/* 16 bytes, then on to the next 16-byte boundary of the destination */
	\op	\fixup, ldp	x3, x4, [x1]
	\op	\fixup, stp	x3, x4, [x0]
	and	x5, x0, #15
	mov	x6, #16
	sub	x5, x6, x5
	add	x0, x0, x5
	add	x1, x1, x5
	sub	x2, x2, x5
1:	\op	\fixup, ldp	x3, x4, [x1]
	\op	\fixup, ldp	x5, x6, [x1, #16]
	\op	\fixup, ldp	x7, x8, [x1, #32]
	\op	\fixup, ldp	x9, x10, [x1, #48]
	\op	\fixup, stp	x3, x4, [x0]
	\op	\fixup, stp	x5, x6, [x0, #16]
	\op	\fixup, stp	x7, x8, [x0, #32]
	\op	\fixup, stp	x9, x10, [x0, #48]
	add	x1, x1, #64
	add	x0, x0, #64
	sub	x2, x2, #64
2:	cmp	x2, #64
	b.hs	1b
	tbz	x2, #5, 3f
	\op	\fixup, ldp	x3, x4, [x1]
	\op	\fixup, ldp	x5, x6, [x1, #16]
	\op	\fixup, stp	x3, x4, [x0]
	\op	\fixup, stp	x5, x6, [x0, #16]
	add	x1, x1, #32
	add	x0, x0, #32
	sub	x2, x2, #32
3:	tbz	x2, #4, 4f
	\op	\fixup, ldp	x3, x4, [x1]
	\op	\fixup, stp	x3, x4, [x0]
	add	x1, x1, #16
	add	x0, x0, #16
	sub	x2, x2, #16
4:	tbz	x2, #3, 5f
	\op	\fixup, ldr	x3, [x1]
	\op	\fixup, str	x3, [x0]
	add	x1, x1, #8
	add	x0, x0, #8
	sub	x2, x2, #8
5:	tbz	x2, #2, 6f
	\op	\fixup, ldr	w3, [x1]
	\op	\fixup, str	w3, [x0]
	add	x1, x1, #4
	add	x0, x0, #4
	sub	x2, x2, #4
6:	tbz	x2, #1, 7f
	\op	\fixup, ldrh	w3, [x1]
	\op	\fixup, strh	w3, [x0]
	add	x1, x1, #2
	add	x0, x0, #2
	sub	x2, x2, #2
7:	cbz	x2, 8f
	\op	\fixup, ldrb	w3, [x1]
	\op	\fixup, strb	w3, [x0]
	sub	x2, x2, #1
8:
.endm

.section .text

/* void mem_copy(void *dst, const void *src, size_t n), the two apart */
.balign 64
.global mem_copy
.type mem_copy, %function
mem_copy:
	copy_body kernel_op, 0
	ret
.size mem_copy, . - mem_copy

/* unsigned long arch_copy_user(void *dst, const void *src, unsigned long n):
 * the bytes not copied. A step that faults is done again byte by byte, up to the
 * one that faults by itself. */
.balign 64
.global arch_copy_user
.type arch_copy_user, %function
arch_copy_user:
	copy_body user_op, .Lcu_bytes
	mov	x0, x2
	ret
.Lcu_bytes:
	cbz	x2, .Lcu_out
	user_op	.Lcu_out, ldrb	w3, [x1]
	user_op	.Lcu_out, strb	w3, [x0]
	add	x1, x1, #1
	add	x0, x0, #1
	sub	x2, x2, #1
	b	.Lcu_bytes
.Lcu_out:
	mov	x0, x2
	ret
.size arch_copy_user, . - arch_copy_user

/* void mem_fill(void *dst, uint64_t pattern, size_t n), n >= 64: the pattern is
 * the byte repeated. Zeroes go a cache block at a time (dc zva), which on most
 * CPUs takes the line without reading it from memory first. */
.balign 64
.global mem_fill
.type mem_fill, %function
mem_fill:
	add	x4, x0, x2              /* the end */
	stp	x1, x1, [x0]
	add	x3, x0, #16
	bic	x3, x3, #15             /* where the aligned part starts */
	cbnz	x1, 3f
	mrs	x5, dczid_el0
	tbnz	x5, #4, 3f              /* not allowed */
	mov	x6, #4
	lsl	x6, x6, x5              /* the block's bytes: 4 << BS (the rest of the register is 0) */
	cmp	x2, x6, lsl #2
	b.lo	3f
	sub	x7, x6, #1
1:	tst	x3, x7                  /* on to a block's start */
	b.eq	2f
	stp	xzr, xzr, [x3], #16
	b	1b
2:	sub	x8, x4, x6              /* the last place a whole block fits */
20:	dc	zva, x3
	add	x3, x3, x6
	cmp	x3, x8
	b.ls	20b
3:	sub	x8, x4, #64
	cmp	x3, x8
	b.hi	5f
4:	stp	x1, x1, [x3]
	stp	x1, x1, [x3, #16]
	stp	x1, x1, [x3, #32]
	stp	x1, x1, [x3, #48]
	add	x3, x3, #64
	cmp	x3, x8
	b.ls	4b
5:	/* less than 64 are left: the last 64, some of them again */
	stp	x1, x1, [x8]
	stp	x1, x1, [x8, #16]
	stp	x1, x1, [x8, #32]
	stp	x1, x1, [x8, #48]
	ret
.size mem_fill, . - mem_fill
