/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/hal.h>
#include <kernel/extable.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/errno.h>

static cpu_context_t early_cpu_ctx;

void arch_halt(void)  { __asm__ volatile("wfi"); }

void arch_idle_deep(volatile int *flag, int deep) { (void)deep; arch_idle_halt(flag); }
/* arch_tick_slow: the generic timer driver (drivers/irqchip/arm-timer) */
int arch_idle_get(void) { return 0; }
int arch_idle_set(int n) { (void)n; return -22; }
int  arch_fw_lock(uint32_t timeout_ms) { (void)timeout_ms; return 0; }
void arch_fw_unlock(void) { }
int  arch_fw_oem(char oem[7], char table[9]) { oem[0] = table[0] = 0; return -ENODEV; }

void arch_idle_halt(volatile int *flag)
{
	/* Mask IRQs, then re-check: a wakeup that already set *flag is now seen with
	 * no race. wfi still wakes on a pending physical IRQ even with PSTATE.I set
	 * (it is an architectural wakeup event), so a resched IPI that lands while
	 * masked breaks the wfi; we then unmask and the handler runs. */
	__asm__ volatile("msr daifset, #2" ::: "memory");
	if (*flag) { __asm__ volatile("msr daifclr, #2" ::: "memory"); return; }
	__asm__ volatile("wfi");
	__asm__ volatile("msr daifclr, #2" ::: "memory");
}

/* A voluntary switch: schedule() lets even a busier task have the CPU (an
 * interrupt's reschedule may leave a lighter task running, see schedule()) */
void arch_yield(void)
{
	process_t *c = task_current();
	if (c) c->yielding = 1;
	__asm__ volatile("svc #0");
}

void arch_cpu_init(void)
{
	/* Use early context until sched_init sets up proper per-CPU areas */
	__asm__ volatile("msr tpidr_el1, %0" :: "r"(&early_cpu_ctx));

	/* enable FP/SIMD access */
	uint64_t cpacr;
	__asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
	cpacr |= (0x3ULL << 20);
	__asm__ volatile("msr cpacr_el1, %0" :: "r"(cpacr));
	__asm__ volatile("isb");
}

cpu_context_t *arch_get_cpu_ctx(void)
{
	cpu_context_t *ctx;
	__asm__ volatile("mrs %0, tpidr_el1" : "=r"(ctx));
	return ctx;
}

void arch_context_init(arch_context_t *ctx, void (*entry)(void), uint64_t stack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->elr  = (uint64_t)entry;
	ctx->spsr = ARCH_SPSR_KERNEL_TASK;
	ctx->sp   = stack_top;
}

void arch_context_init_user(arch_context_t *ctx, uint64_t entry, uint64_t ustack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->elr  = entry;
	ctx->spsr = ARCH_SPSR_USER_TASK;  /* EL0t */
	ctx->sp   = ustack_top;
}

void arch_set_user_kstack(uint64_t kstack_top)
{
	(void)kstack_top;
}

void arch_save_tls(process_t *p)
{
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(p->tls_base));
}

/* no per-task arch state beyond the TLS registers */
void arch_task_fork(process_t *child, const process_t *parent) { (void)child; (void)parent; }
void arch_task_release(process_t *p) { (void)p; }

void arch_restore_tls(process_t *p)
{
	__asm__ volatile("msr tpidr_el0, %0" :: "r"(p->tls_base));
}
void arch_core_regs(uint64_t *r, const arch_context_t *c)
{
	for (int i = 0; i < 31; i++) r[i] = c->regs[i];
	r[31] = c->sp; r[32] = c->elr; r[33] = c->spsr;
}

/* cntvct is user-readable (EL0 access enabled at cpu init) */
int arch_vdso_counter(uint32_t *mult, uint32_t *shift)
{
	uint64_t frq;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	if (!frq) return -1;
	*shift = 20;
	*mult = (uint32_t)((1000000000ULL << 20) / frq);
	return 0;
}

uint64_t arch_counter_ns(uint64_t cnt) { (void)cnt; return 0; }

/* 8 bytes at a time while 8 are left; an 8-byte access that faults (it may
 * straddle into an unmapped page) falls back to bytes, so the count left stays
 * exact */
unsigned long arch_copy_user(void *dst, const void *src, unsigned long n)
{
	__asm__ volatile(
	".Lcu_w%=:\n"
	"	cmp	%[n], #8\n"
	"	b.lo	.Lcu_loop%=\n"
	".Lcu_wld%=:\n"
	"	ldr	x8, [%[src]]\n"
	".Lcu_wst%=:\n"
	"	str	x8, [%[dst]]\n"
	"	add	%[src], %[src], #8\n"
	"	add	%[dst], %[dst], #8\n"
	"	sub	%[n], %[n], #8\n"
	"	b	.Lcu_w%=\n"
	".Lcu_loop%=:\n"
	"	cbz	%[n], .Lcu_out%=\n"
	".Lcu_ld%=:\n"
	"	ldrb	w8, [%[src]]\n"
	".Lcu_st%=:\n"
	"	strb	w8, [%[dst]]\n"
	"	add	%[src], %[src], #1\n"
	"	add	%[dst], %[dst], #1\n"
	"	sub	%[n], %[n], #1\n"
	"	b	.Lcu_loop%=\n"
	".Lcu_out%=:\n"
	_ASM_EXTABLE(".Lcu_wld%=", ".Lcu_loop%=")
	_ASM_EXTABLE(".Lcu_wst%=", ".Lcu_loop%=")
	_ASM_EXTABLE(".Lcu_ld%=", ".Lcu_out%=")
	_ASM_EXTABLE(".Lcu_st%=", ".Lcu_out%=")
	: [n] "+r"(n), [src] "+r"(src), [dst] "+r"(dst)
	:: "x8", "memory", "cc");
	return n;
}

int arch_cas_user(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen)
{
	int rc = -1;
	uint32_t cur = 0, fail;
	__asm__ volatile(
	"1:	ldaxr	%w[cur], [%[p]]\n"
	"	cmp	%w[cur], %w[old]\n"
	"	b.ne	3f\n"
	"2:	stlxr	%w[fail], %w[new], [%[p]]\n"
	"	cbnz	%w[fail], 1b\n"
	"	dmb	ish\n"
	"3:	mov	%w[rc], #0\n"
	"4:\n"
	_ASM_EXTABLE("1b", "4b")
	_ASM_EXTABLE("2b", "4b")
	: [rc] "+r"(rc), [cur] "+&r"(cur), [fail] "=&r"(fail)
	: [p] "r"(uaddr), [old] "r"(old), [new] "r"(new) : "memory", "cc");
	*seen = cur;
	return rc;
}

/* /proc/cpuinfo after "processor": the Cortex-A72 the boards carry, Linux's
 * arm64 field names */
void arch_cpuinfo(arch_text_t *t, int cpu)
{
	(void)cpu;
	t->str(t->c, "BogoMIPS\t: 100.00\n");
	t->str(t->c, "Features\t: fp asimd\n");
	t->str(t->c, "CPU implementer\t: 0x41\n");
	t->str(t->c, "CPU architecture: 8\n");
	t->str(t->c, "CPU variant\t: 0x0\n");
	t->str(t->c, "CPU part\t: 0xd08\n");
	t->str(t->c, "CPU revision\t: 3\n\n");
}

/* exec: the new image starts with no TLS base */
void arch_reset_tls(process_t *p)
{
	(void)p;
	__asm__ volatile("msr tpidr_el0, xzr");
}

/* monotonic ns from the generic counter (EL1 may always read cntvct_el0);
 * split-divide so cnt * 1e9 cannot overflow */
uint64_t arch_mono_ns(void)
{
	uint64_t cnt, frq;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	if (!frq) return 0;
	return (cnt / frq) * 1000000000ULL + ((cnt % frq) * 1000000000ULL) / frq;
}
