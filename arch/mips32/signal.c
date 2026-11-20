/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The MIPS o32 signal frame, as Linux lays it out and musl/gdb read it:
 *   rt_sigframe { u32 ass[4]; u32 code[2]; siginfo (128); ucontext }
 * ucontext { flags; link; stack_t (12); [pad]; mcontext (592) at 24;
 *            sigset (128) at 616 } = 744 bytes.
 * mcontext { regmask; status; u64 pc; u64 gregs[32]; u64 fpregs[32]; ...;
 *            u64 mdhi at 552; u64 mdlo at 560 }.
 * The return path is code[]: li v0, rt_sigreturn; syscall (the cores here
 * execute any readable page). */
#include <kernel/sigframe.h>
#include <kernel/hal.h>
#include <kernel/sched.h>
#include <kernel/lib/string.h>
#include <kernel/mm/swap.h>
#include <asm/context.h>
#include <asm/cp0.h>

#define SA_SIGINFO 4

#define F_CODE   16
#define F_INFO   24
#define F_UC     152
#define F_SIZE   (F_UC + 744)
#define UC_MC    24
#define UC_MASK  616
#define MC_STATUS 4
#define MC_PC    8
#define MC_GREGS 16
#define MC_HI    552
#define MC_LO    560

#define P32(b, o) (*(uint32_t *)((b) + (o)))
#define P64(b, o) (*(uint64_t *)((b) + (o)))

void arch_sig_setup_frame(arch_context_t *tf, process_t *p, int sig, void (*handler)(int),
                          const sigaction_t *sa, const sigqueue_t *si, uint64_t old_mask)
{
	uint32_t usp = (uint32_t)(sig_frame_sp(p, sa->sa_flags, tf->regs[29]) - F_SIZE) & ~7u;
	if (!access_ok((void *)(uintptr_t)usp, F_SIZE)) sig_kill_badframe(p);
	uint8_t kf[F_SIZE] __attribute__((aligned(8)));
	memset(kf, 0, sizeof kf);
	P32(kf, F_CODE)     = 0x24020000u | SYS_ARCH_RT_SIGRETURN;   /* li v0, rt_sigreturn */
	P32(kf, F_CODE + 4) = 0x0000000cu;                            /* syscall */
	sig_put_siginfo(kf + F_INFO, si);
	uint8_t *mc = kf + F_UC + UC_MC;
	P32(mc, MC_STATUS) = tf->status;
	P64(mc, MC_PC) = tf->epc;
	for (int i = 0; i < 32; i++) P64(mc, MC_GREGS + 8 * i) = tf->regs[i];
	P64(mc, MC_HI) = tf->hi;
	P64(mc, MC_LO) = tf->lo;
	P32(kf, F_UC + UC_MASK)     = (uint32_t)old_mask;           /* sigset words: signals 1-32 */
	P32(kf, F_UC + UC_MASK + 4) = (uint32_t)(old_mask >> 32);   /* then 33-64 */
	if (copy_to_user((void *)(uintptr_t)usp, kf, sizeof kf) != 0 &&
	    !(swap_user_retry(usp, sizeof kf) && copy_to_user((void *)(uintptr_t)usp, kf, sizeof kf) == 0))
		sig_kill_badframe(p);
	arch_sync_icache(usp + F_CODE, 8);   /* the return code was just written */
	tf->regs[29] = usp;
	tf->regs[4]  = (uint32_t)sig;
	tf->regs[5]  = (sa->sa_flags & SA_SIGINFO) ? usp + F_INFO : 0;
	tf->regs[6]  = (sa->sa_flags & SA_SIGINFO) ? usp + F_UC : 0;
	tf->regs[31] = usp + F_CODE;
	tf->regs[25] = (uint32_t)(uintptr_t)handler;   /* t9: o32 calls through it */
	tf->epc      = (uint32_t)(uintptr_t)handler;
}

void arch_rt_sigreturn(arch_context_t *ctx, process_t *p)
{
	uint32_t usp = ctx->regs[29];   /* the handler returned with the frame's sp */
	uint8_t uc[744] __attribute__((aligned(8)));
	if (copy_from_user(uc, (const void *)(uintptr_t)(usp + F_UC), sizeof uc) != 0) {
		p->exit_code = SIGSEGV; p->killed_by_sig = 1;
		task_exit();
	}
	uint8_t *mc = uc + UC_MC;
	for (int i = 1; i < 32; i++) {
		if (i == 26 || i == 27) continue;      /* k0, k1: the kernel's */
		ctx->regs[i] = (uint32_t)P64(mc, MC_GREGS + 8 * i);
	}
	ctx->epc = (uint32_t)P64(mc, MC_PC);
	ctx->hi  = (uint32_t)P64(mc, MC_HI);
	ctx->lo  = (uint32_t)P64(mc, MC_LO);
	/* Status is not taken from the user: user mode, interrupts on, always */
	ctx->status = ST_IM | ST_IE | ST_EXL | ST_KSU_U;
	uint64_t mask = (uint64_t)P32(uc, UC_MASK) | (uint64_t)P32(uc, UC_MASK + 4) << 32;
	p->sig_mask = mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
}

/* a kernel-mode pc never reaches eret to user: kseg addresses fault there */
int arch_user_frame_ok(const arch_context_t *tf) { return tf->epc < 0x80000000u && tf->regs[29] < 0x80000000u; }
