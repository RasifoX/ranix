/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of an x86_64 thread: user_regs_struct, the trap flag,
 * the FXSAVE image. */
#include <kernel/proc.h>
#include <asm/ptrace.h>
#include <asm/cpu.h>
#include <kernel/errno.h>

#define USER_TOP 0x00007FFFFFFFF000ULL

void arch_ptrace_get_regs(const process_t *t, const arch_context_t *c, ptrace_regs_t *ur)
{
	ur->r15 = c->r15; ur->r14 = c->r14; ur->r13 = c->r13; ur->r12 = c->r12;
	ur->rbp = c->rbp; ur->rbx = c->rbx;
	ur->r11 = c->r11; ur->r10 = c->r10; ur->r9  = c->r9;  ur->r8  = c->r8;
	ur->rax = c->rax; ur->rcx = c->rcx; ur->rdx = c->rdx;
	ur->rsi = c->rsi; ur->rdi = c->rdi;
	ur->orig_rax = (t->in_syscall || t->ptrace_stop == 2)
	             ? (uint64_t)(long)t->last_syscall : (uint64_t)-1;
	/* gdb tells 64-bit from 32-bit code by the value of cs */
	ur->rip = c->rip; ur->cs  = c->cs;  ur->eflags  = c->rflags;
	ur->rsp = c->rsp; ur->ss  = c->ss;
	ur->ds  = t->user_ds; ur->es = t->user_es;
	ur->fs  = t->user_fs; ur->gs = t->user_gs;
	ur->fs_base = t->tls_base;
	ur->gs_base = t->user_gs_base;
}

/* A selector is 16 bits, and ring 3's or null: Linux's EIO for any other. One
 * that names nothing is taken: the task's cs or ss is SIGSEGV when it goes
 * on, the others read as null. */
static int sel_bad(uint64_t sel) { return (uint16_t)sel && (sel & 3) != 3; }

int arch_ptrace_set_regs(process_t *t, arch_context_t *c, const ptrace_regs_t *ur)
{
	if (sel_bad(ur->cs) || sel_bad(ur->ss) || !(uint16_t)ur->cs || !(uint16_t)ur->ss ||
	    sel_bad(ur->ds) || sel_bad(ur->es) || sel_bad(ur->fs) || sel_bad(ur->gs) ||
	    ur->fs_base >= USER_TOP || ur->gs_base >= USER_TOP)
		return -EIO;
	c->cs = (uint16_t)ur->cs; c->ss = (uint16_t)ur->ss;
	t->user_ds = (uint16_t)ur->ds; t->user_es = (uint16_t)ur->es;
	t->user_fs = (uint16_t)ur->fs; t->user_gs = (uint16_t)ur->gs;
	t->tls_base     = t->user_fs ? 0 : ur->fs_base;   /* a selector brings its own base */
	t->user_gs_base = t->user_gs ? 0 : ur->gs_base;
	seg_changed(t);
	c->r15 = ur->r15; c->r14 = ur->r14; c->r13 = ur->r13; c->r12 = ur->r12;
	c->rbp = ur->rbp; c->rbx = ur->rbx;
	c->r11 = ur->r11; c->r10 = ur->r10; c->r9  = ur->r9;  c->r8  = ur->r8;
	c->rax = ur->rax; c->rcx = ur->rcx; c->rdx = ur->rdx;
	c->rsi = ur->rsi; c->rdi = ur->rdi;
	c->rip = ur->rip;
	c->rflags = RFLAGS_FROM_USER(ur->eflags);   /* as rt_sigreturn */
	c->rsp = ur->rsp;
	if (t->in_syscall) t->last_syscall = (int)ur->orig_rax;   /* the call about to run; -1: none */
	return 0;
}

/* A program may set TF itself, to have a SIGTRAP after each instruction: that one
 * stays in its frame. Only the tracer's is put in and taken out here. */
void arch_ptrace_single_step(arch_context_t *c, int on)
{
	process_t *p = task_current();
	const uint64_t tf = 1UL << 8;        /* RFLAGS.TF */
	if (on && !(c->rflags & tf)) { c->rflags |= tf; p->step_tf = 1; }
	else if (!on && p->step_tf)  { c->rflags &= ~tf; p->step_tf = 0; }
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
