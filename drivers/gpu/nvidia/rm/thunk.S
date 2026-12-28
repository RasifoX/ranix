/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The core's indirect calls go through these names (-mindirect-branch=thunk-extern).
 * Ranix's own code calls directly; so do they. */
.macro thunk reg
	.globl __x86_indirect_thunk_\reg
	.type __x86_indirect_thunk_\reg, @function
__x86_indirect_thunk_\reg:
	jmp *%\reg
.endm
.text
.irp r, rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15
	thunk \r
.endr
/* and returns through this one, in the core for the displays */
	.globl __x86_return_thunk
	.type __x86_return_thunk, @function
__x86_return_thunk:
	ret
.section .note.GNU-stack,"",@progbits
