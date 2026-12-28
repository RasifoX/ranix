/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <generated/autoconf.h>
#include <asm/gdt.h>

/* Call fn on this CPU's IRQ stack (cpu_context.irq_stack, %gs:24) when the
 * interrupt came from the kernel: the task's stack may then be deep in a
 * syscall already, and the handler on top of it ran it off its end (sys_mount's
 * frames under a disk mount, the timer interrupt's hung-task sweep on top:
 * c-umountbusy, 11-27). From user mode the task stack holds only the frame, and
 * the reschedule that follows must be on it, so the call stays there; nested
 * on the IRQ stack it stays too. After save_context: the interrupted CS is at
 * 912(%rsp). Uses rax, rcx and r13 (restored from the frame by restore_context);
 * rdi carries fn's argument through. */
.macro irq_call fn
	testq $3, 912(%rsp)
	jnz 8f
	movq %gs:24, %rax
	leaq -CONFIG_KSTACK_SIZE(%rax), %rcx
	cmpq %rcx, %rsp
	jb 7f
	cmpq %rax, %rsp
	jb 8f
7:	movq %rsp, %r13
	movq %rax, %rsp
	call \fn
	movq %r13, %rsp
	jmp 9f
8:	call \fn
9:
.endm

.macro save_context
	/* DF is the user's to set (std, or a sigreturn frame) and no IDT gate clears it:
	 * with it set the kernel's rep movsb/stosb run backwards, and a page fault's
	 * memset of a fresh page zeroed the page below it, kernel heap.
	 * iretq gives the user's back. The syscall entry clears it through SFMASK. */
	cld
	pushq %rax
	pushq %rbx
	pushq %rcx
	pushq %rdx
	pushq %rsi
	pushq %rdi
	pushq %rbp
	pushq %r8
	pushq %r9
	pushq %r10
	pushq %r11
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	subq  $768, %rsp
	/* the FPU stays as it is: saved at a task switch (arch_fpu_switch) */
.endm

.macro restore_context
	/* the FPU is the task's already (arch_fpu_switch) */
	addq  $768, %rsp
	popq  %r15
	popq  %r14
	popq  %r13
	popq  %r12
	popq  %r11
	popq  %r10
	popq  %r9
	popq  %r8
	popq  %rbp
	popq  %rdi
	popq  %rsi
	popq  %rdx
	popq  %rcx
	popq  %rbx
	popq  %rax
.endm

/* The way to ring 3, for every path: rsp at the frame's rip, the program's
 * registers in place, interrupts off. The IRETQ is where the CPU looks at the
 * cs, ss and rip it is to take. What it refuses faults there, in ring 0, and
 * common_exc makes that the program's own fault. */
.global to_user
to_user:
	swapgs
iretq_to_user:
	iretq

/* uint16_t seg_load_gs(uint16_t sel): gs, loaded with the program's base
 * swapped in, as the load replaces the base in use. Returns what gs holds
 * then: null, when the CPU refused sel. Interrupts are off (their entry goes
 * by the interrupted cs, the NMI's looks at the base); the fence is for old
 * AMD cores, whose swapgs does not wait for the load before it. */
.global seg_load_gs
seg_load_gs:
	movzwl %di, %eax
1:	swapgs
gs_load:
	movl %eax, %gs
	mfence
	swapgs
	ret
2:	xorl %eax, %eax
	jmp 1b
	.pushsection .__ex_table, "a"
	.balign 8
	.quad gs_load, 2b
	.popsection

.macro exc_no_err vec
.global exc_stub_\vec
exc_stub_\vec:
	pushq $0
	pushq $\vec
	jmp  common_exc
.endm

.macro exc_has_err vec
.global exc_stub_\vec
exc_stub_\vec:
	pushq $\vec
	jmp  common_exc
.endm

exc_no_err  0;  exc_no_err  1;  exc_no_err  2;  exc_no_err  3
exc_no_err  4;  exc_no_err  5;  exc_no_err  6;  exc_no_err  7
exc_has_err 8;  exc_no_err  9;  exc_has_err 10; exc_has_err 11
exc_has_err 12; exc_has_err 13; exc_has_err 14; exc_no_err  15
exc_no_err  16; exc_has_err 17; exc_no_err  18; exc_no_err  19

/* NMI, as Linux's paranoid entry. It can arrive anywhere, IRQs off or not,
 * including the first instructions of the syscall entry, where the CPU is in
 * ring 0 on the user's stack with the user's GS. Through common_exc it took
 * that stack and judged GS by the interrupted CS: with the hard lockup
 * detector's NMI every second, Casper reset under load with nothing in pstore
 * (12-01). Here it runs on its own stack (TSS IST2, idt.c), and GS is the
 * kernel's exactly when MSR_GS_BASE holds a kernel address; it is swapped in
 * and back only when it was not. No task state is touched. */
.global exc_stub_nmi
exc_stub_nmi:
	pushq $0
	pushq $2
	save_context
	movl $0xC0000101, %ecx      /* MSR_GS_BASE */
	rdmsr
	xorl %ebx, %ebx
	testl %edx, %edx            /* a kernel address has the top bit set */
	js 1f
	swapgs
	movl $1, %ebx               /* rbx is callee-saved: swap back after */
1:	movq %rsp, %rdi
	call exc_dispatch
	testl %ebx, %ebx
	jz 2f
	swapgs
2:	restore_context
	addq $16, %rsp
	iretq

common_exc:
	/* Before save_context: [RSP+0]=vec [RSP+8]=err [RSP+16]=RIP [RSP+24]=CS */
	testq $3, 24(%rsp)
	jz .exc_from_kernel
	swapgs
.exc_save:
	save_context
.exc_frame:
	/* A fault can nest a syscall/IRQ return path that is mid-flight once syscall
	 * bodies run IRQ-on (e.g. signal_dispatch growing the user stack). That outer
	 * path relies on task->ctx pointing at ITS frame. Save the caller's ctx (r14,
	 * callee-saved, preserved across exc_dispatch), publish the fault frame for
	 * the duration of dispatch — so ptrace GETREGS/single-step and a fatal fault's
	 * coredump act on the trapping registers — then restore the caller's ctx
	 * before returning to our own frame. Mirrors aarch64 .sync_fault. */
	movq %rsp, %r15
	call task_current
	movq 16(%rax), %r14
	movq %r15, 16(%rax)
	movq %rsp, %rdi
	call exc_dispatch
	call task_current
	movq %r14, 16(%rax)
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)           /* returning to user? */
	jnz to_user
	iretq

/* A fault in ring 0. Two instructions there run with the program's gs base in
 * place and take what the program chose: the load of its gs, which goes on at
 * its fixup, and the IRETQ to ring 3. The latter's fault is the program's, at
 * the rip in the frame that was refused; all its other registers are still in
 * the CPU, and go under that frame (iretq_refused). */
.exc_from_kernel:
	cmpq $iretq_to_user, 16(%rsp)
	je 1f
	cmpq $gs_load, 16(%rsp)
	jne .exc_save
	swapgs
	jmp .exc_save
1:	swapgs
	save_context
	movq %rsp, %rdi
	call iretq_refused
	movq %rax, %rsp
	jmp .exc_frame

/* common helper for hardware IRQs (PIC 0x20-0x2F) */
common_irq:
	/* Before save_context: [RSP+0]=vec [RSP+8]=err [RSP+16]=RIP [RSP+24]=CS */
	testq $3, 24(%rsp)
	jz 1f
	swapgs
1:	save_context
	movq %rsp, %rdi
	call prof_sample
	movq %rsp, %r15
	call task_current
	movq 16(%rax), %r14    /* interrupted ctx, restored for a kernel nested IRQ */
	movq %r15, 16(%rax)    /* task->ctx = rsp */

	/* get vector number from the stack (arch_context_t.vector) */
	movq 888(%rsp), %rdi
	irq_call irq_dispatch

	/* An IRQ that interrupted ring 0 (the kernel, e.g. mid-syscall) is
	 * non-preemptible: restore the interrupted path's ctx (saved in r14) and
	 * iretq, leaving need_resched set for the next user boundary. Only an IRQ
	 * that interrupted ring 3 (user) may reschedule. Mirrors aarch64
	 * .irq_ret_kernel — see exceptions_asm.S. */
	testq $3, 912(%rsp)
	jz .irq_ret_kernel

	/* Check for reschedule (per-CPU need_resched at %gs:80) */
	movl %gs:80, %eax
	testl %eax, %eax
	jz .irq_ret
	movl $0, %gs:80

	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)

	call schedule
	call vm_activate
	call sched_get_current_ctx
	movq %rax, %rsp
	call sched_requeue_prev
	call sched_free_dying_kstack

.irq_ret:
	/* Switch to current/new task's saved context before signal delivery */
	call sched_get_current_ctx
	movq %rax, %rsp
	movq %rsp, %rdi
	call signal_dispatch
	call sched_get_current_ctx
	movq %rax, %rsp
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq

.irq_ret_kernel:
	/* Restore the interrupted kernel path's ctx (r14) so a later fork copies
	 * the syscall's frame, not this dangling IRQ frame, then iretq from our own
	 * frame straight back to ring 0 (no swapgs, no schedule, no signals). */
	call task_current
	movq %r14, 16(%rax)
	restore_context
	addq $16, %rsp
	iretq

.macro irq_stub vec
.global irq_stub_\vec
irq_stub_\vec:
	pushq $0
	pushq $0x\vec
	jmp  common_irq
.endm

irq_stub 20; irq_stub 21; irq_stub 22; irq_stub 23
irq_stub 24; irq_stub 25; irq_stub 26; irq_stub 27
irq_stub 28; irq_stub 29; irq_stub 2a; irq_stub 2b
irq_stub 2c; irq_stub 2d; irq_stub 2e; irq_stub 2f
irq_stub 30; irq_stub 31; irq_stub 32; irq_stub 33   /* VEC_MSI_FIRST on */
irq_stub 34; irq_stub 35; irq_stub 36; irq_stub 37
irq_stub 38; irq_stub 39; irq_stub 3a; irq_stub 3b
irq_stub 3c; irq_stub 3d; irq_stub 3e; irq_stub 3f   /* to VEC_MSI_LAST */

.section .rodata
.balign 8
.global irq_stubs_msi
irq_stubs_msi:
	.quad irq_stub_30, irq_stub_31, irq_stub_32, irq_stub_33
	.quad irq_stub_34, irq_stub_35, irq_stub_36, irq_stub_37
	.quad irq_stub_38, irq_stub_39, irq_stub_3a, irq_stub_3b
	.quad irq_stub_3c, irq_stub_3d, irq_stub_3e, irq_stub_3f
.text

/* int $0x80: the same call by the older instruction. The CPU built the lower
 * half of the frame and the gate masked interrupts; from the finished trapframe
 * on it is syscall_entry's path, so nothing the one does is missing in the
 * other. */
.global irq_stub_syscall
irq_stub_syscall:
	swapgs                      /* the gate's callers are user mode */
	/* set_thread_area and get_thread_area are the 32-bit ABI's alone (i386 numbers
	 * 243 and 244): marked by the error code. Every other call is by its 64-bit number. */
	cmpl $243, %eax
	je 1f
	cmpl $244, %eax
	je 2f
	pushq $0
3:	pushq $0x80
	save_context
	jmp .syscall_frame
1:	movl $205, %eax
	pushq $1
	jmp 3b
2:	movl $211, %eax
	pushq $1
	jmp 3b

/* syscall instruction entry: RAX=nr, RCX=user_rip, R11=user_rflags, RSP=user_rsp */
.section .text
.global syscall_entry
syscall_entry:
	swapgs                      /* get kernel GS */
	/* User RSP is in RSP register. Store it in per-CPU area safely. */
	movq %rsp, %gs:48           /* offset 48 is cpu_context.scratch */
	/* switch to kernel stack from per-CPU context offset 16 (kstack_top) */
	movq %gs:16, %rsp

	/* build trapframe */
	pushq $GDT_USER_DS             /* ss */
	pushq %gs:48                   /* rsp (the saved user rsp) */
	pushq %r11                     /* rflags */
	pushq $GDT_USER_CS             /* cs */
	pushq %rcx                     /* rip */
	pushq $0                       /* error */
	pushq $0x80                    /* vector */
	save_context

.syscall_frame:
	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)            /* task->ctx = rsp */

	/* The syscall body runs IRQ-on (Linux model): the trapframe and task->ctx
	 * are now published, the kstack switch is done, and %gs:48 scratch is no
	 * longer live, so an IRQ taken here lands on a fully-built kernel state and
	 * the IRQ stub's CS gate keeps it non-preemptible. Re-mask before the
	 * signal/resched/exit tail (which the timer must not land in). Mirrors
	 * aarch64 daifclr/daifset around syscall_handle. */
	sti
	movq %rsp, %rdi
	call syscall_handle
	cli

	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)

	/* signal dispatch */
	movq %rsp, %rdi
	call signal_dispatch

	/* reschedule check (per-CPU at %gs:80) */
	movl %gs:80, %eax
	testl %eax, %eax
	jz .syscall_ret
	movl $0, %gs:80

	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)

	call schedule
	call vm_activate
	call sched_get_current_ctx
	movq %rax, %rsp
	call sched_requeue_prev
	call sched_free_dying_kstack
	/* The task now current may have been preempted in user mode: its signals
	 * and an rseq restart are handled on its frame, as the IRQ paths do. */
	call sched_get_current_ctx
	movq %rax, %rsp
	movq %rsp, %rdi
	call signal_dispatch
	call sched_get_current_ctx
	movq %rax, %rsp

.syscall_ret:
	restore_context
	addq $16, %rsp
	/* schedule above may have switched to a kernel task's frame: swapping for it
	 * too would run it on the GS base a process set with arch_prctl */
	testq $3, 8(%rsp)
	jz .syscall_iret
	/* SYSRET goes to rcx with the flags of r11 and with fixed selectors (Intel
	 * SDM vol. 2B, AMD APM vol. 3), several times faster than IRETQ. It serves
	 * when the frame says just that, which is what an undisturbed call leaves;
	 * a signal, a tracer, exec or int $0x80 gives another frame, and IRETQ
	 * takes every frame. */
	cmpq %rcx, (%rsp)
	jne to_user
	cmpq %r11, 16(%rsp)
	jne to_user
	cmpq $GDT_USER_CS, 8(%rsp)
	jne to_user
	cmpq $GDT_USER_DS, 32(%rsp)
	jne to_user
	/* it drops RF and VM, and with TF the trap comes at another place */
	testl $0x30100, %r11d
	jnz to_user
	/* Intel's faults in ring 0, on the program's stack, when rcx is not
	 * canonical: only the lower half as 4-level paging has it goes this way */
	movq %rcx, %r11
	shrq $47, %r11
	jnz .syscall_far
	/* an interrupt from ring 3 leaves ss null, and AMD's SYSRET keeps the hidden
	 * part of what ss was: a stack segment that 32-bit code cannot use */
	movl %ss, %r11d
	cmpl $GDT_KDATA, %r11d
	je 1f
	movl $GDT_KDATA, %r11d
	movl %r11d, %ss
1:	movq 16(%rsp), %r11
	movq 24(%rsp), %rsp
	swapgs
	sysretq
.syscall_far:
	movq 16(%rsp), %r11
	jmp to_user
.syscall_iret:
	iretq

/* SYSCALL in 32-bit code, where AMD CPUs have it (on Intel's it is #UD):
 * ENOSYS. Nothing here needs a stack or the kernel's gs: the CPU left the way
 * back in rcx and r11, with interrupts off. */
.global syscall_entry32
syscall_entry32:
	movq $-38, %rax
	sysretl

.global irq_stub_yield
irq_stub_yield:
	testq $3, 8(%rsp)
	jz 1f
	swapgs
1:	pushq $0
	pushq $0x40
	save_context
	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)
	call schedule
	call vm_activate
	call sched_get_current_ctx
	movq %rax, %rsp
	call sched_requeue_prev
	call sched_free_dying_kstack

	/* Switch to new task's saved context before signal delivery */
	call sched_get_current_ctx
	movq %rax, %rsp
	movq %rsp, %rdi
	call signal_dispatch

	call sched_get_current_ctx
	movq %rax, %rsp
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq

/* Per-CPU LAPIC timer — vector 0xF1 */
.global irq_stub_lapic
irq_stub_lapic:
	testq $3, 8(%rsp)
	jz 1f
	swapgs
1:	pushq $0
	pushq $0xF1
	save_context
	movq %rsp, %rdi
	call prof_sample
	movq %rsp, %r15
	call task_current
	movq 16(%rax), %r14    /* interrupted ctx, restored for a kernel nested IRQ */
	movq %r15, 16(%rax)
	irq_call lapic_timer_irq
	/* Kernel (ring 0) interruption is non-preemptible — restore and iretq. */
	testq $3, 912(%rsp)
	jz .lapic_ret_kernel
	movl %gs:80, %eax
	testl %eax, %eax
	jz 3f
	movl $0, %gs:80
	movq %rsp, %r15
	call task_current
	movq %r15, 16(%rax)
	call schedule
	call vm_activate
	call sched_get_current_ctx
	movq %rax, %rsp
	call sched_requeue_prev
	call sched_free_dying_kstack
3:	call sched_get_current_ctx
	movq %rax, %rsp
	movq %rsp, %rdi
	call signal_dispatch
	call sched_get_current_ctx
	movq %rax, %rsp
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq

.lapic_ret_kernel:
	call task_current
	movq %r14, 16(%rax)
	restore_context
	addq $16, %rsp
	iretq

/* IPI reschedule handler — vector 0xF0 */
.global irq_stub_ipi
irq_stub_ipi:
	testq $3, 8(%rsp)
	jz 1f
	swapgs
1:	pushq $0
	pushq $0xF0
	save_context
	movq %rsp, %r15
	call task_current
	movq 16(%rax), %r14    /* interrupted ctx, restored for a kernel nested IPI */
	movq %r15, 16(%rax)
	call smp_ipi_membarrier_ack
	call arch_smp_ipi_ack
	/* Kernel (ring 0) interruption is non-preemptible — restore and iretq. */
	testq $3, 912(%rsp)
	jz .ipi_ret_kernel
	movl $0, %gs:80
	call schedule
	call vm_activate
	call sched_get_current_ctx
	movq %rax, %rsp
	call sched_requeue_prev
	call sched_free_dying_kstack
	call sched_get_current_ctx
	movq %rax, %rsp
	movq %rsp, %rdi
	call signal_dispatch
	call sched_get_current_ctx
	movq %rax, %rsp
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq

.ipi_ret_kernel:
	call task_current
	movq %r14, 16(%rax)
	restore_context
	addq $16, %rsp
	iretq

/* Suspend park IPI — vector 0xF3 (arch/x86_64/sleep.c). The CPU stays in
 * sleep_park_handler until the sleep is over; in S3 it is reset meanwhile and
 * comes back into that handler through the wake page, then returns from here
 * as from any interrupt. Never reschedules. */
.global irq_stub_sleeppark
irq_stub_sleeppark:
	testq $3, 8(%rsp)
	jz 1f
	swapgs
1:	pushq $0
	pushq $0xF3
	save_context
	call sleep_park_handler
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq

/* TLB shootdown IPI — vector 0xF2. Flushes the local TLB and acks. Never
 * reschedules and never touches task->ctx, so it is safe to take while the
 * kernel is mid-syscall (the CPL gate does not apply: there is nothing to
 * preempt). */
.global irq_stub_tlbshoot
irq_stub_tlbshoot:
	testq $3, 8(%rsp)
	jz 1f
	swapgs
1:	pushq $0
	pushq $0xF2
	save_context
	call tlb_shootdown_handler
	restore_context
	addq $16, %rsp
	testq $3, 8(%rsp)
	jnz to_user
	iretq
