/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_HAL_H
#define _KERNEL_HAL_H

#include <asm/context.h>

#include <asm/arch.h>   /* barriers, counter, icache, user-access hooks */

void arch_halt(void);
/* Idle-halt with a race-free wakeup check: disable IRQs, and only if *flag is
 * still 0 enter the low-power halt atomically with re-enabling IRQs (x86 sti;hlt,
 * aarch64 wfi which wakes on a pending IRQ regardless of the mask). Closes the
 * window where a resched IPI lands between the idle loop's flag test and the
 * halt — without it the woken task sits runnable while the CPU sleeps. */
void arch_idle_halt(volatile int *flag);
void arch_idle_deep(volatile int *flag, int deep);  /* the same, deeper if deep and if it can */
void arch_tick_slow(int slow);                      /* this CPU's timer: TICK_SLOW times slower */
/* print, from another CPU, why cpu takes no tick: where it runs and its timer state.
 * 1 it answered (it runs), 0 a vCPU the hypervisor is not running, 2 a CPU that
 * does not run on bare metal, -1 no probe on this arch */
int  arch_cpu_probe(int cpu);
/* Does cpu run at all? Asked with an interrupt that nothing masks (x86: an NMI),
 * so a CPU that loops with interrupts off answers too. 1: it did within ns, 0: it
 * did not, -1: no such interrupt here. It prints nothing and takes no lock, and
 * any number of CPUs may ask about the same one. */
int  arch_cpu_runs(int cpu, uint64_t ns);
#define TICK_SLOW 10
void arch_yield(void);
void arch_idle_init(void);   /* deeper idle states, where the CPU has them */
void prof_init(void);        /* /dev/prof tick sampler, where the arch has one */
int  arch_has_sleep(void);   /* the platform can suspend (S3/S0ix) */

/* Text the arch writes into a buffer common code owns (/proc/cpuinfo) */
typedef struct arch_text {
	void (*str)(void *c, const char *s);
	void (*u64)(void *c, uint64_t v);
	void *c;
} arch_text_t;
void arch_cpuinfo(arch_text_t *t, int cpu);   /* one CPU, after its "processor" line */
void arch_cpu_init(void);

/* Initialize a fresh CPU context for a kernel task: entry finds the stack as a
 * call would have left it. */
void arch_context_init(arch_context_t *ctx, void (*entry)(void), uint64_t stack_top);

/* For the first C function on a stack, which assembly or a context made by hand
 * entered: is its frame on the boundary the ABI promises? The compiler counts on
 * that when it addresses the stack. On another one code writes to the wrong
 * bytes of its own arrays, and nothing faults. Says so if it is not. */
void stack_check_at(uintptr_t frame);
#define stack_check() stack_check_at((uintptr_t)__builtin_frame_address(0))

/* Initialize a CPU context that will drop to unprivileged mode (EL0 / ring3). */
void arch_context_init_user(arch_context_t *ctx, uint64_t entry, uint64_t ustack_top);

/* CPU-specific data area */
typedef struct cpu_context {
	struct cpu_context *self;       /* offset  0 */
	struct process     *current;    /* offset  8 */
	uint8_t            *kstack_top; /* offset 16 — current process kstack */
	uint8_t            *irq_stack;  /* offset 24 — dedicated IRQ stack */
	uint64_t            cpu_id;     /* offset 32 */
	uint64_t            magic;      /* offset 40 */
	uint64_t            scratch;    /* offset 48 — entry path scratch */
	/* SMP fields (offset >= 56 — never touched by assembly) */
	struct process     *rq_head;    /* offset 56 — per-CPU run queue */
	struct process     *rq_tail;    /* offset 64 */
	volatile uint32_t   rq_lock;    /* offset 72 */
	volatile int        online;     /* offset 76 — 1 when CPU is active */
	volatile int        need_resched; /* offset 80 — IPI reschedule flag */
	int                 _pad;       /* offset 84 */
	/* offset 88+ — safe from assembly */
	struct process     *idle;           /* offset 88 — per-CPU idle process */
	uint8_t            *dying_kstack;   /* offset 96 — kstack deferred free after stack switch */
	int                 dying_kstack_order; /* offset 104 */
	int                 _pad2;          /* offset 108 */
	struct process     *pending_requeue; /* offset 112 — prev to add to runqueue after stack switch */
	/* watchdog (C-only) — wd_ticks frozen ⇒ this CPU is wedged with IRQs off */
	volatile uint64_t   wd_ticks;       /* bumped every local timer tick */
	volatile const char *wd_where;      /* breadcrumb: last kernel region entered */
	volatile uint64_t   user_ticks, sys_ticks, idle_ticks;  /* for /proc/stat */
	volatile int        tick_slow;      /* idle a while: the local timer runs slower */
	uint32_t            idle_run;       /* idle ticks in a row */
	int                 rq_n;           /* tasks on rq: counted, not walked, under sched_lock */
	uint32_t vm_tag;                    /* address space whose TLB entries this CPU may hold */
	/* x86_64: whose ds, es, fs and gs the registers hold (NULL: nobody's),
	 * and whether the fs and gs bases there are zero (arch/x86_64/segment.c) */
	struct process *seg_task;
	uint8_t  fs_zero, gs_zero;
	int      no_reclaim;   /* > 0: an allocation failing here must not reclaim (the heap holds its lock) */
	/* rseq mm_cid: the address space whose concurrency id the task running here
	 * holds, and the id; NULL when it holds none (kernel/rseq.c) */
	void    *cid_vm;
	uint32_t cid;
	uint64_t tlb_inbox;   /* x86_64: shootdown requests this CPU has yet to answer, a bit per slot (smp.c) */
	uintptr_t pcpu_off;    /* to this CPU's per-CPU data (kernel/percpu.h); 0 on the boot CPU */
	int resched_due;      /* CPUs this one interrupts when it lets go of sched_lock (kernel/smp.c) */
	struct process *fpu_owner;   /* aarch64: the task whose FP/SIMD registers were loaded last (arch/aarch64/fpsimd.c) */
	uint32_t psi;          /* what the task running here is stalled on (kernel/psi.c), for the other CPUs */
} cpu_context_t;

/* Does c run a task? For other CPUs, which may not look at c->current itself
 * without sched_lock: it can end, and its record go, at any time. */
static inline int cpu_busy(const cpu_context_t *c)
{
	const struct process *p = c->current;
	return p && p != c->idle;
}

/* Get the current CPU's context structure. Implemented in arch/ */
cpu_context_t *arch_get_cpu_ctx(void);
#if defined(__KERNEL__) && defined(ARCH_CPU_CTX)
/* inline in the kernel; the arch's function of that name stays for assembly */
extern inline __attribute__((gnu_inline)) cpu_context_t *arch_get_cpu_ctx(void) { return ARCH_CPU_CTX(); }
#endif

/* SMP: how many CPUs the firmware lists (ACPI MADT, device tree); readies
 * what the secondaries need before they start */
int  arch_smp_cpu_count(void);
/* SMP: the page-table roots a secondary's trampoline loads (0 when it takes none) */
void arch_smp_ap_roots(uint64_t *root0, uint64_t *root1);
/* SMP: start the secondary CPU of firmware slot `slot` (arch-specific boot sequence) */
void arch_smp_boot_cpu(int slot);
int  arch_smp_boot_restarts(void);    /* 1: arch_smp_reset_cpu(slot), and boot_cpu may be asked again */
void arch_smp_reset_cpu(int slot);
/* SMP: send reschedule IPI to cpu_id */
void arch_smp_ipi_send(int cpu_id);
/* SMP: acknowledge and clear IPI (called inside IPI handler) */
void arch_smp_ipi_ack(void);
/* SMP: panic: make every other online CPU call kpanic_stop_check() now, even one
 * spinning with interrupts off (an NMI where the arch has one) */
int  arch_smp_stop_others(void);
/* SMP: secondary CPU arch-level init (called from secondary trampoline) */
void arch_secondary_init(int cpu_id);

/* Update the kernel stack pointer used on privilege transitions (TSS.RSP0 / SP_EL1). */
void arch_set_user_kstack(uint64_t kstack_top);

/* TLS base register save/restore (TPIDR_EL0 on AArch64; on x86_64 FS_BASE and
 * the data segment registers it goes with) */
struct process;
void arch_save_tls(struct process *p);
void arch_restore_tls(struct process *p);
/* The arch's own per-task state a new task takes from its parent, and lets go
 * when its PCB is freed (x86_64: the ioperm bitmap; nothing elsewhere). */
void arch_task_fork(struct process *child, const struct process *parent);
void arch_task_release(struct process *p);
void arch_reset_tls(struct process *p);   /* exec: no TLS base in the new image */

/* One step up a chain of frame pointers: *fp, a frame, becomes its caller's and
 * *ret the address it returns to. 0 where the chain ends, or where the arch
 * keeps none (mips: the saved ra sits wherever each function put it). Every
 * step is checked (pointer-aligned, in kernel space, growing toward the stack
 * base, within 64 KB), so a stale or foreign frame stops the walk instead of
 * faulting it (kernel/optional.c). */
int arch_frame_step(uintptr_t *fp, uintptr_t *ret);
/* Where a frame has its caller's frame pointer and its return address, in
 * pointer-sized words from fp: these are x86_64's and aarch64's. */
#ifndef ARCH_FRAME_UP
#define ARCH_FRAME_UP  0
#define ARCH_FRAME_RET 1
#endif
/* addr is a kernel address that must not be read: x86_64, a stack's guard page.
 * The panic screen asks before it reads a stack word (a stack overflow's own
 * panic has its stack pointer in the guard). */
int arch_kaddr_unreadable(uint64_t addr);

/* monotonic ns from the arch's clock source; 0 when it has none (the tick then) */
uint64_t arch_mono_ns(void);

/* SMAP/PAN enforcement is OFF this phase: arch_user_access_begin/end (asm/arch.h)
 * are no-ops. Every user touch is already routed through them so a later
 * enforcement phase flips the whole tree on in those two hooks per arch. */

/* Bracket helpers for the bulk and user-stack cases (signal frame, ptrace
 * peek/poke) that cannot use copy_*_user. No-ops until enforcement; the single
 * funnel point is the two arch hooks above. */
static inline void uaccess_begin(void) { arch_user_access_begin(); }
static inline void uaccess_end(void)   { arch_user_access_end(); }

/* Safe user memory access */
int  access_ok(const void *addr, size_t n);
int  user_pages_mapped(const void *addr, size_t n);
long copy_from_user(void *dst, const void *src, size_t n);
/* As Linux's pagefault_disable/enable: between them a user page that is not
 * there (or not writable for a store) is not faulted in; the copy fails as for
 * a bad address. For code that holds a spinlock and must not sleep or
 * allocate: it reads with faults off and, on failure, drops its lock, touches
 * the page with faults on, and tries again. Nests. */
void pagefault_disable(void);
void pagefault_enable(void);
int  pagefault_disabled(void);
/* atomic compare-and-swap of a user word: 0 with the value found in *seen (the
 * store happened if that is old), -1 for a bad or unwritable address */
int  user_cas32(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen);
long copy_to_user(void *dst, const void *src, size_t n);
long strncpy_from_user(char *dst, const char *src, size_t n);
/* /dev/mem: may root map the physical page at pa. 0 no; 1 yes unless it is RAM
 * (a board's register window, a PC's devices); 2 yes, RAM too (a PC's first
 * megabyte: the BIOS's tables and the VGA ROM, as Linux's devmem_is_allowed) */
int  arch_devmem_allowed(uint64_t pa);

/* The platform's own I/O port ranges for /proc/ioports, in address order:
 * cb(start, end, name, depth, ud), depth 0 for a bus window, 1 inside one.
 * A PC has its legacy devices (DMA, PIC, timer, keyboard, RTC, VGA, serial)
 * and the two PCI windows around the configuration ports; elsewhere none. */
void arch_ioports_each(void (*cb)(uint32_t start, uint32_t end, const char *name, int depth, void *ud), void *ud);

/* Single-scalar accessors built on the same extable-protected primitive as
 * copy_*_user. Return 0 on success, -1 on bad address/fault. */
long __get_user_n(void *dst, const void *src, size_t n);
long __put_user_n(void *dst, const void *src, size_t n);
#define get_user(x, ptr) \
	__get_user_n(&(x), (ptr), sizeof(*(ptr)))
#define put_user(x, ptr) \
	({ __typeof__(*(ptr)) __pu_v = (x); __put_user_n((ptr), &__pu_v, sizeof(*(ptr))); })

/* File operation buffers. A vfs fops ->read/->write (and the socket, pipe and
 * device code under it) is handed either the calling program's memory (the
 * read(2)/write(2) family, io_uring) or memory of the kernel's own (exec,
 * sendfile, splice, copy-up, page fill, coredump). The kind is never guessed
 * from the address: a kernel caller says so for the span of its call, and
 * everything else is the caller's memory.
 *   kbuf = fop_kbuf_enter(); r = vfs_read(fd, kernel_buf, n); fop_kbuf_leave(kbuf);
 * fop_copy_to/fop_copy_from copy into/out of the current call's buffer: a user
 * buffer only inside user space and through the fault-fixed copy, a kernel
 * buffer only outside it. copy_to_buf/copy_from_buf take the kind explicitly
 * (BUF_USER, BUF_KERNEL) for code that already knows it. All return 0, or -1
 * when the buffer is not of its kind or faults. */
enum { BUF_USER = 0, BUF_KERNEL = 1 };
long copy_to_buf(void *buf, const void *src, size_t n, int kind);
long copy_from_buf(void *dst, const void *buf, size_t n, int kind);
int  fop_kbuf(void);            /* the kind of the current call's buffer */
int  fop_kbuf_enter(void);      /* buffers are the kernel's until leave; returns what to restore */
void fop_kbuf_leave(int saved);
#define fop_copy_to(buf, src, n)   copy_to_buf((buf), (src), (n), fop_kbuf())
#define fop_copy_from(dst, buf, n) copy_from_buf((dst), (buf), (n), fop_kbuf())

/* Device registers in memory. asm/arch.h defines ARCH_REG_ACCESS and has its own where
 * not every load and store of the compiler's will do. */
#ifndef ARCH_REG_ACCESS
#define REG_ACCESS(bits) \
static inline uint##bits##_t reg_read##bits(uint64_t addr) { return *(volatile uint##bits##_t *)(uintptr_t)addr; } \
static inline void reg_write##bits(uint64_t addr, uint##bits##_t val) { *(volatile uint##bits##_t *)(uintptr_t)addr = val; }
REG_ACCESS(8)
REG_ACCESS(16)
REG_ACCESS(32)
REG_ACCESS(64)
#undef REG_ACCESS
#endif

/* idle depth: /sys knob (cpu.c) */
int  arch_idle_get(void);
int  arch_idle_set(int v);

/* Firmware the kernel shares hardware with, as the ACPI tables describe it (x86_64
 * acpi.c; aarch64 has none). arch_fw_lock takes the global lock in the FACS, the
 * one AML takes around every "Lock" field: 0 once held or when the platform has
 * no such lock, -EBUSY when firmware kept it for timeout_ms. arch_fw_oem copies
 * the DSDT's OEM ID and table ID (NUL-terminated); -ENODEV without one. */
int  arch_fw_lock(uint32_t timeout_ms);
void arch_fw_unlock(void);
int  arch_fw_oem(char oem[7], char table[9]);

#endif
