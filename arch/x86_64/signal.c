/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The x86_64 signal frame: rt_sigframe with its ucontext, FXSAVE image and
 * the YMM upper halves, as glibc, musl, gdb and Go read it. */
#include <kernel/sigframe.h>
#include <kernel/hal.h>
#include <kernel/sched.h>
#include <kernel/lib/string.h>
#include <kernel/mm/swap.h>
#include <asm/context.h>
#include <asm/cpu.h>
#include <asm/gdt.h>

#define SA_SIGINFO 4

/* uc_flags */
#define UC_SIGCONTEXT_SS     2   /* csgsfs holds ss, and sigreturn takes it */
#define UC_STRICT_RESTORE_SS 4   /* as it is, even one that cannot be loaded */

/* ucontext_t: flags, link, stack (SS_DISABLE), mcontext gregs[23] in
 * REG_R8..REG_CR2 order, fpregs → the fxsave area, sigmask */
static void sig_fill_ucontext(arch_context_t *tf, process_t *p, int sig, uint8_t *uc,
                              uint64_t uframe, uint64_t old_mask)
{
	memset(uc, 0, 432);
	*(uint64_t *)uc = UC_SIGCONTEXT_SS | (tf->cs == GDT_USER_CS ? UC_STRICT_RESTORE_SS : 0);
	*(int32_t  *)(uc + 24) = 2;                      /* uc_stack.ss_flags = SS_DISABLE */
	uint64_t *g = (uint64_t *)(uc + 40);
	g[0]  = tf->r8;  g[1]  = tf->r9;  g[2]  = tf->r10; g[3]  = tf->r11;
	g[4]  = tf->r12; g[5]  = tf->r13; g[6]  = tf->r14; g[7]  = tf->r15;
	g[8]  = tf->rdi; g[9]  = tf->rsi; g[10] = tf->rbp; g[11] = tf->rbx;
	g[12] = tf->rdx; g[13] = tf->rax; g[14] = tf->rcx; g[15] = tf->rsp;
	g[16] = tf->rip; g[17] = tf->rflags;
	g[18] = (tf->cs & 0xffff) | tf->ss << 48;        /* csgsfs: cs, gs and fs (0, as Linux), ss */
	if (p->fault_sig == sig) {
		g[19] = p->fault_err;  g[20] = p->fault_trap;  g[22] = p->fault_addr;
		p->fault_sig = 0;
	}
	g[21] = old_mask;
	*(uint64_t *)(uc + 224) = uframe + 168;          /* fpregs */
	*(uint64_t *)(uc + 296) = old_mask;              /* uc_sigmask */
}

/* Build the handler frame on the user stack and point tf at the handler. */
int arch_sig_setup_frame(arch_context_t *tf, process_t *p, int sig, void (*handler)(int),
                            const sigaction_t *sa, const sigqueue_t *si, uint64_t old_mask)
{
	int siginfo_wanted = (sa->sa_flags & 4) != 0;   /* SA_SIGINFO */
	/* Frame layout — 168 bytes, rsp kept 8 mod 16 (post-call ABI convention):
	 *   [rsp+  0]  return addr (sa_restorer → rt_sigreturn)
	 *   [rsp+  8]  old_mask
	 *   [rsp+ 16]  orig_rip
	 *   [rsp+ 24]  orig_rsp
	 *   [rsp+ 32]  orig_rflags
	 *   [rsp+ 40]  orig_rax
	 *   [rsp+ 48]  orig_rbx
	 *   [rsp+ 56]  orig_rcx
	 *   [rsp+ 64]  orig_rdx
	 *   [rsp+ 72]  orig_rsi
	 *   [rsp+ 80]  orig_rdi
	 *   [rsp+ 88]  orig_rbp
	 *   [rsp+ 96]  orig_r8
	 *   [rsp+104]  orig_r9
	 *   [rsp+112]  orig_r10
	 *   [rsp+120]  orig_r11
	 *   [rsp+128]  orig_r12
	 *   [rsp+136]  orig_r13
	 *   [rsp+144]  orig_r14
	 *   [rsp+152]  orig_r15
	 *   [rsp+160]  padding × 1
	 *   [rsp+168]  fxsave area (512 bytes, 16-byte aligned)
	 *   [rsp+680]  siginfo_t (128 bytes, SA_SIGINFO)
	 *   [rsp+808]  ucontext_t, Linux x86_64 layout (424 bytes) + 8 pad
	 *   [rsp+1240] upper halves of ymm0-15 (256 bytes, → total 1496)
	 * rt_sigreturn reads base = ctx->rsp (= frame_base+8 after handler ret).
	 * SA_SIGINFO handlers get the ucontext in rdx: JavaScriptCore's GC suspend
	 * handler reads uc_mcontext.gregs[REG_RSP] and faulted at 0xa0 when it was
	 * NULL. It is a snapshot: rt_sigreturn restores from the fields above, so
	 * edits a handler makes to the ucontext are not applied.
	 * The FP/SSE state must round-trip or a handler's xmm use corrupts the
	 * interrupted code's vector registers (same class as the aarch64 bug). */
	/* 128: the System V red zone, which a handler on the same stack must not touch.
	 * 8-mod-16 entry; usp+168 is 16-aligned. */
	uint64_t usp = ((sig_frame_sp(p, sa->sa_flags, tf->rsp - 128) & ~15UL) - 1496);
	/* Bad/overflowed user sp: writing the frame would fault in the kernel and
	 * panic. The caller forces a SIGSEGV instead. */
	if (!access_ok((void *)usp, 1496)) {   /* a lazy page is fine: copy_to_user below faults it in */
		return -1;
	}
	/* Staged in the kernel: a frame on a read-only stack passes the mapped check
	 * above and would fault on a raw store. */
	uint8_t kframe[1496] __attribute__((aligned(16)));
	memset(kframe, 0, sizeof kframe);   /* parts left unset (siginfo without SA_SIGINFO, pads) go out as zeros */
	uint64_t uframe = usp;
	usp = (uint64_t)kframe;
	*(uint64_t *)(usp +   0) = sa->sa_restorer ? (uint64_t)sa->sa_restorer : tf->rip;
	*(uint64_t *)(usp +   8) = old_mask;
	*(uint64_t *)(usp +  16) = tf->rip;
	*(uint64_t *)(usp +  24) = tf->rsp;
	*(uint64_t *)(usp +  32) = tf->rflags;
	*(uint64_t *)(usp +  40) = tf->rax;
	*(uint64_t *)(usp +  48) = tf->rbx;
	*(uint64_t *)(usp +  56) = tf->rcx;
	*(uint64_t *)(usp +  64) = tf->rdx;
	*(uint64_t *)(usp +  72) = tf->rsi;
	*(uint64_t *)(usp +  80) = tf->rdi;
	*(uint64_t *)(usp +  88) = tf->rbp;
	*(uint64_t *)(usp +  96) = tf->r8;
	*(uint64_t *)(usp + 104) = tf->r9;
	*(uint64_t *)(usp + 112) = tf->r10;
	*(uint64_t *)(usp + 120) = tf->r11;
	*(uint64_t *)(usp + 128) = tf->r12;
	*(uint64_t *)(usp + 136) = tf->r13;
	*(uint64_t *)(usp + 144) = tf->r14;
	*(uint64_t *)(usp + 152) = tf->r15;
	*(uint64_t *)(usp + 160) = 0;
	/* the FPU is in the registers (it is kept at task switches): take it */
	arch_fpu_save(p);
	memcpy((void *)(usp + 168), p->fpu, 512);          /* fxsave image, 16-aligned */
	memcpy((void *)(usp + 1240), p->fpu + 512, 256);   /* ymm upper halves */
	if (siginfo_wanted) sig_put_siginfo((uint8_t *)(usp + 680), si);
	sig_fill_ucontext(tf, p, sig, (uint8_t *)(usp + 808), uframe, old_mask);
	usp = uframe;
	if (copy_to_user((void *)usp, kframe, sizeof(kframe)) != 0 &&
	    !(swap_user_retry(usp, sizeof(kframe)) && copy_to_user((void *)usp, kframe, sizeof(kframe)) == 0)) {
		return -1;
	}
	tf->rsp                  = usp;
	tf->rdi                  = (uint64_t)sig;
	if (siginfo_wanted) {
		tf->rsi = usp + 680;   /* siginfo_t * */
		tf->rdx = usp + 808;   /* ucontext_t * */
	}
	tf->rip                  = (uint64_t)handler;
	tf->cs                   = GDT_USER_CS;            /* 64-bit code, whatever was interrupted */
	tf->ss                   = GDT_USER_DS;
	tf->rflags              &= ~(0x400UL | 0x100UL);   /* the handler starts with DF and TF clear (SysV ABI, Linux) */
	return 0;
}

void arch_rt_sigreturn(arch_context_t *ctx, process_t *p)
{
	/* After handler ret + restorer syscall, ctx->rsp = frame_base+8.
	 * Frame layout matches signal_dispatch: offsets from frame_base+8. */
	uint64_t base = ctx->rsp;
	uint8_t kframe[160 + 512] __attribute__((aligned(16)));
	if (copy_from_user(kframe, (void *)base, sizeof(kframe)) != 0) {
		p->exit_code = SIGSEGV; p->killed_by_sig = 1;
		task_exit();
	}
	if (copy_from_user(p->fpu + 512, (void *)(base + 1232), 256) != 0) {
		p->exit_code = SIGSEGV; p->killed_by_sig = 1;
		task_exit();
	}
	uint64_t kf = (uint64_t)kframe;
	p->sig_mask   = *(uint64_t *)(kf +   0) & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	ctx->rip      = *(uint64_t *)(kf +   8);
	ctx->rsp      = *(uint64_t *)(kf +  16);
	/* RFLAGS comes from the untrusted user stack — keep only the user arithmetic
	 * flags (CF PF AF ZF SF TF DF OF) and force IF=1 / IOPL=0 / reserved bit, so
	 * a crafted frame can't run ring-3 with interrupts masked or grant itself I/O
	 * privilege (CS isn't restored, so no ring change, but the flags still matter). */
	ctx->rflags   = (*(uint64_t *)(kf +  24) & 0x00000CD5UL) | 0x202UL;
	ctx->rax      = *(uint64_t *)(kf +  32);
	ctx->rbx      = *(uint64_t *)(kf +  40);
	ctx->rcx      = *(uint64_t *)(kf +  48);
	ctx->rdx      = *(uint64_t *)(kf +  56);
	ctx->rsi      = *(uint64_t *)(kf +  64);
	ctx->rdi      = *(uint64_t *)(kf +  72);
	ctx->rbp      = *(uint64_t *)(kf +  80);
	ctx->r8       = *(uint64_t *)(kf +  88);
	ctx->r9       = *(uint64_t *)(kf +  96);
	ctx->r10      = *(uint64_t *)(kf + 104);
	ctx->r11      = *(uint64_t *)(kf + 112);
	ctx->r12      = *(uint64_t *)(kf + 120);
	ctx->r13      = *(uint64_t *)(kf + 128);
	ctx->r14      = *(uint64_t *)(kf + 136);
	ctx->r15      = *(uint64_t *)(kf + 144);
	memcpy(p->fpu, (void *)(kf + 160), 512);
	/* fxrstor runs in ring 0 and #GPs on a reserved MXCSR bit */
	*(uint32_t *)&p->fpu[24] &= 0xffff;
	arch_fpu_load(p);   /* back into the registers: no frame restores it now */
	/* A handler edits the ucontext it was given: a JIT moves rip past a trapping
	 * instruction, Go injects a call. That copy is what the program sees as its
	 * registers, so it wins over the frame's. Frame base + 808, as in signal.c. */
	uint64_t g[19], umask, flags;
	if (copy_from_user(&flags, (void *)(base - 8 + 808), sizeof(flags)) != 0 ||
	    copy_from_user(g, (void *)(base - 8 + 808 + 40), sizeof(g)) != 0 ||
	    copy_from_user(&umask, (void *)(base - 8 + 808 + 296), sizeof(umask)) != 0 ||
	    !(flags & UC_SIGCONTEXT_SS))
		return;   /* no ucontext: a frame built by hand, not by delivery */
	ctx->r8  = g[0];  ctx->r9  = g[1];  ctx->r10 = g[2];  ctx->r11 = g[3];
	ctx->r12 = g[4];  ctx->r13 = g[5];  ctx->r14 = g[6];  ctx->r15 = g[7];
	ctx->rdi = g[8];  ctx->rsi = g[9];  ctx->rbp = g[10]; ctx->rbx = g[11];
	ctx->rdx = g[12]; ctx->rax = g[13]; ctx->rcx = g[14]; ctx->rsp = g[15];
	ctx->rip = g[16];
	/* ring 3 selectors; one that names no code or stack of ring 3 ends the
	 * task on the way out (arch_user_frame_ok) */
	ctx->cs = (g[18] & 0xffff) | 3;
	ctx->ss = g[18] >> 48 | 3;
	if (ctx->cs == GDT_USER_CS && !(flags & UC_STRICT_RESTORE_SS) && !seg_frame_ok(ctx)) ctx->ss = GDT_USER_DS;
	ctx->rflags = (g[17] & 0x00000CD5UL) | 0x202UL;
	p->sig_mask = umask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
}

/* iretq faults in ring 0 on a non-canonical rip or rsp, on a selector ring 3
 * cannot run on, and on a rip past a 32-bit segment */
int arch_user_frame_ok(const arch_context_t *tf)
{
	if ((tf->rip | tf->rsp) >> 47) return 0;
	return (tf->cs == GDT_USER_CS && tf->ss == GDT_USER_DS) || seg_frame_ok(tf);
}
