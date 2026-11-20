/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 CPU: contexts, idle, the counter, caches, user copy, TLS. One CPU
 * for now (the BMIPS4350's second thread comes with SMP). */
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/extable.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <asm/cp0.h>
#include <asm/mmu.h>
#include <asm/cpu.h>

static cpu_context_t cpu0_ctx;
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
	ctx->regs[29] = (uint32_t)stack_top;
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

/* ── caches: index ops over the whole cache are simplest and the caches are
 *    small (24Kc, BMIPS4350: 32-64 KB); line 16 bytes is the smallest here ── */
#define CACHE_LINE 16

void arch_clean_dcache(uintptr_t va, size_t len)
{
	for (uintptr_t a = va & ~(uintptr_t)(CACHE_LINE - 1); a < va + len; a += CACHE_LINE)
		__asm__ volatile("cache 0x19, 0(%0)" :: "r"(a) : "memory");   /* Hit_Writeback_D */
	__asm__ volatile("sync" ::: "memory");
}

void arch_sync_icache(uintptr_t va, size_t len)
{
	arch_clean_dcache(va, len);
	for (uintptr_t a = va & ~(uintptr_t)(CACHE_LINE - 1); a < va + len; a += CACHE_LINE)
		__asm__ volatile("cache 0x10, 0(%0)" :: "r"(a) : "memory");   /* Hit_Invalidate_I */
	__asm__ volatile("sync" ::: "memory");
}

/* the whole I-cache by index (Index_Invalidate_I over a 64 KB kseg0 span) */
void arch_flush_icache_all(void)
{
	for (uintptr_t a = 0x80000000u; a < 0x80010000u; a += CACHE_LINE)
		__asm__ volatile("cache 0x00, 0(%0)" :: "r"(a) : "memory");
	__asm__ volatile("sync" ::: "memory");
}

/* ── user copy: a byte loop whose load and store each fault out through
 *    __ex_table, leaving n the bytes not copied ── */
unsigned long arch_copy_user(void *dst, const void *src, unsigned long n)
{
	unsigned long t;
	__asm__ volatile(
		"	.set push\n	.set noreorder\n"
		"0:	beqz	%[n], 3f\n"
		"	nop\n"
		"1:	lbu	%[t], 0(%[s])\n"
		"2:	sb	%[t], 0(%[d])\n"
		"	addiu	%[s], %[s], 1\n"
		"	addiu	%[d], %[d], 1\n"
		"	b	0b\n"
		"	addiu	%[n], %[n], -1\n"
		"3:\n"
		"	.set pop\n"
		_ASM_EXTABLE("1b", "3b")
		_ASM_EXTABLE("2b", "3b")
		: [n] "+r"(n), [s] "+r"(src), [d] "+r"(dst), [t] "=&r"(t) :: "memory");
	return n;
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
