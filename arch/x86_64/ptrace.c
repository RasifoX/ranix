/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of an x86_64 thread: user_regs_struct, the trap flag,
 * the FXSAVE image. */
#include <kernel/proc.h>
#include <asm/ptrace.h>
#include <kernel/errno.h>

void arch_ptrace_get_regs(const process_t *t, const arch_context_t *c, ptrace_regs_t *ur)
{
	ur->r15 = c->r15; ur->r14 = c->r14; ur->r13 = c->r13; ur->r12 = c->r12;
	ur->rbp = c->rbp; ur->rbx = c->rbx;
	ur->r11 = c->r11; ur->r10 = c->r10; ur->r9  = c->r9;  ur->r8  = c->r8;
	ur->rax = c->rax; ur->rcx = c->rcx; ur->rdx = c->rdx;
	ur->rsi = c->rsi; ur->rdi = c->rdi;
	ur->orig_rax = (t->in_syscall || t->ptrace_stop == 2)
	             ? (uint64_t)(long)t->last_syscall : (uint64_t)-1;
	/* Linux's selectors, not ours: gdb tells 64-bit from 32-bit by the value of cs */
	ur->rip = c->rip; ur->cs  = 0x33;  ur->eflags  = c->rflags;
	ur->rsp = c->rsp; ur->ss  = 0x2b;
	ur->fs_base = t->tls_base;
}

void arch_ptrace_set_regs(arch_context_t *c, const ptrace_regs_t *ur)
{
	c->r15 = ur->r15; c->r14 = ur->r14; c->r13 = ur->r13; c->r12 = ur->r12;
	c->rbp = ur->rbp; c->rbx = ur->rbx;
	c->r11 = ur->r11; c->r10 = ur->r10; c->r9  = ur->r9;  c->r8  = ur->r8;
	c->rax = ur->rax; c->rcx = ur->rcx; c->rdx = ur->rdx;
	c->rsi = ur->rsi; c->rdi = ur->rdi;
	c->rip = ur->rip;
	/* a tracee runs at ring 3 — sanitize like rt_sigreturn: keep the user
	 * arithmetic flags, force IF=1 / IOPL=0 so SETREGS can't disable IRQs or
	 * grant I/O privilege in the tracee. */
	c->rflags = (ur->eflags & 0x00000CD5UL) | 0x202UL;
	c->rsp = ur->rsp;
}

void arch_ptrace_single_step(arch_context_t *c, int on)
{
	if (on) c->rflags |= (1UL << 8);     /* RFLAGS.TF */
	else    c->rflags &= ~(1UL << 8);
}

/* the tracee is stopped, off the CPU: its FPU state is in its task, put
 * there when it left the CPU (arch_fpu_switch) */
void *arch_ptrace_fpregs(process_t *t, arch_context_t *c, size_t *len)
{
	(void)c;
	*len = 512;   /* the fxsave image */
	return t->fpu;
}

/* reserved MXCSR bits would #GP in fxrstor; loaded when it runs next */
void arch_ptrace_fpregs_written(process_t *t, arch_context_t *c)
{
	(void)c;
	*(uint32_t *)&t->fpu[24] &= 0xffff;
}

/* ── debug registers through ptrace (u_debugreg), as Linux checks them ─────
 * Addresses in user space only (a kernel one is EINVAL: Linux refuses to
 * register it, LTP ptrace08), DR7 a breakpoint per enabled slot with a valid
 * type and length (not I/O; an execute one 1 byte long; the address aligned to
 * the length), and each reads back what was written (LTP ptrace10; Ranix took
 * the writes, dropped them, and read 0).
 * They are kept, not loaded into the CPU: arming them needs a #DB entry that
 * trusts MSR_GS_BASE rather than CS. A data breakpoint on the user stack after
 * MOV SS defers the #DB to the first instruction of syscall/int3 in kernel mode
 * with the user's GS (CVE-2018-8897; LTP ptrace09 reset Casper when they were
 * armed). Until that entry exists a debugger's watchpoint stays silent, as before. */
#define DR6_RESERVED 0xFFFF0FF0ULL
#define USER_TOP     0x00007FFFFFFFF000ULL

static int dr7_slot_ok(uint64_t dr7, int i, uint64_t addr)
{
	unsigned rw = (unsigned)(dr7 >> (16 + 4 * i)) & 3, ln = (unsigned)(dr7 >> (18 + 4 * i)) & 3;
	if (rw == 2) return 0;                          /* I/O breakpoints: not for users */
	if (rw == 0 && ln != 0) return 0;               /* an execute one is 1 byte */
	uint64_t len = ln == 0 ? 1 : ln == 1 ? 2 : ln == 3 ? 4 : 8;
	return (addr & (len - 1)) == 0 && addr + len <= USER_TOP;
}

long arch_ptrace_debugreg(struct process *t, unsigned n, uint64_t *val, int write)
{
	if (n == 4 || n == 5 || n > 7) return -EIO;
	unsigned slot = n < 4 ? n : n == 6 ? 4 : 5;
	if (!write) {
		*val = n == 6 ? (t->hwbp[4] | DR6_RESERVED) : t->hwbp[slot];
		return 0;
	}
	uint64_t v = *val;
	if (n < 4) {
		if (v >= USER_TOP) return -EINVAL;
		uint64_t dr7 = t->hwbp[5];
		if ((dr7 & (3ULL << (2 * n))) && !dr7_slot_ok(dr7, (int)n, v)) return -EINVAL;
		t->hwbp[n] = v;
		return 0;
	}
	if (n == 6) { t->hwbp[4] = v & 0xF; return 0; }
	v &= 0xFFFF00FFULL;                             /* enables, types, lengths; no GD, GE/LE */
	for (int i = 0; i < 4; i++)
		if ((v & (3ULL << (2 * i))) && !dr7_slot_ok(v, i, t->hwbp[i])) return -EINVAL;
	t->hwbp[5] = v;
	return 0;
}
