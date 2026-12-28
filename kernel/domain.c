/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── domains: code the kernel runs outside itself ────────────────────────────
 * A domain is an address space with an image in it, a port (where to start and
 * on which stack) and what it was granted. A task that calls into it switches
 * to that address space, drops to user privilege and runs the domain's code
 * itself. It comes back by a system call, or because the code broke a rule: a
 * fault, a privileged instruction, a call it may not make, more CPU time than
 * an operation may take. Then whatever the trap left on the task's kernel stack
 * is dropped, the call returns an error where it was made, and "domaind" starts
 * the domain again: a new address space, the image from the copy in the kernel,
 * the same grants. Only granted memory outlives an instance: it belongs to the
 * domain.
 *
 * Everything an instance can reach is mapped before it first runs. There is no
 * demand paging inside, so every page fault there is an error.
 *
 * What this does not hold: a device the domain drives reaches memory by
 * physical address. Without an IOMMU a wrong address given to it is not
 * stopped here. A domain contains mistakes, not an enemy with a device.
 *
 * The same code can be built into the kernel as well, and a domain be placed
 * there (domain_place): it is then called instead of entered. What it does not
 * have there is the wall; how it is stopped, started and started again is the
 * same, so what its owner keeps between two instances is kept in one way.
 *
 * The port's busy flag serialises all of it: whoever holds the port may enter
 * the domain, change its state or replace its instance.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/domain.h>
#include <kernel/cgroup.h>
#include <kernel/cmdline.h>
#include <kernel/elf.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kout.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/sigframe.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <asm/mmu.h>
#include <domain_images.h>   /* build/: domain_images[], made by the Makefile */

/* CPU time, in the task's own ticks: a virtual CPU the host does not run, or a
 * task switched out, does not use any. */
#define CALL_TICKS       (20 * TIMER_HZ / 1000)     /* an operation: 20 ms, some hundred times what one needs */
#define START_TICKS      (1000 * TIMER_HZ / 1000)   /* a start, which may wait for hardware */
#define START_TRIES      5                          /* domain_start waits for as many; domaind goes on */
#define CLAIM_SPIN_NS    200000ULL                  /* a port that is taken is spun on this long, then slept on */

/* A stopped domain starts again at once. When the instance did not live
 * YOUNG_NS, the next start waits 1, 2, 4 ... RETRY_MAX_MS ms. */
#define YOUNG_NS         100000000ULL
#define RETRY_MAX_MS     1000u

#define LOG_LINES        20    /* a domain's log lines in a second; the rest get -EAGAIN */

/* Kernel stack left at the way in. Inside, an interrupt starts below the task's
 * own frames: a trap frame (under 1 KB) and a handler (the timer's, 4.8 KB). */
#define KSTACK_ROOM      7168

/* The domain's side of its address space. The page below the stack and the
 * ones between grants stay unmapped. */
#define STACK_PAGES      4
#define STACK_TOP        ARCH_USER_STACK_TOP
#define BOOT_VA          ARCH_USER_MMAP_BASE
#define GRANTS_VA        (BOOT_VA + 2 * PAGE_SIZE)
#define GRANTS_MAX       ((PAGE_SIZE - sizeof(dom_boot_t)) / sizeof(dom_grant_t))

enum { DOM_NEW = 0, DOM_RUNNING, DOM_STOPPED };

typedef struct grant {
	struct grant *next;
	uint64_t      phys;                 /* the first page */
	uint64_t      bytes;                /* whole pages */
	int           order;                /* the block domain_grant_ram took for it, or -1: the caller's memory */
	dom_grant_t   g;
} grant_t;

struct domain {
	domain_t             *next;
	char                  name[24];
	const domain_image_t *img;
	dom_port_t            port;
	volatile int          state;
	uint8_t               inside;       /* it runs in the kernel (ops->inside) */
	uint8_t               listed;       /* it is on the list: from its first start on */
	uint8_t               quiet;        /* its device was made quiet (ops->quiet) after the last instance */
	volatile uint32_t     fail_starts;  /* test kernels: so many starts fail */
	volatile uint32_t     interrupt;    /* test kernels: the next interrupt that finds a task inside ends it */
	vm_space_t           *vs;           /* the address space outside, from before the first instance there until one runs inside */
	uint64_t              entry;        /* the image's */
	grant_t              *grants;
	const domain_ops_t   *ops;
	void                 *priv;
	uint32_t              ngrants;
	uint64_t              grant_va;     /* where the next grant goes */
	uint64_t              up_ns, down_ns, retry_ns;
	uint32_t              strikes;      /* instances in a row that died young */
	uint32_t              starts, stops, spaces;      /* spaces: address spaces made for it */
	uint32_t              back_us;      /* the last stop to running again */
	uint32_t              quiet_us, load_us, init_us;   /* of that: its device made quiet, the image loaded, its first operation */
	uint64_t              calls;
	uint64_t              log_tick;     /* when the second of these lines began */
	uint32_t              log_lines;
	const char           *why;          /* the last stop: what, where, touching what, doing what */
	uint64_t              why_pc, why_addr;
	uint32_t              why_op;
};

static domain_t  *domains;              /* never shrinks: read without a lock */
static spinlock_t domains_lock = SPINLOCK_INIT;
static process_t *domaind_task;
static volatile int domaind_due;

/* ── in and out ───────────────────────────────────────────── */

static int port_take(dom_port_t *pt) { return __atomic_exchange_n(&pt->busy, 1, __ATOMIC_ACQUIRE) == 0; }
static void port_drop(dom_port_t *pt) { __atomic_store_n(&pt->busy, 0, __ATOMIC_RELEASE); }

/* The port, for who starts or ends an instance and may sleep. Whoever is inside
 * is out again within microseconds as a rule, but busy callers would take the
 * port from each other for as long as they like: they are turned away meanwhile.
 * A start that is on may keep it for long. */
static void port_claim(dom_port_t *pt)
{
	uint64_t spin_end = mono_ns() + CLAIM_SPIN_NS;
	__atomic_fetch_add(&pt->wanted, 1, __ATOMIC_SEQ_CST);
	while (!port_take(pt)) {
		if (mono_ns() < spin_end) cpu_relax();
		else task_sleep_until(kernel_ticks + 1);
	}
	__atomic_fetch_sub(&pt->wanted, 1, __ATOMIC_SEQ_CST);
}

vm_space_t *domain_space(const process_t *p) { return task_in_domain(p) ? p->dom->d->vs : p->vm; }

int domain_enterable(void)
{
	process_t *p = task_current();
	return p && p->pid && !p->dom && !in_irq_ctx() && irq_enabled() && !spin_held_count() &&
	       (uintptr_t)__builtin_frame_address(0) - (uintptr_t)p->kstack >= KSTACK_ROOM;
}

/* The current task into pt, whose port it holds, until it returns or is
 * stopped (pt->stopped). */
static long port_run(dom_port_t *pt, uint32_t op, uint64_t arg, uint32_t ticks)
{
	process_t *p = task_current();
	pt->op = op;
	pt->ticks0 = p->ticks;
	pt->budget = ticks;
	pt->stopped = 0;
	pt->resched = 0;
	uint64_t f = irq_save();
	pt->ctx = p->ctx;
	p->dom = pt;
	long r = arch_domain_enter(pt, op, arg);   /* interrupts on inside; back with them off */
	if (pt->resched) arch_get_cpu_ctx()->need_resched = 1;
	irq_restore(f);
	return r;
}

/* The way out, taken from a trap, a call or a tick that found the task inside */
static void __attribute__((noreturn)) port_leave(dom_port_t *pt, long ret)
{
	process_t *p = task_current();
	irq_disable();
	p->ctx = pt->ctx;
	p->dom = NULL;
	vm_activate();                              /* the task's own address space and trap stack */
	arch_domain_leave(pt->ksp, ret);
}

static void __attribute__((noreturn)) port_stop(dom_port_t *pt, long err, const char *what, uint64_t pc, uint64_t addr)
{
	domain_t *d = pt->d;
	d->why = what;
	d->why_pc = pc;
	d->why_addr = addr;
	d->why_op = pt->op;
	pt->stopped = 1;
	port_leave(pt, err);
}

void domain_fault(const char *what, uint64_t pc, uint64_t addr)
{
	port_stop(task_current()->dom, -EFAULT, what, pc, addr);
}

void domain_user_return(arch_context_t *tf)
{
	process_t *p = task_current();
	dom_port_t *pt = p->dom;
	if (p->ticks - pt->ticks0 > pt->budget) port_stop(pt, -ETIME, "out of time", CTX_PC(tf), 0);
	if (pt->d->interrupt && pt->op != DOM_OP_INIT) { pt->d->interrupt = 0; port_stop(pt, -EFAULT, "ended for a test", CTX_PC(tf), 0); }
	/* registers the CPU cannot go back with would fault in the kernel */
	if (!arch_user_frame_ok(tf)) port_stop(pt, -EFAULT, "lost its stack", CTX_PC(tf), CTX_SP(tf));
}

/* A line for the log from inside: printable bytes only, one line */
static long domain_log(domain_t *d, const void *text, size_t len)
{
	char line[DOM_LOG_MAX + 1];
	if (len > DOM_LOG_MAX) len = DOM_LOG_MAX;
	if (copy_from_user(line, text, len) != 0) return -EFAULT;
	if (kernel_ticks - d->log_tick >= TIMER_HZ) { d->log_tick = kernel_ticks; d->log_lines = 0; }
	if (++d->log_lines > LOG_LINES) return -EAGAIN;
	for (size_t i = 0; i < len; i++)
		if (line[i] < 0x20 || line[i] > 0x7e) line[i] = ' ';
	line[len] = 0;
	kprintf(KERN_INFO "domain: %s: %s\n", d->name, line);
	return (long)len;
}

void domain_syscall(arch_context_t *ctx)
{
	dom_port_t *pt = task_current()->dom;
	unsigned long n = (unsigned long)CTX_SYSCALL_N(ctx);
	switch (n) {
	case DOM_SYS_RETURN:
		port_leave(pt, (long)CTX_SYSCALL_ARG0(ctx));
	case DOM_SYS_LOG:
		CTX_SYSCALL_RET(ctx, domain_log(pt->d, (const void *)(uintptr_t)CTX_SYSCALL_ARG0(ctx),
		                                (size_t)CTX_SYSCALL_ARG1(ctx)));
		return;
	case DOM_SYS_DMA_ON:
		/* only while it starts: later there is nothing to turn on, and a
		 * running instance has no business near the switch */
		CTX_SYSCALL_RET(ctx, pt->op == DOM_OP_INIT && pt->d->ops && pt->d->ops->dma_on
		                     ? pt->d->ops->dma_on(pt->d->priv) : -ENODEV);
		return;
	default:
		port_stop(pt, -EFAULT, "forbidden call", CTX_PC(ctx), n);
	}
}

/* ── an instance ──────────────────────────────────────────── */

/* A zeroed page of the instance's own at va: the kernel's address for it, or NULL */
static void *instance_page(vm_space_t *vs, uint64_t va, uint32_t flags)
{
	if (cgroup_charge_mem(vs, NULL, PAGE_SIZE) != 0) return NULL;
	void *pa = pmm_alloc_colour(PMM_KEY_VA(va));
	if (pa) {
		void *kva = (void *)PHYS_TO_VIRT(pa);
		memset(kva, 0, PAGE_SIZE);
		if (vm_map(vs, va, (uint64_t)pa, VM_USER | VM_READ | flags) == 0) return kva;
		pmm_free(pa);
	}
	cgroup_uncharge_mem(vs, PAGE_SIZE);
	return NULL;
}

/* The pages of the image that its file has no byte of. The loader leaves them to
 * the first touch, and inside nothing is paged in: they are there from the start. */
static int instance_zero_pages(vm_space_t *vs, const domain_image_t *img)
{
	const elf64_hdr_t *h = (const void *)img->elf;
	const elf64_phdr_t *ph = (const void *)(img->elf + h->phoff);
	for (int i = 0; i < h->phnum; i++) {
		if (ph[i].type != PT_LOAD) continue;
		for (uint64_t va = ph[i].vaddr & PAGE_MASK; va < ph[i].vaddr + ph[i].memsz; va += PAGE_SIZE)
			if (!arch_vm_get_paddr(vs->root, va) &&
			    !instance_page(vs, va, ph[i].flags & ELF_PF_W ? VM_WRITE : 0)) return -ENOMEM;
	}
	return 0;
}

/* len bytes of the instance's own at va, whatever rights it has there: from the
 * image, or zeroed when from is NULL. 0, or -EFAULT: a page is not there. */
static int instance_write(vm_space_t *vs, uint64_t va, const unsigned char *from, uint64_t len)
{
	for (uint64_t n; len; va += n, len -= n) {
		uint64_t off = va & (PAGE_SIZE - 1), pa = arch_vm_get_paddr(vs->root, va - off);
		n = PAGE_SIZE - off < len ? PAGE_SIZE - off : len;
		if (!pa) return -EFAULT;
		unsigned char *to = (unsigned char *)PHYS_TO_VIRT(pa) + off;
		if (from) { memcpy(to, from, n); from += n; }
		else memset(to, 0, n);
	}
	return 0;
}

/* The address space of the instance before, as a new one finds it: what it could
 * write is written anew. It takes no memory: the driver of the disk that memory
 * would be freed to starts this way too. */
static int instance_again(domain_t *d)
{
	const elf64_hdr_t *h = (const void *)d->img->elf;
	const elf64_phdr_t *ph = (const void *)(d->img->elf + h->phoff);
	int r = instance_write(d->vs, STACK_TOP - STACK_PAGES * PAGE_SIZE, NULL, STACK_PAGES * PAGE_SIZE);
	for (int i = 0; i < h->phnum && !r; i++) {
		if (ph[i].type != PT_LOAD || !(ph[i].flags & ELF_PF_W)) continue;
		r = instance_write(d->vs, ph[i].vaddr, d->img->elf + ph[i].offset, ph[i].filesz);
		if (!r) r = instance_write(d->vs, ph[i].vaddr + ph[i].filesz, NULL, ph[i].memsz - ph[i].filesz);
	}
	d->port.pc = d->entry;
	return r;
}

/* An address space for d: its image, the port's stack, the boot page and the
 * grants. The port held, or nothing of d outside. */
static int instance_load(domain_t *d)
{
	int r = -ENOMEM;
	vm_space_t *vs = vm_create();
	if (!vs) return r;
	elf_info_t ei;
	memset(&ei, 0, sizeof ei);
	if (elf_load(vs, d->img->elf, d->img->len, 0, &ei) != 0) { r = -ENOEXEC; goto fail; }
	if (instance_zero_pages(vs, d->img) != 0) goto fail;
	for (int i = 1; i <= STACK_PAGES; i++)
		if (!instance_page(vs, STACK_TOP - (uint64_t)i * PAGE_SIZE, VM_WRITE)) goto fail;
	dom_boot_t *b = instance_page(vs, BOOT_VA, 0);
	if (!b) goto fail;
	b->abi = DOM_ABI;
	for (grant_t *m = d->grants; m; m = m->next) {
		uint32_t fl = VM_USER | VM_READ | VM_NOFREE | (m->g.kind & DOM_GRANT_RO ? 0 : VM_WRITE);
		if ((m->g.kind & ~DOM_GRANT_RO) == DOM_GRANT_MMIO) fl |= VM_NOCACHE | VM_DEVICE;
		for (uint64_t o = 0; o < m->bytes; o += PAGE_SIZE)
			if (vm_map(vs, (m->g.va & PAGE_MASK) + o, m->phys + o, fl) != 0) goto fail;
		b->grant[b->ngrants++] = m->g;
	}
	d->vs = vs;
	d->spaces++;
	d->port.pc = d->entry = ei.entry;
	d->port.sp = STACK_TOP;
	return 0;
fail:
	vm_destroy(vs);
	return r;
}

/* d's instance is no good any more: when may the next one start? Port held. */
static void instance_stopped(domain_t *d)
{
	uint64_t now = mono_ns();
	if (d->up_ns && now - d->up_ns >= YOUNG_NS) d->strikes = 0;
	uint32_t ms = !d->strikes ? 0 : d->strikes > 10 ? RETRY_MAX_MS : 1u << (d->strikes - 1);
	d->strikes++;
	d->stops++;
	d->up_ns = 0;
	d->retry_ns = now + (uint64_t)(ms > RETRY_MAX_MS ? RETRY_MAX_MS : ms) * 1000000ULL;
	d->state = DOM_STOPPED;
}

/* Nothing runs d's image any more: its device stops reaching memory. Once for an
 * instance. Port held. */
static void instance_drop(domain_t *d)
{
	uint64_t t0 = mono_ns();
	if (!d->quiet && d->ops && d->ops->quiet) {
		d->ops->quiet(d->priv);
		d->quiet_us = (uint32_t)((mono_ns() - t0) / 1000);
	}
	d->quiet = 1;
}

/* The first operation of an instance, wherever it runs. Port held. */
static long instance_init(domain_t *d)
{
	dom_port_t *pt = &d->port;
	pt->stopped = 0;
	d->quiet = 0;
	if (d->fail_starts) { d->fail_starts--; return -EIO; }
	uint64_t t0 = mono_ns();
	long r = d->inside ? 0 : d->vs ? instance_again(d) : instance_load(d);
	if (r) return r;
	uint64_t t1 = mono_ns();
	d->starts++;
	pt->yields = !d->inside;
	r = d->inside ? d->ops->inside(d->priv, DOM_OP_INIT, 0) : port_run(pt, DOM_OP_INIT, BOOT_VA, START_TICKS);
	pt->yields = 0;
	d->load_us = (uint32_t)((t1 - t0) / 1000);
	d->init_us = (uint32_t)((mono_ns() - t1) / 1000);
	return r;
}

/* A new instance: the first one, or one in place of the last if d still is to
 * have one. Only one task is ever at it: domain_start for a new domain, domaind
 * for a stopped one. A second one would want the port of a domain that runs by
 * then, and turn its callers away for nothing. The log line comes last: a serial
 * console takes longer to print it than the restart takes. */
static void instance_start(domain_t *d, int from)
{
	dom_port_t *pt = &d->port;
	port_claim(pt);
	if (d->state != from) { port_drop(pt); return; }   /* domain_stop came first */
	instance_drop(d);
	const char *was = d->why;
	uint64_t was_pc = d->why_pc, was_addr = d->why_addr;
	uint32_t was_op = d->why_op;
	long r = instance_init(d);
	if (r == 0) {
		d->up_ns = mono_ns();
		d->back_us = (uint32_t)((d->up_ns - d->down_ns) / 1000);
		d->state = DOM_RUNNING;
	} else {
		if (!pt->stopped) { d->why = "start failed"; d->why_pc = 0; d->why_addr = (uint64_t)-r; d->why_op = DOM_OP_INIT; }
		instance_stopped(d);
	}
	uint32_t back = d->back_us, quiet = d->quiet_us, load = d->load_us, init = d->init_us, n = d->starts, tries = d->strikes;
	const char *why = d->why;
	uint64_t why_pc = d->why_pc, why_addr = d->why_addr;
	port_drop(pt);
	if (r == 0 && d->ops && d->ops->up) d->ops->up(d->priv);
	if (r != 0) {
		if (tries < 5 || tries % 64 == 0)
			kprintf(KERN_ERR "domain: %s: did not start (%s at pc 0x%llx, address 0x%llx, %ld), tried %u times\n",
			        d->name, why, why_pc, why_addr, r, tries);
	} else if (was) {
		kprintf(KERN_WARN "domain: %s: %s at pc 0x%llx, address 0x%llx, operation %u; running again after %u us (%u quiet, %u load, %u init; start %u)\n",
		        d->name, was, was_pc, was_addr, was_op, back, quiet, load, init, n);
	}
}

/* The thread that starts what is stopped */
static void domaind(void)
{
	__atomic_store_n(&domaind_task, task_current(), __ATOMIC_RELEASE);
	for (;;) {
		uint64_t next = 0;
		__atomic_store_n(&domaind_due, 0, __ATOMIC_SEQ_CST);
		for (domain_t *d = __atomic_load_n(&domains, __ATOMIC_ACQUIRE); d; d = d->next) {
			if (d->state == DOM_STOPPED && mono_ns() >= d->retry_ns) instance_start(d, DOM_STOPPED);
			if (d->state == DOM_STOPPED && (!next || d->retry_ns < next)) next = d->retry_ns;
		}
		task_sleep_flag_until_ns(&domaind_due, next);
	}
}

static void domaind_kick(void)
{
	__atomic_store_n(&domaind_due, 1, __ATOMIC_SEQ_CST);
	process_t *t = __atomic_load_n(&domaind_task, __ATOMIC_ACQUIRE);
	if (t) task_wake(t);                    /* else it has not looked at any domain yet */
}

/* It is there before a domain runs: when one breaks, there may be no memory for a thread */
static int domaind_make(void)
{
	static volatile int made;
	if (__atomic_exchange_n(&made, 1, __ATOMIC_ACQ_REL) || proc_create("domaind", domaind) > 0) return 0;
	__atomic_store_n(&made, 0, __ATOMIC_RELEASE);
	return -ENOMEM;
}

/* ── the kernel's side ────────────────────────────────────── */

/* A file's program headers and every number in them this file or the loader goes
 * by, before anything of it is used: an image of domain/domain.lds's shape */
#define IMAGE_MAX        (16ULL << 20)              /* of memory, from ARCH_USER_CODE_BASE on */
static const elf64_phdr_t *image_headers(const unsigned char *elf, size_t len)
{
	const elf64_hdr_t *h = (const void *)elf;
	if (len < sizeof *h || memcmp(h->magic, "\177ELF", 4) != 0 || h->class != ELF_CLASS64 || h->data != ELF_LSB ||
	    h->type != ET_EXEC || h->machine != ARCH_ELF_MACHINE || h->phentsize != sizeof(elf64_phdr_t) ||
	    !h->phnum || h->phnum > 16 || h->phoff > len || len - h->phoff < h->phnum * sizeof(elf64_phdr_t)) return NULL;
	const elf64_phdr_t *ph = (const void *)(elf + h->phoff);
	int code = 0;
	for (int i = 0; i < h->phnum; i++) {
		if (ph[i].filesz > len || ph[i].offset > len - ph[i].filesz) return NULL;
		if (ph[i].type == PT_INTERP) return NULL;
		if (ph[i].type != PT_LOAD) continue;
		if (ph[i].vaddr < ARCH_USER_CODE_BASE || ph[i].memsz > IMAGE_MAX || ph[i].filesz > ph[i].memsz ||
		    ph[i].vaddr - ARCH_USER_CODE_BASE > IMAGE_MAX - ph[i].memsz) return NULL;
		if ((ph[i].flags & ELF_PF_X) && h->entry >= ph[i].vaddr && h->entry < ph[i].vaddr + ph[i].filesz) code = 1;
	}
	return code ? ph : NULL;
}

int domain_driver_read(const unsigned char *elf, size_t len, dom_driver_t *out)
{
	static const char owner[8] = DOM_NOTE_NAME;
	const elf64_phdr_t *ph = image_headers(elf, len);
	if (!ph) return -ENOEXEC;
	for (int i = 0; i < ((const elf64_hdr_t *)elf)->phnum; i++) {
		struct { uint32_t namesz, descsz, type; char owner[8]; } n;
		if (ph[i].type != PT_NOTE || ph[i].filesz < sizeof n + sizeof *out) continue;
		memcpy(&n, elf + ph[i].offset, sizeof n);
		if (n.namesz != sizeof DOM_NOTE_NAME || n.type != DOM_NOTE_DRIVER || n.descsz != sizeof *out ||
		    memcmp(n.owner, owner, sizeof owner) != 0) continue;
		memcpy(out, elf + ph[i].offset + sizeof n, sizeof *out);
		if (out->abi != DOM_ABI || !out->name[0] || out->name[sizeof out->name - 1]) return -ENOEXEC;
		for (const char *c = out->name; *c; c++)
			if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-')) return -ENOEXEC;
		return 0;
	}
	return -ENOEXEC;
}

domain_t *domain_new(const char *name, const char *image)
{
	const domain_image_t *img = NULL;
	for (size_t i = 0; i < sizeof domain_images / sizeof domain_images[0]; i++)
		if (strcmp(domain_images[i].name, image) == 0) img = &domain_images[i];
	return img ? domain_new_from(name, img) : NULL;
}

domain_t *domain_new_from(const char *name, const domain_image_t *img)
{
	if (domaind_make() != 0) return NULL;
	domain_t *d = kmalloc(sizeof *d);
	if (!d) return NULL;
	memset(d, 0, sizeof *d);
	for (size_t i = 0; name[i] && i < sizeof d->name - 1; i++) d->name[i] = name[i];
	d->img = img;
	d->port.d = d;
	d->grant_va = GRANTS_VA;
	return d;
}

void domain_free(domain_t *d)
{
	if (!d) return;
	if (d->vs) vm_destroy(d->vs);
	for (grant_t *m = d->grants, *next; m; m = next) {
		next = m->next;
		if (m->order >= 0) buddy_free(m->phys, m->order);
		kfree(m);
	}
	kfree(d);
}

int domain_grant(domain_t *d, uint32_t kind, uint32_t tag, uint64_t phys, uint64_t bytes)
{
	uint64_t off = phys & (PAGE_SIZE - 1), whole = (off + bytes + PAGE_SIZE - 1) & PAGE_MASK;
	if (!bytes || bytes > whole) return -EINVAL;
	if (d->state != DOM_NEW || d->ngrants >= GRANTS_MAX) return -EBUSY;
	grant_t *m = kmalloc(sizeof *m);
	if (!m) return -ENOMEM;
	m->phys = phys - off;
	m->bytes = whole;
	m->order = -1;
	m->g = (dom_grant_t){ .va = d->grant_va + off, .len = bytes, .kind = kind, .tag = tag,
	                      .bus = (kind & ~DOM_GRANT_RO) == DOM_GRANT_DMA ? phys : 0 };
	m->next = d->grants;
	d->grants = m;
	d->ngrants++;
	d->grant_va += whole + PAGE_SIZE;
	return 0;
}

void *domain_grant_ram(domain_t *d, uint32_t kind, uint32_t tag, size_t bytes)
{
	int order = 0;
	while (((size_t)PAGE_SIZE << order) < bytes) order++;
	void *pa = buddy_alloc(order);
	if (!pa) return NULL;
	memset((void *)PHYS_TO_VIRT(pa), 0, (size_t)PAGE_SIZE << order);
	if (domain_grant(d, kind, tag, (uint64_t)pa, bytes) != 0) { buddy_free((uint64_t)pa, order); return NULL; }
	d->grants->order = order;
	return (void *)PHYS_TO_VIRT(pa);
}

void domain_set_ops(domain_t *d, const domain_ops_t *ops, void *priv)
{
	d->ops = ops;
	d->priv = priv;
}

void domain_place(domain_t *d, int inside)
{
	if (d->state != DOM_NEW) return;
	d->inside = inside && d->ops && d->ops->inside;
}

int domain_prepare(domain_t *d) { return d->vs ? 0 : instance_load(d); }

int domain_inside(const domain_t *d) { return d->inside; }

int domain_start(domain_t *d)
{
	if (!d->listed) {
		uint64_t f = spin_lock_irq(&domains_lock);
		d->listed = 1;
		d->next = domains;
		__atomic_store_n(&domains, d, __ATOMIC_RELEASE);
		spin_unlock_irq(&domains_lock, f);
	}
	if (d->state == DOM_NEW) {
		d->down_ns = mono_ns();
		d->strikes = 0;
		d->why = NULL;
		instance_start(d, DOM_NEW);
		if (d->state != DOM_RUNNING) domaind_kick();   /* the next tries are domaind's */
	}
	while (d->state == DOM_STOPPED && d->strikes < START_TRIES) task_sleep_until(kernel_ticks + 1);
	if (d->state != DOM_RUNNING) return -EIO;
	/* it runs inside: only now is it sure that nobody goes back outside, where a start takes no memory */
	if (d->inside && d->vs) { vm_destroy(d->vs); d->vs = NULL; }
	return 0;
}

void domain_stop(domain_t *d)
{
	port_claim(&d->port);
	instance_drop(d);
	d->up_ns = 0;
	d->state = DOM_NEW;
	port_drop(&d->port);
	while (d->port.wanted) task_sleep_until(kernel_ticks + 1);   /* domaind, come to start it: it finds it new, and goes */
}

void domain_worked(domain_t *d) { if (d->strikes) d->strikes = 0; }

void domain_reject(domain_t *d, const char *what)
{
	while (!port_take(&d->port)) {
		if (d->state != DOM_RUNNING) return;    /* already on its way back */
		cpu_relax();                            /* someone inside, on another CPU: out in 20 ms at the latest */
	}
	int was = d->state == DOM_RUNNING;
	if (was) {
		d->why = what;
		d->why_pc = d->why_addr = 0;
		d->why_op = d->port.op;
		d->down_ns = mono_ns();
		instance_stopped(d);
	}
	port_drop(&d->port);
	if (was) domaind_kick();
}

int domain_call(domain_t *d, uint32_t op, uint64_t arg, int64_t *res)
{
	dom_port_t *pt = &d->port;
	if (!domain_enterable()) return -EDEADLK;
	/* away first, busy second: -EBUSY is only for a task inside, which is on
	 * another CPU and out again soon, so a caller may spin on it. A start keeps
	 * the port for longer, and may need this very CPU. */
	if (d->state != DOM_RUNNING || pt->wanted) return -ENODEV;
	if (!port_take(pt)) return d->state == DOM_RUNNING ? -EBUSY : -ENODEV;
	if (d->state != DOM_RUNNING) { port_drop(pt); return -ENODEV; }
	d->calls++;
	long r = d->inside ? d->ops->inside(d->priv, op, arg) : port_run(pt, op, arg, CALL_TICKS);
	if (!pt->stopped) {
		port_drop(pt);
		*res = r;
		return 0;
	}
	d->down_ns = mono_ns();
	instance_stopped(d);
	port_drop(pt);
	domaind_kick();
	return (int)r;
}

/* /proc/domains, root's: it shows where a domain stopped */
int domains_report(char *buf, size_t sz)
{
	static const char *const st[] = { "new", "running", "stopped" };
	kout_t o;
	kout_init(&o, buf, sz);
	for (domain_t *d = __atomic_load_n(&domains, __ATOMIC_ACQUIRE); d; d = d->next) {
		kout_s(&o, d->name);
		kout_s(&o, " runs=");     kout_s(&o, d->inside ? "inside" : "outside");
		kout_s(&o, " state=");    kout_s(&o, st[d->state]);
		kout_s(&o, " starts=");   kout_u(&o, d->starts);
		kout_s(&o, " stops=");    kout_u(&o, d->stops);
		kout_s(&o, " spaces=");   kout_u(&o, d->spaces);
		kout_s(&o, " calls=");    kout_u(&o, d->calls);
		kout_s(&o, " back_us=");  kout_u(&o, d->back_us);
		kout_s(&o, " quiet_us="); kout_u(&o, d->quiet_us);
		kout_s(&o, " load_us=");  kout_u(&o, d->load_us);
		kout_s(&o, " init_us=");  kout_u(&o, d->init_us);
		if (d->why) {
			kout_s(&o, " op=");   kout_u(&o, d->why_op);
			kout_s(&o, " pc=");   kout_x(&o, d->why_pc);
			kout_s(&o, " addr="); kout_x(&o, d->why_addr);
			kout_s(&o, " why=");  kout_s(&o, d->why);
		}
		kout_c(&o, '\n');
		if (d->ops && d->ops->show) d->ops->show(d->priv, &o);
		static const char *const kinds[] = { "  ? ", "  shared ", "  dma ", "  registers " };
		for (grant_t *m = d->grants; m; m = m->next) {
			kout_s(&o, kinds[m->g.kind & 3]);
			kout_u(&o, m->g.tag);
			kout_s(&o, m->g.kind & DOM_GRANT_RO ? " r- " : " rw ");
			kout_u(&o, m->g.len);
			kout_c(&o, '\n');
		}
	}
	return (int)o.len;
}

static int (*movers[4])(const char *name, int out);

void domains_add_mover(int (*fn)(const char *name, int out))
{
	size_t i = 0;
	while (i < sizeof movers / sizeof movers[0] - 1 && movers[i]) i++;
	movers[i] = fn;
}

long domains_command(const char *cmd, size_t len)
{
	char name[16];
	size_t n = 0;
	while (n < len && cmd[n] != ' ' && cmd[n] != '\n' && n < sizeof name - 1) { name[n] = cmd[n]; n++; }
	name[n] = 0;
	if (!n || n >= len || cmd[n] != ' ') return -EINVAL;
	cmd += n + 1;
	len -= n + 1;
	if (len && cmd[len - 1] == '\n') len--;
	int out = len == 3 && memcmp(cmd, "out", 3) == 0;
	if (!out && !(len == 2 && memcmp(cmd, "in", 2) == 0)) return -EINVAL;
	int r = -ENODEV;
	for (size_t i = 0; i < sizeof movers / sizeof movers[0] && movers[i] && r == -ENODEV; i++) r = movers[i](name, out);
	return r;
}

/* ── tests (userspace/test_domain.c, test_nicmove.c) ──────── */

/* An operation in d as soon as it runs and nobody is inside */
static long test_call(domain_t *d, uint32_t op, uint64_t arg)
{
	int64_t res = 0;
	int r;
	while ((r = domain_call(d, op, arg, &res)) == -EBUSY || r == -ENODEV) {
		if (kloop_should_stop()) return -EINTR;
		if (r == -ENODEV) task_sleep_until(kernel_ticks + 1);
		else yield();
	}
	return r ? r : (long)res;
}

static long test_named(const dom_test_t *ut)
{
	dom_test_t t;
	if (copy_from_user(&t, ut, sizeof t) != 0) return -EFAULT;
	t.name[sizeof t.name - 1] = 0;
	domain_t *d = __atomic_load_n(&domains, __ATOMIC_ACQUIRE);
	while (d && strcmp(d->name, t.name) != 0) d = d->next;
	if (!d) return -ENODEV;
	switch (t.what) {
	case DOMT_N_BREAK:
		if (!d->inside) return test_call(d, DOM_OP_BREAK, 0);
		domain_reject(d, "ended for a test");
		return -EFAULT;
	case DOMT_N_INTERRUPT:
		if (d->inside) return -EINVAL;     /* a kernel function cannot be ended halfway */
		d->interrupt = 1;
		for (uint64_t end = kernel_ticks + TIMER_HZ; d->interrupt && kernel_ticks < end; ) task_sleep_until(kernel_ticks + 1);
		return __atomic_exchange_n(&d->interrupt, 0, __ATOMIC_ACQ_REL) ? -EAGAIN : 0;
	case DOMT_N_LIE:
		return test_call(d, DOM_OP_LIE, t.n);
	case DOMT_N_FAIL_STARTS:
		d->fail_starts = t.n;
		return 0;
	case DOMT_N_ENTRY:
		if (d->inside) return -EINVAL;
		d->port.pc = 1ULL << 62;           /* until its next start; no paging mode has this address */
		return 0;
	}
	return -EINVAL;
}

/* PR_RANIX_DOMAIN_TEST: run one operation of the self-test image. Its domain is
 * made by the first call. Test kernels only (ranix.test_hooks): half of the
 * operations are there to break it. */
long domain_test(uint64_t op, uint64_t arg)
{
	static mutex_t lock = MUTEX_INIT;
	static domain_t *t;
	static uint64_t word;                       /* something of the kernel's to try to reach */
	static int hooks = -1;
	if (hooks < 0) hooks = cmdline_has("ranix.test_hooks") ? 1 : 0;
	if (!hooks) return -EINVAL;
	if (op == DOMT_KERNEL_WORD) return (long)(uintptr_t)&word;
	if (op == DOMT_NAMED) return test_named((const dom_test_t *)(uintptr_t)arg);
	if (op != DOMT_BENCH && (op < DOM_OP_FIRST || op > DOMT_LAST)) return -EINVAL;
	mutex_lock(&lock);
	int r = 0;
	if (!t) {
		domain_t *d = domain_new("selftest", "selftest");
		uint64_t *w = d ? domain_grant_ram(d, DOM_GRANT_SHARED, 0, PAGE_SIZE) : NULL;
		if (w && domain_grant_ram(d, DOM_GRANT_SHARED | DOM_GRANT_RO, 1, PAGE_SIZE)) {
			for (int i = 0; i < 100; i++) w[i] = (uint64_t)i;
			t = d;
		} else {
			domain_free(d);
			r = -ENOMEM;
		}
	}
	if (!r && t->state == DOM_NEW) r = domain_start(t);
	mutex_unlock(&lock);
	if (r) return r;
	int64_t res = 0;
	uint64_t t0 = mono_ns(), n = op == DOMT_BENCH ? arg : 1;
	for (uint64_t i = 0; i < n && !r; i++) {
		while ((r = domain_call(t, op == DOMT_BENCH ? DOMT_PING : (uint32_t)op, arg, &res)) == -EBUSY) {
			if (kloop_should_stop()) return -EINTR;
			yield();
		}
	}
	return r ? r : op == DOMT_BENCH ? (long)(mono_ns() - t0) : (long)res;
}
