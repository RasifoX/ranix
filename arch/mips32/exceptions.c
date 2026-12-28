/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS32 exceptions in C: what mips_trap_entry hands over. Returns to the
 * assembly 0 (leave through the signal check), 1 (switch task first) or 2
 * (a kernel path was interrupted: back to it untouched). */
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/syscall.h>
#include <kernel/extable.h>
#include <kernel/lib/string.h>
#include <kernel/mm/vm.h>
#include <asm/cp0.h>
#include <asm/cpu.h>



/* the refill and general vectors at their fixed kseg0 addresses */
void mips_vectors_install(void)
{
	memcpy((void *)0x80000000u, mips_tlb_refill, (size_t)(mips_tlb_refill_end - mips_tlb_refill));
	memcpy((void *)0x80000180u, mips_gen_vector, (size_t)(mips_gen_vector_end - mips_gen_vector));
	arch_sync_icache(0x80000000u, 0x200);
	write_c0(12, read_c0(12) & ~ST_BEV);
}

static const char *exc_name(uint32_t e)
{
	static const char *n[] = { "interrupt", "TLB modified", "TLB load", "TLB store",
		"address error (load)", "address error (store)", "bus error (fetch)",
		"bus error (data)", "syscall", "breakpoint", "reserved instruction",
		"coprocessor unusable", "overflow", "trap" };
	return e < sizeof n / sizeof n[0] ? n[e] : "exception";
}

/* rdhwr rt, $29 (UserLocal): o32's TLS register, emulated where the core has
 * none to read (Linux does the same) */
static int emulate_rdhwr(arch_context_t *tf, process_t *p)
{
	uint32_t insn;
	if (copy_from_user(&insn, (const void *)(uintptr_t)tf->epc, 4) != 0) return 0;
	if ((insn & 0xffe0ffffu) != 0x7c00e83bu) return 0;   /* rdhwr rt, $29 */
	tf->regs[(insn >> 16) & 31] = (uint32_t)p->tls_base;
	tf->epc += 4;
	return 1;
}

static void mips_fault(arch_context_t *tf, uint32_t exc, int user)
{
	uint32_t va = tf->badvaddr;
	int fault_bus = 0;   /* past a regular file's end: SIGBUS, as x86 (c1232) */
	if (exc == EXC_MOD || exc == EXC_TLBL || exc == EXC_TLBS) {
		int irqs_on = (tf->status & ST_IE) != 0;
		int fr = user ? vm_user_fault(va, exc != EXC_TLBL, irqs_on) : vm_handle_fault_irq(va, exc != EXC_TLBL, irqs_on);
		if (fr == 0) return;
		fault_bus = fr == VM_FAULT_SIGBUS;
	}
	process_t *p = task_current();
	if (user) {
		if (exc == EXC_RI && emulate_rdhwr(tf, p)) return;
		int sig = SIGSEGV, code = 1;   /* SEGV_MAPERR */
		uint64_t addr = va;
		switch (exc) {
		case EXC_MOD: case EXC_TLBL: case EXC_TLBS:
			code = vm_segv_code(p->vm, va, exc == EXC_MOD);   /* MOD: there, but read-only */
			break;
		case EXC_ADEL: case EXC_ADES: sig = SIGBUS; code = 1; break;   /* BUS_ADRALN */
		case EXC_RI:   case EXC_CPU: sig = SIGILL; code = 1; addr = tf->epc; break;
		case EXC_BP:   sig = SIGTRAP; code = 1; addr = tf->epc; break;
		case EXC_OV:   sig = SIGFPE; code = 1; addr = tf->epc; break;   /* FPE_INTOVF */
		case EXC_TR:   sig = SIGTRAP; code = 2; addr = tf->epc; break;
		}
		if (fault_bus) { sig = SIGBUS; code = 2; }   /* BUS_ADRERR */
		kprintf(KERN_WARN "fault: %s pid=%d (%s) epc=0x%x badvaddr=0x%x ra=0x%x sp=0x%x\n",
		        exc_name(exc), p ? (int)p->pid : -1, p ? p->name : "?", tf->epc, va,
		        tf->regs[31], tf->regs[29]);
		task_force_fault(tf, sig, code, addr, tf->cause, exc);
		return;
	}
	unsigned long fixup = search_extable(tf->epc);
	if (fixup) { tf->epc = (uint32_t)fixup; return; }
	panic_report(exc_name(exc), tf);
}

/* o32 passes the 5th and 6th syscall arguments on the user stack */
static void syscall_stack_args(arch_context_t *tf)
{
	uint32_t a[2] = { 0, 0 };
	(void)copy_from_user(a, (const void *)(uintptr_t)(tf->regs[29] + 16), sizeof a);
	tf->uarg[0] = a[0];
	tf->uarg[1] = a[1];
	tf->orig_a3 = tf->regs[7];
}

int mips_trap(arch_context_t *tf)
{
	uint32_t exc = CAUSE_EXC(tf->cause);
	int user = CTX_FROM_USER(tf);
	process_t *p = task_current();
	cpu_context_t *c = arch_get_cpu_ctx();

	if (exc == EXC_INT) {
		arch_context_t *old = p ? p->ctx : 0;
		if (p) p->ctx = tf;
		irq_dispatch(CAUSE_IP(tf->cause) & (tf->status >> 8));
		if (!user) { if (p) p->ctx = old; return 2; }
		if (c->need_resched) { c->need_resched = 0; return 1; }
		return 0;
	}
	if (exc == EXC_SYS) {
		tf->epc += 4;
		p->ctx = tf;
		if (!user) return 1;                 /* arch_yield */
		syscall_stack_args(tf);
		irq_enable();                        /* the syscall body runs with IRQs on */
		syscall_handle(tf);
		irq_disable();
		if (c->need_resched) { c->need_resched = 0; p->ctx = tf; return 1; }
		return 0;
	}
	arch_context_t *old = p ? p->ctx : 0;
	if (p) p->ctx = tf;
	mips_fault(tf, exc, user);
	if (p) p->ctx = old;
	return 0;
}

/* on the way out: deliver signals, then this frame is the task's context
 * (signal_dispatch may have slept and repointed it) */
arch_context_t *mips_trap_exit(arch_context_t *tf)
{
	signal_dispatch(tf);
	process_t *p = task_current();
	if (p) p->ctx = tf;
	return tf;
}

/* ── panic screen ────────────────────────────────────────────────────────── */
static uint32_t panic_badvaddr, panic_cause;

void arch_panic_snapshot(void)
{
	panic_badvaddr = read_c0(8);
	panic_cause = read_c0(13);
}

void arch_panic_fault(arch_context_t *ctx, uint64_t sp, int compact, int tiny)
{
	if (!ctx) return;
	uint32_t exc = CAUSE_EXC(ctx->cause);
	kprintf("  fault   %s at 0x%08x (cause 0x%08x)\n", exc_name(exc), ctx->badvaddr, ctx->cause);
	if (exc >= EXC_MOD && exc <= EXC_ADES)
		panic_fault_detail(ctx->badvaddr, sp, exc == EXC_MOD || exc == EXC_TLBS || exc == EXC_ADES,
		                   exc == EXC_MOD, 0, compact, tiny);
}

void arch_panic_registers(arch_context_t *ctx, int tiny)
{
	kprintf("    EPC %08x SP %08x STATUS %08x CAUSE %08x\n", ctx->epc, ctx->regs[29], ctx->status, ctx->cause);
	if (tiny) return;
	for (int i = 0; i < 32; i += 8) {
		kprintf("   ");
		for (int j = i; j < i + 8; j++) kprintf(" %08x", ctx->regs[j]);
		kprintf("\n");
	}
}
