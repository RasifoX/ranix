/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * x86_64 AP trampoline — copied to physical 0x7000 at runtime.
 * APs start in 16-bit real mode here.
 * Data area at page-relative offset 0xF00.
 *
 * Data layout (at TRAMP_PHYS + DATA_OFF):
 *   +0x00  uint64_t pml4_phys
 *   +0x08  uint64_t apic_ids     (virtual address of cpu_apic_id[], index = cpu id)
 *   +0x10  uint64_t kstacks      (virtual address of ap_kstacks[], each a stack base)
 *   +0x18  uint32_t ncpus        (entries in both tables)
 *   +0x1C  uint32_t kstack_size
 *   +0x20  GDT entries (5 × 8 = 40 bytes)
 *
 * Nothing here is per AP: every AP finds its own index by looking its APIC id up
 * in the table, so an AP that starts late (after the boot CPU has moved on to the
 * next one) still gets its own stack and id, never another AP's. An APIC id not
 * in the table parks.
 *   +0x50  GDT pointer (6 bytes: limit + base)
 */

#define TRAMP_PHYS   0x7000
#define DATA_OFF     0xF00

#define TDATA_PML4    0x00
#define TDATA_APICIDS 0x08
#define TDATA_KSTACKS 0x10
#define TDATA_NCPUS   0x18
#define TDATA_KSSIZE  0x1C

.section ".trampoline", "ax"
.code16
.global trampoline_start
trampoline_start:
	cli
	cld

	xor  %ax, %ax
	mov  %ax, %ds
	mov  %ax, %es
	mov  %ax, %ss

	/* Enable A20 */
	inb  $0x92, %al
	or   $0x02, %al
	outb %al, $0x92

	/* Load minimal 32/64-bit GDT */
	lgdtl (TRAMP_PHYS + DATA_OFF + 0x50)

	/* Enter protected mode */
	mov  %cr0, %eax
	or   $0x01, %eax
	mov  %eax, %cr0

	ljmp $0x08, $(TRAMP_PHYS + .Lpm32 - trampoline_start)

.code32
.Lpm32:
	mov  $0x10, %ax
	mov  %ax, %ds
	mov  %ax, %es
	mov  %ax, %ss
	xor  %ax, %ax
	mov  %ax, %fs
	mov  %ax, %gs

	/* Enable PAE */
	mov  %cr4, %eax
	or   $0x20, %eax
	mov  %eax, %cr4

	/* 5-level paging if the CPU has LA57 (the BSP enabled it the same way);
	 * setup_trampoline() then hands us a PML5 in TDATA_PML4. */
	mov  $7, %eax
	xor  %ecx, %ecx
	cpuid
	test $(1 << 16), %ecx
	jz   .Lno_la57
	mov  %cr4, %eax
	or   $(1 << 12), %eax     /* CR4.LA57 */
	mov  %eax, %cr4
.Lno_la57:

	/* Detect NX (CPUID.80000001:EDX.NX) into edi before we touch cr3/eax. */
	mov  $0x80000001, %eax
	cpuid
	and  $(1 << 20), %edx
	mov  %edx, %edi

	/* Load top-level table (PML5 under 5-level, else PML4) */
	mov  $(TRAMP_PHYS + DATA_OFF + TDATA_PML4), %ebx
	mov  (%ebx), %eax
	mov  %eax, %cr3

	/* Enable LME + NXE (NXE before any NX-tagged PTE is walked). */
	mov  $0xC0000080, %ecx
	rdmsr
	or   $0x100, %eax
	test %edi, %edi
	jz   1f
	or   $0x800, %eax
1:
	wrmsr

	/* Enable paging */
	mov  %cr0, %eax
	or   $0x80000001, %eax
	mov  %eax, %cr0

	ljmp $0x18, $(TRAMP_PHYS + .Llm64 - trampoline_start)

.code64
.Llm64:
	mov  $0x10, %ax
	mov  %ax, %ds
	mov  %ax, %es
	mov  %ax, %ss
	xor  %ax, %ax
	mov  %ax, %fs
	mov  %ax, %gs

	/* Own APIC id: the x2APIC id from CPUID leaf 0xB where there, else the
	 * 8-bit xAPIC id from leaf 1 (the MADT lists the same numbers) */
	xor  %eax, %eax
	cpuid
	mov  %eax, %r8d
	mov  $1, %eax
	cpuid
	shr  $24, %ebx
	mov  %ebx, %r9d
	cmp  $0xB, %r8d
	jb   1f
	mov  $0xB, %eax
	xor  %ecx, %ecx
	cpuid
	test %ebx, %ebx
	jz   1f
	mov  %edx, %r9d
1:
	/* index = position of that id in cpu_apic_id[1..ncpus-1] */
	movabsq $(TRAMP_PHYS + DATA_OFF + TDATA_APICIDS), %rax
	mov  (%rax), %rsi
	movabsq $(TRAMP_PHYS + DATA_OFF + TDATA_NCPUS), %rax
	movl (%rax), %ecx
	mov  $1, %edi
2:
	cmp  %ecx, %edi
	jae  .Lhalt
	cmp  (%rsi,%rdi,4), %r9d
	je   3f
	inc  %edi
	jmp  2b
3:
	/* stack = ap_kstacks[index] + kstack_size */
	movabsq $(TRAMP_PHYS + DATA_OFF + TDATA_KSTACKS), %rax
	mov  (%rax), %rax
	mov  (%rax,%rdi,8), %rsp
	movabsq $(TRAMP_PHYS + DATA_OFF + TDATA_KSSIZE), %rax
	movl (%rax), %eax
	add  %rax, %rsp

	/* cpu_id argument: %edi holds the index */
	/* Call C entry — synchronization happens inside secondary_cpu_main */
	movabsq $secondary_cpu_main, %rax
	call *%rax

.Lhalt:
	cli
	hlt
	jmp  .Lhalt

/* Data area at DATA_OFF */
.org DATA_OFF
trampoline_data:
	.quad 0          /* pml4_phys */
	.quad 0          /* apic_ids */
	.quad 0          /* kstacks */
	.long 0          /* ncpus */
	.long 0          /* kstack_size */

/* GDT at DATA_OFF + 0x20 */
.org (DATA_OFF + 0x20)
trampoline_gdt:
	.quad 0                       /* null */
	.quad 0x00CF9A000000FFFF      /* 32-bit code */
	.quad 0x00CF92000000FFFF      /* 32-bit data */
	.quad 0x00AF9A000000FFFF      /* 64-bit code */
	.quad 0x00AF92000000FFFF      /* 64-bit data */
trampoline_gdt_end:

/* GDT pointer at DATA_OFF + 0x50 */
.org (DATA_OFF + 0x50)
trampoline_gdt_ptr:
	.word (trampoline_gdt_end - trampoline_gdt - 1)
	.long (TRAMP_PHYS + DATA_OFF + 0x20)

.global trampoline_end
trampoline_end:
