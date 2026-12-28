/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kexec_stub(rdi = its own page, rsi = the list, rdx = entry, rcx = CR4): runs
 * at its physical address on the identity map, copies every page of the list
 * and jumps to the new kernel. A list page: the next one's address (0: last),
 * the number of pairs, then (destination, source) pairs. */
.section ".rodata"
.code64
.global kexec_stub, kexec_stub_end
.balign 16
kexec_stub:
	endbr64
	cli
	cld
	lea  4096(%rdi), %rsp
	mov  %rdx, %r11
	mov  %rcx, %cr4           /* first: CET holds CR0.WP, PGE the old translations */
	mov  $0x80000011, %eax    /* PG, ET, PE; no write protection, no FPU traps */
	mov  %rax, %cr0
	mov  %cr3, %rax
	mov  %rax, %cr3
	lidt no_idt(%rip)
	mov  %rsi, %rbx
1:	mov  8(%rbx), %rdx
	lea  16(%rbx), %rax
2:	test %rdx, %rdx
	jz   3f
	mov  (%rax), %rdi
	mov  8(%rax), %rsi
	mov  $512, %ecx
	rep  movsq
	add  $16, %rax
	dec  %rdx
	jmp  2b
3:	mov  (%rbx), %rbx
	test %rbx, %rbx
	jnz  1b
	mov  %cr3, %rax
	mov  %rax, %cr3
	xor  %eax, %eax
	xor  %ebp, %ebp
	xor  %edi, %edi
	jmp  *%r11
.balign 8
no_idt:
	.word 0
	.quad 0
kexec_stub_end:
