/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SCTLR_EL1 in full: its value out of reset is the CPU maker's or the firmware's.
 * Everything not named here is off. */
#define SCTLR_M     (1 << 0)    /* MMU */
#define SCTLR_C     (1 << 2)    /* data cache */
#define SCTLR_SA    (1 << 3)    /* a misaligned stack pointer faults, at EL1 */
#define SCTLR_SA0   (1 << 4)    /*  and at EL0 */
#define SCTLR_EOS   (1 << 11)   /* an exception return synchronizes, and an entry */
#define SCTLR_EIS   (1 << 22)
#define SCTLR_I     (1 << 12)   /* instruction cache */
#define SCTLR_DZE   (1 << 14)   /* programs may: dc zva, which memset clears with, */
#define SCTLR_UCT   (1 << 15)   /*  read ctr_el0 (cache line sizes), */
#define SCTLR_nTWI  (1 << 16)   /*  wfi and */
#define SCTLR_nTWE  (1 << 18)   /*  wfe, which spin loops wait with, */
#define SCTLR_UCI   (1 << 26)   /*  clean and invalidate caches (__clear_cache) */
#define SCTLR_TSCXT (1 << 20)   /* scxtnum_el0 traps */
#define SCTLR_SPAN  (1 << 23)   /* an exception leaves PSTATE.PAN as it is */
#define SCTLR_nTLSMD (1 << 28)  /* 32-bit load and store multiple as ever */
#define SCTLR_LSMAOE (1 << 29)
#define SCTLR_ON (SCTLR_M | SCTLR_C | SCTLR_SA | SCTLR_SA0 | SCTLR_EOS | SCTLR_EIS | \
	SCTLR_I | SCTLR_DZE | SCTLR_UCT | SCTLR_nTWI | SCTLR_nTWE | SCTLR_UCI | \
	SCTLR_TSCXT | SCTLR_SPAN | SCTLR_nTLSMD | SCTLR_LSMAOE)

.section ".text.boot", "ax"
.global enable_mmu

/* enable_mmu(uint64_t ttbr0_phys, uint64_t ttbr1_phys) */
enable_mmu:
	ldr x2, =0x000000000044FF00
	msr mair_el1, x2

	ldr x2, =0xB7103510		/* T0SZ=16 T1SZ=16 (48-bit VA, 4-level) TG0=4KB TG1=4KB */
	/* IPS: as many physical address bits as this CPU has (PARange, the same
	 * coding), up to the 48 a descriptor holds. An address past it faults. */
	mrs x3, id_aa64mmfr0_el1
	and x3, x3, #0xf
	mov x4, #5
	cmp x3, x4
	csel x3, x3, x4, lo
	orr x2, x2, x3, lsl #32
	msr tcr_el1, x2
	isb

	msr ttbr0_el1, x0
	msr ttbr1_el1, x1
	isb

	ic  iallu
	tlbi vmalle1is
	dsb sy
	isb

	ldr x2, =SCTLR_ON
	msr sctlr_el1, x2
	isb

	ret

/*
 * inval_dcache_region(x9 = start, x10 = size) — invalidate by VA to PoC.
 * Clobbers x9-x13. Used by secondaries to drop stale clean lines for the
 * page tables (primary wrote them caches-off, so no coherency snoop reached
 * this core) before turning the MMU on with cacheable table walks.
 */
.global inval_dcache_region
inval_dcache_region:
	add  x10, x9, x10
	mrs  x11, ctr_el0
	ubfx x11, x11, #16, #4   /* DminLine: log2(words per line) */
	mov  x12, #4
	lsl  x12, x12, x11       /* line size in bytes */
	sub  x13, x12, #1
	bic  x9, x9, x13         /* align start down to a line */
1:	dc   ivac, x9
	add  x9, x9, x12
	cmp  x9, x10
	b.lo 1b
	dsb  sy
	isb
	ret
