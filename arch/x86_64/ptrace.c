/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of an x86_64 thread: user_regs_struct, the trap flag,
 * the FXSAVE image. */
#include <kernel/proc.h>
#include <asm/ptrace.h>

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
