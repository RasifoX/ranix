/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_DOMAIN_H
#define KERNEL_DOMAIN_H

/* Domains (kernel/domain.c): a driver, or any code the kernel must not depend
 * on, running outside the kernel. It has an address space of its own and user
 * privilege, and reaches only its image, its stack and what it was granted.
 *
 * A kernel task goes into a domain itself and runs its code there, on the
 * domain's stack, as in a function call that changes the address space: no
 * other thread and no scheduler are involved. When the code faults, uses up
 * its time or makes a call it may not, the task comes back with an error, the
 * kernel goes on, and the domain is started again from its pristine image. */

#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/config.h>
#include <kernel/kout.h>
#include <asm/arch.h>
#include <uapi/domain.h>
#ifndef ARCH_HAS_DOMAINS
#error "asm/arch.h does not say whether this arch has domains (ARCH_HAS_DOMAINS)"
#endif

typedef struct domain domain_t;

/* A way into a domain: where it starts and the stack it starts on. One task at
 * a time is inside, so the code behind a port needs no locks of its own. The
 * first three are known to the arch's entry code by their offsets. */
typedef struct dom_port {
	uint64_t          ksp;       /*  0: the task's kernel stack at the way in. What interrupts it inside builds its
	                              *     frame below this; the way out comes back to it */
	uint64_t          pc;        /*  8: the image's entry */
	uint64_t          sp;        /* 16: the top of the port's stack in the domain */
	domain_t         *d;
	arch_context_t   *ctx;       /* the task's own trap frame, put aside while it is inside */
	uint64_t          ticks0;    /* the task's CPU ticks at the way in */
	uint32_t          budget;    /* and how many more it may use */
	uint32_t          op;        /* what it was asked */
	volatile uint32_t busy;      /* a task has the port */
	volatile uint32_t wanted;    /* so many wait for it to start or end an instance: no more calls until then */
	uint8_t           stopped;   /* it did not return by itself */
	uint8_t           yields;    /* a long operation (a start): the task may be switched out inside */
	uint8_t           resched;   /* it was asked for the CPU while inside: on the way out */
} dom_port_t;

/* An image as the build put it into the kernel */
typedef struct { const char *name; const unsigned char *elf; unsigned long len; } domain_image_t;

#if IS_ENABLED(CONFIG_DOMAIN) && ARCH_HAS_DOMAINS

/* A domain named name that will run image; not started. NULL when there is no
 * such image or no memory. */
domain_t *domain_new(const char *name, const char *image);
domain_t *domain_new_from(const char *name, const domain_image_t *img);   /* the same; img stays as long as the domain */
/* What the driver in the len bytes of a file at elf says of itself, copied to
 * *out: 0, or -ENOEXEC when that is no driver this kernel can run in a domain */
int       domain_driver_read(const unsigned char *elf, size_t len, dom_driver_t *out);
void      domain_free(domain_t *d);                          /* one that was never started; granted memory stays the caller's */
/* Grant it memory, before its first start: bytes rounded up to pages,
 * contiguous and zeroed. It belongs to the domain, not to an instance: a
 * restart finds it as it was. The kernel's address for it, or NULL. */
void     *domain_grant_ram(domain_t *d, uint32_t kind, uint32_t tag, size_t bytes);
/* The same for what is there already: bytes at physical address phys, a device's
 * registers (DOM_GRANT_MMIO) or contiguous memory of the caller's. The domain
 * reaches the whole pages they lie on. 0 or -errno. */
int       domain_grant(domain_t *d, uint32_t kind, uint32_t tag, uint64_t phys, uint64_t bytes);
/* What the owner of the domain's device does around a start, called by the
 * thread that starts it. quiet: no instance runs, and the one that comes must
 * find the device unable to reach memory. dma_on: the new instance has reset the
 * device. inside: the same code built into the kernel, for a domain that can be
 * run in there (domain_place). Before the first start. */
typedef struct {
	void (*quiet)(void *priv);
	long (*dma_on)(void *priv);
	void (*up)(void *priv);      /* the new instance runs */
	long (*inside)(void *priv, uint32_t op, uint64_t arg);
	void (*show)(void *priv, kout_t *o);      /* its lines in /proc/domains */
} domain_ops_t;
void      domain_set_ops(domain_t *d, const domain_ops_t *ops, void *priv);
/* Where its code runs: outside, or (inside) in the kernel, called as any
 * function. Everything else is the same either way: one task at a time, and the
 * same stop, start and start again. Only what is not running can be placed
 * (domain_stop). A new domain is placed outside. */
void      domain_place(domain_t *d, int inside);
int       domain_inside(const domain_t *d);
/* The memory a start outside needs, taken now, while it still runs inside: the
 * start after it, and every start again, then takes none. 0 or -errno. */
int       domain_prepare(domain_t *d);
/* Start it. 0, or -EIO when it did not start in a few tries; it goes on being
 * tried on its own until domain_stop. */
int       domain_start(domain_t *d);
/* End its instance, after quiet(); it stays away until domain_start. May sleep. */
void      domain_stop(domain_t *d);
/* Its instance got something done that was asked of it: when it ends, however
 * soon, the next one starts at once and not after a wait that grows. */
void      domain_worked(domain_t *d);
/* What it left in shared memory cannot be: it is stopped as for a fault, and started again */
void      domain_reject(domain_t *d, const char *what);
/* Run operation op with arg in d, on this task. 0 with its result in *res;
 * -EBUSY: another task is inside; -ENODEV: it is not running (it may be on its
 * way back); -EFAULT, -ETIME: it broke a rule or used up its time, and is being
 * started again; -EDEADLK: not from here (domain_enterable). */
int       domain_call(domain_t *d, uint32_t op, uint64_t arg, int64_t *res);
/* May this task go into a domain now: interrupts on, no spinlock held, not in
 * one already, and room on its kernel stack for the interrupts it takes there */
int       domain_enterable(void);
/* A driver from a file (insmod), the len bytes at elf (vmalloc): it runs in a
 * domain for every device it knows and nobody drives. 0: it does, and elf is
 * its own; 1: it did not start on any, but elf is in use; else -errno. */
int       domain_driver_load(unsigned char *elf, size_t len);
int       domain_driver_loaded(const char *name);
int       domain_drivers_report(char *buf, size_t sz);       /* /proc/modules */
int       domains_report(char *buf, size_t sz);              /* /proc/domains */
/* A write to it: "NAME out", "NAME in". Whoever has drivers that can move says how. */
long      domains_command(const char *cmd, size_t len);
/* each is asked in turn; -ENODEV: no device of its kind has that name */
void      domains_add_mover(int (*mover)(const char *name, int out));
long      domain_test(uint64_t op, uint64_t arg);            /* PR_RANIX_DOMAIN_TEST, test kernels only */

/* What the rest of the kernel asks about the running task */
static inline int task_in_domain(const process_t *p) { return p && p->dom; }
/* a system call instruction inside a domain; may not return */
void domain_syscall(arch_context_t *ctx);
/* on the way back into a domain from an interrupt; does not return when its time is up */
void domain_user_return(arch_context_t *tf);
/* the arch: a trap inside a domain that ends it; what names it, addr is what it touched */
void domain_fault(const char *what, uint64_t pc, uint64_t addr) __attribute__((noreturn));
vm_space_t *domain_space(const process_t *p);                /* the address space p runs in there */

/* The kernel stack a trap from user mode starts on: its top, but for a task
 * inside a domain, whose own frames lie above the way in */
static inline uint64_t domain_trap_stack(const process_t *p, uint64_t top)
{
	return task_in_domain(p) ? p->dom->ksp : top;
}

/* A task inside a domain keeps the CPU until it is out, as in the rest of the
 * kernel: a low-priority sender switched out there would keep the driver from
 * everyone else. Its time there is bounded, and the switch it was asked for
 * comes on the way out. */
static inline int domain_keeps_cpu(process_t *p)
{
	if (!task_in_domain(p) || p->dom->yields || p->state != PROC_RUNNING) return 0;
	p->dom->resched = 1;
	return 1;
}

/* The arch's part. arch_domain_enter: from the current task, with interrupts
 * off, into pt->pc on pt->sp with op and arg as its two arguments and
 * interrupts on; the kernel stack pointer goes to pt->ksp first, and
 * vm_activate() then switches the address space and the trap stack. It returns
 * what arch_domain_leave was given, interrupts off. arch_domain_leave: drop
 * everything on this kernel stack below ksp and return there. */
long arch_domain_enter(dom_port_t *pt, uint64_t op, uint64_t arg);
void arch_domain_leave(uint64_t ksp, long ret) __attribute__((noreturn));

#else   /* no domains in this kernel: every question is answered no */

static inline int task_in_domain(const process_t *p) { (void)p; return 0; }
static inline void domain_syscall(arch_context_t *ctx) { (void)ctx; }
static inline void domain_user_return(arch_context_t *tf) { (void)tf; }
static inline vm_space_t *domain_space(const process_t *p) { return p->vm; }
static inline uint64_t domain_trap_stack(const process_t *p, uint64_t top) { (void)p; return top; }
static inline int domain_keeps_cpu(process_t *p) { (void)p; return 0; }
static inline int domains_report(char *buf, size_t sz) { (void)buf; (void)sz; return 0; }
static inline long domains_command(const char *cmd, size_t len) { (void)cmd; (void)len; return -ENOSYS; }
static inline int domain_driver_load(unsigned char *elf, size_t len) { (void)elf; (void)len; return -ENOEXEC; }
static inline int domain_driver_loaded(const char *name) { (void)name; return 0; }
static inline int domain_drivers_report(char *buf, size_t sz) { (void)buf; (void)sz; return 0; }
static inline int domain_enterable(void) { return 0; }
static inline long domain_test(uint64_t op, uint64_t arg) { (void)op; (void)arg; return -ENOSYS; }

#endif
#endif
