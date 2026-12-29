/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/percpu.h>
#include <kernel/kstat.h>
#include <kernel/board.h>
#include <kernel/ksyms.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <asm/ptrace.h>
#include <asm/context.h>
#include <asm/gdt.h>
#include <asm/idt.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/proc.h>
#include <kernel/rseq.h>
#include <kernel/extable.h>
#include <kernel/ptrace.h>
#include <kernel/syscall.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/irq.h>
#include <kernel/watchdog.h>
#include <asm/nmi_watchdog.h>
#include <kernel/domain.h>
#include <asm/domain.h>

void exceptions_init(void)
{
	gdt_init(0);
	idt_init();
}

static const char *exc_name(uint64_t vec)
{
	static const char *names[] = {
		"divide error", "debug", "NMI", "breakpoint",
		"overflow", "bound range", "invalid opcode", "device not available",
		"double fault", "coprocessor segment", "invalid TSS", "segment not present",
		"stack fault", "general protection", "page fault", "(reserved)",
		"x87 error", "alignment check", "machine check", "SIMD error",
	};
	if (vec < 20) return names[vec];
	return "unknown";
}

static uint64_t read_cr2(void)
{
	uint64_t v;
	__asm__ volatile("mov %%cr2, %0" : "=r"(v));
	return v;
}

/* An NMI is a message to the CPU, never the fault of what it interrupts. One
 * nobody claims is counted, and said at the next tick (the console's lock may be
 * held under this one), and the CPU goes on, as Linux does. It went down the
 * path of a program's fault: a probe's NMI that a busy host delivered late
 * killed whatever ran there with SIGSEGV, init included. */
static volatile uint32_t nmi_unclaimed;

static void nmi_dispatch(arch_context_t *ctx)
{
	kpanic_stop_check();   /* another CPU panicked and stops this one (arch_smp_stop_others) */
	kstat_inc(KSTAT_NMI);
	if (nmi_watchdog_nmi(ctx, (int)arch_get_cpu_ctx()->cpu_id)) return;   /* the hard lockup detector's */
	if (arch_cpu_probe_nmi(ctx)) return;
	__atomic_fetch_add(&nmi_unclaimed, 1, __ATOMIC_RELAXED);
}

static void nmi_report(void)
{
	static uint32_t told;
	uint32_t n = nmi_unclaimed, was = told;
	if (n == was || !__sync_bool_compare_and_swap(&told, was, n)) return;
	kprintf(KERN_WARN "nmi: %u NMI%s for no known reason, going on\n", n - was, n - was == 1 ? "" : "s");
}

/* DR6 (Intel SDM vol. 3, 17.2.3): why the debug exception came. The CPU sets its
 * bits and never clears them. */
#define DR6_BS   (1UL << 14)      /* a single step */
#define DR6_INIT 0xFFFF0FF0UL
static uint64_t debug_status_take(void)
{
	uint64_t v;
	__asm__ volatile("mov %%dr6, %0" : "=r"(v));
	__asm__ volatile("mov %0, %%dr6" :: "r"(DR6_INIT));
	return v;
}

/* si_code of an x87 or SSE exception: the flags raised that are not masked, the
 * first of them in the order Linux looks (measured). Status and control word, or
 * MXCSR with the masks 7 bits above the flags: Intel SDM vol. 1, 8.1.3 and
 * 10.2.3. They are still in the registers: the kernel uses none of its own. */
static int fpe_code(uint64_t vector)
{
	uint32_t mx;
	uint16_t sw, cw;
	if (vector == 19) {
		__asm__ volatile("stmxcsr %0" : "=m"(mx));
		mx &= ~(mx >> 7);
	} else {
		__asm__ volatile("fnstsw %0; fnstcw %1" : "=m"(sw), "=m"(cw));
		mx = sw & ~(uint32_t)cw;
	}
	if (mx & 0x01) return 7;      /* FPE_FLTINV */
	if (mx & 0x04) return 3;      /* FPE_FLTDIV */
	if (mx & 0x08) return 4;      /* FPE_FLTOVF */
	if (mx & 0x12) return 5;      /* FPE_FLTUND; a denormal operand too */
	if (mx & 0x20) return 6;      /* FPE_FLTRES */
	return 0;
}

/* The IRETQ to ring 3 faulted (exceptions_asm.S): tf holds the program's
 * registers and the fault, tf->rsp is where the refused rip, cs, rflags, rsp
 * and ss lie. Put together they are the frame of a fault the program made
 * itself. The two overlap. */
arch_context_t *iretq_refused(arch_context_t *tf)
{
	const uint64_t regs = __builtin_offsetof(arch_context_t, r15), rip = __builtin_offsetof(arch_context_t, rip);
	arch_context_t *uf = (arch_context_t *)(tf->rsp - rip);
	memmove((uint8_t *)uf + regs, (uint8_t *)tf + regs, rip - regs);
	return uf;
}

void exc_dispatch(arch_context_t *ctx)
{
	if (ctx->vector == 2) { nmi_dispatch(ctx); return; }
	if ((ctx->cs & 3) == 3 && task_in_domain(task_current())) { x86_domain_trap(ctx, exc_name(ctx->vector)); return; }

	if ((ctx->cs & 3) == 3) {
		process_t *cur = task_current();
		if (cur) cur->uctx = ctx;
	}

	int fault_bus = 0;   /* the page fault was past a file's end: SIGBUS */
	uint64_t cr2 = ctx->vector == 14 ? read_cr2() : 0;   /* once: a fault that sleeps leaves another task's there */
	if (ctx->vector == 14) {
		int is_write = (ctx->error_code & (1 << 1)) != 0;
		int is_present = (ctx->error_code & (1 << 0)) != 0;
		/* Handle both translation faults (not present) and permission faults (COW) */
		if (!is_present || is_write) {
			uint64_t ft0 = slowsys_on > 0 ? slowsys_ns() : 0;
			{	/* the kernel touched user memory with a spinlock held: the fault
				 * may sleep or shoot TLBs, which that lock forbids. Name the place. */
				static int told;
				if (!(ctx->cs & 3) && spin_held_count() > 0 && !pagefault_disabled() && told < 5) {
					told++;
					uint64_t off = 0;
					const char *sym = ksym_lookup(ctx->rip, &off);
					kprintf(KERN_ERR "fault: user page %p touched under a spinlock at %s+0x%lx\n",
					        (void *)cr2, sym ? sym : "?", (unsigned long)off);
					spin_dump_held();
				}
			}
			int irqs_on = (ctx->rflags & 0x200) != 0;   /* IF */
			int fr = (ctx->cs & 3) == 3 ? vm_user_fault(cr2, is_write, irqs_on) : vm_handle_fault_irq(cr2, is_write, irqs_on);
			fault_bus = fr == VM_FAULT_SIGBUS;
			if (ft0) { process_t *fc = task_current(); if (fc) { fc->ss_faults++; fc->ss_fault_ns += slowsys_ns() - ft0; } }
			if (fr == 0) {
				ptrace_apply_singlestep(ctx);
				/* a fault that slept (disk, swap) switched the task out: an rseq
				 * critical section it was in restarts, as Linux does; a bad area's
				 * forced SIGSEGV goes out before user mode */
				if ((ctx->cs & 3) == 3 && rseq_user_return(ctx, task_current())) signal_dispatch(ctx);
				return;
			}
		}
	}

	/* Debug traps: single-step (#DB) or breakpoint (#BP, int3). A traced ring-3
	 * process stops for the SIGTRAP below as for any signal, so the tracer can
	 * put another in its place; a step whose tracer is gone just resumes.
	 * A program that set TF itself, or ran int1, gets the signal too. */
	int stepped = 0;
	if (ctx->vector == 1) {
		if ((ctx->cs & 3) != 3) return;
		process_t *p = task_current();
		stepped = debug_status_take() & DR6_BS;
		if (stepped && (p->step_tf || p->single_step)) {
			arch_ptrace_single_step(ctx, 0);
			if (!p->tracer) { signal_dispatch(ctx); return; }
		}
	}

	/* Ring-3 fault: the program's signal, which is the end of it without a handler */
	if ((ctx->cs & 3) == 3) {
		process_t *p = task_current();
		int sig = SIGSEGV, code = 0x80 /* SI_KERNEL */;
		uint64_t addr = 0;
		switch (ctx->vector) {
		case 0:  sig = SIGFPE;  code = 1 /* FPE_INTDIV */;  addr = ctx->rip; break;
		case 1:  sig = SIGTRAP; code = stepped ? 2 /* TRAP_TRACE */ : 1 /* TRAP_BRKPT */; addr = ctx->rip; break;
		case 3:  sig = SIGTRAP; break;
		case 6:  sig = SIGILL;  code = 2 /* ILL_ILLOPN */;  addr = ctx->rip; break;
		case 14: addr = cr2;
		         code = vm_segv_code(p->vm, addr, (ctx->error_code & 1) != 0);
		         if (fault_bus) { sig = SIGBUS; code = 2 /* BUS_ADRERR */; }   /* past a file's end */
		         break;
		case 16: case 19:
		         sig = SIGFPE;  code = fpe_code(ctx->vector); addr = ctx->rip; break;
		case 11: case 12: sig = SIGBUS; break;
		case 17: sig = SIGBUS;  code = 1 /* BUS_ADRALN */; break;
		default: break;
		}
		if (!(p->tracer && sig == SIGTRAP) && task_fault_fatal(sig)) {   /* a debugger's are no fault */
			kprintf(KERN_WARN "fault: %s pid=%d (%s) rip=0x%llx vec=%d err=0x%llx\n",
			        sig_fault_label(sig), (int)p->pid, p->name, ctx->rip, (int)ctx->vector, ctx->error_code);
			if (ctx->vector == 14)
				kprintf(KERN_WARN "fault: cr2=0x%llx\n", addr);
			kprintf(KERN_WARN "fault: rax=0x%llx rbx=0x%llx rbp=0x%llx rsp=0x%llx\n",
			        ctx->rax, ctx->rbx, ctx->rbp, ctx->rsp);
			kprintf(KERN_WARN "fault: rdi=0x%llx rsi=0x%llx rdx=0x%llx rcx=0x%llx\n",
			        ctx->rdi, ctx->rsi, ctx->rdx, ctx->rcx);
		}
		task_force_fault(ctx, sig, code, addr, ctx->error_code, ctx->vector);
		return;
	}

	unsigned long fixup = search_extable(ctx->rip);
	if (fixup) {
		ctx->rip = fixup;
		return;
	}

	panic_report(exc_name(ctx->vector), ctx);
}

/* ---- sampling profiler: where the CPUs are, at every timer interrupt ----
 * /dev/prof: write 1 to start (the buffer empties), 0 to stop, read the samples:
 * 24 bytes each: rip, caller, pid, cpu. For finding what eats a live machine. */
#include <kernel/errno.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/pages.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <asm/cpu.h>
#define PROF_N (1U << 16)
typedef struct { uint64_t rip, caller; uint32_t pid; uint32_t cpu; } prof_t;
static prof_t *prof_buf;       /* 1.5 MB, made at the first start and kept for the readers */
static volatile uint32_t prof_n;
static volatile int prof_on;

/* Does [a, a+n) lie on a stack this CPU may be running on: the current task's
 * (its kstack up to the top the switch set) or this CPU's IRQ stack? Frame
 * pointers read from an interrupted context are data: a kernel thread's first
 * rbp, or one asm reused, points anywhere, and one slot past a stack's top is
 * its guard page (prof_sample read it and panicked, 11-30). */
static int on_this_stack(uint64_t a, uint64_t n)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	process_t *p = task_current();
	if (a & 7) return 0;
	uint64_t lo = p && p->kstack ? (uint64_t)p->kstack : 0, hi = (uint64_t)c->kstack_top;
	if (lo && a >= lo && a + n <= hi && a + n > a) return 1;
	hi = (uint64_t)c->irq_stack; lo = hi - KSTACK_SIZE;
	return c->irq_stack && a >= lo && a + n <= hi && a + n > a;
}

/* Soft lockup: a task that has held a CPU in the kernel for seconds without once
 * switching starves everything queued behind it (the kernel is not preemptible).
 * Say where it is, from the interrupted frame, every 5 s while it lasts. */
struct on { process_t *p; uint64_t sw, since, told; };
static DEFINE_PER_CPU(struct on, on);
void softlockup_fresh(void) { this_cpu_ptr(&on)->p = NULL; }      /* a wait that was meant ends: cpu_watch */
static void softlockup_check(arch_context_t *ctx)
{
	struct on *st = this_cpu_ptr(&on);
	process_t *p = task_current();
	if (!p || !p->pid || (ctx->cs & 3)) { st->p = NULL; return; }
	if (st->p != p || st->sw != p->hung_switches) {
		st->p = p; st->sw = p->hung_switches; st->since = kernel_ticks; st->told = 0;
		return;
	}
	uint64_t held = kernel_ticks - st->since;
	if (held < 5 * TIMER_HZ || held - st->told < 5 * TIMER_HZ) return;
	st->told = held;
	uint64_t r1 = 0, r2 = 0, fp = ctx->rbp;
	if (on_this_stack(fp, 16)) {
		r1 = ((uint64_t *)fp)[1];
		uint64_t f2 = ((uint64_t *)fp)[0];
		if (f2 > fp && on_this_stack(f2, 16)) r2 = ((uint64_t *)f2)[1];
	}
	kprintf(KERN_ERR "softlockup: cpu%d pid %d (%s) in the kernel for %lu s at %p <- %p <- %p\n",
	        (int)arch_get_cpu_ctx()->cpu_id, (int)p->pid, p->name, (unsigned long)(held / TIMER_HZ),
	        (void *)ctx->rip, (void *)r1, (void *)r2);
}

void prof_sample(arch_context_t *ctx)
{
	nmi_watchdog_tick((int)arch_get_cpu_ctx()->cpu_id);
	nmi_report();
	softlockup_check(ctx);
	if (!prof_on) return;
	uint32_t i = __sync_fetch_and_add(&prof_n, 1);
	if (i >= PROF_N) { prof_on = 0; return; }
	process_t *p = task_current();
	/* In the kernel the top of stack is usually who called: the leaves that sample
	 * most (irq_restore) say nothing by themselves. */
	uint64_t caller = 0;
	if (!(ctx->cs & 3)) {
		/* the frame chain names who called even when the top of stack is data;
		 * only followed when it stays on this stack, asm may use rbp otherwise */
		if (on_this_stack(ctx->rsp, 8)) caller = *(uint64_t *)ctx->rsp;
		/* irq_restore: the tick waited behind its popf and lands on the epilogue,
		 * pop %rbp (the return address one slot up) or ret (on top): the caller
		 * is whose IRQs-off stretch it was, not irq_restore itself */
		uint8_t op = *(const uint8_t *)ctx->rip;
		if (ctx->rip - (uint64_t)irq_restore < 64 && (op == 0x5d || op == 0xc3)) {
			if (on_this_stack(ctx->rsp, 16)) caller = *(uint64_t *)(ctx->rsp + (op == 0x5d ? 8 : 0));
		} else if (ctx->rbp > ctx->rsp && on_this_stack(ctx->rbp, 16))
			caller = *(uint64_t *)(ctx->rbp + 8);
	}
	prof_buf[i] = (prof_t){ctx->rip, caller, p ? (uint32_t)p->pid : 0, (uint32_t)arch_get_cpu_ctx()->cpu_id};
}

static ssize_t prof_read(vfs_file_t *f, void *buf, size_t len)
{
	size_t have = (size_t)prof_n * sizeof(prof_t);
	if (have > PROF_N * sizeof(prof_t)) have = PROF_N * sizeof(prof_t);
	if ((size_t)f->pos >= have) return 0;
	if (len > have - (size_t)f->pos) len = have - (size_t)f->pos;
	if (fop_copy_to(buf, (uint8_t *)prof_buf + f->pos, len)) return -14;
	f->pos += (off_t)len;
	return (ssize_t)len;
}

static ssize_t prof_write(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f;
	char c = 0;
	if (len && fop_copy_from(&c, buf, 1)) return -14;
	/* '1' starts, '0' stops; anything else (the newline of echo, written apart) leaves it */
	if (c == '1' && !prof_buf) {
		prof_t *b = pages_zalloc(PROF_N * sizeof(prof_t)), *had = NULL;
		if (!b) return -ENOMEM;
		if (!__atomic_compare_exchange_n(&prof_buf, &had, b, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			pages_free(b, PROF_N * sizeof(prof_t));   /* another writer was as quick */
	}
	if (c == '1') { prof_n = 0; prof_on = 1; } else if (c == '0') prof_on = 0;
	return (ssize_t)len;
}

static vfs_fops_t prof_fops = { .read = prof_read, .write = prof_write };

void prof_init(void)
{
	nmi_watchdog_probe();   /* shares the timer interrupt with the profiler */
	devfs_register_device("prof", S_IFCHR | 0600, 0x0F05, &prof_fops);
}

/* ── panic screen: what a fault looks like here ─────────────────────────── */
static uint64_t panic_cr2, panic_cr3;

void arch_panic_snapshot(void)
{
	__asm__ volatile("mov %%cr2,%0" : "=r"(panic_cr2));
	__asm__ volatile("mov %%cr3,%0" : "=r"(panic_cr3));
}

/* Page fault: what kind of access, at which address, from which mode. */
void arch_panic_fault(arch_context_t *ctx, uint64_t sp, int compact, int tiny)
{
    uint64_t cr2 = panic_cr2;
    /* a double fault after a push into a stack's guard page (kstack.c): the
     * page fault could not push its frame on the stack that ran off its base */
    if (ctx && ctx->vector == 8 && x86_kstack_guard_hit(cr2)) {
        process_t *p = task_current();
        kprintf("  fault   kernel stack overflow: a push at 0x%016llx hit the guard page below the stack of pid %d (%s)\n",
                cr2, p ? (int)p->pid : -1, p ? p->name : "?");
    }
    if (ctx && ctx->vector == 14) {
        kprintf("  fault   %s %s at 0x%016llx in %s mode\n",
                (ctx->error_code & 2)  ? "write" : (ctx->error_code & 16 ? "exec" : "read"),
                (ctx->error_code & 1)  ? "(protection)" : "(not present)",
                cr2, (ctx->error_code & 4) ? "user" : "kernel");
        panic_fault_detail(cr2, sp, (ctx->error_code & 2) != 0,
                           (ctx->error_code & 1) != 0, (ctx->error_code & 16) != 0,
                           compact, tiny);
    }
}

void arch_panic_registers(arch_context_t *ctx, int tiny)
{
    uint64_t cr2 = panic_cr2, cr3 = panic_cr3;
    kprintf("    RIP %016llx RSP %016llx RFL %08llx CS %llx ERR %llx\n", ctx->rip, ctx->rsp, ctx->rflags, ctx->cs, ctx->error_code);
    if (!tiny) {
        kprintf("    RAX %016llx RBX %016llx RCX %016llx RDX %016llx\n", ctx->rax, ctx->rbx, ctx->rcx, ctx->rdx);
        kprintf("    RSI %016llx RDI %016llx RBP %016llx\n", ctx->rsi, ctx->rdi, ctx->rbp);
        kprintf("    R8  %016llx R9  %016llx R10 %016llx R11 %016llx\n", ctx->r8, ctx->r9, ctx->r10, ctx->r11);
        kprintf("    R12 %016llx R13 %016llx R14 %016llx R15 %016llx\n", ctx->r12, ctx->r13, ctx->r14, ctx->r15);
        kprintf("    CR2 %016llx CR3 %016llx\n", cr2, cr3);
    }
}

/* ranix.wdtest=stack: the page fault this push takes cannot push its own frame
 * onto page 0, so the CPU raises a double fault, which runs on its IST stack
 * (gdt.c) and panics. Without the IST the double fault faulted too: a triple
 * fault, a reset, and nothing said. */
void arch_wdtest_bad_stack(void)
{
	__asm__ volatile("mov $0x1000, %%rsp\n\tpushq $0" ::: "memory");
	for (;;) ;
}
