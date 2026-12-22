/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 CPU: contexts, idle, the counter, caches, user copy, TLS. One CPU
 * for now (the BMIPS4350's second thread comes with SMP). */
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/irq.h>
#include <kernel/extable.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <kernel/mm/pmm.h>
#include <asm/cp0.h>
#include <asm/mmu.h>
#include <kernel/mm/mmu.h>
#include <asm/cpu.h>

static cpu_context_t cpu0_ctx;
static void cache_geometry(void);
/* where entry from user mode finds this CPU's kernel stack top */
uint8_t **mips_kstack_slot = &cpu0_ctx.kstack_top;
void mips_vectors_install(void);

/* Count ticks at half the pipeline clock on these cores; the board says how fast */
uint32_t mips_count_hz = 100000000u;

void arch_halt(void) { __asm__ volatile("wait"); }
void arch_idle_deep(volatile int *flag, int deep) { (void)deep; arch_idle_halt(flag); }
int  arch_idle_get(void) { return 0; }
int  arch_idle_set(int n) { (void)n; return -EINVAL; }
int  arch_fw_lock(uint32_t timeout_ms) { (void)timeout_ms; return 0; }
void arch_fw_unlock(void) { }
int  arch_fw_oem(char oem[7], char table[9]) { oem[0] = table[0] = 0; return -ENODEV; }

/* Not every core ends 'wait' on an interrupt it may not take (QEMU's 24Kc
 * does not), so interrupts go on first. A wakeup landing between the flag
 * test and the wait is handled at once and the wait lasts to the next tick
 * at most (1 ms). */
void arch_idle_halt(volatile int *flag)
{
	irq_enable();
	if (!*flag) __asm__ volatile("wait");
}

void arch_yield(void)
{
	process_t *c = task_current();
	if (c) c->yielding = 1;
	__asm__ volatile("syscall" ::: "memory");
}

void arch_cpu_init(void)
{
	cpu0_ctx.self = &cpu0_ctx;
	cache_geometry();
	mips_vectors_install();
	/* timer and all lines unmasked at the CPU; Status.IE decides */
	write_c0(12, (read_c0(12) & ~(ST_BEV | ST_IE)) | ST_IM);
}

cpu_context_t *arch_get_cpu_ctx(void) { return &cpu0_ctx; }

void arch_context_init(arch_context_t *ctx, void (*entry)(void), uint64_t stack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->epc = (uint32_t)(uintptr_t)entry;
	ctx->status = ST_IM | ST_IE | ST_EXL;          /* kernel mode once eret clears EXL */
	ctx->regs[29] = (uint32_t)stack_top - 16;      /* o32: the callee's argument save area */
}

void arch_context_init_user(arch_context_t *ctx, uint64_t entry, uint64_t ustack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->epc = (uint32_t)entry;
	ctx->status = ST_IM | ST_IE | ST_EXL | ST_KSU_U;
	ctx->regs[29] = (uint32_t)ustack_top;
}

void arch_set_user_kstack(uint64_t kstack_top) { cpu0_ctx.kstack_top = (uint8_t *)(uintptr_t)kstack_top; }

/* TLS is the rdhwr $29 value the RI handler hands back: p->tls_base itself */
void arch_save_tls(process_t *p)    { (void)p; }
void arch_restore_tls(process_t *p) { (void)p; }
void arch_task_fork(process_t *child, const process_t *parent) { (void)child; (void)parent; }
void arch_task_release(process_t *p) { (void)p; }
void arch_reset_tls(process_t *p)   { p->tls_base = 0; }

void arch_core_regs(uint64_t *r, const arch_context_t *c)
{
	for (int i = 0; i < 32; i++) r[6 + i] = c->regs[i];
	r[38] = c->lo; r[39] = c->hi; r[40] = c->epc;
	r[41] = c->badvaddr; r[42] = c->status; r[43] = c->cause;
}

/* ── the counter: CP0 Count widened to 64 bits ─────────────────────────── */
static uint32_t cnt_last, cnt_high;

uint64_t arch_counter(void)
{
	uint64_t f = irq_save();
	uint32_t now = read_c0(9);
	if (now < cnt_last) cnt_high++;
	cnt_last = now;
	uint64_t v = (uint64_t)cnt_high << 32 | now;
	irq_restore(f);
	return v;
}

uint64_t arch_mono_ns(void)
{
	uint64_t c = arch_counter();
	return c / mips_count_hz * 1000000000ULL + (c % mips_count_hz) * 1000000000ULL / mips_count_hz;
}

/* Count is not readable from user mode here: the vDSO keeps the tick base */
int arch_vdso_counter(uint32_t *mult, uint32_t *shift) { (void)mult; (void)shift; return -1; }
uint64_t arch_counter_ns(uint64_t cnt) { (void)cnt; return 0; }

/* ── caches ────────────────────────────────────────────────────────────
 * Geometry from Config1. Where a D-cache way is larger than a page (the
 * BMIPS4350's is), one physical page can sit in the cache under two indexes,
 * the kernel's kseg0 one and a user mapping's: they would not see each other's
 * writes. User pages are allocated at the colour of their address
 * (pmm_alloc_colour), so the two views are one; a page mapped at another
 * colour is written back and dropped by index when its mapping comes and goes
 * (mips_cache_user_page), and the whole cache wherever a space's pages change
 * hands at once (mips_cache_sync_all). QEMU has no caches to speak of. */
static uint32_t d_line = 16, d_size = 16384, i_line = 16, i_size = 16384;
int mips_cache_aliases;
static uint32_t d_colours = 1;   /* pages per D-cache way where it aliases */

static void cache_geometry(void)
{
	uint32_t c1;
	__asm__ volatile("mfc0 %0, $16, 1" : "=r"(c1));
	uint32_t il = (c1 >> 19) & 7, is = (c1 >> 22) & 7, ia = (c1 >> 16) & 7;
	uint32_t dl = (c1 >> 10) & 7, ds = (c1 >> 13) & 7, da = (c1 >> 7) & 7;
	if (il) { i_line = 2u << il; i_size = (64u << is) * i_line * (ia + 1); }
	if (dl) { d_line = 2u << dl; d_size = (64u << ds) * d_line * (da + 1); }
	mips_cache_aliases = dl && (64u << ds) * d_line > PAGE_SIZE;
	if (mips_cache_aliases) d_colours = (64u << ds) * d_line / PAGE_SIZE;
	kprintf(KERN_INFO "mips: icache %u KB line %u, dcache %u KB line %u %u-way%s\n",
	        i_size >> 10, i_line, d_size >> 10, d_line, da + 1,
	        mips_cache_aliases ? ", aliasing" : "");
}

/* for code that must handle the caches itself (kexec's last stub) */
void mips_cache_geometry(uint32_t *dsize, uint32_t *dline, uint32_t *isize, uint32_t *iline)
{
	*dsize = d_size; *dline = d_line; *isize = i_size; *iline = i_line;
}

static void dcache_wbinv_all(void)
{
	for (uintptr_t a = 0x80000000u; a < 0x80000000u + d_size; a += d_line)
		__asm__ volatile("cache 0x01, 0(%0)" :: "r"(a) : "memory");   /* Index_Writeback_Inv_D */
	__asm__ volatile("sync" ::: "memory");
}

void arch_flush_icache_all(void)
{
	for (uintptr_t a = 0x80000000u; a < 0x80000000u + i_size; a += i_line)
		__asm__ volatile("cache 0x00, 0(%0)" :: "r"(a) : "memory");   /* Index_Invalidate_I */
	__asm__ volatile("sync" ::: "memory");
}

/* every view of every page consistent with memory (aliasing caches) */
void mips_cache_sync_all(void)
{
	if (!mips_cache_aliases) return;
	dcache_wbinv_all();
	arch_flush_icache_all();
}

/* pages per D-cache way: the colours a page can take (include/kernel/mm/pmm.h) */
uint32_t arch_cache_colours(void) { return d_colours; }

/* A user mapping of pa at va comes or goes. At the page's own colour the user
 * and the kernel share the cache lines: nothing to do for data, and only for
 * code is the kernel's view written back for the I-cache to fetch. At another
 * colour the lines the mapping can occupy, in every way, are written back and
 * dropped by index, whichever page sits there, and the kernel's view too. */
void mips_cache_user_page(uint32_t va, uint64_t pa, int exec)
{
	if (!mips_cache_aliases) return;
	uint32_t c1, ways, waysize, ioff;
	__asm__ volatile("mfc0 %0, $16, 1" : "=r"(c1));
	ways = ((c1 >> 7) & 7) + 1;
	waysize = d_size / ways;
	ioff = va & (waysize - 1) & ~(uint32_t)(PAGE_SIZE - 1);
	int same = ioff == ((uint32_t)pa & (waysize - 1) & ~(uint32_t)(PAGE_SIZE - 1));
	if (same && !exec) return;
	for (uint32_t w = 0; !same && w < ways; w++)
		for (uint32_t o = 0; o < PAGE_SIZE; o += d_line)
			__asm__ volatile("cache 0x01, 0(%0)" :: "r"(0x80000000u + w * waysize + ioff + o) : "memory");
	/* the kernel's own view of the page: written back, gone from the cache */
	uintptr_t k = (uintptr_t)PHYS_TO_VIRT(pa);
	for (uint32_t o = 0; o < PAGE_SIZE; o += d_line)
		__asm__ volatile("cache 0x15, 0(%0)" :: "r"(k + o) : "memory");   /* Hit_Writeback_Inv_D */
	if (exec) {
		uint32_t iways = ((c1 >> 16) & 7) + 1, iwaysize = i_size / iways;
		uint32_t ii = va & (iwaysize - 1) & ~(uint32_t)(PAGE_SIZE - 1);
		for (uint32_t w = 0; w < iways; w++)
			for (uint32_t o = 0; o < PAGE_SIZE; o += i_line)
				__asm__ volatile("cache 0x00, 0(%0)" :: "r"(0x80000000u + w * iwaysize + ii + o) : "memory");
	}
	__asm__ volatile("sync" ::: "memory");
}

/* one page's lines: the kernel's view written back, the task's I lines dropped */
void arch_sync_icache_page(uint64_t pa, uint64_t uva)
{
	if (!mips_cache_aliases) { arch_sync_icache((uintptr_t)PHYS_TO_VIRT(pa), PAGE_SIZE); return; }
	mips_cache_user_page((uint32_t)uva, pa, 1);
}

void arch_clean_dcache(uintptr_t va, size_t len)
{
	if (mips_cache_aliases) {   /* this view written back and dropped: no other view sees stale lines */
		for (uintptr_t l = va & ~(uintptr_t)(d_line - 1); l < va + len; l += d_line)
			__asm__ volatile("cache 0x15, 0(%0)" :: "r"(l) : "memory");   /* Hit_Writeback_Inv_D */
		__asm__ volatile("sync" ::: "memory");
		return;
	}
	for (uintptr_t a = va & ~(uintptr_t)(d_line - 1); a < va + len; a += d_line)
		__asm__ volatile("cache 0x19, 0(%0)" :: "r"(a) : "memory");   /* Hit_Writeback_D */
	__asm__ volatile("sync" ::: "memory");
}

void arch_sync_icache(uintptr_t va, size_t len)
{
	if (mips_cache_aliases) {   /* the user's index of this code is unknown here: all of I */
		arch_clean_dcache(va, len);
		arch_flush_icache_all();
		return;
	}
	arch_clean_dcache(va, len);
	for (uintptr_t a = va & ~(uintptr_t)(i_line - 1); a < va + len; a += i_line)
		__asm__ volatile("cache 0x10, 0(%0)" :: "r"(a) : "memory");   /* Hit_Invalidate_I */
	__asm__ volatile("sync" ::: "memory");
}

/* ── user copy: words while both ends are aligned and four bytes are left,
 *    then bytes. Each load and store can fault out through __ex_table: a word
 *    that faults (it may cross into an unmapped page) falls back to bytes,
 *    so n is exactly the bytes not copied. ── */
unsigned long arch_copy_user(void *dst, const void *src, unsigned long n)
{
	unsigned long t, a;
	__asm__ volatile(
		"	.set push\n	.set noreorder\n"
		"	or	%[a], %[s], %[d]\n"
		"	andi	%[a], %[a], 3\n"
		"	bnez	%[a], 2f\n"
		"	nop\n"
		"0:	sltiu	%[a], %[n], 4\n"
		"	bnez	%[a], 2f\n"
		"	nop\n"
		"10:	lw	%[t], 0(%[s])\n"
		"11:	sw	%[t], 0(%[d])\n"
		"	addiu	%[s], %[s], 4\n"
		"	addiu	%[d], %[d], 4\n"
		"	b	0b\n"
		"	addiu	%[n], %[n], -4\n"
		"2:	beqz	%[n], 3f\n"
		"	nop\n"
		"20:	lbu	%[t], 0(%[s])\n"
		"21:	sb	%[t], 0(%[d])\n"
		"	addiu	%[s], %[s], 1\n"
		"	addiu	%[d], %[d], 1\n"
		"	b	2b\n"
		"	addiu	%[n], %[n], -1\n"
		"3:\n"
		"	.set pop\n"
		_ASM_EXTABLE("10b", "2b")
		_ASM_EXTABLE("11b", "2b")
		_ASM_EXTABLE("20b", "3b")
		_ASM_EXTABLE("21b", "3b")
		: [n] "+r"(n), [s] "+r"(src), [d] "+r"(dst), [t] "=&r"(t), [a] "=&r"(a) :: "memory");
	return n;
}

int arch_cas_user(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen)
{
	int rc = -1;
	uint32_t cur = 0, t;
	__asm__ volatile(
		"	.set push\n	.set noreorder\n"
		"	sync\n"
		"1:	ll	%[cur], 0(%[p])\n"
		"	bne	%[cur], %[old], 3f\n"
		"	move	%[t], %[new]\n"
		"2:	sc	%[t], 0(%[p])\n"
		"	beqz	%[t], 1b\n"
		"	nop\n"
		"	sync\n"
		"3:	move	%[rc], $0\n"
		"4:\n"
		"	.set pop\n"
		_ASM_EXTABLE("1b", "4b")
		_ASM_EXTABLE("2b", "4b")
		: [rc] "+r"(rc), [cur] "+&r"(cur), [t] "=&r"(t)
		: [p] "r"(uaddr), [old] "r"(old), [new] "r"(new) : "memory");
	*seen = cur;
	return rc;
}

void arch_cpuinfo(arch_text_t *t, int cpu)
{
	(void)cpu;
	t->str(t->c, "system type\t\t: ");
	t->str(t->c, "MIPS\n");
	t->str(t->c, "cpu model\t\t: MIPS32 PRId 0x");
	static const char hx[] = "0123456789abcdef";
	uint32_t prid = read_c0(15);
	char b[9];
	for (int i = 0; i < 8; i++) b[i] = hx[(prid >> (28 - 4 * i)) & 15];
	b[8] = 0;
	t->str(t->c, b);
	t->str(t->c, "\nBogoMIPS\t\t: ");
	t->u64(t->c, mips_count_hz * 2 / 1000000);
	t->str(t->c, ".00\nisa\t\t\t: mips1 mips2 mips32r1\n\n");
}

/* No frame chain to follow: gcc's mips frames keep $ra and $fp wherever each
 * function's prologue put them (include/kernel/hal.h) */
int arch_frame_step(uintptr_t *fp, uintptr_t *ret) { (void)fp; (void)ret; return 0; }
