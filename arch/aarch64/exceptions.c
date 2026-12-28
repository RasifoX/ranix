/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <arch/aarch64/exceptions.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/extable.h>
#include <kernel/irq.h>
#include <kernel/ptrace.h>
#include <kernel/syscall.h>
#include <kernel/mm/vm.h>
#include <asm/cpu.h>
#include <asm/cpufeature.h>
#include <asm/mmu.h>
#include <asm/esr.h>
#include <asm/offsets.h>

#define AT(type, field, offset) _Static_assert(__builtin_offsetof(type, field) == (offset), #type "." #field ": asm/offsets.h")
AT(cpu_context_t, current, CPU_CURRENT);
AT(cpu_context_t, irq_stack, CPU_IRQ_STACK);
AT(cpu_context_t, need_resched, CPU_NEED_RESCHED);
AT(process_t, ctx, TASK_CTX);
AT(arch_context_t, regs[19], FRAME_X19);
AT(arch_context_t, regs[30], FRAME_LR);
AT(arch_context_t, sp, FRAME_SP);
AT(arch_context_t, elr, FRAME_PC);
AT(arch_context_t, spsr, FRAME_PSTATE);
AT(arch_context_t, link, FRAME_LINK);
_Static_assert(sizeof(arch_context_t) == FRAME_SIZE && !(FRAME_SIZE & 15), "FRAME_SIZE: asm/offsets.h");

void exceptions_init(void)
{
	uint64_t vbar = (uint64_t)exception_vectors;
	if (vbar & 0x7FF)
		kpanic("vector table not 2048-byte aligned");
	__asm__ volatile("msr vbar_el1, %0; isb" :: "r"(vbar));
	/* the debug registers come up with any value, and their lock closed: open
	 * it, with no breakpoint, watchpoint or step on, so a step can be armed */
	__asm__ volatile("msr mdscr_el1, xzr\n msr osdlr_el1, xzr\n msr oslar_el1, xzr\n isb");
}

/* ESR_EL1 exception class descriptions */
static const char *ec_name(uint32_t ec)
{
	switch (ec) {
	case EC_UNKNOWN:   return "undefined instruction";
	case EC_WFX:       return "WF* trap";
	case EC_FP_ACCESS: return "SVE/SIMD access";
	case EC_ILLEGAL:   return "illegal execution state";
	case EC_SVC64:     return "SVC (AArch64)";
	case EC_SYSREG:    return "system register access";
	case EC_IABT_EL0:  return "instruction abort (EL0)";
	case EC_IABT_EL1:  return "instruction abort (EL1)";
	case EC_PC_ALIGN:  return "PC alignment fault";
	case EC_DABT_EL0:  return "data abort (EL0)";
	case EC_DABT_EL1:  return "data abort (EL1)";
	case EC_SP_ALIGN:  return "SP alignment fault";
	case EC_FP_EXC:    return "floating-point exception";
	case EC_SERROR:    return "SError";
	case EC_BP_EL0:    return "breakpoint (EL0)";
	case EC_BP_EL1:    return "breakpoint (EL1)";
	case EC_STEP_EL0:  return "software step (EL0)";
	case EC_STEP_EL1:  return "software step (EL1)";
	case EC_WP_EL0:    return "watchpoint (EL0)";
	case EC_WP_EL1:    return "watchpoint (EL1)";
	case EC_BRK64:     return "BRK";
	default:           return "unknown";
	}
}

/* An abort the memory code can answer: a page that is not there, or a write
 * to one mapped read-only (copy on write). A read or a fetch refused on a page
 * that is there stays refused: coming back for it would fault for ever.
 * Returns vm_handle_fault_irq's answer. */
static int abort_resolve(arch_context_t *tf, uint64_t esr, uint64_t far)
{
	/* cache maintenance reports itself as a write; it needs only read access */
	int is_write = (esr & ESR_WNR) && !(esr & ESR_CM) && ESR_EC(esr) != EC_IABT_EL0;
	if (!FSC_IS_TRANSLATION(esr) && !(FSC_IS_PERMISSION(esr) && is_write)) return -1;
	uint64_t t0 = slowsys_on > 0 ? slowsys_ns() : 0;
	int irqs_on = (tf->spsr & PSTATE_I) == 0;
	int r = (tf->spsr & 0xF) == 0 ? vm_user_fault(far, is_write, irqs_on) : vm_handle_fault_irq(far, is_write, irqs_on);   /* 0: from EL0 */
	if (t0) { process_t *p = task_current(); if (p) { p->ss_faults++; p->ss_fault_ns += slowsys_ns() - t0; } }
	return r;
}

/* The signal an exception from EL0 stands for */
typedef struct {
	int sig, code;
	uint64_t addr;   /* si_addr */
	uint64_t esr;    /* what the frame's esr_context says; 0: no record */
} user_fault_t;

/* A data or instruction abort the memory code refused */
static user_fault_t abort_signal(uint64_t esr, uint64_t far, int resolved)
{
	user_fault_t f = { SIGSEGV, SEGV_MAPERR, far, esr };
	uint32_t fsc = ESR_FSC(esr);
	if (far >= ARCH_USER_VA_END) {
		/* nothing about the kernel's addresses: always "not mapped" at level 0 */
		uint64_t keep = ESR_EC(esr) == EC_IABT_EL0 ? 0 : ESR_CM | ESR_WNR;
		f.esr = (esr & (ESR_EC_MASK | ESR_IL | keep)) | FSC_TRANSLATION_L0;
	} else if (resolved == VM_FAULT_SIGBUS) {
		f.sig = SIGBUS; f.code = 2 /* BUS_ADRERR */;             /* past a file's end */
	} else if (fsc == FSC_ALIGNMENT) {
		f.sig = SIGBUS; f.code = 1 /* BUS_ADRALN */;
	} else if (fsc == FSC_EXTERNAL || fsc == FSC_PARITY) {
		f.sig = SIGBUS; f.code = 3 /* BUS_OBJERR */;
	} else {
		f.code = vm_segv_code(task_current()->vm, far, FSC_IS_PERMISSION(esr));
	}
	return f;
}

/* FPE_ code of a trapped floating-point exception (ESR: which are valid, and which) */
static int fpe_code(uint64_t esr)
{
	if (!(esr & (1UL << 23))) return 14;   /* FPE_FLTUNK: the CPU does not say */
	if (esr & 1)  return 7;    /* FPE_FLTINV */
	if (esr & 2)  return 3;    /* FPE_FLTDIV */
	if (esr & 4)  return 4;    /* FPE_FLTOVF */
	if (esr & 8)  return 5;    /* FPE_FLTUND */
	if (esr & 16) return 6;    /* FPE_FLTRES */
	return 14;
}

static user_fault_t user_fault(arch_context_t *tf, uint64_t esr, uint64_t far, int resolved)
{
	switch (ESR_EC(esr)) {
	case EC_IABT_EL0:
	case EC_DABT_EL0:
		return abort_signal(esr, far, resolved);
	case EC_PC_ALIGN:
		return (user_fault_t){ SIGBUS, 1 /* BUS_ADRALN */, far, esr };
	case EC_SP_ALIGN:   /* far_el1 says nothing for this one */
		return (user_fault_t){ SIGBUS, 1 /* BUS_ADRALN */, tf->sp, esr };
	case EC_BRK64:
		return (user_fault_t){ SIGTRAP, 1 /* TRAP_BRKPT */, tf->elr, 0 };
	case EC_BP_EL0:
		return (user_fault_t){ SIGTRAP, 4 /* TRAP_HWBKPT */, tf->elr, 0 };
	case EC_WP_EL0:
		return (user_fault_t){ SIGTRAP, 4 /* TRAP_HWBKPT */, far, 0 };
	case EC_FP_EXC:
		return (user_fault_t){ SIGFPE, fpe_code(esr), tf->elr, 0 };
	default:            /* undefined, privileged, or of an extension that is not on */
		return (user_fault_t){ SIGILL, 1 /* ILL_ILLOPC */, tf->elr, 0 };
	}
}

/* What a program that dies of a fault was doing */
static void user_fault_log(const arch_context_t *tf, int sig, uint64_t esr, uint64_t far)
{
	process_t *p = task_current();
	kprintf(KERN_WARN "fault: %s pid=%d (%s) elr=0x%llx far=0x%llx esr=0x%llx (%s)\n",
	        sig_fault_label(sig), (int)p->pid, p->name, tf->elr, far, esr, ec_name(ESR_EC(esr)));
	kprintf(KERN_WARN "fault: x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
	        tf->regs[0], tf->regs[1], tf->regs[2], tf->regs[3]);
	kprintf(KERN_WARN "fault: x8=0x%llx fp=0x%llx lr=0x%llx sp=0x%llx\n",
	        tf->regs[8], tf->regs[29], tf->regs[30], tf->sp);
	uint64_t fp = tf->regs[29];
	for (int i = 0; i < 6; i++) {   /* the callers, by the frame records */
		uint64_t rec[2];
		if ((fp & 7) || copy_from_user(rec, (void *)fp, sizeof rec)) break;
		kprintf(KERN_WARN "fault: frame[%d] fp=0x%llx lr=0x%llx\n", i, rec[0], rec[1]);
		if (rec[0] <= fp) break;
		fp = rec[0];
	}
}

/* An exception from EL0 that is no system call and no page to bring in */
static void user_exception(arch_context_t *tf, uint64_t esr, uint64_t far, int resolved)
{
	uint32_t ec = ESR_EC(esr), insn;
	/* reading an ID register (HWCAP_CPUID): undefined at EL0, or its own class
	 * on CPUs with FEAT_IDST */
	if ((ec == EC_UNKNOWN || ec == EC_SYSREG) && !(tf->elr & 3) &&
	    copy_from_user(&insn, (void *)tf->elr, sizeof insn) == 0 && cpu_emulate_mrs(tf, insn))
		return;
	if (ec == EC_STEP_EL0) {        /* one instruction of a traced task has run */
		ptrace_trap(2 /* TRAP_TRACE */);
		return;
	}
	if (ec == EC_BRK64 && ptrace_trap(1 /* TRAP_BRKPT */)) return;

	user_fault_t f = user_fault(tf, esr, far, resolved);
	if (task_fault_fatal(f.sig)) user_fault_log(tf, f.sig, esr, far);
	task_force_fault(tf, f.sig, f.code, f.addr, f.esr, ec);
}

void sync_dispatch(arch_context_t *tf)
{
	uint64_t esr, far;
	__asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
	__asm__ volatile("mrs %0, far_el1" : "=r"(far));
	uint32_t ec = ESR_EC(esr);
	int resolved = -1;
	process_t *p = task_current();   /* none yet for a fault early in the boot */

	/* The exception level it came from (SPSR) decides, NOT the ELR's value: a
	 * kernel control-flow corruption can branch to a low (user-range) address,
	 * and that EL1 fault must panic, not kill whatever process runs. */
	if (CTX_FROM_USER(tf)) p->uctx = p->ctx = tf;

	if (ec == EC_IABT_EL0 || ec == EC_DABT_EL0 || ec == EC_DABT_EL1) {
		arch_context_t *ctx = p ? p->ctx : NULL;
		resolved = abort_resolve(tf, esr, far);
		if (p) p->ctx = ctx;     /* a wait for the disk in there left its own */
		if (resolved == 0) return;
	}
	if (CTX_FROM_USER(tf)) {
		user_exception(tf, esr, far, resolved);
		return;
	}

	unsigned long fixup = search_extable(tf->elr);
	if (fixup) {
		tf->elr = fixup;
		return;
	}
	panic_report(ec_name(ec), tf);
}

/* An interrupt. While its handlers run the task's context is the frame it came in on,
 * where the tick looks for what it interrupted; then it is again what the code that
 * goes on left there. */
void irq_entry(arch_context_t *tf)
{
	process_t *p = task_current();
	arch_context_t *ctx = p->ctx;
	p->ctx = tf;
	irq_dispatch(0);
	p->ctx = ctx;
}

/* An exception no vector is meant to take: an SError (the machine's own report
 * of a lost write or a memory error), an FIQ, or AArch32 code. */
void bad_vector(arch_context_t *tf)
{
	uint64_t esr;
	__asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
	panic_report(ec_name(ESR_EC(esr)), tf);
}

/* ── panic screen: what a fault looks like here ─────────────────────────── */
static uint64_t panic_esr, panic_far;

void arch_panic_snapshot(void)
{
	__asm__ volatile("mrs %0, far_el1" : "=r"(panic_far));
	__asm__ volatile("mrs %0, esr_el1" : "=r"(panic_esr));
}

/* Synchronous abort: decode ESR into the kind of fault and the access. */
void arch_panic_fault(arch_context_t *ctx, uint64_t sp, int compact, int tiny)
{
    uint64_t esr = panic_esr, far = panic_far;
    if (ctx) {
        kprintf("  fault   ESR 0x%08llx  FAR 0x%016llx\n", esr, far);
        uint32_t ec2 = (uint32_t)(esr >> 26) & 0x3F;
        if (ec2 == 0x20 || ec2 == 0x21 || ec2 == 0x24 || ec2 == 0x25) {
            uint32_t fsc = (uint32_t)esr & 0x3F;
            int      lvl = fsc & 3, has_lvl = 0, is_perm = 0;
            const char *kind;
            if      (fsc <= 0x03)                 { kind = "address size fault"; has_lvl = 1; }
            else if (fsc <= 0x07)                 { kind = "translation fault";  has_lvl = 1; }
            else if (fsc >= 0x08 && fsc <= 0x0B)  { kind = "access flag fault";  has_lvl = 1; }
            else if (fsc >= 0x0C && fsc <= 0x0F)  { kind = "permission fault";   has_lvl = 1; is_perm = 1; }
            else if (fsc == 0x10)                   kind = "external abort";
            else if (fsc == 0x21)                   kind = "alignment fault";
            else                                    kind = "fault";
            int is_fetch = (ec2 == 0x20 || ec2 == 0x21);
            int is_write = !is_fetch && (esr & (1u << 6));
            if (!tiny) {
                kprintf("  decode  %s", kind);
                if (has_lvl) kprintf(" L%d", lvl);
                kprintf(" \xc2\xb7 %s\n", is_fetch ? "instruction fetch" : (is_write ? "write" : "read"));
            }
            panic_fault_detail(far, sp, is_write, is_perm, is_fetch, compact, tiny);
        }
    }
}

void arch_panic_registers(arch_context_t *ctx, int tiny)
{
    kprintf("    ELR %016llx SP %016llx PSTATE %08llx\n", ctx->elr, ctx->sp, ctx->spsr);
    if (!tiny)
        for (int i = 0; i < 31; i += 4) {
            kprintf("    ");
            for (int j = i; j < i + 4 && j < 31; j++)
                kprintf("X%02d %016llx ", j, ctx->regs[j]);
            kprintf("\n");
        }
}
