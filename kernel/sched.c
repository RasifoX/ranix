/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/ino.h>
#include <kernel/percpu.h>
#include <kernel/kstat.h>
#include <kernel/mm/filecopy.h>
#include <kernel/sleep.h>   /* clock_boottime_ns: a task's start (proc.c) */
#include <kernel/rlimit.h>  /* rlimit_nice_ok: setpriority on a group (signal.c) */
#include <kernel/board.h>
#include <kernel/psi.h>
#include <kernel/keys.h>   /* a task's keyrings across fork, exec and exit (proc.c) */
#include <kernel/rseq.h>
#include <kernel/proc.h>
#include <kernel/domain.h>
#include <kernel/nsproxy.h>
#include <kernel/pid_namespace.h>
#include <kernel/user_namespace.h>
#include <kernel/capabilities.h>
#include <kernel/net/net.h>
#include <kernel/cgroup.h>
#include <kernel/asess.h>
#include <kernel/config.h>
#include <kernel/hal.h>
#include <kernel/bug.h>
#include <kernel/cmdline.h>
#include <kernel/tick.h>
#include <kernel/elf.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/mm/heap.h>
#include <kernel/irq.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/oom.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/swap.h>
#include <kernel/mm/pmm.h>
#include <kernel/vfs.h>
#include <kernel/sync.h>
#include <kernel/look.h>
#include <kernel/lib/string.h>
#include <kernel/smp.h>
#include <kernel/cpumask.h>
#include <asm/mmu.h>
#include <kernel/hungtask.h>
#include <kernel/net/tcp.h>
#include <kernel/time.h>
#include <kernel/ksyms.h>
#include <kernel/csprng.h>
#include <kernel/ptrace.h>
#include <asm/ptrace.h>
#include <kernel/tty/tty_core.h>
#include <kernel/errno.h>
#include <kernel/landlock.h>
#include <kernel/acct.h>
#include <kernel/sysrq.h>
#include <kernel/poll.h>


static process_t **proctab;
static int         proc_cap = 0;
static process_t   idle_proc;
static uint8_t     idle_kstack[KSTACK_SIZE] __attribute__((aligned(16)));
static uint8_t     irq_stack[KSTACK_SIZE] __attribute__((aligned(16)));
static int         proc_cnt  = 0;

#define PROCTAB_INIT_CAP 64

/* The table doubles under sched_lock, but some readers look a pid up without
 * it (a stale-by-a-tick hint is all they need). Freeing the old array at once
 * let such a read land in freed memory (c1331's return path: a general
 * protection fault). The array it replaces is kept until the next doubling,
 * long after any lockless reader of it is done, and the new one is published
 * before proc_cnt can pass the old size. */
static process_t **proctab_prev;
/* One bit per slot, set while a task is there: behind the table, in the same
 * memory. The table keeps its largest size, so once the pids have gone round a
 * walk slot by slot looks at 32768 of them to find a handful of tasks
 * (task_next). */
static unsigned long *proctab_used;
#define LONG_BITS (8 * (int)sizeof(long))

static int proctab_grow(void)
{
	int new_cap = proc_cap ? proc_cap * 2 : PROCTAB_INIT_CAP;
	size_t slots = (size_t)new_cap * sizeof(process_t *), bits = (size_t)new_cap / 8;
	process_t **nb = kmalloc(slots + bits);
	if (!nb) return -1;
	memset(nb, 0, slots + bits);
	unsigned long *used = (unsigned long *)(nb + new_cap);
	if (proctab) {
		memcpy(nb, proctab, (size_t)proc_cap * sizeof(process_t *));
		memcpy(used, proctab_used, (size_t)proc_cap / 8);
	}
	kfree(proctab_prev);
	proctab_prev = proctab;
	__atomic_store_n(&proctab, nb, __ATOMIC_RELEASE);
	__atomic_store_n(&proctab_used, used, __ATOMIC_RELEASE);
	proc_cap = new_cap;
	return 0;
}

/* p (or nobody) has the pid from now on. sched_lock held. */
static void proctab_set(int pid, process_t *p)
{
	proctab[pid] = p;
	unsigned long bit = 1UL << (pid % LONG_BITS), *w = &proctab_used[pid / LONG_BITS];
	*w = p ? *w | bit : *w & ~bit;
}

/* Who belongs to whom, found by number: tasks by thread group (tgid), by parent
 * (ppid) and by tracer, in chains of the number's low bits. A chain holds other
 * numbers' tasks too, so the walks below compare. Newest first, as the list of all
 * tasks is. fork, exit, wait and signals looked through that list for each of these,
 * under sched_lock: with 1000 idle processes a fork and its exit took five times as
 * long. All of it under sched_lock; ppid and tracer of a task on the lists change
 * only through task_set_ppid and task_set_tracer. */
#define TASK_CHAINS 1024   /* a power of two */
static process_t *by_group[TASK_CHAINS], *by_parent[TASK_CHAINS], *by_tracer[TASK_CHAINS];
/* Ended threads nobody waits for or traces, linked by l_traced, which they do not
 * need; the next task created releases them (reap_dead_threads). */
static process_t *dead_threads;
#define TASK_CHAIN(nr) ((unsigned)(nr) & (TASK_CHAINS - 1))

#define task_link_add(head, t, l) do { \
	process_t **h_ = (head), *t_ = (t); \
	t_->l.next = *h_; \
	t_->l.at = h_; \
	if (*h_) (*h_)->l.at = &t_->l.next; \
	*h_ = t_; \
} while (0)
#define task_link_del(t, l) do { \
	process_t *t_ = (t); \
	if (!t_->l.at) break; \
	*t_->l.at = t_->l.next; \
	if (t_->l.next) t_->l.next->l.at = t_->l.at; \
	t_->l.next = NULL; \
	t_->l.at = NULL; \
} while (0)

/* every task of thread group tg; of parent pp (its threads, too, have a ppid); traced
 * by tr. The body may move t itself to another chain, no other task. */
#define for_each_group_task(t, tg) \
	for (process_t *t = by_group[TASK_CHAIN(tg)]; t; t = t->l_group.next) if (t->tgid == (pid_t)(tg))
#define for_each_kid(t, pp) \
	for (process_t *n_, *t = by_parent[TASK_CHAIN(pp)]; t && (n_ = t->l_kids.next, 1); t = n_) if (t->ppid == (pid_t)(pp))
#define for_each_tracee(t, tr) \
	for (process_t *n_, *t = by_tracer[TASK_CHAIN(tr)]; t && (n_ = t->l_traced.next, 1); t = n_) if (t->tracer == (pid_t)(tr))

/* p, its pid, tgid and ppid set, onto the lists; and off them */
static void task_enlist(process_t *p)
{
	process_t *head = proctab[0];
	p->born = ino_serial();
	p->next = head->next;
	p->at   = &head->next;
	if (p->next && p->next != head) p->next->at = &p->next;
	head->next = p;
	task_link_add(&by_group[TASK_CHAIN(p->tgid)], p, l_group);
	task_link_add(&by_parent[TASK_CHAIN(p->ppid)], p, l_kids);
}

static void task_delist(process_t *p)
{
	if (p->at) {
		*p->at = p->next;
		if (p->next && p->next != proctab[0]) p->next->at = p->at;
		p->at = NULL;
	}
	task_link_del(p, l_group);
	task_link_del(p, l_kids);
	task_link_del(p, l_traced);
}

static void task_set_ppid(process_t *p, pid_t ppid)
{
	task_link_del(p, l_kids);
	p->ppid = ppid;
	pidns_note_parent(p);
	task_link_add(&by_parent[TASK_CHAIN(ppid)], p, l_kids);
}

void task_set_tracer_locked(process_t *p, pid_t tracer)
{
	task_link_del(p, l_traced);
	__atomic_store_n(&p->tracer, tracer, __ATOMIC_RELEASE);   /* what was set for it before, it sees */
	if (!p->at) return;   /* reaped; somebody's pin keeps it */
	if (tracer) task_link_add(&by_tracer[TASK_CHAIN(tracer)], p, l_traced);
	else if (p->state == PROC_ZOMBIE && p->pid != p->tgid && !p->reaped) task_link_add(&dead_threads, p, l_traced);
}

void task_set_tracer(process_t *p, pid_t tracer)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	task_set_tracer_locked(p, tracer);
	spin_unlock_irq(&sched_lock, f);
}

static int proctab_ensure(void)
{
	if (proc_cnt < proc_cap) return 0;
	return proctab_grow();
}

/* Monotonic climbing pid allocation: hand out fresh pids up
 * to PID_MAX before ever reusing a freed one. Quick reuse is unsafe — a stale
 * reference to a dead pid (a `timeout` parent's liveness probe / kill, musl's
 * __thread_list_lock keyed on a tid) would then land on an unrelated process
 * that reused the number. Only after the space fills do we wrap and reuse. */
int pid_max = 32768;   /* kernel.pid_max: Linux's default (PID_MAX_DEFAULT) */
static int last_pid = 0;
static int alloc_pid(void)
{
	int lim = __atomic_load_n(&pid_max, __ATOMIC_RELAXED);
	if (proc_cnt < lim && proctab_ensure() == 0) {
		last_pid = proc_cnt;
		kstat_inc(KSTAT_FORKS);
		__atomic_store_n(&proc_cnt, last_pid + 1, __ATOMIC_RELEASE);   /* after the table that holds it */
		return last_pid;
	}
	/* wrap: below pid_max only, which root may have lowered under pids in use
	 * (they stay; new ones come from below it, as Linux) */
	int top = proc_cnt < lim ? proc_cnt : lim;
	/* past the wrap, from RESERVED_PIDS (300) as Linux alloc_pid, clear of the
	 * daemons started early */
	int lo = top > 300 ? 300 : 1;
	if (last_pid >= top || last_pid < lo) last_pid = lo - 1;
	for (int n = 1; n <= top - lo; n++) {
		int i = last_pid + n;
		if (i >= top) i = lo + (i - top) % (top - lo);
		if (!proctab[i]) { last_pid = i; kstat_inc(KSTAT_FORKS); return i; }
	}
	return -1;
}

static void runqueue_add(process_t *p);

/* Any thread of a group may be asleep in wait for its children. sched_lock held. */
static void wake_group_waiters(pid_t tgid)
{
	for_each_group_task(c, tgid)
		if (c->in_wait && c->state == PROC_SLEEPING) {
			c->state = PROC_READY;
			if (!c->on_cpu) runqueue_add(c);
		}
}

/* A tracer waits like a parent, and is usually not one */
void proc_wake_tracer(process_t *p)
{
	if (!p->tracer) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *t = (p->tracer > 0 && (int)p->tracer < proc_cnt) ? proctab[p->tracer] : NULL;
	if (t && t->state == PROC_SLEEPING) {
		t->state = PROC_READY;
		if (!t->on_cpu) runqueue_add(t);
	}
	spin_unlock_irq(&sched_lock, f);
}

void proc_wake_waiters(pid_t tgid)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	wake_group_waiters(tgid);
	spin_unlock_irq(&sched_lock, f);
}

#define KSTACK_CANARY 0xDEADBEEFCAFEBABEULL

_Static_assert(KSTACK_SIZE >= 2 * PAGE_SIZE && !(KSTACK_SIZE & (KSTACK_SIZE - 1)),
               "CONFIG_KSTACK_SIZE must be a power of two, two pages or more");
/* as configured; kstack_size= on the command line changes both */
static int kstack_size_val  = KSTACK_SIZE;
static int kstack_order_val = __builtin_ctzll(KSTACK_SIZE / PAGE_SIZE);   /* buddy order */

/* Bytes of task kernel stacks given out: /proc/meminfo KernelStack */
int64_t kstack_bytes;

static uint8_t *kstack_alloc(void)
{
	uint8_t *ks = arch_kstack_alloc(kstack_order_val);
	if (!ks) return NULL;
	__atomic_add_fetch(&kstack_bytes, (int64_t)PAGE_SIZE << kstack_order_val, __ATOMIC_RELAXED);
	*(uint64_t *)ks = KSTACK_CANARY;
	return ks;
}

/* Where p's stack begins, its highest address */
uint8_t *kstack_top(const process_t *p) { return p->kstack + kstack_size_val; }

void kstack_free(uint8_t *ks)
{
	if (!ks) return;
	arch_kstack_free(ks, kstack_order_val);
	__atomic_sub_fetch(&kstack_bytes, (int64_t)PAGE_SIZE << kstack_order_val, __ATOMIC_RELAXED);
}

/* The return addresses of a task that is not running, from its saved frame,
 * at most max: pcs[0] is where it stopped. Every frame read lies inside the
 * task's own kernel stack and each is above the last, all under sched_lock, so
 * the task cannot run (and move its frames) or exit (and free its stack)
 * meanwhile. Frame pointers are data: a stale or garbage rbp walked unbounded
 * read the next stack's guard page and panicked (test_rescue's "stuck" report,
 * 12-02). 0 for a running task: it has no saved frame. */
int task_backtrace(process_t *p, uint64_t *pcs, int max)
{
	int n = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	uint64_t lo = (uint64_t)p->kstack;
	uint64_t hi = lo + (p->kstack == idle_kstack ? sizeof idle_kstack : (PAGE_SIZE << kstack_order_val));
	arch_context_t *ctx = p->ctx;
	if (!p->on_cpu && lo && ctx && (uint64_t)ctx >= lo && (uint64_t)ctx + sizeof *ctx <= hi && max > 0) {
		pcs[n++] = CTX_PC(ctx);
		uint64_t fp = CTX_FP(ctx);
		while (n < max && !(fp & 7) && fp >= lo + 16 && fp + 16 <= hi) {
			uint64_t next = ((uint64_t *)fp)[ARCH_FRAME_UP], ret = ((uint64_t *)fp)[ARCH_FRAME_RET];
			if (!ret) break;
			pcs[n++] = ret;
			if (next <= fp) break;
			fp = next;
		}
	}
	spin_unlock_irq(&sched_lock, f);
	return n;
}

/* Canary at the base (lowest address) of the kernel stack — the last word before
 * an overflow runs off the bottom. schedule() checks it per context switch; this
 * lets the common user-return path catch a breach in the same trap that caused
 * it. (idle/pid 0 uses a static stack without the canary — skip it.) */
/* The canary is gone: before the panic, the lowest words of the stack, named
 * where they are kernel text. Return addresses there mean the stack ran off its
 * base (a deep call chain); data with none means something else wrote it. */
static void kstack_breach(process_t *p)
{
	const uintptr_t *w = (const uintptr_t *)p->kstack;
	kprintf(KERN_ERR "kstack: pid %d (%s) canary gone; lowest words of its stack:\n", (int)p->pid, p->name);
	for (int i = 0; i < 16; i++) {
		uint64_t off;
		const char *s = ksym_lookup((uint64_t)w[i], &off);
		if (s) kprintf(KERN_ERR "  +%3d %p %s+0x%llx\n", i * (int)sizeof w[0], (void *)w[i], s, (unsigned long long)off);
		else   kprintf(KERN_ERR "  +%3d %p\n", i * (int)sizeof w[0], (void *)w[i]);
	}
	kpanic("kstack overflow detected");
}

void kstack_check(void)
{
	process_t *p = task_current();
	if (p && p->pid != 0 && p->kstack && *(uint64_t *)p->kstack != KSTACK_CANARY)
		kstack_breach(p);
}



/*
 * sched_lock is the single lock for everything scheduler-related: the per-CPU
 * runqueues, process state machine, the global process list, proctab/pid space,
 * pending-signal bits and the context switch. It is the scalability ceiling —
 * the runqueues are already per-CPU (cpu->rq_head/tail) but every queue op,
 * wakeup, signal post and switch contends this one lock.
 *
 * SPLITTING IT (per-rq locks) — design, deferred as too invasive to land safely:
 *
 *   Locks, in acquisition order (always low → high to avoid ABBA):
 *     L1  proc_lock      — global process list (->next), proctab[], pid alloc.
 *     L2  rq->lock       — one per CPU (cpu_context_t already reserves rq_lock):
 *                          rq_head/tail, in_rq, sched_next. For two rqs, lock the
 *                          lower cpu_id first.
 *     L3  p->pi_lock     — per-task: state, on_cpu, sleeping_on_queue,
 *                          wake_deadline, sig_pending/sig_mask, itimer fields.
 *   A task's pi_lock nests inside its target rq->lock; rq->lock nests inside
 *   proc_lock. Never take proc_lock while holding an rq->lock.
 *
 *   Field ownership:
 *     - rq_head/tail/in_rq/sched_next  → that CPU's rq->lock.
 *     - state/on_cpu/sig_pending/...   → p->pi_lock (today these ride sched_lock).
 *     - ->next list + proctab + pids   → proc_lock.
 *
 *   wake/enqueue (task_wake, task_signal*, tick deadline): take p->pi_lock, set
 *   state READY; if !on_cpu, pick a target CPU and enqueue. pick_cpu() today
 *   reads every CPU's rq_len — under per-rq locks that must become a lockless
 *   snapshot (cache an atomic rq->nr_running per CPU and read it unlocked; exact
 *   length is only a hint) so enqueue locks just the chosen rq->lock, not all of
 *   them. Order: pi_lock → target rq->lock.
 *
 *   schedule(): lock this CPU's rq->lock, pop. On empty, work-steal: snapshot
 *   nr_running unlocked to choose a victim, then lock victim rq->lock (lower id
 *   first vs self) and re-check before popping (the task may have left). The
 *   prev requeue (sched_requeue_prev) takes prev->pi_lock then this rq->lock.
 *
 *   Cross-CPU signal/group/pgrp walks take proc_lock to traverse ->next, then
 *   per-target pi_lock (+ that target's rq->lock only if it must be enqueued) —
 *   so a long walk no longer blocks every other CPU's schedule().
 *
 *   The hard parts that make this unsafe to ship without a soak: pick_cpu/steal
 *   reading all runqueues, the three-lock enqueue-from-walk path, and keeping
 *   the prev-requeue / dying-kstack handoff in schedule() atomic across the new
 *   lock boundaries. A single missed invariant is a rare runqueue corruption or
 *   lost wakeup the suite won't deterministically catch — so until that soak
 *   exists, the one lock stays.
 */
spinlock_t sched_lock = SPINLOCK_INIT;
static int sched_quantum_val = SCHED_QUANTUM;


/* What runs at every tick, in the order it was registered. Only ever added to at
 * the end, and nothing is given back: a tick that comes during a registration
 * finds the list as it was or with the new one on it. */
struct tick_cb { tick_fn_t fn; struct tick_cb *next; };
static struct tick_cb *tick_first, **tick_end = &tick_first;

static void itimer_charge_cpu(process_t *p);
static void run_charge(process_t *p);

void tick_register(tick_fn_t fn)
{
	struct tick_cb *c = kmalloc(sizeof *c);
	if (!c) return;
	*c = (struct tick_cb){ .fn = fn };
	__atomic_store_n(tick_end, c, __ATOMIC_RELEASE);
	tick_end = &c->next;
}

/* A CPU that runs work but takes no tick is wedged with IRQs off, or, under a
 * hypervisor, a vCPU the host is not running (12-20: in loaded TCG boots one
 * vCPU went seconds without running while the other watched, and these
 * watchdogs panicked a healthy machine). Time cannot tell the two apart from
 * outside, so the first sustained freeze (three sweeps) is reported with where
 * the CPU was, and the panic waits for WD_PANIC_NS of it: an IRQ-off wedge
 * never thaws, a starved vCPU does. A spinlock wait has its own verdict
 * (kernel/sync.c), which panics as soon as the wait-for graph proves a
 * deadlock. */
#define WD_PANIC_NS 60000000000ULL

/* The frozen CPU's own account (x86: an NMI, arch/x86_64/smp.c); none elsewhere yet. */
__attribute__((weak)) int arch_cpu_probe(int cpu) { (void)cpu; return -1; }
struct wd_seen { uint64_t ticks, since; unsigned frozen; int told; };

static void wd_check(struct wd_seen *w, int i, const char *stop)
{
	cpu_context_t *c = all_cpus[i];
	if (!c || !c->online) return;
	process_t *cur = c->current;
	uint64_t now = mono_ns();
	/* An idle CPU halted in WFI/HLT legitimately takes no tick until an IPI
	 * wakes it (x86 secondaries lack a per-CPU timer): only a CPU running real
	 * work with frozen ticks counts. */
	if (cpu_busy(c) && c->wd_ticks == w->ticks) {
		if (!w->frozen++) w->since = now;
	} else {
		if (w->told)
			kprintf(KERN_WARN "sched: cpu%d takes ticks again after %lu ms\n",
			        i, (unsigned long)((now - w->since) / 1000000ULL));
		w->frozen = 0;
		w->told = 0;
	}
	w->ticks = c->wd_ticks;
	if (w->frozen < 3) return;
	const char *where = c->wd_where ? (const char *)c->wd_where : "?";
	int pid = cur ? (int)cur->pid : -1, sc = cur ? cur->last_syscall : -1;
	const char *name = cur ? cur->name : "-";
	if (!w->told) {
		w->told = 1;
		kprintf(KERN_ERR "sched: cpu%d took no tick for %lu ms in %s, pid=%d (%s) syscall=%d: "
		        "IRQs off, or a vCPU off the host cpu\n", i,
		        (unsigned long)((now - w->since) / 1000000ULL), where, pid, name, sc);
		arch_cpu_probe(i);   /* where it is and why no tick comes, from the CPU itself */
	}
	if (now - w->since < WD_PANIC_NS) return;
	/* It spins for a lock with interrupts off, and no tick comes however well it
	 * is: the CPU to blame, if any, is the lock's holder. The time starts over. */
	if (spin_waits(i)) { w->since = now; return; }
	/* Asked once more before the panic: a vCPU the hypervisor does not run
	 * is not a wedged CPU (12-21: an Arch image under TCG whose QEMU was
	 * swapping at its memory cap); the wait starts over, with a line. */
	if (arch_cpu_probe(i) == 0) {
		kprintf(KERN_ERR "sched: cpu%d without ticks for %lu s, not run by the hypervisor: "
		        "waiting, no panic\n", i, (unsigned long)((now - w->since) / 1000000000ULL));
		w->since = now;
		return;
	}
	kprintf(KERN_ERR "sched: cpu%d wedged in %s, pid=%d (%s) syscall=%d\n", i, where, pid, name, sc);
	kpanic(stop);
}

/* Runs on CPU0 only, every 2.5 s. */
static void sched_watchdog(void)
{
	static DEFINE_PER_CPU(struct wd_seen, seen);
	static unsigned n;
	static int warm;

	if (++n % (TIMER_HZ * 5 / 2) != 0) return;
	if (warm < 2) {
		warm++;
		for (int i = 0; i < smp_ncpus; i++)
			if (all_cpus[i]) per_cpu(seen, i).ticks = all_cpus[i]->wd_ticks;
		return;
	}
	for (int i = 0; i < smp_ncpus; i++)
		wd_check(per_cpu_ptr(&seen, i), i, "cpu wedged (watchdog)");
}

void tick_notify(void)
{
	irq_ctx_enter();
	/* sched_tick always runs on every CPU */
	sched_tick();
	/* Global callbacks (tcp_tick) run on CPU0 only */
	if (arch_get_cpu_ctx()->cpu_id == 0) {
		/* sched_tick ran above; its slot depends on who registered first */
		for (struct tick_cb *c = __atomic_load_n(&tick_first, __ATOMIC_ACQUIRE); c; c = __atomic_load_n(&c->next, __ATOMIC_ACQUIRE))
			if (c->fn != sched_tick) c->fn();
		sched_watchdog();
		spin_report_bad_unlocks();
		/* khungtaskd: sweep every 512 ticks (~5s @100Hz). The timeout it checks
		 * is much larger (20s), so a coarse sweep loses no responsiveness. */
		static unsigned ht;
		if ((++ht & 0x1FF) == 0) hung_task_check();
	}
	irq_ctx_exit();
}

/* What the tick interrupted: every arch's interrupt entry leaves its frame in
 * p->ctx. A page fault, or a task ended by a signal, is kernel time as well,
 * outside any system call, and so is a domain's code. */
static int tick_in_user(process_t *p)
{
	return CTX_FROM_USER(p->ctx) && !task_in_domain(p);
}

/* /proc/stat's user, system and idle time for the CPU this tick ran on, from both
 * ticks: the BSP's (sched_tick) counted neither, so a one-CPU machine (the
 * modem, a uniprocessor PC) showed all zeros to top and vmstat. */
static void cpu_time_charge(cpu_context_t *cc, process_t *current)
{
	if (current->pid != 0) {
		if (tick_in_user(current)) cc->user_ticks++; else cc->sys_ticks++;
	} else cc->idle_ticks += cc->tick_slow ? TICK_SLOW : 1;
}

/* From an idle CPU's tick: is there a task it should take? While a queue is not
 * empty, one CPU a tick looks through them, and only one that finds a task it may
 * run goes to schedule(), out of its slow tick. All of them went, at every tick,
 * for as long as a task waited for the CPU it is bound to or was woken for. */
static int idle_may_take(int self);
static int idle_looks(cpu_context_t *cc)
{
	static volatile uint64_t looked __attribute__((aligned(64)));   /* when the last one did */
	if (cc->rq_head) return 1;
	if (!sched_any_queued()) return 0;
	uint64_t was = looked, now = mono_ns();
	if (now - was < 1000000000ULL / TIMER_HZ || atomic_cmpxchg64(&looked, was, now) != was) return 0;
	return idle_may_take((int)cc->cpu_id);
}

/* Per-CPU tick: scheduler accounting only, no global bookkeeping. Runs on
 * every CPU from its own local timer; the global walk (kernel_ticks, sleeper
 * wakeups, itimers, watchdog) stays on the BSP's tick_notify. */
void sched_tick_local(void)
{
	arch_get_cpu_ctx()->wd_ticks++;
	process_t *current = task_current();
	if (!current) return;
	current->ticks++;
	cpu_context_t *cc = arch_get_cpu_ctx();
	cpu_time_charge(cc, current);
	look_tick();
	if (current->pid != 0) {
		run_charge(current);
		cc->idle_run = 0;
	} else {
		/* Nothing to do for a while: wake less often, so the core can really sleep.
		 * Not the BSP, its tick is the clock. */
		if (cc->cpu_id != 0 && !cc->tick_slow && ++cc->idle_run >= 8) {
			cc->tick_slow = 1;
			arch_tick_slow(1);
		}
	}
	itimer_charge_cpu(current);
	kwatch_tick_local(current, cc);
	if (current->pid != 0) {
		if (--current->ticks_remaining <= 0)
			arch_get_cpu_ctx()->need_resched = 1;
	} else if (idle_looks(cc)) {
		cc->need_resched = 1;
	}
}

/* The cpu0-only sched_watchdog cannot report a wedge on cpu0 itself — its own
 * tick is what runs the check, so a cpu0 lockup silently freezes the detector.
 * cpu1 runs this twin to close that blind spot. Own state, single runner →
 * lock-free. */
static void sched_watchdog_remote(void)
{
	static DEFINE_PER_CPU(struct wd_seen, seen);
	static unsigned n, warm;

	if (++n % (TIMER_HZ * 5 / 4) != 0) return;
	if (warm < 2) {
		warm++;
		for (int i = 0; i < smp_ncpus; i++)
			if (all_cpus[i]) per_cpu(seen, i).ticks = all_cpus[i]->wd_ticks;
		return;
	}
	for (int i = 0; i < smp_ncpus; i++)
		wd_check(per_cpu_ptr(&seen, i), i, "cpu wedged (cross-cpu watchdog)");
}

void tick_notify_local(void)
{
	irq_ctx_enter();
	sched_tick_local();
	if (arch_get_cpu_ctx()->cpu_id == 1) sched_watchdog_remote();
	irq_ctx_exit();
}

volatile uint64_t kernel_ticks  = 0;

/* What the tick has to end or signal, by when it is due (kernel/lib/timeq.h), so
 * it looks at the tasks whose time has come and at no other.
 *
 *  sleepers  timed sleeps, by the tick they end at (t->wake_deadline). A task
 *            woken early leaves its entry; its next timed sleep, mostly a later
 *            one, only changes wake_deadline, and the entry, coming up early,
 *            moves there (sleeper_due). So a wait whose timeout hardly ever comes,
 *            the common kind, costs a comparison to arm and nothing to end, and
 *            however many there were, the queue holds one entry a task.
 *  itimers   ITIMER_REAL, by mono_ns; under sched_lock.
 *
 * sleepers_lock nests inside sched_lock; poll_block and others arm without it. */
static struct timeq sleepers, itimers;
static spinlock_t   sleepers_lock = SPINLOCK_INIT;
static void fine_drop(process_t *t);

/* The next sleeper whose deadline has come, its deadline cleared; NULL when no
 * more are due. Cleared by compare and swap: a task woken early may be arming
 * its next sleep on another CPU right now, and storing 0 over that took its end
 * away for good. If it has, its own sched_note_wake_deadline queues it again.
 * Caller holds sched_lock. */
static process_t *sleeper_due(uint64_t now)
{
	process_t *t = NULL;
	struct timeq_node *n;
	uint64_t f = spin_lock_irq(&sleepers_lock);
	while (!t && (n = timeq_due(&sleepers, now))) {
		process_t *c = avl_entry(n, process_t, sleep_q);
		uint64_t d = __atomic_load_n(&c->wake_deadline, __ATOMIC_RELAXED);
		if (d > now) { timeq_set(&sleepers, n, d); continue; }
		timeq_del(&sleepers, n);
		if (d && atomic_cmpxchg64(&c->wake_deadline, d, 0) == d) t = c;
	}
	spin_unlock_irq(&sleepers_lock, f);
	return t;
}

/* A task leaves the pid table: nothing may find it through the queues (sched_lock held). */
static void sched_timers_drop(process_t *t)
{
	uint64_t f = spin_lock_irq(&sleepers_lock);
	timeq_del(&sleepers, &t->sleep_q);
	spin_unlock_irq(&sleepers_lock, f);
	timeq_del(&itimers, &t->itimer_q);
	fine_drop(t);
}

/* The BSP's tick is the clock; slowed while all is idle, it would come up to a
 * slow tick late for something due sooner: bring it back. */
static void bsp_kick(void)
{
	cpu_context_t *b = all_cpus[0];
	if (!b || !b->tick_slow) return;
	b->need_resched = 1;
	if (arch_get_cpu_ctx() != b) smp_ipi_resched(0);
}

void sched_note_wake_deadline(uint64_t deadline)
{
	process_t *me = task_current();
	if (!deadline || !me || !me->pid) return;
	uint64_t f = spin_lock_irq(&sleepers_lock);
	if (!me->sleep_q.queued || deadline < me->sleep_q.at) timeq_set(&sleepers, &me->sleep_q, deadline);
	spin_unlock_irq(&sleepers_lock, f);
	if (deadline <= kernel_ticks + 2 * TICK_SLOW) bsp_kick();
}

#define NS_PER_TICK (1000000000ULL / TIMER_HZ)

void itimer_real_set(process_t *p, uint64_t value, uint64_t interval)
{
	p->itimer_interval = interval;
	p->itimer_deadline_ns = value ? mono_ns() + value * NS_PER_TICK : 0;
	if (!value) { timeq_del(&itimers, &p->itimer_q); return; }
	timeq_set(&itimers, &p->itimer_q, p->itimer_deadline_ns);
	if (value <= 2 * TICK_SLOW) bsp_kick();
}

uint64_t itimer_real_left_ns(const process_t *p)
{
	if (!p->itimer_deadline_ns) return 0;
	uint64_t now = mono_ns();
	return p->itimer_deadline_ns > now ? p->itimer_deadline_ns - now : 1000;   /* due, not yet sent: Linux's 1 us */
}

/* A sleeper the tick ends (sched_lock held). */
static void tick_wake(process_t *t)
{
	if (t->state != PROC_SLEEPING) return;
	t->state = PROC_READY;
	if (!t->on_cpu) runqueue_add(t);
	arch_get_cpu_ctx()->need_resched = 1;
}

/* Is a sleeper or an ITIMER_REAL due within so many ticks? Asked without a lock. */
static int tick_due(uint64_t ticks)
{
	uint64_t alarm = timeq_next(&itimers);
	return timeq_next(&sleepers) <= kernel_ticks + ticks ||
	       (alarm != ~0ULL && alarm <= mono_ns() + ticks * NS_PER_TICK);
}

/* The tick's part: SIGALRM for every ITIMER_REAL that is due, an interval one
 * set again from where it was due (skipping what it missed, one SIGALRM for them
 * as Linux). Under sched_lock. */
static void itimers_tick(void)
{
	if (!itimers.first) return;
	uint64_t now = mono_ns();
	struct timeq_node *n;
	while ((n = timeq_due(&itimers, now))) {
		process_t *t = avl_entry(n, process_t, itimer_q);
		if (t->itimer_interval) {
			uint64_t step = t->itimer_interval * NS_PER_TICK, d = t->itimer_deadline_ns + step;
			if (d <= now) d += ((now - d) / step + 1) * step;
			t->itimer_deadline_ns = d;
			timeq_set(&itimers, n, d);
		} else {
			t->itimer_deadline_ns = 0;
			timeq_del(&itimers, n);
		}
		sig_add_locked(t, SIG_BIT(SIGALRM));
		tick_wake(t);
	}
}

/* How much CPU a task has used lately: run_recent, +16 a tick it runs, halved
 * every RUN_HALF ticks. A CPU-bound loop sits between 512 and 1024, a task that
 * mostly sleeps near 0. It is the short form of Linux CFS's vruntime: normal
 * tasks queue by it and a woken task preempts a busier one (runqueue_add,
 * schedule). Only the CPU running the task writes it (its tick); others read a
 * value at most a tick old, which is all an ordering hint needs. */
#define RUN_HALF   32
/* A woken task preempts only a task that used this much more CPU lately (two
 * ticks' worth): two light tasks do not knock each other off on every wakeup
 * (Linux: sched_wakeup_granularity). */
#define WAKE_GRAN  32

static uint32_t run_recent_now(const process_t *p)
{
	uint64_t n = (kernel_ticks - p->run_recent_at) / RUN_HALF;
	return n >= 32 ? 0 : p->run_recent >> n;
}

/* A tick's charge by nice, as CFS scales vruntime by the task's weight
 * (sched_prio_to_weight: each step about 10% of the CPU, nice 0 = 1024): 16 at
 * nice 0, less for a lower nice, more for a higher. It was 16 for every nice, so
 * nice told only the slice length (±2.5% a step) and two loops a step apart
 * shared the CPU almost evenly (LTP nice05; Linux gives about 1.25 to 1). */
static const uint32_t nice_weight[40] = {
	88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
	 9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
	 1024,   820,   655,   526,   423,   335,   272,   215,   172,   137,
	  110,    87,    70,    56,    45,    36,    29,    23,    18,    15,
};
static uint32_t run_tick_charge(const process_t *p)
{
	int n = p->nice < -20 ? -20 : p->nice > 19 ? 19 : p->nice;
	uint32_t c = (16u * 1024u * 16u / nice_weight[n + 20] + 8) / 16;   /* rounded */
	return c ? c : 1;
}

static void run_charge(process_t *p)
{
	uint64_t n = (kernel_ticks - p->run_recent_at) / RUN_HALF;
	if (n) {
		p->run_recent = n >= 32 ? 0 : p->run_recent >> n;
		p->run_recent_at += n * RUN_HALF;
	}
	p->run_recent += run_tick_charge(p);
}

/* fork and clone: the child starts with its parent's recent use (Linux places a
 * new task at the queue's current vruntime, not ahead of it), so forking cannot
 * jump the queue, and it queues like a preempted task, without preempting. */
static void sched_fork_share(process_t *child, process_t *parent)
{
	child->run_recent    = parent->run_recent;
	child->run_recent_at = parent->run_recent_at;
	child->preempted     = 1;
}

/* The real-time priority p runs at: its own (FIFO, RR) or, if higher, the one it
 * inherits while it holds a PI futex (pi_prio). 0 for a normal task. */
int sched_rt_prio(const process_t *p)
{
	int own = p->sched_policy == SCHED_FIFO || p->sched_policy == SCHED_RR ? p->rt_priority : 0;
	return own > p->pi_prio ? own : p->pi_prio;
}
static inline int is_rt(const process_t *p) { return sched_rt_prio(p) > 0; }

/* The CPUs that run their idle task, and those with tasks queued. A CPU's bit follows
 * its task and its queue; whoever reads the words takes no lock and gets a hint. A
 * wake-up finds a CPU with nothing to do in a few words, and an idle CPU a queue to
 * take from, without a look into the context of every CPU. 64 CPUs share a cache
 * line, no more, and a bit that stays as it is costs them no write. */
typedef struct { volatile uint32_t half[2] __attribute__((aligned(64))); } cpu_line_t;
static cpu_line_t cpus_idle[TASK_CPU_LONGS], cpus_queued[TASK_CPU_LONGS];

static inline uint64_t cpus_word(const cpu_line_t *m, int w)
{
	return m[w].half[0] | (uint64_t)m[w].half[1] << 32;
}

static void cpus_mark(cpu_line_t *m, int cpu, int on)
{
	volatile uint32_t *h = &m[cpu / 64].half[cpu / 32 % 2];
	uint32_t bit = 1u << (cpu % 32);
	if (!(*h & bit) == !on) return;
	if (on) atomic_or32(h, bit);
	else    atomic_and32(h, ~bit);
}

/* Is a task queued on any CPU? Needs no lock. */
int sched_any_queued(void)
{
	for (int w = 0; w < TASK_CPU_LONGS; w++) if (cpus_word(cpus_queued, w)) return 1;
	return 0;
}

/* The first CPU after `cpu` that is not in its idle task, -1 when there is none.
 * Needs no lock. */
int sched_next_busy(int cpu)
{
	while (++cpu < smp_ncpus) {
		uint64_t busy = ~cpus_word(cpus_idle, cpu / 64) >> (cpu % 64);
		if (busy) {
			cpu += __builtin_ctzll(busy);
			return cpu < smp_ncpus ? cpu : -1;
		}
		cpu |= 63;
	}
	return -1;
}

/* Per-CPU runqueue helpers — caller must hold sched_lock */

static void cpu_rq_count(cpu_context_t *cpu, int more)
{
	cpu->rq_n += more;
	cpus_mark(cpus_queued, (int)cpu->cpu_id, cpu->rq_head != NULL);
}

/* Order: real-time tasks first, higher priority first, in arrival order within
 * one priority (SCHED_FIFO/RR); then normal tasks by run_recent, the least used
 * first, arrival order among equals. A task that slept a lot, woken or preempted,
 * does not wait out CPU-bound loops' slices; a loop that waited long enough
 * decays below the others and runs, so none starves. */
static void cpu_rq_add(cpu_context_t *cpu, process_t *p)
{
	if ((uint64_t)p < ARCH_KERNEL_VA_MIN) {
		kprintf(KERN_ERR "sched: cpu_rq_add bad p=%p cpu%d\n", p, (int)cpu->cpu_id);
		kpanic("cpu_rq_add: invalid process ptr");
	}
	if (p->in_rq) return;   /* already queued — guard against double-enqueue corruption */
	p->in_rq = 1;
	p->sched_next = NULL;
	process_t *prev = NULL, *q = cpu->rq_head;
	if (is_rt(p)) {
		while (q && sched_rt_prio(q) >= sched_rt_prio(p)) { prev = q; q = q->sched_next; }
	} else {
		uint32_t r = run_recent_now(p);
		while (q && (is_rt(q) || run_recent_now(q) <= r)) { prev = q; q = q->sched_next; }
	}
	p->sched_next = q;
	if (prev) prev->sched_next = p; else cpu->rq_head = p;
	if (!q) cpu->rq_tail = p;
	cpu_rq_count(cpu, 1);
}

static process_t *cpu_rq_pop(cpu_context_t *cpu)
{
	if (!cpu->rq_head) return NULL;
	process_t *p = cpu->rq_head;
	if ((uint64_t)p < ARCH_KERNEL_VA_MIN) {
		kprintf(KERN_ERR "sched: cpu_rq_pop bad head %p on cpu%d rq_tail=%p\n",
		        p, (int)cpu->cpu_id, cpu->rq_tail);
		cpu->rq_head = cpu->rq_tail = NULL;
		cpu->rq_n = 0;
		kpanic("cpu_rq_pop: corrupt rq_head");
	}
	process_t *nxt = p->sched_next;
	if (nxt && (uint64_t)nxt < ARCH_KERNEL_VA_MIN) {
		kprintf(KERN_ERR "sched: cpu_rq_pop bad sched_next %p in proc pid=%lld cpu%d\n",
		        nxt, (long long)p->pid, (int)cpu->cpu_id);
		kpanic("cpu_rq_pop: corrupt sched_next");
	}
	cpu->rq_head = nxt;
	if (!cpu->rq_head) cpu->rq_tail = NULL;
	p->sched_next = NULL;
	p->in_rq = 0;
	cpu_rq_count(cpu, -1);
	return p;
}

/* sched_setaffinity restriction: an empty mask is the default (unrestricted),
 * otherwise CPU cpu_id must be set in the mask. Caller holds sched_lock. */
static inline int cpu_allowed(process_t *p, int cpu_id)
{
	return task_cpus_allows(&p->cpu_affinity, cpu_id);
}

/* The mask is a value in the PCB: a change copies it under sched_lock, the
 * lock every placement decision above already holds, and nothing is freed. */
void task_affinity_swap(process_t *p, const task_cpus_t *m, task_cpus_t *old)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (old) *old = p->cpu_affinity;
	p->cpu_affinity = *m;
	spin_unlock_irq(&sched_lock, f);
}

void task_affinity_read(process_t *p, task_cpus_t *out)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	*out = p->cpu_affinity;
	spin_unlock_irq(&sched_lock, f);
}

/* dumpable lives in the address space (Linux mm->flags): see proc.h */
int task_dumpable(process_t *t)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	int d = t->vm ? t->vm->dumpable_x ^ 1 : 1;
	spin_unlock_irq(&sched_lock, f);
	return d;
}

void task_set_dumpable(process_t *p, int d)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (p->vm) p->vm->dumpable_x = (uint8_t)(d ^ 1);
	spin_unlock_irq(&sched_lock, f);
}

/* the first queued task allowed on self_id, and the one before it (work-stealing
 * respects sched_setaffinity: a pinned task must not be dragged onto a forbidden CPU) */
static process_t *cpu_rq_find(cpu_context_t *cpu, int self_id, process_t **prev)
{
	process_t *p = cpu->rq_head;
	for (*prev = NULL; p && !cpu_allowed(p, self_id); p = p->sched_next) *prev = p;
	return p;
}

/* pop that one */
static process_t *cpu_rq_steal(cpu_context_t *cpu, int self_id)
{
	process_t *prev, *p = cpu_rq_find(cpu, self_id, &prev);
	if (!p) return NULL;
	if (prev) prev->sched_next = p->sched_next;
	else cpu->rq_head = p->sched_next;
	if (cpu->rq_tail == p) cpu->rq_tail = prev;
	p->sched_next = NULL;
	p->in_rq = 0;
	cpu_rq_count(cpu, -1);
	return p;
}

/* take p out of cpu's queue: 1 if it was there */
static int cpu_rq_take(cpu_context_t *cpu, process_t *p)
{
	process_t *prev = NULL, *q = cpu->rq_head;
	while (q && q != p) { prev = q; q = q->sched_next; }
	if (!q) return 0;
	if (prev) prev->sched_next = p->sched_next; else cpu->rq_head = p->sched_next;
	if (cpu->rq_tail == p) cpu->rq_tail = prev;
	p->sched_next = NULL;
	p->in_rq = 0;
	cpu_rq_count(cpu, -1);
	return 1;
}

/* Count processes in a CPU's runqueue */
static int cpu_rq_len(cpu_context_t *cpu)
{
	return cpu->rq_n;
}

/* Would p, queued on a CPU running cur, take that CPU at once? Real-time over
 * normal and over lower real-time priority; a normal task woken from sleep over
 * a normal task that used clearly more CPU lately (wakeup preemption). */
static int wake_preempts(const process_t *p, const process_t *cur)
{
	if (is_rt(p)) return sched_rt_prio(p) > sched_rt_prio(cur);
	if (is_rt(cur) || p->preempted) return 0;
	return run_recent_now(p) + WAKE_GRAN < run_recent_now(cur);
}

/* Has this CPU nothing to do and nothing queued, and may p run on it? */
static int cpu_free(process_t *p, int cpu)
{
	uint64_t m = cpus_word(cpus_idle, cpu / 64) & ~cpus_word(cpus_queued, cpu / 64);
	return (m >> (cpu % 64) & 1) && cpu_allowed(p, cpu) && all_cpus[cpu]->online;
}

/* A free CPU for p: home if it is one, else the one p ran on last (what it used is in
 * that CPU's caches), else the first. NULL: every CPU it may run on has something. */
static cpu_context_t *pick_free_cpu(process_t *p, cpu_context_t *home)
{
	if (home && cpu_free(p, (int)home->cpu_id)) return home;
	if (cpu_free(p, p->last_cpu)) return all_cpus[p->last_cpu];
	int bound = task_cpus_any(&p->cpu_affinity);
	for (int w = 0; w < TASK_CPU_LONGS; w++) {
		uint64_t m = cpus_word(cpus_idle, w) & ~cpus_word(cpus_queued, w);
		if (bound) m &= p->cpu_affinity.bits[w];
		for (; m; m &= m - 1) {
			cpu_context_t *c = all_cpus[w * 64 + __builtin_ctzll(m)];
			if (c && c->online) return c;
		}
	}
	return NULL;
}

/* Pick the least-loaded online CPU the task is allowed on (both arches —
 * without this, x86 piled every task onto the CPU that forked it). Among equals:
 * `home` (a preempted task stays where it ran rather than wait behind another
 * CPU's loop), else the CPU whose running task it would preempt, the busiest one
 * (the first CPU before, so every wakeup on a full machine landed on CPU 0). */
static cpu_context_t *pick_cpu(process_t *p, cpu_context_t *home)
{
	cpu_context_t *best = pick_free_cpu(p, home);
	int best_len = 0, best_rank = 0;
	if (best) return best;
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (!c || !c->online || !cpu_allowed(p, i)) continue;
		/* What it is running counts: an idle CPU beats one whose queue is merely empty */
		process_t *cur = c->current;
		int busy = cur && cur->pid != 0;
		int l = cpu_rq_len(c) * 2 + busy;
		int rank = c == home ? 1 << 30
		         : busy && wake_preempts(p, cur) ? 1 + (int)(is_rt(cur) ? 0 : run_recent_now(cur)) : 0;
		if (!best || l < best_len || (l == best_len && rank > best_rank)) {
			best = c; best_len = l; best_rank = rank;
		}
	}
	if (!best) best = arch_get_cpu_ctx();   /* mask excludes all online CPUs: fall back */
	return best;
}

/* Internal: must hold sched_lock. The chosen CPU is interrupted only when the
 * task should run there now: the CPU is idle, or wake_preempts. Otherwise it
 * waits its turn in the queue (the running task's slice end, or a CPU going idle
 * steals it). Before, every queued task interrupted its CPU, and queued at the
 * back, behind the CPU-bound loops it had just displaced: with every CPU busy a
 * woken task waited about a tick (timerfd/POSIX timer medians 0.8-1.1 ms), and
 * a normal task's wakeup took the CPU from a SCHED_FIFO task. */
static void runqueue_add(process_t *p)
{
	if (p->pid == 0) return;
	cpu_context_t *self = arch_get_cpu_ctx();
	cpu_context_t *cpu = pick_cpu(p, p->preempted && cpu_allowed(p, (int)self->cpu_id) ? self : NULL);
	process_t *cur = cpu->current;
	cpu_rq_add(cpu, p);
	if (cur && cur->pid != 0 && !wake_preempts(p, cur)) return;
	cpu->need_resched = 1;
	smp_ipi_resched_locked((int)cpu->cpu_id);
}

/* p inherits real-time priority prio (0: no more) from the waiters of its PI
 * futexes. Queued, it moves to its new place, and interrupts the CPU if it now
 * goes first; running, a lower priority gives way at the next reschedule. */
void sched_set_pi_prio(process_t *p, int prio)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	int was = sched_rt_prio(p);
	p->pi_prio = prio;
	if (sched_rt_prio(p) != was) {
		for (int i = 0; i < smp_ncpus; i++) {
			cpu_context_t *cpu = all_cpus[i];
			if (!cpu) continue;
			int moved = p->in_rq && cpu_rq_take(cpu, p);
			if (moved) cpu_rq_add(cpu, p);
			process_t *cur = cpu->current;
			if (!(moved && cur && (!cur->pid || wake_preempts(p, cur))) &&
			    !(cur == p && sched_rt_prio(p) < was)) continue;
			cpu->need_resched = 1;
			smp_ipi_resched_locked((int)cpu->cpu_id);
		}
	}
	spin_unlock_irq(&sched_lock, f);
}

/* The next CPU after i, other than self, that has tasks queued; -1: none */
static int next_queued(int i, int self)
{
	while (++i < smp_ncpus) {
		uint64_t m = cpus_word(cpus_queued, i / 64) >> (i % 64);
		if (!m) { i |= 63; continue; }
		i += __builtin_ctzll(m);
		if (i != self && i < smp_ncpus && all_cpus[i]->online) return i;
	}
	return -1;
}

/* Is a task queued on another CPU that this one may run? */
static int idle_may_take(int self)
{
	process_t *p = NULL, *prev;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (int i = -1; !p && (i = next_queued(i, self)) >= 0; ) p = cpu_rq_find(all_cpus[i], self, &prev);
	spin_unlock_irq(&sched_lock, f);
	return p != NULL;
}

/* Pop from current CPU; if empty, try work-stealing */
static process_t *runqueue_pop(void)
{
	cpu_context_t *cpu = arch_get_cpu_ctx();
	int self_id = (int)cpu->cpu_id;
	process_t *p = cpu_rq_pop(cpu);
	if (p) return p;

	/* work stealing: steal the first affinity-allowed task off the busiest CPU.
	 * A lone runnable task on a busy CPU must not starve this idle one. */
	cpu_context_t *victim = NULL;
	int max_len = 0;
	for (int i = -1; (i = next_queued(i, self_id)) >= 0; ) {
		int l = cpu_rq_len(all_cpus[i]);
		if (l > max_len) { victim = all_cpus[i]; max_len = l; }
	}
	if (!victim) return NULL;
	p = cpu_rq_steal(victim, self_id);
	/* all it has is bound elsewhere: the others may have one that is not */
	for (int i = -1; !p && (i = next_queued(i, self_id)) >= 0; )
		if (all_cpus[i] != victim) p = cpu_rq_steal(all_cpus[i], self_id);
	return p;
}



/* ── scheduler ───────────────────────────────────────────── */

void stack_check_at(uintptr_t frame)
{
	unsigned off = (unsigned)(frame % ARCH_STACK_ALIGN);
	if (off)
		kprintf(KERN_ERR "stack: %s on cpu%d starts %u bytes off a %d-byte boundary\n",
		        task_current()->name, (int)arch_get_cpu_ctx()->cpu_id, off, ARCH_STACK_ALIGN);
}

static void idle_loop(void)
{
	/* Reschedule the instant a task becomes runnable instead of sleeping in
	 * WFI/HLT until the next timer tick — yield/wake latency 10ms→µs. No lost
	 * wakeups: need_resched on an idle CPU is set by an interrupt (wakes WFI)
	 * or the requeue just before idling (caught on the first iteration). */
	while (1) {
		cpu_context_t *c = arch_get_cpu_ctx();
		poll_run_later();   /* what an interrupt logged: not at the next tick only */
		if (c->need_resched) {
			c->need_resched = 0;   /* consume the hint; runqueue is the truth */
			arch_yield();
		} else {
			/* Atomic re-check + halt: a resched IPI landing between the test
			 * above and the halt must not be lost (else the woken task waits
			 * runnable while this CPU sleeps until an unrelated tick). */
			arch_idle_halt(&c->need_resched);
		}
	}
}

/* On a CPU that sits in its idle task: it takes work from here on. */
void sched_cpu_online(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	uint64_t f = spin_lock_irq(&sched_lock);
	cpus_mark(cpus_idle, (int)c->cpu_id, 1);
	c->online = 1;
	spin_unlock_irq(&sched_lock, f);
}

void sched_init(void)
{
	process_t *p = &idle_proc;
	memset(p, 0, sizeof(*p));
	p->pid   = 0;
	p->state = PROC_RUNNING;
	p->on_cpu = 1;
	p->entry = idle_loop;
	p->next  = p;
	p->kstack = idle_kstack;
	p->ticks_remaining = sched_quantum_val;
	p->fs = &init_fs;   /* pid 1 inherits its umask (022) */
	memcpy(p->name, "idle", 5);

	uint8_t *sp_top = idle_kstack + KSTACK_SIZE;
	arch_context_t *ctx = (arch_context_t *)(sp_top - sizeof(arch_context_t));
	arch_context_init(ctx, idle_loop, (uint64_t)sp_top);
	p->ctx = ctx;

	cpu_context_t *cpu = arch_get_cpu_ctx();
	cpu->self         = cpu;
	cpu->current      = p;
	cpu->kstack_top   = sp_top;
	cpu->irq_stack    = irq_stack + KSTACK_SIZE;
	cpu->cpu_id       = 0;
	cpu->magic        = 0xCAFEBABE;
	cpu->rq_head      = NULL;
	cpu->rq_tail      = NULL;
	cpu->rq_n         = 0;
	cpu->online       = 1;
	cpu->need_resched = 0;
	cpu->idle         = p;
	all_cpus[0]       = cpu;
	cpus_mark(cpus_idle, 0, 1);

	/* without it nothing can run; carrying on would write through NULL */
	if (proctab_grow()) kpanic("sched: no memory for the process table");
	proctab_set(0, p);
	proc_cnt   = 2;   /* pid 1 stays free for init; kernel threads start before it */

	{
		char buf[16];
		if (cmdline_get("sched_quantum", buf, sizeof(buf))) {
			int v = 0;
			for (const char *s = buf; *s >= '0' && *s <= '9'; s++)
				v = v * 10 + (*s - '0');
			if (v > 0) sched_quantum_val = v;
		}
		if (cmdline_get("kstack_size", buf, sizeof(buf))) {
			int v = 0;
			for (const char *s = buf; *s >= '0' && *s <= '9'; s++)
				v = v * 10 + (*s - '0');
			/* must be a multiple of PAGE_SIZE and at least 4096 */
			if (v >= 4096 && (v & (v - 1)) == 0) {
				int pages = v / 4096;
				int order = 0;
				while ((1 << order) < pages) order++;
				kstack_size_val  = (1 << order) * 4096;
				kstack_order_val = order;
			}
		}
	}

	tick_register(sched_tick);

	tick_register(tcp_tick);

}

/* Charge the running process's CPU-time interval timers for this tick.
 * ITIMER_PROF counts every tick the process is current (user + kernel time);
 * ITIMER_VIRTUAL counts only ticks spent in user mode.
 * Caller holds no lock; runs in timer-IRQ context with the process current. */
static void itimer_charge_cpu(process_t *p)
{
	if (!p || p->pid == 0) return;
	int in_user = tick_in_user(p);
	/* user/system CPU-time split for times(2) and cputime clocks. Lock-free:
	 * a process is current on at most one CPU, so only this CPU writes these. */
	if (in_user) p->utime_ticks++; else p->stime_ticks++;
	if (!p->vtimer_value && !p->ptimer_value) return;
	uint64_t f = spin_lock_irq(&sched_lock);   /* set under the lock task_signal uses */
	if (in_user && p->vtimer_value && --p->vtimer_value == 0) {
		p->vtimer_value = p->vtimer_interval;
		sig_add_locked(p, SIG_BIT(SIGVTALRM));
	}
	if (p->ptimer_value && --p->ptimer_value == 0) {
		p->ptimer_value = p->ptimer_interval;
		sig_add_locked(p, SIG_BIT(SIGPROF));
	}
	spin_unlock_irq(&sched_lock, f);
}

/* Load: tasks running or waiting to run, as an exponential average in 1/1024ths,
 * sampled every 5 s the way Linux does. */
uint64_t load_avg[3];
int sched_running_now(void)
{
	int n = 0;
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (!c) continue;
		n += c->rq_n;                    /* every queued task, as Linux nr_running; a counter, read unlocked in the tick */
		n += cpu_busy(c);
	}
	return n;
}

static void load_sample(void)
{
	static const uint64_t EXP[3] = {943, 1006, 1019};   /* e^(-5/60), /300, /900, in 1/1024 */
	uint64_t now = (uint64_t)sched_running_now() * 1024;
	for (int i = 0; i < 3; i++)
		load_avg[i] = (load_avg[i] * EXP[i] + now * (1024 - EXP[i])) / 1024;
}

/* The BSP's tick is the clock, so it was never slowed; but at 1 kHz it keeps the
 * whole package out of its deep sleep states. With every CPU idle and nothing due
 * within two slow ticks, it runs TICK_SLOW times slower and
 * kernel_ticks moves TICK_SLOW at a time (kept aligned, so modulo users still
 * fire). Anything that needs it sooner brings it back. */
static int bsp_may_slow(void)
{
	if (kernel_ticks % TICK_SLOW) return 0;
	if (sched_any_queued() || sched_next_busy(-1) >= 0) return 0;
	return !tick_due(2 * TICK_SLOW);
}

static void bsp_fast(cpu_context_t *c)
{
	if (!c->tick_slow) return;
	c->tick_slow = 0;
	c->idle_run = 0;
	arch_tick_slow(0);
}

void sched_bsp_wake(void)            /* from the BSP's idle loop, on need_resched */
{
	bsp_fast(arch_get_cpu_ctx());
}

/* How far kernel_ticks goes at this tick. The interrupt says that a tick is over, the
 * clock how many are: a guest's CPU that the host did not run took one for all it
 * missed, and a slow tick cut short was none, so that 6 s were 5 s of ticks and every
 * timeout counted in them came late. Never backwards. */
uint64_t tick_step = 1;
static uint64_t ticks_gone(int slow)
{
	static int64_t zero_ns = 0x7fffffffffffffffLL;   /* what the clock said at tick 0; not known yet */
	uint64_t step = slow ? TICK_SLOW : 1, now = mono_ns();
	int64_t at = (int64_t)(now - (kernel_ticks + step) * NS_PER_TICK);   /* tick 0, were this one on time */
	if (!now) return step;
	if (at <= zero_ns) {   /* the first look, or the ticks ran ahead of the clock */
		zero_ns = at;
		return step;
	}
	return step + (uint64_t)(at - zero_ns) / NS_PER_TICK;
}

void sched_tick(void)
{
	static uint64_t load_at = 5 * TIMER_HZ;
	{
		cpu_context_t *bc = arch_get_cpu_ctx();
		uint64_t gone = ticks_gone(bc->tick_slow);
		psi_tick(gone);
		tick_step = gone;
		kernel_ticks += gone;
		if (bc->tick_slow && !bsp_may_slow()) bsp_fast(bc);
		else if (!bc->tick_slow && (!task_current() || !task_current()->pid)) {
			if (++bc->idle_run >= 32 && bsp_may_slow()) {
				bc->tick_slow = 1;
				arch_tick_slow(1);
			}
		} else {
			bc->idle_run = 0;
		}
	}
	if (kernel_ticks >= load_at) {
		load_at = kernel_ticks + 5 * TIMER_HZ;
		load_sample();
	}
	arch_get_cpu_ctx()->wd_ticks++;   /* watchdog heartbeat (timer-IRQ driven) */
	process_t *current = task_current();
	if (!current) return;

	current->ticks++;
	cpu_time_charge(arch_get_cpu_ctx(), current);
	look_tick();
	if (current->pid != 0) run_charge(current);
	itimer_charge_cpu(current);
	kwatch_tick_local(current, arch_get_cpu_ctx());

	/* this CPU's own matters: the task on it and its queue */
	if (current->pid != 0) {
		if (--current->ticks_remaining <= 0)
			arch_get_cpu_ctx()->need_resched = 1;
	} else if (arch_get_cpu_ctx()->rq_head) {
		arch_get_cpu_ctx()->need_resched = 1;
	}

	/* Every other sleeper is woken by whoever it waits for. With nothing due the
	 * lock all CPUs want is left alone; what one of them arms just now is the next
	 * tick's. */
	if (tick_due(0)) {
		uint64_t f = spin_lock_irq(&sched_lock);
		for (process_t *t; (t = sleeper_due(kernel_ticks)); ) tick_wake(t);
		itimers_tick();
		spin_unlock_irq(&sched_lock, f);
	}
	poll_run_later();
}

/* process lifecycle (proc_create/exec/fork/vfork/clone/find/wait) -> kernel/proc.c */

void sched_free_dying_kstack(void)
{
	cpu_context_t *cpu = arch_get_cpu_ctx();

	if (cpu->dying_kstack) {
		arch_kstack_free(cpu->dying_kstack, cpu->dying_kstack_order);
		__atomic_sub_fetch(&kstack_bytes, (int64_t)PAGE_SIZE << cpu->dying_kstack_order, __ATOMIC_RELAXED);
		cpu->dying_kstack = NULL;
	}
}

/*
 * Called from assembly AFTER the stack switch (mov sp, x0).  At that point
 * the previous process's kstack is no longer in use by this CPU, so it is
 * safe to make prev visible to other CPUs via the runqueue.
 */
void sched_requeue_prev(void)
{
	cpu_context_t *cpu = arch_get_cpu_ctx();
	process_t *p = cpu->pending_requeue;
	if (!p) return;
	cpu->pending_requeue = NULL;

	uint64_t f = spin_lock_irq(&sched_lock);
	p->on_cpu = 0;
	/* Only requeue a genuinely runnable process. A process that exited
	 * after being marked for requeue (PROC_DEAD/ZOMBIE) must not go back
	 * into the runqueue, or schedule() could resume its task_exit. */
	if (p->state == PROC_READY) {
		runqueue_add(p);
		/* Woken while it was still leaving (on_cpu), it is queued only now and
		 * may preempt this CPU, which has already chosen and cleared
		 * need_resched: interrupt it again rather than wait for the next tick. */
		if (cpu->need_resched && cpu->current && cpu->current->pid)
			arch_smp_ipi_send((int)cpu->cpu_id);
	}
	spin_unlock_irq(&sched_lock, f);
}

/* Pop the next runnable task, skipping dead ones.
 * NULL when nothing can run (the caller picks the idle task). */
static inline process_t *sched_pick_next(cpu_context_t *cpu)
{
	process_t *next = runqueue_pop();
	/* Never run a process that has already exited. A dying process can be
	 * left in a runqueue (e.g. requeued READY in the return path, then it
	 * takes a fatal signal and calls task_exit before being descheduled).
	 * Running it would resume task_exit's arch_yield, making task_exit
	 * "return" and the fatal signal re-fire — an unkillable livelock. */
	while (next && (next->state == PROC_DEAD || next->state == PROC_ZOMBIE)) {
		next->on_cpu = 0;
		next = runqueue_pop();
	}
	return next;
}

/*
 * When switching away from a dead process: defer kstack freeing until
 * after the stack switch (mov sp,x0), then mark it PROC_ZOMBIE so
 * proc_reap knows schedule() has completed and process_t is safe to free.
 * That may be as soon as sched_lock is let go, before this CPU has switched stacks:
 * prev is marked as off the CPU here, and sched_requeue_prev gets nothing to do.
 * Wake the parent again — it may have found PROC_DEAD too early.
 */
static inline void sched_retire_dead(process_t *prev, cpu_context_t *cpu)
{
	if (prev->state == PROC_DEAD && prev->pid != 0 && prev->kstack) {
		cpu->dying_kstack       = prev->kstack;
		cpu->dying_kstack_order = kstack_order_val;
		cpu->pending_requeue    = NULL;
		prev->on_cpu = 0;
		prev->kstack = NULL;
		prev->state  = PROC_ZOMBIE;
		if (prev->pid != prev->tgid && !prev->tracer) task_link_add(&dead_threads, prev, l_traced);
		if (prev->autoreap && prev->ppid > 0 && (int)prev->ppid < proc_cnt && proctab[prev->ppid] &&
		    proctab[prev->ppid]->sighand)
			proctab[prev->ppid]->sighand->autoreap_zombies++;   /* the parent frees it (proc_reap_auto) */
		if ((prev->pid == prev->tgid || prev->tracer) && prev->ppid > 0 && (int)prev->ppid < proc_cnt) {
			process_t *pp = proctab[prev->ppid];
			if (pp && pp->state == PROC_SLEEPING) {
				pp->state = PROC_READY;
				if (!pp->on_cpu) runqueue_add(pp);
			}
			wake_group_waiters(prev->ppid);
		}
	}
}

/* A task's time slice in ticks */
static int sched_slice(process_t *p)
{
	/* nice −20 → 2×quantum, nice +19 → ~half quantum */
	int q = sched_quantum_val - (p->nice * sched_quantum_val) / 40;
	/* cgroup cpu.weight scales the slice (100 = baseline) */
	q = (int)((long)q * cgroup_cpu_weight(p->cgroup) / 100);
	return q < 1 ? 1 : q;
}

/* The other half of wakeup preemption: an interrupt's reschedule (not
 * arch_yield: a kernel wait that yields must let the other task run) leaves the
 * running task on its CPU when the first task queued here should not take it
 * (the same rule as wake_preempts, without the margin: queue order):
 *  - real-time: SCHED_FIFO keeps it against anything but a higher priority,
 *    SCHED_RR too until its slice is over;
 *  - normal: kept against a task that used more CPU lately than it; with none
 *    queued here, kept until its slice is over, and then too if no other CPU
 *    has work queued (else this CPU may steal it, as before; a lone loop no
 *    longer hops to the idle task and back every slice).
 * Before, every reschedule switched: a light task woken at once could be swapped
 * for a queued CPU-bound loop by the next IPI, and requeued behind it. */
static int sched_keep_prev(process_t *prev, cpu_context_t *cpu)
{
	if (domain_keeps_cpu(prev)) return 1;
	if (prev->state != PROC_RUNNING || !prev->pid || prev->yielding || prev->exiting) return 0;
	if (!cpu_allowed(prev, (int)cpu->cpu_id)) return 0;
	process_t *h = cpu->rq_head;
	if (is_rt(prev)) {
		int next = h ? sched_rt_prio(h) : 0, own = sched_rt_prio(prev);
		if (next < own) return 1;
		if (next > own) return 0;
		return prev->sched_policy == SCHED_FIFO || prev->ticks_remaining > 0;
	}
	if (!h) {
		if (prev->ticks_remaining > 0) return 1;
		return !sched_any_queued();   /* slice over: work queued elsewhere goes first */
	}
	return !is_rt(h) && run_recent_now(prev) < run_recent_now(h);
}

void schedule(void)
{
	arch_get_cpu_ctx()->wd_where = "schedule";
	{	/* switching away with a spinlock held: the lock goes to sleep with the task,
		 * and is released later on whatever CPU it wakes up on. Name the lock. */
		static int told;
		process_t *me = task_current();
		if (me && me->pid && told < 2 && spin_held_count() > 0) {
			told++;
			kprintf(KERN_ERR "sched: pid %d (%s) leaves the CPU holding a spinlock\n",
			        (int)me->pid, me->name);
			spin_dump_held();
			uintptr_t fp = (uintptr_t)__builtin_frame_address(0), ret;
			for (int k = 0; k < 12 && arch_frame_step(&fp, &ret); k++) {
				uint64_t off = 0;
				const char *sy = ksym_lookup(ret, &off);
				kprintf(KERN_ERR "  %s+0x%lx\n", sy ? sy : "?", (unsigned long)off);
			}
		}
	}
	if (task_current()->net_tx_due && task_current()->state != PROC_RUNNING) {
		task_current()->net_tx_due = 0;   /* it waits (or ends), maybe for the answer to frames nobody has sent yet */
		net_rx_wake();
	}
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *prev = task_current();

	cpu_context_t *cpu = arch_get_cpu_ctx();
	BUG_ON(cpu->magic != 0xCAFEBABE);   /* per-CPU area / GS-base corruption tripwire */

	/* Always pass prev to sched_requeue_prev to clear on_cpu (a dead one: sched_retire_dead) */
	cpu->pending_requeue = prev;

	/* SIGKILL can land after a task decided to sleep and before it marked itself:
	 * sig_wake_locked saw it running and woke nobody. Under sched_lock this check
	 * and that wake cannot miss each other. task_exit may still wait on I/O. */
	if (prev->state == PROC_SLEEPING && !prev->exiting &&
	    (prev->sig_pending & SIG_BIT(SIGKILL))) {
		prev->state = PROC_RUNNING;
		prev->sleeping_on_queue = 0;
	}
	if (sched_keep_prev(prev, cpu)) {
		cpu->pending_requeue = NULL;
		if (prev->ticks_remaining <= 0) prev->ticks_remaining = sched_slice(prev);
		spin_unlock_irq(&sched_lock, f);
		return;
	}
	prev->yielding  = 0;
	prev->preempted = prev->state == PROC_RUNNING;   /* runnable as it leaves; asleep: 0 */
	if (prev->state == PROC_RUNNING) {
		prev->state = PROC_READY;
	}

	process_t *next = sched_pick_next(cpu);
	if (!next) {
		cpu_context_t *_cpu = arch_get_cpu_ctx();
		next = _cpu->idle ? _cpu->idle : &idle_proc;
	}
	if ((uint64_t)next < ARCH_KERNEL_VA_MIN) {
		kprintf(KERN_ERR "sched: bad next=%p prev=%p cpu%d rq_head=%p rq_tail=%p\n",
		        next, prev, (int)arch_get_cpu_ctx()->cpu_id,
		        arch_get_cpu_ctx()->rq_head, arch_get_cpu_ctx()->rq_tail);
		kpanic("schedule: invalid next process");
	}
	/* getrusage: left asleep, a voluntary switch; still runnable, involuntary
	 * (as Linux counts, sched_yield included) */
	if (next != prev && prev->pid) {
		if (prev->preempted) prev->nivcsw++;
		else if (prev->state == PROC_SLEEPING) prev->nvcsw++;
	}
	/* rseq: a task that leaves the CPU restarts its critical section and
	 * learns its (maybe new) CPU on its way back to user mode */
	if (next != prev) { rseq_switch_out(prev); kstat_inc(KSTAT_CTXT); }   /* /proc/stat ctxt: switches made */
	next->state = PROC_RUNNING;
	next->on_cpu = 1;
	next->last_cpu = (int)cpu->cpu_id;
	next->ticks_remaining = sched_slice(next);

	arch_save_tls(prev);
	arch_fpu_switch(prev, next);   /* the FPU changes hands here, and only here */

	if (next->pid != 0 && next->kstack &&
	    *(uint64_t *)next->kstack != KSTACK_CANARY)
		kstack_breach(next);

	sched_retire_dead(prev, cpu);

	look_switched();   /* prev is in no look: they do not sleep */
	cpu->current = next;
	cpus_mark(cpus_idle, (int)cpu->cpu_id, next->pid == 0);
	cpu->psi = next->psi;
	next->hung_switches++;
	/* IMPORTANT: update the syscall kstack pointer */
	cpu->kstack_top = (uint8_t *)(uintptr_t)domain_trap_stack(next, (uint64_t)(uintptr_t)kstack_top(next));
	smp_mb();

	arch_restore_tls(next);

	spin_unlock_irq(&sched_lock, f);
}

void yield(void)      { arch_yield(); }

/* sched_yield: with no other task that could run, here or taken from another CPU's
 * queue, the caller goes on, and no switch to the idle task and back is made. */
void sched_yield_task(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (!c->need_resched && !c->rq_head && !sched_any_queued()) return;
	arch_yield();
}

/* For long loops in the kernel, which is not preemptible: give the CPU up if the
 * tick says someone is waiting for it. Only where no spinlock is held. */
int sched_cpu_wanted(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	return c->need_resched || __atomic_load_n(&c->rq_head, __ATOMIC_RELAXED) != NULL;
}

void cond_resched(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (c->need_resched && task_current() && task_current()->pid) {
		c->need_resched = 0;
		arch_yield();
	}
}
EXPORT(cond_resched);
void task_sleep(void) {
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	c->sleeping_on_queue = 0;   /* a bare sleep relies on the per-tick poll */
	c->state = PROC_SLEEPING;
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
}

/* Sleep until explicitly woken (task_wake) or a signal arrives (task_signal
 * wakes a sleeping target). sleeping_on_queue=1 → the per-tick blanket wake
 * leaves it alone; the caller must loop on its own condition. */
void task_sleep_interruptible(void) {
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	c->sleeping_on_queue = 1;
	c->state = PROC_SLEEPING;
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
}

/* The current task marked itself asleep and then found that it need not sleep:
 * it goes on. A wake that came in between has nothing left to do. */
void task_sleep_cancel(void)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	c->sleeping_on_queue = 0;
	c->state = PROC_RUNNING;
	spin_unlock_irq(&sched_lock, f);
}

/* Caller holds sched_lock, taken with irq_flags, and has checked its condition. */
void task_sleep_locked(uint64_t irq_flags)
{
	process_t *c = task_current();
	c->sleeping_on_queue = 1;
	c->state = PROC_SLEEPING;
	spin_unlock_irq(&sched_lock, irq_flags);
	arch_yield();
}

/* Mark SLEEPING (sleeping_on_queue=1) then drop `lock`, atomically against a
 * waker holding the same lock. The caller has published its wakeup handle (a
 * waiter field) under `lock`; the waker wakes it with task_wake. IRQs stay
 * masked between the two unlocks, so the registration can't be preempted. */
void task_sleep_unlock(spinlock_t *lock, uint64_t lock_flags) {
	process_t *c = task_current();
	uint64_t sf = spin_lock_irq(&sched_lock);
	c->sleeping_on_queue = 1;
	c->state = PROC_SLEEPING;
	/* a signal already pending woke nobody: see sleep_on_locked */
	if (task_has_actionable_signal()) { c->state = PROC_READY; c->sleeping_on_queue = 0; }
	spin_unlock_irq(&sched_lock, sf);
	spin_unlock_irq(lock, lock_flags);
	arch_yield();
}

/* ── fine wakeups ────────────────────────────────────────────────────────────
 * Ends of sleeps in ns, by the CPU slept on, whose one-shot timer is set for the
 * first of them. As with the sleepers (above): a task has one entry however often
 * it sleeps, and woken early it leaves the entry, which moves to the end of a
 * later sleep, or goes, when it comes to the front. The entry is on the CPU the
 * task last slept so on (fine_cpu, written by the task alone); sleeping on another
 * it takes it along, hence the lock, which nests inside sched_lock. */
struct fine_cpu { spinlock_t lock; struct timeq q; };
static DEFINE_PER_CPU(struct fine_cpu, fine);
int hrtimer_on;

static struct fine_cpu *fine_mine(void) { return this_cpu_ptr(&fine); }

/* The first entry a task still waits for; q->lock held. */
static struct timeq_node *fine_first(struct fine_cpu *q)
{
	struct timeq_node *n;
	while ((n = q->q.first)) {
		uint64_t d = __atomic_load_n(&avl_entry(n, process_t, fine_q)->wake_ns, __ATOMIC_RELAXED);
		if (d == n->at) break;
		if (d) timeq_set(&q->q, n, d);
		else   timeq_del(&q->q, n);
	}
	return n;
}

uint64_t hrtimer_next(void)
{
	struct fine_cpu *q = fine_mine();
	uint64_t f = spin_lock_irq(&q->lock);
	struct timeq_node *n = fine_first(q);
	uint64_t at = n ? n->at : ~0ULL;
	spin_unlock_irq(&q->lock, f);
	return at;
}

/* The next task here whose end has come, taken out; NULL: no more. Under sched_lock. */
static process_t *fine_due(struct fine_cpu *q, uint64_t now)
{
	uint64_t f = spin_lock_irq(&q->lock);
	struct timeq_node *n = fine_first(q);
	if (n && n->at > now) n = NULL;
	if (n) timeq_del(&q->q, n);
	spin_unlock_irq(&q->lock, f);
	return n ? avl_entry(n, process_t, fine_q) : NULL;
}

/* A task that ends, or that sleeps on another CPU from now on: its entry goes. */
static void fine_drop(process_t *t)
{
	struct fine_cpu *q = per_cpu_ptr(&fine, t->fine_cpu);
	uint64_t f = spin_lock_irq(&q->lock);
	timeq_del(&q->q, &t->fine_q);
	spin_unlock_irq(&q->lock, f);
}

/* The timer woke this CPU for t; if it is idle and t may run here, run it here.
 * pick_cpu would hand it to the first idle CPU, which then has to be woken by
 * an IPI as well: under a hypervisor that is a second halted vCPU to bring back,
 * a few hundred microseconds on a busy host. */
static void hr_wake_here(process_t *t)
{
	cpu_context_t *me = arch_get_cpu_ctx();
	int idle = (!me->current || !me->current->pid) && !cpu_rq_len(me);
	if (!idle || !cpu_allowed(t, (int)me->cpu_id)) { runqueue_add(t); return; }
	cpu_rq_add(me, t);
	me->need_resched = 1;
}

static void hr_early_learn(uint64_t now);

void hrtimer_run(uint64_t now)
{
	hr_early_learn(now);
	if (hrtimer_next() > now) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (process_t *t; (t = fine_due(fine_mine(), now)); ) {
		if (t->state != PROC_SLEEPING) continue;   /* just woken by another */
		t->wake_ns = 0;
		t->wake_deadline = 0;   /* the tick backstop has nothing left to do */
		t->state = PROC_READY;
		if (!t->on_cpu) hr_wake_here(t);
		arch_get_cpu_ctx()->need_resched = 1;
	}
	spin_unlock_irq(&sched_lock, f);
}

/* The current task, about to sleep (interrupts off), also ends at `end` on its
 * CPU's one-shot timer. Without one its tick deadline alone ends it. */
void sched_note_wake_ns(uint64_t end)
{
	if (!hrtimer_on) return;
	process_t *c = task_current();
	int cpu = (int)arch_get_cpu_ctx()->cpu_id;
	if (c->fine_cpu != cpu) {
		fine_drop(c);
		c->fine_cpu = cpu;
	}
	struct fine_cpu *q = per_cpu_ptr(&fine, cpu);
	uint64_t f = spin_lock_irq(&q->lock);
	c->wake_ns = end;
	int sooner = !c->fine_q.queued || end < c->fine_q.at;
	if (sooner) timeq_set(&q->q, &c->fine_q, end);
	sooner = sooner && q->q.first == &c->fine_q;
	spin_unlock_irq(&q->lock, f);
	if (sooner) arch_timer_reprogram();
}

/* The idle loop's wait. A fine wakeup due within hr_early_ns is waited for by
 * spinning, interrupts on, as Linux's poll idle state and a KVM guest's
 * haltpoll do: a halted CPU has to be woken first (in a guest, its host
 * thread rescheduled, a few hundred microseconds on a busy host), a spinning
 * one takes the interrupt at once. Further off, or none: halt as before. */
/* How far ahead: the latest an early interrupt itself has come lately (a
 * maximum that decays by 1/16 per interrupt; a mean missed the tail) + 50 us,
 * between 50 us and 1 ms. On hardware that stays near 50 us; a guest on a busy
 * host (its vCPU thread rescheduled) learned 400 us and more. */
#define EARLY_MIN 50000ULL
#define EARLY_MAX 1000000ULL
static uint64_t hr_early_ns = 300000ULL;     /* learned below */
static uint64_t hr_early_late = 250000ULL;   /* decaying maximum of that lateness */
static DEFINE_PER_CPU(uint64_t, hr_early_at);   /* this CPU's early interrupt, 0 = none set */

/* When this CPU's timer should go off for its earliest fine wakeup: ahead of
 * it, so an idle CPU is awake (spinning in sched_idle_wait) when it comes; the
 * early interrupt only sets the timer again for the end itself. A halted CPU
 * is otherwise woken late (in a guest, measured 260 us). */
uint64_t hrtimer_program_at(uint64_t now)
{
	uint64_t next = hrtimer_next(), *at = this_cpu_ptr(&hr_early_at);
	*at = 0;
	if (next == ~0ULL) return next;
	if (next <= now + hr_early_ns) return next;
	return *at = next - hr_early_ns;
}

/* From the timer interrupt: an early interrupt came this late; learn from it. */
static void hr_early_learn(uint64_t now)
{
	uint64_t *early = this_cpu_ptr(&hr_early_at), at = *early;
	if (!at || now < at) return;
	*early = 0;
	uint64_t late = now - at;
	if (late > EARLY_MAX) late = EARLY_MAX;
	hr_early_late -= hr_early_late / 16;
	if (late > hr_early_late) hr_early_late = late;
	uint64_t e = hr_early_late + EARLY_MIN;
	hr_early_ns = e > EARLY_MAX ? EARLY_MAX : e;
}

/* How long this CPU's idles last, a moving average: a deep state (C6) takes tens of
 * us to leave, which a wake every few us pays each time. Below IDLE_DEEP_MIN the
 * next idle is likely short too and stays shallow (HLT, C1), as Linux's menu
 * governor does. On bare metal a pipe and a loopback TCP round trip waking
 * the other CPU were 1.4x and 2x Linux with C6 on every idle. */
#define IDLE_DEEP_MIN 400000ULL     /* ns */
static DEFINE_PER_CPU(uint64_t, idle_avg_ns);

void sched_idle_wait(volatile int *flag, int deep)
{
	uint64_t next = hrtimer_on ? hrtimer_next() : ~0ULL;
	uint64_t now = mono_ns();
	if (next != ~0ULL) {
		if (next > now && next - now <= hr_early_ns) {
			while (!*flag && mono_ns() < next + 50000) cpu_relax();
			return;
		}
	}
	uint64_t *avg = this_cpu_ptr(&idle_avg_ns);
	/* a timer due sooner than the deep state pays for itself also stays shallow */
	int shallow = *avg < IDLE_DEEP_MIN || (next != ~0ULL && next > now && next - now < IDLE_DEEP_MIN);
	arch_idle_deep(flag, deep && !shallow);
	uint64_t took = mono_ns() - now;
	*avg = *avg - *avg / 8 + took / 8;
}

/* Sleep to a CLOCK_MONOTONIC instant (or a signal). With a one-shot timer the
 * CPU's timer is set for it; the tick deadline (rounded up, +1) stays as the
 * backstop, and is the only end without one. */
void task_sleep_until_ns(uint64_t end)
{
	uint64_t now = mono_ns();
	if (now >= end) return;
	uint64_t tick_ns = 1000000000ULL / TIMER_HZ;
	uint64_t backstop = kernel_ticks + (end - now + tick_ns - 1) / tick_ns + 1;
	if (!hrtimer_on) { task_sleep_until(backstop); return; }
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	c->wake_deadline      = backstop;
	c->sleeping_on_queue  = 1;
	c->state              = PROC_SLEEPING;
	sched_note_wake_deadline(backstop);
	sched_note_wake_ns(end);
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
	c->wake_ns = 0;
	c->wake_deadline = 0;
}

void task_sleep_flag_until_ns(volatile int *flag, uint64_t end)
{
	uint64_t now = mono_ns();
	if (end && now >= end) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	if (*flag || task_has_actionable_signal()) { spin_unlock_irq(&sched_lock, f); return; }
	if (end) {
		uint64_t tick_ns = 1000000000ULL / TIMER_HZ;
		uint64_t backstop = kernel_ticks + (end - now + tick_ns - 1) / tick_ns + 1;
		c->wake_deadline = backstop;
		sched_note_wake_deadline(backstop);
		if (hrtimer_on) sched_note_wake_ns(end);
	}
	c->sleeping_on_queue = 1;
	c->state = PROC_SLEEPING;
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
	c->wake_ns = 0;
	c->wake_deadline = 0;
}

/* Sleep to end (0: no end) unless one of sigs is pending or a signal is
 * actionable, decided under sched_lock. A caller that looked for its signals
 * and found none would otherwise go to sleep after a sender had already posted
 * one and found it running (its wake a no-op): sigtimedwait slept forever then
 * (test_pidfdinfo, about 1 in 100 on Casper). A sender sets the bit and wakes
 * under sched_lock, so it either comes before this look or finds the task
 * asleep. */
void task_sleep_unless_sigs_until_ns(uint64_t sigs, uint64_t end)
{
	uint64_t now = mono_ns();
	if (end && now >= end) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	if ((c->sig_pending & sigs) || task_has_actionable_signal()) { spin_unlock_irq(&sched_lock, f); return; }
	if (end) {
		uint64_t tick_ns = 1000000000ULL / TIMER_HZ;
		uint64_t backstop = kernel_ticks + (end - now + tick_ns - 1) / tick_ns + 1;
		c->wake_deadline = backstop;
		sched_note_wake_deadline(backstop);
		if (hrtimer_on) sched_note_wake_ns(end);
	}
	c->sleeping_on_queue = 1;
	c->state = PROC_SLEEPING;
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
	c->wake_ns = 0;
	c->wake_deadline = 0;
}

/* Sleep until tick `deadline` (or a signal). Woken by the deadline sweep in
 * sched_tick, not the per-tick blanket wake — no churn while sleeping. */
void task_sleep_until(uint64_t deadline) {
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *c = task_current();
	c->wake_deadline      = deadline;
	c->sleeping_on_queue  = 1;   /* deadline sweep / signal wakes us */
	c->state              = PROC_SLEEPING;
	sched_note_wake_deadline(deadline);
	spin_unlock_irq(&sched_lock, f);
	arch_yield();
	c->wake_deadline = 0;
}

/* task_exit -> kernel/proc.c */

/* task_wake for a caller that holds sched_lock */
void task_wake_locked(process_t *p)
{
	if (!p || p->state != PROC_SLEEPING) return;
	p->state = PROC_READY;
	p->sleeping_on_queue = 0;
	if (!p->on_cpu) runqueue_add(p);
	arch_get_cpu_ctx()->need_resched = 1;
}

void task_wake(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	task_wake_locked(p);
	spin_unlock_irq(&sched_lock, f);
}

/* cgroup OOM killer: SIGKILL the current task, the one whose charge just went
 * past memory.max (over_cg is not used to pick a victim). Lives here for direct access to proctab / runqueue under one sched_lock. The
 * kill is lock-free (set SIGKILL in sig_pending, inline-wake if sleeping) rather
 * than via task_signal — that avoids the lock-ordering and cross-CPU IPI paths
 * that deadlocked when invoked from the memory-charge path. Caller must hold no
 * other lock (this takes only sched_lock, never under vm fault_lock). */
void cgroup_oom_kill(void *over_cg)
{
	/* The task that just tried to grow past memory.max is, by construction, the
	 * one over the limit — kill it (Linux's behaviour for a memcg charge that
	 * can't be satisfied). SIGKILL is set directly in sig_pending rather than via
	 * task_signal: it's the current task, so it dies on the way out of this
	 * syscall, and we avoid the proctab walk / cross-CPU wake that deadlocked.
	 * over_cg is the cgroup whose memory.max refused: with memory.oom.group set
	 * from the task's cgroup up to it, the rest of that cgroup goes too. The
	 * callers hold no lock here, so that walk is safe where this one was not. */
	process_t *cur = task_current();
	cgroup_mem_event(over_cg, CG_MEV_OOM);   /* memory.events */
	if (!cur || cur->pid <= 1) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	cur->sig_pending |= SIG_BIT(SIGKILL);
	spin_unlock_irq(&sched_lock, f);
	cgroup_mem_event(cur->cgroup, CG_MEV_OOM_KILL);
	cgroup_oom_group_kill(cur->cgroup, over_cg);
}

void task_wake_no_resched(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (p && p->state == PROC_SLEEPING) {
		p->state = PROC_READY;
		p->sleeping_on_queue = 0;
		if (!p->on_cpu) runqueue_add(p);
	}
	spin_unlock_irq(&sched_lock, f);
}

/* signal delivery (task_signal, signal_dispatch, …) → kernel/signal.c */

arch_context_t *sched_get_current_ctx(void)
{
	return task_current()->ctx;
}

process_t *task_current(void)
{
	return arch_get_cpu_ctx()->current;
}

/* The first pid at or after i that a task has, -1 when none follows. How to go
 * over all tasks: for (int i = task_next(0); i >= 0; i = task_next(i + 1)).
 * Holding sched_lock the walk is exact; without it a task that comes or goes
 * meanwhile may be missed or gone when looked at, no other. */
int task_next(int i)
{
	int n = __atomic_load_n(&proc_cnt, __ATOMIC_ACQUIRE);
	const unsigned long *used = __atomic_load_n(&proctab_used, __ATOMIC_ACQUIRE);
	if (i < 0) i = 0;
	while (i < n) {
		unsigned long w = __atomic_load_n(&used[i / LONG_BITS], __ATOMIC_RELAXED) >> (i % LONG_BITS);
		if (w) {
			i += __builtin_ctzll(w);
			return i < n ? i : -1;
		}
		i += LONG_BITS - i % LONG_BITS;
	}
	return -1;
}
/* Linux nr_threads: every task that exists, threads and zombies not yet
 * reaped included, the idle tasks (pid 0) not. /proc/loadavg's total and
 * sysinfo's procs. */
int task_nr_threads(void)
{
	int n = 0;
	for (int i = task_next(1); i >= 0; i = task_next(i + 1)) n++;
	return n;
}
int task_last_pid(void) { return __atomic_load_n(&last_pid, __ATOMIC_RELAXED); }

process_t *task_each(process_t *prev, int *i)
{
	process_t *p = NULL;
	proc_put(prev);
	uint64_t f = spin_lock_irq(&sched_lock);
	int k = task_next(*i);
	if (k >= 0 && (p = proctab[k])) p->refcount++;
	spin_unlock_irq(&sched_lock, f);
	*i = k + 1;
	return p;
}

/* proctab[i] without locking — for callers already holding sched_lock (the
 * hung-task sweep walks every slot under one lock hold). */
process_t *task_peek_locked(int i)
{
	return (i < 0 || i >= proc_cnt) ? NULL : proctab[i];
}

/* live processes owned by ruid — RLIMIT_NPROC enforcement. Walks the global
 * list (sentinel = proctab[0]) under sched_lock; a process counts until it is
 * reaped (unlinked here), matching how Linux charges the limit. */
int proc_count_uid(uid_t uid)
{
	int n = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next)
		if (t->uid == uid) n++;
	spin_unlock_irq(&sched_lock, f);
	return n;
}

void rlimit_store_group(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	for_each_group_task(t, p->tgid) {
		if (t == p) continue;
		memcpy(t->rlim_cur, p->rlim_cur, sizeof t->rlim_cur);
		memcpy(t->rlim_max, p->rlim_max, sizeof t->rlim_max);
		t->rlim_set = p->rlim_set;
	}
	spin_unlock_irq(&sched_lock, f);
}

/* zombie reaping / wait helpers (proc_find_zombie/_or_sleep, proc_check_or_sleep, proc_reap) -> kernel/proc.c */

/* Process lifecycle + signal delivery — split out for readability,
 * compiled as part of this file. */
#include "proc.c"
#include "signal.c"
