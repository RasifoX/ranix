/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The aarch64 signal frame. */
#include <kernel/sigframe.h>
#include <kernel/hal.h>
#include <kernel/sched.h>
#include <kernel/lib/string.h>
#include <kernel/mm/swap.h>
#include <asm/context.h>

#define SA_SIGINFO 4

/* Build the handler frame on the user stack and point tf at the handler. */
void arch_sig_setup_frame(arch_context_t *tf, process_t *p, int sig, void (*handler)(int),
                            const sigaction_t *sa, const sigqueue_t *si, uint64_t old_mask)
{
	int siginfo_wanted = (sa->sa_flags & 4) != 0;   /* SA_SIGINFO */
	/* Frame layout — 736 bytes, 16-byte aligned:
	 *   [sp+  0]  orig_elr  (PC to resume)
	 *   [sp+  8]  orig_x30  (LR)
	 *   [sp+ 16]  old_mask
	 *   [sp+ 24]  padding
	 *   [sp+ 32]  orig_x0 .. orig_x18  (19 caller-saved + indirect-result regs)
	 *   [sp+184]  orig_x29 (frame pointer)
	 *   [sp+192]  orig_spsr
	 *   [sp+200]  orig_fpsr (4) + orig_fpcr (4)
	 *   [sp+208]  orig_q0 .. q31  (512 bytes)
	 *   [sp+720]  padding × 2
	 *   [sp+736]  siginfo_t (128 bytes, SA_SIGINFO)  (→ total 864)
	 *
	 * The FP/SIMD state MUST round-trip: musl's memcpy/strlen are vectorised,
	 * so a signal landing mid-copy whose handler clobbers q-regs would resume
	 * the interrupted op with garbage SIMD state and corrupt memory silently.
	 */
	uint64_t usp = (sig_frame_sp(p, sa->sa_flags, tf->sp) - 864) & ~15UL;
	/* If the user stack can't hold the frame (bad/overflowed sp), writing it
	 * would fault in EL1 and panic. Linux force_sigsegv's the task instead. */
	if (!access_ok((void *)usp, 864)) {   /* a lazy page is fine: copy_to_user below faults it in */
		sig_kill_badframe(p);
	}
	/* Staged in the kernel: a frame on a read-only stack passes the mapped check
	 * above and would fault on a raw store. */
	uint8_t kframe[864] __attribute__((aligned(16)));
	memset(kframe, 0, sizeof kframe);   /* parts left unset (siginfo without SA_SIGINFO, pads) go out as zeros */
	uint64_t uframe = usp;
	usp = (uint64_t)kframe;
	*(uint64_t *)(usp +   0) = tf->elr;
	*(uint64_t *)(usp +   8) = tf->regs[30];
	*(uint64_t *)(usp +  16) = old_mask;
	*(uint64_t *)(usp +  24) = 0;
	for (int _i = 0; _i <= 18; _i++)
		*(uint64_t *)(usp + 32 + (uint64_t)_i * 8) = tf->regs[_i];
	*(uint64_t *)(usp + 184) = tf->regs[29];
	*(uint64_t *)(usp + 192) = tf->spsr;
	*(uint32_t *)(usp + 200) = tf->fpsr;
	*(uint32_t *)(usp + 204) = tf->fpcr;
	for (int _i = 0; _i < 64; _i++)
		*(uint64_t *)(usp + 208 + (uint64_t)_i * 8) = tf->qregs[_i];
	if (siginfo_wanted) sig_put_siginfo((uint8_t *)(usp + 736), si);
	usp = uframe;
	if (copy_to_user((void *)usp, kframe, sizeof(kframe)) != 0 &&
	    !(swap_user_retry(usp, sizeof(kframe)) && copy_to_user((void *)usp, kframe, sizeof(kframe)) == 0)) {
		sig_kill_badframe(p);
	}
	tf->sp                   = usp;
	tf->regs[30]             = sa->sa_restorer ? (uint64_t)sa->sa_restorer
	                                            : tf->elr;
	tf->regs[0]              = (uint64_t)sig;
	if (siginfo_wanted) {
		tf->regs[1] = usp + 736;   /* siginfo_t * */
		tf->regs[2] = 0;           /* ucontext * (unused by RT sigqueue clients) */
	}
	tf->elr                  = (uint64_t)handler;
}

void arch_rt_sigreturn(arch_context_t *ctx, process_t *p)
{
	/* Restore full frame saved by signal_dispatch */
	uint64_t usp  = ctx->sp;
	uint8_t kframe[736];
	if (copy_from_user(kframe, (void *)usp, sizeof(kframe)) != 0) {
		p->exit_code = SIGSEGV; p->killed_by_sig = 1;
		task_exit();
	}
	uint64_t kf = (uint64_t)kframe;
	ctx->elr      = *(uint64_t *)(kf +   0);
	ctx->regs[30] = *(uint64_t *)(kf +   8);
	p->sig_mask   = *(uint64_t *)(kf +  16) & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	for (int _i = 0; _i <= 18; _i++)
		ctx->regs[_i] = *(uint64_t *)(kf + 32 + (uint64_t)_i * 8);
	ctx->regs[29] = *(uint64_t *)(kf + 184);
	/* PSTATE comes from the untrusted user stack — sanitize before it reaches
	 * `msr spsr_el1; eret`: keep only NZCV, forcing the rest to 0 (= EL0t, IRQs
	 * enabled, IL/SS clear). Without this a crafted frame with M=EL1h would eret
	 * straight into the kernel with user-controlled registers (local root). */
	ctx->spsr     = *(uint64_t *)(kf + 192) & 0xF0000000UL;
	ctx->fpsr     = *(uint32_t *)(kf + 200);
	ctx->fpcr     = *(uint32_t *)(kf + 204);
	for (int _i = 0; _i < 64; _i++)
		ctx->qregs[_i] = *(uint64_t *)(kf + 208 + (uint64_t)_i * 8);
	ctx->sp       = usp + 864;
}

/* eret takes any EL0 pc and sp; a bad one faults in EL0, as a user fault */
int arch_user_frame_ok(const arch_context_t *tf) { (void)tf; return 1; }
