/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/board.h>
#include <kernel/sync.h>
#include <kernel/irq.h>
#include <kernel/sched.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/kout.h>
#include <kernel/smp.h>
#include <kernel/percpu.h>
#include <kernel/time.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/lib/lockwait.h>
#include <kernel/watchdog.h>

/* Atomic read-modify-write for shared refcounts and flags under SMP. The
 * compiler's __atomic builtins emit each arch's own form: LOCK xadd/cmpxchg on
 * x86_64, an LL/SC loop on aarch64 (built -march=armv8-a -mno-outline-atomics,
 * so no LSE instruction a cortex-a72 lacks, and no libgcc helper call). An arch
 * whose CPU cannot do one width in hardware (64-bit on a 32-bit CPU) supplies
 * the __atomic_*_8 helper the compiler calls instead. Sequentially consistent,
 * as the hand-written loops were (acquire+release). */
uint32_t atomic_fetch_add32(volatile uint32_t *p, uint32_t v)
{
	return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

uint32_t atomic_sub_fetch32(volatile uint32_t *p, uint32_t v)
{
	return __atomic_sub_fetch(p, v, __ATOMIC_SEQ_CST);
}

uint64_t atomic_fetch_add64(volatile uint64_t *p, uint64_t v)
{
	return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

uint64_t atomic_sub_fetch64(volatile uint64_t *p, uint64_t v)
{
	return __atomic_sub_fetch(p, v, __ATOMIC_SEQ_CST);
}

/* Compare-and-swap: if *p == old, store new. Returns the value *p held before. */
uint32_t atomic_cmpxchg32(volatile uint32_t *p, uint32_t old, uint32_t nw)
{
	__atomic_compare_exchange_n(p, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return old;   /* on failure the builtin wrote the value it found */
}

uint64_t atomic_cmpxchg64(volatile uint64_t *p, uint64_t old, uint64_t nw)
{
	__atomic_compare_exchange_n(p, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return old;
}

/* Atomic bit-set / bit-clear on a 32-bit word (returns the previous value). */
uint32_t atomic_or32(volatile uint32_t *p, uint32_t v)
{
	return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

uint32_t atomic_and32(volatile uint32_t *p, uint32_t v)
{
	return __atomic_fetch_and(p, v, __ATOMIC_SEQ_CST);
}

/* Verify the atomic RMW produces correct results (a wrong builtin lowering or a
 * broken arch helper). Panics on mismatch so a broken build can
 * never boot. Concurrency itself is exercised by the SMP cow-race test, which
 * pounds the vm refcount through atomic_fetch_add32/sub32. */
void atomic_selftest(void)
{
	volatile uint64_t q = 0;
	if (atomic_fetch_add64(&q, 5) != 0 || q != 5) kpanic("atomic64 add");
	if (atomic_sub_fetch64(&q, 2) != 3 || q != 3) kpanic("atomic64 sub");

	volatile uint32_t v = 10;
	if (atomic_cmpxchg32(&v, 10, 20) != 10 || v != 20) kpanic("cmpxchg32 hit");
	if (atomic_cmpxchg32(&v, 10, 30) != 20 || v != 20) kpanic("cmpxchg32 miss");

	volatile uint64_t w = 0x1ULL << 40;
	if (atomic_cmpxchg64(&w, 0x1ULL << 40, 0x2ULL << 40) != (0x1ULL << 40) ||
	    w != (0x2ULL << 40)) kpanic("cmpxchg64");

	volatile uint32_t b = 0xF0;
	if (atomic_or32(&b, 0x0F) != 0xF0 || b != 0xFF) kpanic("or32");
	if (atomic_and32(&b, 0xF0) != 0xFF || b != 0xF0) kpanic("and32");

	atomic_t a = ATOMIC_INIT(5);
	if (atomic_read(&a) != 5) kpanic("atomic_t read");
	if (atomic_add_return(&a, 3) != 8 || atomic_read(&a) != 8) kpanic("atomic_t add");
	if (atomic_dec_and_test(&a)) kpanic("atomic_t dec_and_test early");
	atomic_set(&a, 1);
	if (!atomic_dec_and_test(&a)) kpanic("atomic_t dec_and_test");
	atomic64_t a64 = ATOMIC64_INIT(0);
	if (atomic64_inc_return(&a64) != 1) kpanic("atomic64_t inc");

	kprintf(KERN_DEBUG "atomic: selftest ok\n");
}

/* Owner tracking is unsafe until the per-CPU context pointer (tpidr_el1 / gs
 * base) is established in arch_cpu_init; enabled from main right after. */
volatile int spin_diag_on = 0;

/* Set by the arch at boot when a hypervisor runs this kernel. A line of tickets
 * hands the lock to one certain CPU, and a hypervisor may have stopped just that
 * one: all behind it spin until it runs again, and with more CPUs in the guests
 * than in the host that is most of the time. In a guest a waiter takes no ticket
 * ahead: whoever runs and sees the lock free takes it. The lock's fields and the
 * unlock are the same, so the two ways may meet on one lock. */
volatile int spin_no_line = 0;

/* Per-CPU lock bookkeeping, read by the wait verdict and the reports. A ticket
 * lock hands itself to one specific ticket, so "who is queued with which
 * ticket" is what tells a waiting lock's story: the holder (owner), the CPU
 * whose ticket is being served, or nobody at all (a ticket that will never
 * come). wait is written before the ticket is taken (wait_known is
 * LOCKWAIT_TAKING until the ticket is), and owner before wait is cleared, so a
 * CPU inside spin_lock is never invisible to the verdict. The held list is best
 * effort: an IRQ nesting into an update can blur it, the owner field stays
 * authoritative. */
#define SPIN_HELD_MAX 8
struct spin_cpu {
	spinlock_t *volatile wait;    /* lock this CPU is queued on, NULL if none */
	volatile uint32_t    wait_ticket;
	volatile int         wait_known;
	void *volatile       wait_pc;
	spinlock_t *volatile held[SPIN_HELD_MAX];
	void *volatile       held_pc[SPIN_HELD_MAX];
	volatile int         nheld;   /* may exceed SPIN_HELD_MAX; extras untracked */
	volatile int         irq_depth;   /* > 0: inside an interrupt handler */
	volatile uint64_t    wait_turn;   /* when this CPU last looked at how its wait goes */
	volatile uint64_t    off_told;    /* when a waiter last noted that no host CPU runs this one */
};
static DEFINE_PER_CPU(struct spin_cpu, spin_cpus);

/* What the holder leaves in owner: its CPU and its ticket. The unlock need not take
 * it back: with the next ticket served it says nothing any more. So a lock is let go
 * with one store, and there is no moment at which it is served and nobody's. A lock
 * of zeros is free. */
_Static_assert(MAX_CPUS < 0xFFFF, "a CPU's number has 16 bits in spinlock_t.owner");
static inline uint32_t spin_mark(int cpu, uint32_t ticket)
{
	return ((uint32_t)cpu + 1) << 16 | (ticket & 0xFFFF);
}

/* The CPU that holds l, -1 for none. */
static inline int spin_owner(const spinlock_t *l)
{
	uint32_t o = l->owner;
	return (o & 0xFFFF) == (l->head & 0xFFFF) ? (int)(o >> 16) - 1 : -1;
}

static inline int spin_swap(spinlock_t *l, uint64_t was, uint64_t now)
{
#if __SIZEOF_POINTER__ == 8
	return __atomic_compare_exchange_n(&l->word, &was, now, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
#else
	return atomic_cmpxchg64(&l->word, was, now) == was;
#endif
}

/* Taking and letting go of a lock keep what stands before and after them apart on
 * every machine as far as x86 does: code written there may count on it. */
static inline void spin_order(void)
{
#ifndef ARCH_STRONG_ORDER
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* The lock seen free is taken with the ticket that comes next, and has its owner in
 * the same exchange. With CPUs in line it is not free: they come first. head never
 * passes tail, so a tail that has not moved by the exchange was served all along. */
static inline int spin_take_free(spinlock_t *l, int self)
{
	union { struct { uint32_t tail, owner; }; uint64_t word; } was, now;
	was.word = l->word;
	if (__atomic_load_n(&l->head, __ATOMIC_ACQUIRE) != was.tail) return 0;
	now.tail = was.tail + 1; now.owner = spin_mark(self, was.tail);
	if (!spin_swap(l, was.word, now.word)) return 0;
	spin_order();
	return 1;
}

/* Interrupt context as the lock checks see it: the common IRQ dispatch
 * (irq_handle) and the timer tick bracket their handlers with these. */
void irq_ctx_enter(void)
{
	if (spin_diag_on) this_cpu_ptr(&spin_cpus)->irq_depth++;
}

void irq_ctx_exit(void)
{
	if (!spin_diag_on) return;
	struct spin_cpu *sc = this_cpu_ptr(&spin_cpus);
	if (sc->irq_depth > 0) sc->irq_depth--;
}

int in_irq_ctx(void)
{
	return spin_diag_on && this_cpu_ptr(&spin_cpus)->irq_depth > 0;
}
EXPORT(in_irq_ctx);

/* Lock notes: discipline violations and long waits. kprintf may take the very
 * lock involved, so they are recorded here with the faulty call's address and
 * printed from the cpu0 tick (spin_report_bad_unlocks), or by a deadlock report.
 * A ring: the newest SPIN_EV_MAX survive a burst, a skipped count says so. */
enum { SPIN_EV_BAD_UNLOCK, SPIN_EV_IRQS_ON_HELD, SPIN_EV_IRQ_UNSAFE,
       SPIN_EV_LONG_WAIT, SPIN_EV_HOLDER_OFF, SPIN_EV_WAIT_END };
#define SPIN_EV_MAX 16
static struct spin_ev {
	volatile uint32_t seq;    /* index + 1 once the fields are written */
	spinlock_t *lock;
	void *pc, *pc2;
	int kind, cpu, other;
	uint64_t ms;
} spin_ev[SPIN_EV_MAX];
static volatile uint32_t spin_ev_n, spin_ev_shown;
volatile uint32_t spin_bad_unlocks;   /* discipline violations, total, for tests and the log */

static void spin_ev_add(int kind, spinlock_t *l, void *pc, void *pc2, int other, uint64_t ms)
{
	uint32_t i = atomic_fetch_add32(&spin_ev_n, 1);
	struct spin_ev *e = &spin_ev[i % SPIN_EV_MAX];
	if (kind <= SPIN_EV_IRQ_UNSAFE) atomic_fetch_add32(&spin_bad_unlocks, 1);
	e->seq = 0;
	e->lock = l; e->pc = pc; e->pc2 = pc2; e->kind = kind; e->other = other; e->ms = ms;
	e->cpu = spin_diag_on ? (int)arch_get_cpu_ctx()->cpu_id : -1;
	smp_wmb();
	e->seq = i + 1;
}

/* Under a hypervisor the vCPU holding (or next in line for) the lock can be off
 * the host CPU for a long time, so time alone proves nothing: after
 * SPIN_STUCK_NS without the lock moving the wait-for graph is asked
 * (kernel/lib/lockwait.c). A cycle or a lost ticket, seen twice, is a deadlock
 * and panics; a holder that waits on no lock is only noted. SPIN_GIVEUP_NS is
 * the backstop for a holder that never comes back: a panic, unless this is a
 * guest and the hypervisor is not running that CPU (cpu_off_host). */
#define SPIN_STUCK_NS   10000000000ULL
#define SPIN_GIVEUP_NS  60000000000ULL
#define SPIN_STUCK_MAX  (1ULL << 36)   /* backstop if the clock does not move */

static void spin_print_pc(const char *pre, void *pc)
{
	uint64_t off = 0;
	const char *s = pc ? ksym_lookup((uint64_t)pc, &off) : NULL;
	if (s) kprintf("%s%s+0x%lx", pre, s, (unsigned long)off);
	else   kprintf("%s%p", pre, pc);
}

static void spin_print_ev(const struct spin_ev *e)
{
	switch (e->kind) {
	case SPIN_EV_IRQS_ON_HELD:
		kprintf(KERN_ERR "smp: cpu%d unlocked IRQs while holding a spinlock (%p)",
		        e->cpu, (void *)e->lock);
		spin_print_pc(" at ", e->pc);
		break;
	case SPIN_EV_IRQ_UNSAFE:
		kprintf(KERN_ERR "smp: cpu%d took lock %p %s", e->cpu, (void *)e->lock,
		        e->other ? "in an interrupt" : "with IRQs on");
		spin_print_pc(" at ", e->pc);
		kprintf(", and it is taken %s", e->other ? "with IRQs on" : "in an interrupt");
		spin_print_pc(" at ", e->pc2);
		kprintf(": an interrupt on the holder's cpu waits for it forever");
		break;
	case SPIN_EV_LONG_WAIT:
		kprintf(KERN_ERR "smp: cpu%d waiting %lu ms for lock %p", e->cpu,
		        (unsigned long)e->ms, (void *)e->lock);
		spin_print_pc(" at ", e->pc);
		kprintf("; cpu%d has it", e->other);
		spin_print_pc(" (taken at ", e->pc2);
		kprintf(") and waits on no lock: a long hold, or a vCPU off the host cpu");
		break;
	case SPIN_EV_HOLDER_OFF:
		kprintf(KERN_WARN "smp: cpu%d waited %lu ms for lock %p", e->cpu,
		        (unsigned long)e->ms, (void *)e->lock);
		spin_print_pc(" at ", e->pc);
		kprintf("; the hypervisor is not running cpu%d", e->other);
		spin_print_pc(", which took it at ", e->pc2);
		kprintf(": waiting on, no panic");
		break;
	case SPIN_EV_WAIT_END:
		kprintf(KERN_ERR "smp: cpu%d got lock %p after %lu ms", e->cpu,
		        (void *)e->lock, (unsigned long)e->ms);
		spin_print_pc(" at ", e->pc);
		break;
	default:
		kprintf(KERN_ERR "smp: cpu%d unlocked %p held by cpu%d",
		        e->cpu, (void *)e->lock, e->other);
		spin_print_pc(" at ", e->pc);
	}
	kprintf("\n");
}

/* Print the notes from index from on; returns where it stopped (a note still
 * being written ends the run, the next call picks it up). */
static uint32_t spin_print_evs(uint32_t from)
{
	uint32_t n = spin_ev_n;
	if (n - from > SPIN_EV_MAX) {
		kprintf(KERN_ERR "smp: %u lock notes overwritten before they were shown\n",
		        n - from - SPIN_EV_MAX);
		from = n - SPIN_EV_MAX;
	}
	for (; from != n; from++) {
		const struct spin_ev *e = &spin_ev[from % SPIN_EV_MAX];
		if (e->seq != from + 1) break;
		spin_print_ev(e);
	}
	return from;
}

/* What this CPU holds and where each was taken: for a report about the holder. */
void spin_dump_held(void)
{
	if (!spin_diag_on) return;
	int c = arch_get_cpu_ctx()->cpu_id;
	struct spin_cpu *sc = this_cpu_ptr(&spin_cpus);
	for (int i = 0; i < sc->nheld && i < SPIN_HELD_MAX; i++) {
		kprintf(KERN_ERR "  cpu%d holds %p", c, (void *)sc->held[i]);
		spin_print_pc(" taken at ", sc->held_pc[i]);
		kprintf("\n");
	}
}

int spin_held_count(void)
{
	if (!spin_diag_on) return 0;
	return this_cpu_ptr(&spin_cpus)->nheld;
}

/* Record a lock-discipline violation found outside spin_unlock: IRQs enabled
 * while holding a lock. */
void spin_note_violation(void *lock, void *pc)
{
	spin_ev_add(SPIN_EV_IRQS_ON_HELD, lock, pc, NULL, -1, 0);
}

/* Called from the cpu0 tick (IRQ context, no lock held). */
void spin_report_bad_unlocks(void)
{
	uint32_t shown = spin_ev_shown;
	if (shown == spin_ev_n) return;
	spin_ev_shown = spin_print_evs(shown);
}

/* Where cpu took l, from its held list; NULL when not recorded. */
static void *spin_taken_at(int cpu, spinlock_t *l)
{
	if (!percpu_present(cpu)) return NULL;
	struct spin_cpu *sc = per_cpu_ptr(&spin_cpus, cpu);
	int nh = sc->nheld < SPIN_HELD_MAX ? sc->nheld : SPIN_HELD_MAX;
	for (int i = 0; i < nh; i++)
		if (sc->held[i] == l) return sc->held_pc[i];
	return NULL;
}

static int spin_ncpus(void)
{
	int n = smp_ncpus;
	return n < 1 ? 1 : n > MAX_CPUS ? MAX_CPUS : n;
}

static int lw_owner(const void *l) { return spin_owner(l); }
static uint32_t lw_head(const void *l) { return ((const spinlock_t *)l)->head; }
static uint32_t lw_tail(const void *l) { return ((const spinlock_t *)l)->tail; }
static void lw_cpu(int c, struct lockwait_cpu *out)
{
	struct spin_cpu *sc = per_cpu_ptr(&spin_cpus, c);
	out->wait = sc->wait;
	out->ticket = sc->wait_ticket;
	out->ticket_known = sc->wait_known;
}

static enum lockwait_verdict spin_judge(spinlock_t *l, int self, int *who)
{
	struct lockwait_ops ops = { lw_owner, lw_head, lw_tail, lw_cpu, spin_ncpus() };
	return lockwait_judge(l, self, &ops, who);
}

int spin_waits(int cpu)
{
	const struct spin_cpu *sc = per_cpu_ptr(&spin_cpus, cpu);
	uint64_t t = sc->wait_turn;
	return sc->wait && t && (int64_t)(mono_ns() - t) < 5000000000LL;   /* signed: its clock may be a little ahead */
}

/* Everything the panic needs, from one look at the lock: the verdict was
 * reached on these values, and the line that names the cause must agree. One
 * CPU tells it, however many wait for the lock and come here at the same moment. */
static void __attribute__((noreturn))
spin_deadlock(spinlock_t *l, uint32_t my, int self, void *pc, uint64_t ms,
              enum lockwait_verdict v, int who)
{
	static volatile uint32_t teller;   /* its id + 1 */
	uint32_t by = atomic_cmpxchg32(&teller, 0, (uint32_t)self + 1);
	if (by == (uint32_t)self + 1)   /* the telling itself waits for a lock; the panic screen needs none */
		kpanic("spinlock deadlock");
	while (by) { kpanic_stop_check(); nmi_watchdog_touch(); cpu_relax(); }
	uint32_t head = l->head, tail = l->tail;
	int owner = spin_owner(l);
	kprintf(KERN_ERR "smp: cpu%d stuck %lu ms on lock %p (serving=%u next=%u mine=%u) "
	        "held by cpu%d\n", self, (unsigned long)ms, (void *)l, head, tail, my, owner);
	spin_print_pc("  waiter at ", pc);
	kprintf(" (last mark %s)\n", arch_get_cpu_ctx()->wd_where ?
	        (const char *)arch_get_cpu_ctx()->wd_where : "?");
	for (int c = 0; c < spin_ncpus(); c++) {
		struct spin_cpu *sc = per_cpu_ptr(&spin_cpus, c);
		if (sc->wait) {
			kprintf(KERN_ERR "  cpu%d waits %p ticket %u%s", c, (void *)sc->wait,
			        sc->wait_ticket, sc->wait_known == LOCKWAIT_TICKET ? "" :
			        sc->wait_known ? " or later" : " (being taken)");
			spin_print_pc(" from ", sc->wait_pc);
			kprintf("\n");
		}
		int nh = sc->nheld < SPIN_HELD_MAX ? sc->nheld : SPIN_HELD_MAX;
		for (int i = 0; i < nh; i++) {
			kprintf(KERN_ERR "  cpu%d holds %p", c, (void *)sc->held[i]);
			spin_print_pc(" from ", sc->held_pc[i]);
			kprintf("\n");
		}
	}
	if (v == LOCKWAIT_CYCLE)
		kprintf(KERN_ERR "  the holders wait on each other: deadlock\n");
	else if (v == LOCKWAIT_LOST)
		kprintf(KERN_ERR "  ticket %u is no cpu's and no cpu owns the lock: "
		        "lost by an unlock without a lock\n", head);
	else {
		kprintf(KERN_ERR "  cpu%d has it and waits on no lock, but in %lu s it never "
		        "let go\n", who, (unsigned long)(ms / 1000));
		if (who >= 0) arch_cpu_probe(who);   /* where it runs */
	}
	spin_print_evs(spin_ev_n - (spin_ev_n < SPIN_EV_MAX ? spin_ev_n : SPIN_EV_MAX));
	kpanic(v == LOCKWAIT_BUSY ? "spinlock held too long" : "spinlock deadlock");
}

/* IRQ safety of a lock, learnt from use: a lock taken in an interrupt must
 * never be taken with IRQs on, or the interrupt can land on its holder's CPU
 * and spin on it forever. The first use of each kind is kept with its call
 * site; the call that completes the pair is reported, once per lock. The site
 * table is keyed by address and probed a few slots; when full, a site prints
 * as 0. */
#define SPIN_USE_IRQ      1u
#define SPIN_USE_IRQS_ON  2u
#define SPIN_USE_REPORTED 4u
#define SPIN_SITE_SLOTS   512
static struct { spinlock_t *volatile lock; void *volatile pc[2]; } spin_site[SPIN_SITE_SLOTS];

static int spin_site_slot(spinlock_t *l)
{
	uint64_t h = ((uint64_t)(uintptr_t)l >> 3) * 0x9E3779B97F4A7C15ULL;
	for (int k = 0; k < 8; k++) {
		int s = (int)((h >> 55) + k) % SPIN_SITE_SLOTS;
		spinlock_t *cur = spin_site[s].lock;
		if (cur == l) return s;
		if (!cur && __atomic_compare_exchange_n(&spin_site[s].lock, &cur, l, 0,
		                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return s;
		if (spin_site[s].lock == l) return s;
	}
	return -1;
}

static void spin_note_use(spinlock_t *l, struct spin_cpu *sc, void *pc, int irqs_on)
{
	uint32_t kind = sc->irq_depth > 0 ? SPIN_USE_IRQ : irqs_on ? SPIN_USE_IRQS_ON : 0;
	if (!kind || (l->use & kind)) return;
	int s = spin_site_slot(l);
	if (s >= 0) spin_site[s].pc[kind == SPIN_USE_IRQ ? 0 : 1] = pc;
	uint32_t old = atomic_or32(&l->use, kind);
	uint32_t other = kind == SPIN_USE_IRQ ? SPIN_USE_IRQS_ON : SPIN_USE_IRQ;
	if (!(old & other) || (atomic_or32(&l->use, SPIN_USE_REPORTED) & SPIN_USE_REPORTED))
		return;
	void *opc = s >= 0 ? spin_site[s].pc[kind == SPIN_USE_IRQ ? 1 : 0] : NULL;
	spin_ev_add(SPIN_EV_IRQ_UNSAFE, l, pc, opc, kind == SPIN_USE_IRQ, 0);
}

/* One wait for a lock, watched: what it last saw move, and when. */
struct spin_watch {
	uint64_t spins, t0, noted;
	uint64_t excused;   /* of the wait, how much its holder is not blamed for */
	uint32_t seen;
	int confirm;
};

/* Noted once a minute for each such CPU, however many wait for it. */
static void spin_note_off(spinlock_t *l, void *pc, int who, uint64_t ms)
{
	volatile uint64_t *told = &per_cpu_ptr(&spin_cpus, who)->off_told;
	uint64_t now = mono_ns(), last = *told;
	if (last && now - last < SPIN_GIVEUP_NS) return;
	if (atomic_cmpxchg64(told, last, now) != last) return;
	spin_ev_add(SPIN_EV_HOLDER_OFF, l, pc, spin_taken_at(who, l), who, ms);
}

/* One turn of a wait for ticket my of l: time passes, and a lock that has not
 * moved for long is judged. */
static void spin_wait_turn(struct spin_watch *w, spinlock_t *l, uint32_t my, int self, void *pc)
{
	if (spin_owner(l) == self)
		kpanic("recursive spinlock (self-deadlock)");
	/* pause/yield: lets the host's pause-loop exit hand our time to the
	 * vCPU we are waiting for, and spares the sibling hyperthread. */
#ifndef SPIN_NO_RELAX
	cpu_relax();
#endif
	if ((++w->spins & 0xFFFF) != 0) return;
	/* With IRQs off no tick comes here, however well this CPU is: the one that is
	 * stuck, or that its host does not run, is the lock's holder. */
	nmi_watchdog_touch();
	uint64_t now = mono_ns();
	uint32_t h = l->head;
	this_cpu_ptr(&spin_cpus)->wait_turn = now;
	if (!w->t0 || h != w->seen) {   /* it moves */
		w->t0 = now; w->seen = h; w->spins = 0; w->confirm = 0; w->excused = 0;
		return;
	}
	uint64_t waited = now - w->t0;
	if (waited < SPIN_STUCK_NS && w->spins < SPIN_STUCK_MAX) return;
	int who;
	enum lockwait_verdict v = spin_judge(l, self, &who);
	uint64_t ms = waited / 1000000ULL;
	if (v != LOCKWAIT_BUSY && w->confirm++)       /* the same verdict a second time */
		spin_deadlock(l, my, self, pc, ms, v, who);
	if (v != LOCKWAIT_BUSY) return;
	w->confirm = 0;
	if (waited - w->excused >= SPIN_GIVEUP_NS || w->spins >= 4 * SPIN_STUCK_MAX) {
		int off = waited >= SPIN_GIVEUP_NS && cpu_off_host(who);
		if (!off && l->head == h) spin_deadlock(l, my, self, pc, ms, v, who);
		w->excused = mono_ns() - w->t0; w->spins = 0;
		if (off) spin_note_off(l, pc, who, ms);
		return;
	}
	if (!w->noted) {
		w->noted = now;
		spin_ev_add(SPIN_EV_LONG_WAIT, l, pc, spin_taken_at(who, l), who, ms);
	}
}

static void spin_wait_over(const struct spin_watch *w, spinlock_t *l, void *pc)
{
	if (w->noted)
		spin_ev_add(SPIN_EV_WAIT_END, l, pc, NULL, -1, (mono_ns() - w->t0) / 1000000ULL);
}

/* The wait in line, with ticket my until it is served. */
static void spin_wait_line(spinlock_t *l, uint32_t my, int self, void *pc)
{
	struct spin_watch w = { .seen = l->head };
	while (l->head != my)
		spin_wait_turn(&w, l, my, self, pc);
	spin_wait_over(&w, l, pc);
}

/* The wait without a line (spin_no_line). What this CPU shows meanwhile is the
 * ticket that came next when it last looked, for the reports: it has none. */
static void spin_wait_free(spinlock_t *l, struct spin_cpu *sc, int self, void *pc)
{
	struct spin_watch w = { .seen = l->head };
	for (;;) {
		uint32_t my = l->tail;
		if (l->head == my) {
			if (spin_take_free(l, self)) break;
			continue;
		}
		sc->wait_ticket = my; sc->wait_known = LOCKWAIT_NO_TICKET;
		spin_wait_turn(&w, l, my, self, pc);
	}
	spin_wait_over(&w, l, pc);
}

volatile int spin_alone;

static void spin_lock_at(spinlock_t *l, void *pc, int irqs_on)
{
	if (spin_alone) return;
	if (!spin_diag_on) {
		/* Fast path must not touch arch_get_cpu_ctx(): locks are taken very early
		 * in boot before the per-CPU area (x86 GS-base) is set up, and a deref
		 * there triple-faults. owner is only needed for the diag path below. */
		uint32_t my = atomic_fetch_add32(&l->tail, 1);   /* take a ticket */
		while (l->head != my)
			cpu_relax();
		return;
	}
	int self = (int)arch_get_cpu_ctx()->cpu_id;
	struct spin_cpu *sc = this_cpu_ptr(&spin_cpus);
	if (spin_take_free(l, self)) goto held;   /* nearly always: nobody has it */
	/* With a ticket: whatever runs on this CPU before our turn and takes the same lock
	 * lines up behind our own ticket, and our ticket is then served to a CPU
	 * that is not looking. Catch it here, not seconds later. */
	spinlock_t *ow = sc->wait; uint32_t ot = sc->wait_ticket; void *op = sc->wait_pc;
	int ok = sc->wait_known;
	int line = !spin_no_line;
	if (ow == l && ok == LOCKWAIT_TICKET)   /* our own earlier ticket comes first, and we spin here */
		spin_deadlock(l, l->tail, self, pc, 0, LOCKWAIT_CYCLE, self);
	sc->wait_known = LOCKWAIT_TAKING; sc->wait_pc = pc; sc->wait = l;
	/* taking the lock is a full barrier either way: wait is visible before it */
	if (line) {
		uint32_t my = atomic_fetch_add32(&l->tail, 1);   /* take a ticket */
		sc->wait_ticket = my; sc->wait_known = LOCKWAIT_TICKET;
		if (l->head != my) spin_wait_line(l, my, self, pc);
		l->owner = spin_mark(self, my);   /* owner first: never invisible to a verdict */
	} else {
		sc->wait_ticket = l->tail; sc->wait_known = LOCKWAIT_NO_TICKET;
		spin_wait_free(l, sc, self, pc);
	}
	__atomic_thread_fence(__ATOMIC_RELEASE);
	sc->wait = ow; sc->wait_ticket = ot; sc->wait_pc = op; sc->wait_known = ok;
held:;
	int n = sc->nheld++;
	if (n >= 0 && n < SPIN_HELD_MAX) { sc->held[n] = l; sc->held_pc[n] = pc; }
	spin_note_use(l, sc, pc, irqs_on);
}

void spin_lock(spinlock_t *l)
{
	spin_lock_at(l, __builtin_return_address(0), spin_diag_on && irq_enabled());
}

void spin_unlock(spinlock_t *l)
{
	if (spin_alone) return;   /* taken without a ticket, or never to be released */
	/* Only the holder moves head: a store with release ordering hands over, no
	 * locked instruction. The critical section is visible before it. */
	uint32_t next = l->head + 1;
	if (!spin_diag_on) {
		l->owner = 0;
		__atomic_store_n(&l->head, next, __ATOMIC_RELEASE);
		return;
	}
	int self = (int)arch_get_cpu_ctx()->cpu_id;
	struct spin_cpu *sc = this_cpu_ptr(&spin_cpus);
	int nh = sc->nheld;
	if (l->owner != spin_mark(self, next - 1)) {
		/* the unlock that breaks the lock is named here, at its call */
		spin_ev_add(SPIN_EV_BAD_UNLOCK, l, __builtin_return_address(0), NULL, spin_owner(l), 0);
	} else if (nh > 0 && nh <= SPIN_HELD_MAX && sc->held[nh - 1] == l) {
		sc->nheld = nh - 1;   /* the one taken last, nearly always */
	} else {
		if (nh > SPIN_HELD_MAX) nh = SPIN_HELD_MAX;
		for (int i = nh - 1; i >= 0; i--)
			if (sc->held[i] == l) {
				for (int j = i; j < nh - 1; j++) {
					sc->held[j] = sc->held[j + 1]; sc->held_pc[j] = sc->held_pc[j + 1];
				}
				break;
			}
		if (sc->nheld > 0) sc->nheld--;
	}
	__atomic_store_n(&l->head, next, __ATOMIC_RELEASE);
	spin_order();
}

uint64_t spin_lock_irq(spinlock_t *l)
{
	uint64_t flags = irq_save();
	spin_lock_at(l, __builtin_return_address(0), 0);
	return flags;
}
EXPORT(spin_lock_irq);

int spin_trylock_irq(spinlock_t *l, uint64_t *flags)
{
	uint64_t f = irq_save();
	if (spin_alone) { *flags = f; return 1; }
	struct spin_cpu *sc = spin_diag_on ? this_cpu_ptr(&spin_cpus) : NULL;
	int got;
	if (sc) {
		got = spin_take_free(l, (int)arch_get_cpu_ctx()->cpu_id);
	} else {   /* too early for a CPU of its own (spin_lock_at) */
		uint32_t t = l->tail;
		got = l->head == t && __sync_bool_compare_and_swap(&l->tail, t, t + 1);
	}
	if (!got) {
		irq_restore(f);
		return 0;
	}
	if (sc) {
		int n = sc->nheld++;
		if (n >= 0 && n < SPIN_HELD_MAX) { sc->held[n] = l; sc->held_pc[n] = __builtin_return_address(0); }
		spin_note_use(l, sc, __builtin_return_address(0), 0);
	}
	*flags = f;
	return 1;
}

void spin_unlock_irq(spinlock_t *l, uint64_t flags)
{
	spin_unlock(l);
	if (l == &sched_lock && arch_get_cpu_ctx()->resched_due) smp_ipi_resched_flush();
	irq_restore(flags);
}
EXPORT(spin_unlock_irq);

/* The lock checks fire at the faulty call (boot self-test, before the other
 * CPUs start): an unlock by a CPU that is not the owner, and a lock taken both
 * in an interrupt and with IRQs on, each leave a note naming this function.
 * The notes and counters are rolled back after, so the log stays clean. */
void spin_selftest(void)
{
	static spinlock_t t = SPINLOCK_INIT;
	uint32_t n0 = spin_ev_n, bad0 = spin_bad_unlocks, shown0 = spin_ev_shown;
	int ok = 1;

	/* an unlock of a lock another CPU holds (never taken here, so this CPU's
	 * held list is untouched); the lock's counters are put back after */
	t.owner = spin_mark((int)arch_get_cpu_ctx()->cpu_id + 1, 0);
	spin_unlock(&t);
	t.head = t.tail = t.owner = 0;
	struct spin_ev *e = &spin_ev[n0 % SPIN_EV_MAX];
	if (spin_ev_n != n0 + 1 || e->kind != SPIN_EV_BAD_UNLOCK || e->lock != &t) ok = 0;

	irq_ctx_enter();
	uint64_t f = spin_lock_irq(&t);  /* in an interrupt: fine on its own */
	spin_unlock_irq(&t, f);
	irq_ctx_exit();
	if (spin_ev_n != n0 + 1) ok = 0;
	f = irq_save();
	spin_lock_at(&t, (void *)spin_selftest, 1);   /* and with IRQs on: the pair */
	spin_unlock(&t);
	irq_restore(f);
	e = &spin_ev[(n0 + 1) % SPIN_EV_MAX];
	if (spin_ev_n != n0 + 2 || e->kind != SPIN_EV_IRQ_UNSAFE || e->lock != &t ||
	    e->pc != (void *)spin_selftest || e->other != 0)
		ok = 0;

	/* the two ways to take it leave the same lock behind, one after the other */
	int line0 = spin_no_line;
	for (int i = 0; i < 4; i++) {
		uint32_t at = t.head;
		spin_no_line = i & 1;
		f = spin_lock_irq(&t);
		if (t.head != at || t.tail != at + 1 || spin_owner(&t) != (int)arch_get_cpu_ctx()->cpu_id) ok = 0;
		uint64_t g;
		if (spin_trylock_irq(&t, &g)) ok = 0;
		spin_unlock_irq(&t, f);
		if (t.head != at + 1 || t.tail != at + 1 || spin_owner(&t) != -1) ok = 0;
	}
	spin_no_line = line0;

	spin_ev_n = n0; spin_ev_shown = shown0; spin_bad_unlocks = bad0;
	if (!ok) kpanic("spinlock checks selftest");
	kprintf(KERN_DEBUG "spin: selftest ok\n");
}

/* A code address as "name+0xoff" when the kernel's symbols cover it, else hex:
 * a long wait names where it waited and where the lock was taken without the
 * build's ELF at hand (Nitro 11-24 needed the image's kernel dug out to read
 * one such line: ext2_flushd waiting on ext2_sync_all). The table has text
 * symbols only, so the lock itself stays an address. */
static const char *sym_or_hex(const void *p, char *buf, size_t n)
{
	uint64_t off;
	const char *s = ksym_lookup((uint64_t)(uintptr_t)p, &off);
	kout_t o;
	kout_init(&o, buf, n);
	if (s && off < 0x10000) { kout_s(&o, s); kout_s(&o, "+"); kout_x(&o, off); }
	else kout_x(&o, (uint64_t)(uintptr_t)p);
	return buf;
}

/* A free mutex is taken in one exchange and let go with one store: those who wait only
 * look at it and never keep its holder from letting go. owner is for the reports. */
static inline int mutex_take(mutex_t *m, void *pc)
{
	if (m->locked || __atomic_exchange_n(&m->locked, 1, __ATOMIC_SEQ_CST)) return 0;
	spin_order();
	m->owner = task_current();
	m->owner_at = pc;
	return 1;
}

/* Before a wait gives up the CPU it looks at the lock for a while: most holders are
 * running on another CPU and let go within microseconds, and a yield takes the
 * scheduler's lock and may send an interrupt, more work than what is waited for. With
 * eight threads in mmap and munmap the CPUs did little else. Every few rounds it
 * yields all the same: the holder may be waiting for this CPU. */
#define MUTEX_LOOKS 400
static void mutex_wait_turn(const mutex_t *m, int round)
{
	if (smp_ncpus > 1 && (round & 7) != 7)
		for (int i = 0; i < MUTEX_LOOKS; i++) {
			if (!m->locked) return;
			cpu_relax();
		}
	yield();   /* an unlock wakes nobody, so a sleep here could last for good */
}

void mutex_lock(mutex_t *m)
{
	uint64_t since = 0;
	int told = 0, round = 0;
	while (1) {
		if (mutex_take(m, __builtin_return_address(0))) return;
		process_t *o = m->owner;
		void *at = m->owner_at;
		if (!since) since = kernel_ticks;
		else if (!told && kernel_ticks - since > 5 * TIMER_HZ) {
			told = 1;           /* a lock held this long is a bug: name its holder */
			char sw[64], sa[64];
			process_t *me = task_current();
			kprintf(KERN_ERR "mutex: %p waited 5 s by pid %d (%s) at %s; held by pid %d (%s) state %d, taken at %s\n",
			        m, me ? (int)me->pid : -1, me ? me->name : "?",
			        sym_or_hex(__builtin_return_address(0), sw, sizeof sw),
			        o ? (int)o->pid : -1, o ? o->name : "?", o ? (int)o->state : -1,
			        sym_or_hex(at, sa, sizeof sa));
		}
		mutex_wait_turn(m, round++);
	}
}
EXPORT(mutex_lock);
EXPORT(mutex_lock_killable);

int mutex_lock_killable(mutex_t *m)
{
	uint64_t since = 0;
	int told = 0, round = 0;
	while (1) {
		if (mutex_take(m, __builtin_return_address(0))) return 0;
		process_t *o = m->owner;
		process_t *me = task_current();
		if (me && me->pid && fatal_signal_pending(me)) return -EINTR;
		if (!since) since = kernel_ticks;
		else if (!told && kernel_ticks - since > 5 * TIMER_HZ) {
			told = 1;
			kprintf(KERN_ERR "mutex: %p waited 5 s (killable) by pid %d (%s); held by pid %d (%s)\n",
			        (void *)m, me ? (int)me->pid : -1, me ? me->name : "?",
			        o ? (int)o->pid : -1, o ? o->name : "?");
		}
		mutex_wait_turn(m, round++);
	}
}

int mutex_trylock(mutex_t *m) { return mutex_take(m, __builtin_return_address(0)); }

void mutex_unlock(mutex_t *m)
{
	m->owner = 0;
	__atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE);
	spin_order();
}
EXPORT(mutex_unlock);
