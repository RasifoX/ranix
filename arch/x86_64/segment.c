/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The user's data segment registers: ds, es, fs and gs, and the bases of fs
 * and gs. 64-bit code needs the bases (fs is its thread pointer, Wine keeps
 * its TEB at gs); 32-bit code goes through ds, es or ss at every access.
 *
 * The kernel uses none of them but gs, whose base swapgs puts aside at entry,
 * so what the user loaded is in the registers until another program's are. A
 * switch reads them into the task that leaves and loads the next one's; a
 * kernel thread has none and leaves them, and a program that comes back after
 * it finds its own (cpu->seg_task, p->seg_cpu).
 *
 * A selector brings its descriptor's base. With a null one the base is what
 * the kernel wrote to the MSR, and user code loading null again zeroes it on
 * most CPUs, which no register shows (rdmsr does, as slowly as a write). So
 * from one program to the next only a base of zero counts as still there. */
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/errno.h>
#include <kernel/extable.h>
#include <asm/cpu.h>
#include <asm/gdt.h>

#define MSR_FS_BASE        0xC0000100U
#define MSR_KERNEL_GS_BASE 0xC0000102U   /* the user's gs base, while the kernel runs */

/* a descriptor's access rights as LAR gives them */
#define AR_USER  0xF000u       /* present, ring 3, a segment: not a gate or a table */
#define AR_CODE  0x0800u
#define AR_RW    0x0200u       /* data: writable */

#define SEG_READ(reg) ({ uint32_t v_; __asm__ volatile("mov %%" #reg ", %0" : "=r"(v_)); (uint16_t)v_; })

/* The selectors a program or its tracer chose: whether one names a segment,
 * and one ring 3 may use, is the CPU's to say, at the load. One it refuses
 * faults there and becomes null, as on Linux. The value is what the register
 * holds then. gs has seg_load_gs (exceptions_asm.S). */
#define SEG_LOAD(reg, sel) ({ \
	uint32_t v_ = (uint16_t)(sel); \
	__asm__ volatile("1:	mov %0, %%" #reg "\n" \
	                 "	jmp 3f\n" \
	                 "2:	xor %0, %0\n" \
	                 "	jmp 1b\n" \
	                 "3:\n" \
	                 _ASM_EXTABLE("1b", "2b") : "+r"(v_) :: "cc"); \
	(uint16_t)v_; })

/* Is ss a stack for ring 3: data it can write? */
int seg_stack_ok(uint16_t ss)
{
	uint32_t ar = 0;   /* no such descriptor for ring 3: left as it is */
	__asm__ volatile("1:	lar %1, %0\n"
	                 "2:\n"
	                 _ASM_EXTABLE("1b", "2b") : "+r"(ar) : "r"((uint32_t)ss | 3) : "cc");
	return (ar & (AR_USER | AR_CODE | AR_RW)) == (AR_USER | AR_RW);
}

static uint64_t base_read(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static void base_write(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static void fs_set(cpu_context_t *c, uint16_t sel, uint64_t base)
{
	if (sel > 3 || SEG_READ(fs) != sel) sel = SEG_LOAD(fs, sel);
	if (sel <= 3 && (base || !c->fs_zero)) base_write(MSR_FS_BASE, base);
	c->fs_zero = sel <= 3 && !base;
}

static void gs_set(cpu_context_t *c, uint16_t sel, uint64_t base)
{
	if (sel > 3 || SEG_READ(gs) != sel) sel = seg_load_gs(sel);
	if (sel <= 3 && (base || !c->gs_zero)) base_write(MSR_KERNEL_GS_BASE, base);
	c->gs_zero = sel <= 3 && !base;
}

/* p's, whatever the registers hold. Interrupts off. */
static void seg_load(cpu_context_t *c, process_t *p)
{
	if (p->user_ds > 3 || SEG_READ(ds) != p->user_ds) SEG_LOAD(ds, p->user_ds);
	if (p->user_es > 3 || SEG_READ(es) != p->user_es) SEG_LOAD(es, p->user_es);
	if (p->tls_base) p->user_fs = 0;   /* a base of its own (CLONE_SETTLS): no selector */
	fs_set(c, p->user_fs, p->tls_base);
	gs_set(c, p->user_gs, p->user_gs_base);
	c->seg_task = p;
	p->seg_cpu = (uint16_t)(c->cpu_id + 1);
}

/* p leaves the CPU, or is copied: its registers into p */
void arch_save_tls(process_t *p)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (c->seg_task != p) return;      /* a kernel thread */
	p->user_ds = SEG_READ(ds);
	p->user_es = SEG_READ(es);
	p->user_fs = SEG_READ(fs);
	p->user_gs = SEG_READ(gs);
	if (p->user_fs) { p->tls_base = 0;     c->fs_zero = 0; }
	if (p->user_gs) { p->user_gs_base = 0; c->gs_zero = 0; }
}

void arch_restore_tls(process_t *p)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (p->pid && !p->kthread && (c->seg_task != p || p->seg_cpu != c->cpu_id + 1)) seg_load(c, p);
	io_bitmap_switch(p);   /* arch/x86_64/ioperm.c: its ports, or none */
}

/* the registers changed behind seg_task: CPU bring-up, S3 */
void seg_forget(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	c->seg_task = NULL;
	c->fs_zero = c->gs_zero = 0;
}

/* p's copy was written (a tracer): it is loaded when p runs next */
void seg_changed(process_t *p)
{
	p->seg_cpu = 0;
}

/* A guest ran on this CPU: the exit left ds, es, fs and gs null, the bases of
 * fs and gs in place. The VMM's were saved before it. */
void seg_after_guest(process_t *p)
{
	gdt_reload();
	if (p->user_ds || p->user_es || p->user_fs || p->user_gs) {
		seg_forget();
		seg_load(arch_get_cpu_ctx(), p);
	}
}

/* Ring 3 code that is no program of its own runs in p's place (a domain,
 * arch/x86_64/domain.c) and can do to these registers what a program can. So
 * it is as if another program had run: p's are put away before and loaded again
 * after, and those a kernel thread found in them are when their owner runs
 * next. Interrupts off. */
void seg_lend(process_t *p)
{
	arch_save_tls(p);
	arch_get_cpu_ctx()->seg_task = NULL;
}

void seg_take_back(process_t *p)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (SEG_READ(fs)) c->fs_zero = 0;
	if (SEG_READ(gs)) c->gs_zero = 0;
	c->seg_task = NULL;                      /* a switch inside may have loaded p's */
	if (p->pid && !p->kthread) seg_load(c, p);
}

void seg_fork(process_t *child, process_t *parent)
{
	if (parent == task_current()) arch_save_tls(parent);
	child->user_ds = parent->user_ds;
	child->user_es = parent->user_es;
	child->user_fs = parent->user_fs;
	child->user_gs = parent->user_gs;
}

/* exec: the new image starts with null selectors and no bases */
void arch_reset_tls(process_t *p)
{
	p->user_ds = p->user_es = p->user_fs = p->user_gs = 0;
	p->tls_base = p->user_gs_base = 0;
	seg_changed(p);
	if (p != task_current()) return;
	uint64_t f = irq_save();
	seg_load(arch_get_cpu_ctx(), p);
	irq_restore(f);
}

/* arch_prctl(2): the FS and GS bases a thread's TLS sits on */
#define ARCH_SET_GS    0x1001
#define ARCH_SET_FS    0x1002
#define ARCH_GET_FS    0x1003
#define ARCH_GET_GS    0x1004
#define ARCH_GET_CPUID 0x1011
#define ARCH_SET_CPUID 0x1012

long sys_arch_prctl(int code, uint64_t addr)
{
	process_t *me = task_current();
	uint64_t f, v;
	switch (code) {
	case ARCH_SET_FS:
	case ARCH_SET_GS:
		/* wrmsr #GPs in ring 0 on a non-canonical base */
		if (!access_ok((void *)addr, 0)) return -EPERM;
		f = irq_save();
		if (code == ARCH_SET_FS) {
			me->user_fs = 0;
			me->tls_base = addr;
			fs_set(arch_get_cpu_ctx(), 0, addr);
		} else {
			me->user_gs = 0;
			me->user_gs_base = addr;
			gs_set(arch_get_cpu_ctx(), 0, addr);
		}
		irq_restore(f);
		return 0;
	/* the base in use, which user code may have changed by loading a selector */
	case ARCH_GET_FS:
	case ARCH_GET_GS:
		v = base_read(code == ARCH_GET_FS ? MSR_FS_BASE : MSR_KERNEL_GS_BASE);
		return copy_to_user((void *)addr, &v, sizeof v) ? -EFAULT : 0;
	/* CPUID is always allowed here, and turning it off needs CPUID faulting,
	 * which Ranix does not use: ENODEV, as Linux without
	 * X86_FEATURE_CPUID_FAULT (LTP arch_prctl01) */
	case ARCH_GET_CPUID: return 1;
	case ARCH_SET_CPUID: return -ENODEV;
	default:             return -EINVAL;
	}
}
