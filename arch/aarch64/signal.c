/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The aarch64 signal frame (asm/sigcontext.h), as libgcc's and gdb's unwinders,
 * glibc, musl, Go and the JVM read it, and as they hand it back edited. */
#include <kernel/sigframe.h>
#include <kernel/hal.h>
#include <kernel/sched.h>
#include <kernel/vdso.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/mm/swap.h>
#include <kernel/mm/vm.h>
#include <asm/context.h>
#include <asm/fpsimd.h>
#include <asm/sigcontext.h>

#define SA_SIGINFO   4
#define SA_RESTORER  0x04000000UL

/* The frame record every handler starts with: x29 points at it, so a frame
 * pointer walk goes from the handler to the interrupted function. */
typedef struct { uint64_t fp, lr; } frame_record_t;

/* the frame, the record above it, and the most the 16-byte alignment skips */
unsigned long arch_sigframe_max(void) { return SIGFRAME_SIZE + sizeof(frame_record_t) + 16; }

static int frame_write(uint64_t to, const void *from, size_t n)
{
	if (copy_to_user((void *)to, from, n) == 0) return 0;
	return swap_user_retry(to, n) && copy_to_user((void *)to, from, n) == 0 ? 0 : -1;
}

static void frame_fill(sigframe_t *f, const arch_context_t *tf, process_t *p, int sig, uint64_t old_mask)
{
	sig_ucontext_t *uc = &f->uc;
	uc->ss_sp    = (uint64_t)p->altstack.ss_sp;
	uc->ss_flags = p->altstack.ss_size ? p->altstack.ss_flags : SS_DISABLE;
	uc->ss_size  = p->altstack.ss_size;
	uc->sigmask  = old_mask;
	memcpy(uc->regs, tf->regs, sizeof uc->regs);
	uc->sp     = tf->sp;
	uc->pc     = tf->elr;
	uc->pstate = tf->spsr;
	const fpsimd_state_t *fp = &task_fpsimd(p)->st;
	arch_fpu_save(p);
	f->fpsimd.head = (sigctx_head_t){ FPSIMD_MAGIC, sizeof f->fpsimd };
	f->fpsimd.fpsr = fp->fpsr;
	f->fpsimd.fpcr = fp->fpcr;
	memcpy(f->fpsimd.vregs, fp->vregs, sizeof f->fpsimd.vregs);
	if (p->fault_sig == sig) {
		uc->fault_address = p->fault_addr;
		if (p->fault_err) {
			f->esr.head = (sigctx_head_t){ ESR_MAGIC, sizeof f->esr };
			f->esr.esr  = p->fault_err;
		}
		p->fault_sig = 0;
	}
}

/* Build the handler frame on the user stack and point tf at the handler. */
int arch_sig_setup_frame(arch_context_t *tf, process_t *p, int sig, void (*handler)(int),
                         const sigaction_t *sa, const sigqueue_t *si, uint64_t old_mask)
{
	uint64_t rec = ((sig_frame_sp(p, sa->sa_flags, tf->sp) & ~15UL) - sizeof(frame_record_t));
	uint64_t usp = rec - SIGFRAME_SIZE;
	/* no room below a bad or overflowed sp: the caller forces a SIGSEGV */
	if (!access_ok((void *)usp, SIGFRAME_SIZE + sizeof(frame_record_t))) return -1;
	sigframe_t f;                    /* staged: a raw store to a read-only stack would fault in the kernel */
	memset(&f, 0, sizeof f);
	frame_fill(&f, tf, p, sig, old_mask);
	int info = (sa->sa_flags & SA_SIGINFO) != 0;
	if (info) sig_put_siginfo(f.info, si);
	frame_record_t fr = { tf->regs[29], tf->regs[30] };
	if (frame_write(usp, &f, sizeof f) || frame_write(rec, &fr, sizeof fr)) return -1;

	tf->regs[0] = (uint64_t)sig;
	if (info) {
		tf->regs[1] = usp + __builtin_offsetof(sigframe_t, info);
		tf->regs[2] = usp + __builtin_offsetof(sigframe_t, uc);
	}
	/* glibc sets no restorer on this ABI: the handler returns through the
	 * vDSO's __kernel_rt_sigreturn, which unwinders know by its instructions */
	tf->regs[30] = (sa->sa_flags & SA_RESTORER) ? (uint64_t)sa->sa_restorer : vdso_sigreturn(p->vm);
	tf->regs[29] = rec;
	tf->sp       = usp;
	tf->elr      = (uint64_t)handler;
	tf->spsr    &= ~PSTATE_BTYPE_TCO;
	return 0;
}

/* The FP/SIMD record of the frame's list at rec, which must be well formed:
 * 0, or -1 for a list that is broken, has none, or has one twice. */
static int frame_fpsimd(uint64_t rec, sigctx_fpsimd_t *fp)
{
	int have = 0;
	for (uint32_t off = 0; off + sizeof(sigctx_head_t) <= SIGCTX_RESERVED; ) {
		sigctx_head_t h;
		if (copy_from_user(&h, (void *)(rec + off), sizeof h)) return -1;
		if (!h.magic) return !h.size && have ? 0 : -1;
		if (h.size < sizeof h || h.size > SIGCTX_RESERVED - off || (h.size & 15)) return -1;
		if (h.magic == FPSIMD_MAGIC) {
			if (have++ || h.size != sizeof *fp || copy_from_user(fp, (void *)(rec + off), sizeof *fp)) return -1;
		} else if (h.magic != ESR_MAGIC) {
			return -1;
		}
		off += h.size;
	}
	return have ? 0 : -1;
}

/* The general registers come back before the rest is judged, as on Linux: the
 * SIGSEGV for a broken frame then shows where the frame would have gone, and
 * its si_addr is the sp it named. */
void arch_rt_sigreturn(arch_context_t *ctx, process_t *p)
{
	uint64_t usp = ctx->sp;
	sig_ucontext_t uc;
	sigctx_fpsimd_t fp;
	if ((usp & 15) || copy_from_user(&uc, (void *)(usp + __builtin_offsetof(sigframe_t, uc)), sizeof uc)) goto bad;
	p->sig_mask = uc.sigmask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	memcpy(ctx->regs, uc.regs, sizeof ctx->regs);
	ctx->sp   = uc.sp;
	ctx->elr  = uc.pc;
	ctx->spsr = uc.pstate & PSTATE_USER_BITS;
	if (!pstate_user_ok(uc.pstate) || frame_fpsimd(usp + SIGFRAME_RECORDS, &fp)) goto bad;
	fpsimd_state_t *st = &task_fpsimd(p)->st;   /* nothing sleeps from here to the load */
	st->fpsr = fp.fpsr;
	st->fpcr = fp.fpcr;
	memcpy(st->vregs, fp.vregs, sizeof st->vregs);
	arch_fpu_load(p);
	stack_t ss = { .ss_sp = (void *)uc.ss_sp, .ss_flags = uc.ss_flags, .ss_size = uc.ss_size };
	sig_altstack_set(p, &ss, uc.sp);   /* a handler may have edited it; an invalid one is left out */
	return;
bad:
	task_force_sig(SIGSEGV, 0);
	p->fault_code = vm_segv_code(p->vm, ctx->sp, 0);
	p->fault_addr = ctx->sp;
}

/* eret takes any EL0 pc and sp; a bad one faults in EL0, as a user fault */
int arch_user_frame_ok(const arch_context_t *tf) { (void)tf; return 1; }
