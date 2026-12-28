/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* nvk_on_stack(top, fn, a, b, c): fn(a, b, c) on another stack. The frame pointer
 * leads back to the old one. */
	.text
	.globl nvk_on_stack
	.type nvk_on_stack, @function
nvk_on_stack:
	push %rbp
	mov  %rsp, %rbp
	mov  %rdi, %rsp
	mov  %rsi, %rax
	mov  %rdx, %rdi
	mov  %rcx, %rsi
	mov  %r8, %rdx
	call *%rax
	mov  %rbp, %rsp
	pop  %rbp
	ret
	.size nvk_on_stack, . - nvk_on_stack
	.section .note.GNU-stack,"",@progbits
