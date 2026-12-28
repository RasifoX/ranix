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
 * from one program to the next only a base of zero counts as still there.
 *
 * Three descriptors are the thread's own, for a base that 32-bit code can reach
 * (set_thread_area): they go into the CPU's table before any selector is looked
 * up in it. */
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/errno.h>
#include <kernel/extable.h>
#include <asm/cpu.h>
#include <asm/gdt.h>
#include <asm/ldt.h>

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
	gdt_tls_load(p->tls_desc);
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
	for (int i = 0; i < GDT_TLS_ENTRIES; i++) child->tls_desc[i] = parent->tls_desc[i];
}

/* p's selectors and bases were set: into the registers, or when it runs next */
static void seg_reload(process_t *p)
{
	seg_changed(p);
	if (p != task_current()) return;
	uint64_t f = irq_save();
	seg_load(arch_get_cpu_ctx(), p);
	irq_restore(f);
}

/* exec: the new image starts with null selectors and no bases */
void arch_reset_tls(process_t *p)
{
	p->user_ds = p->user_es = p->user_fs = p->user_gs = 0;
	p->tls_base = p->user_gs_base = 0;
	for (int i = 0; i < GDT_TLS_ENTRIES; i++) p->tls_desc[i] = 0;
	seg_reload(p);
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

/* ── the thread's own segments ─────────────────────────────────────────── */

/* The descriptor u asks for, 0 for an entry given back; -EINVAL for one that may
 * not be a thread's: 16-bit, code, or not present. */
static int tls_desc_make(const struct user_desc *u, uint64_t *desc)
{
	int none = !u->base_addr && !u->limit && !u->contents && !u->read_exec_only && !u->seg_32bit &&
	           !u->limit_in_pages && !u->seg_not_present && !u->useable;
	*desc = 0;
	if (none || user_desc_empty(u)) return 0;
	if (!u->seg_32bit || u->contents > 1 || u->seg_not_present) return -EINVAL;
	uint64_t type = 1 | (u->read_exec_only ? 0 : 2) | (uint64_t)u->contents << 2;   /* 1: accessed, so a load does not write the table */
	*desc = (u->limit & 0xffff) | (uint64_t)(u->base_addr & 0xffffff) << 16 |
	        (type | 0x10 | 3 << 5 | 1 << 7) << 40 |          /* a segment, ring 3, present */
	        (uint64_t)(u->limit >> 16 & 0xf) << 48 | (uint64_t)u->useable << 52 |
	        1ULL << 54 | (uint64_t)u->limit_in_pages << 55 | (uint64_t)(u->base_addr >> 24) << 56;
	return 0;
}

static void tls_desc_show(uint64_t d, uint32_t entry, struct user_desc *u)
{
	memset(u, 0, sizeof *u);   /* its unused bits go to the program too */
	u->entry_number    = entry;
	u->base_addr       = (uint32_t)(d >> 16 & 0xffffff) | (uint32_t)(d >> 56) << 24;
	u->limit           = (uint32_t)(d & 0xffff) | (uint32_t)(d >> 48 & 0xf) << 16;
	u->seg_32bit       = d >> 54 & 1;
	u->contents        = d >> 42 & 3;
	u->read_exec_only  = !(d >> 41 & 1);
	u->limit_in_pages  = d >> 55 & 1;
	u->seg_not_present = !(d >> 47 & 1);
	u->useable         = d >> 52 & 1;
}

/* p's entry idx, or the one u names for -1; -1 there too takes a free one, if the
 * caller may, and tells it which. p is the current task or a stopped one. */
long seg_tls_set(process_t *p, int idx, struct user_desc *u, int allocate)
{
	struct user_desc d;
	uint64_t desc;
	if (copy_from_user(&d, u, sizeof d)) return -EFAULT;
	int r = tls_desc_make(&d, &desc);
	if (r) return r;
	if (idx == -1) idx = (int)d.entry_number;
	if (idx == -1 && allocate) {
		for (idx = 0; idx < GDT_TLS_ENTRIES && p->tls_desc[idx]; idx++) { }
		if (idx == GDT_TLS_ENTRIES) return -ESRCH;
		idx += GDT_TLS_MIN;
		if (put_user((uint32_t)idx, &u->entry_number)) return -EFAULT;
	}
	if (idx < GDT_TLS_MIN || idx >= GDT_TLS_MIN + GDT_TLS_ENTRIES) return -EINVAL;
	/* a register that names the entry holds what it was: reload them all */
	uint64_t f = irq_save();
	if (p == task_current()) arch_save_tls(p);
	p->tls_desc[idx - GDT_TLS_MIN] = desc;
	irq_restore(f);
	seg_reload(p);
	return 0;
}

long seg_tls_get(process_t *p, int idx, struct user_desc *u)
{
	struct user_desc d;
	if (idx == -1 && get_user(idx, (int *)&u->entry_number)) return -EFAULT;
	if (idx < GDT_TLS_MIN || idx >= GDT_TLS_MIN + GDT_TLS_ENTRIES) return -EINVAL;
	tls_desc_show(p->tls_desc[idx - GDT_TLS_MIN], (uint32_t)idx, &d);
	return copy_to_user(u, &d, sizeof d) ? -EFAULT : 0;
}

/* set_thread_area(2) and get_thread_area(2), which only the 32-bit ABI has: by int
 * $0x80 with its numbers, 243 and 244, and the address in ebx (exceptions_asm.S gives
 * them the numbers that x86_64 leaves unused, and error code 1). A 64-bit program that
 * runs 32-bit code of its own gets its fs there so: Wine, for 32-bit Windows programs. */
long sys_thread_area(const arch_context_t *ctx, int set)
{
	if (ctx->error_code != 1) return -ENOSYS;   /* the syscall instruction */
	struct user_desc *u = (struct user_desc *)(uint64_t)(uint32_t)ctx->rbx;
	return set ? seg_tls_set(task_current(), -1, u, 1) : seg_tls_get(task_current(), -1, u);
}
