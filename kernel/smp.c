/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/kstat.h>
#include <kernel/smp.h>
#include <kernel/percpu.h>
#include <kernel/cpumask.h>
#include <kernel/hal.h>
#include <kernel/tick.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/irq.h>
#include <kernel/sync.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/config.h>
#include <kernel/fdt.h>
#include <kernel/cmdline.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <asm/mmu.h>
#include <asm/cpu.h>

int smp_ncpus = 1;
EXPORT(smp_ncpus);
cpu_context_t *all_cpus[MAX_CPUS];

/*
 * Per-CPU bring-up state. all_cpus[] and ap_boot_sync[] stay statically sized by
 * MAX_CPUS; the bulky per-CPU memory below is allocated in smp_init() sized to
 * the detected CPU count, so a 4-core box doesn't carry MAX_CPUS worth of kernel
 * stacks. Non-static so arch code can reference them.
 */
cpu_context_t  *ap_cpu_ctxs;       /* contiguous (small per element) */
uint8_t       **ap_kstacks;        /* per-CPU: each a physically-contiguous stack */
uint8_t       **ap_irq_stacks;     /* (kernel stacks must be phys-contiguous for the */
process_t      **ap_idle_procs;    /*  pre-MMU AP entry — so no single big array cap) */

/*
 * Separate initial trap-frames for secondary idle processes — kept off the
 * kstack so arch_context_init() doesn't clobber the live call-frames that
 * secondary_cpu_main() uses on ap_kstacks.
 */
static arch_context_t *ap_idle_init_ctxs;

/* Allocate `n` zeroed, page-rounded bytes from the buddy; returns a direct-map
 * virtual pointer (VIRT_TO_PHYS works on it for the trampoline's sp_phys). */
static void *percpu_alloc(uint64_t n)
{
	uint64_t pages = (n + PAGE_SIZE - 1) / PAGE_SIZE;
	int order = 0;
	while (((uint64_t)1 << order) < pages) order++;
	void *p = buddy_alloc(order);
	if (!p) return NULL;
	void *v = (void *)PHYS_TO_VIRT((uint64_t)p);
	memset(v, 0, pages * PAGE_SIZE);
	return v;
}

/*
 * AP trampoline sync block — in .bss.boot (NOLOAD, zeroed by boot.S) so VMA ==
 * physical address and it's reachable from pre-MMU trampoline code, without
 * bloating the binary by MAX_CPUS*sizeof zeros the way .data.boot would.
 */
__attribute__((section(".bss.boot")))
volatile struct ap_boot_sync {
	uint64_t ttbr0_phys;    /* offset  0 — page-table root 0 (aarch64 TTBR0), when the arch wants it */
	uint64_t ttbr1_phys;    /* offset  8 — page-table root 1 (aarch64 TTBR1) */
	uint64_t sp_phys;       /* offset 16 — physical kstack top */
	int32_t  cpu_id;        /* offset 24 */
	volatile int32_t ready; /* offset 28 — AP signals when C init done */
	volatile int32_t go;    /* offset 32 — BSP releases AP (AP_GO_RUN) or turns it away (AP_GO_ABORT) */
	volatile int32_t token; /* offset 36 — start token, see AP_TOK_* (40 bytes total) */
} ap_boot_sync[MAX_CPUS];

/*
 * AP start token. The boot CPU offers one token per AP before it sends the start
 * signal; the AP takes it with one compare-and-swap before it runs any kernel code
 * that touches shared state. When the boot CPU stops waiting it revokes the token
 * with the same compare-and-swap, so exactly one of the two wins: either the AP
 * took it (the boot CPU waits for it to finish) or the boot CPU revoked it (the AP
 * arrives late, sees the revoked token and parks with interrupts off, touching
 * nothing). A CPU nobody waits for never takes a lock, never shows up in all_cpus[].
 */
enum { AP_TOK_NONE = 0, AP_TOK_OFFERED, AP_TOK_TAKEN, AP_TOK_REVOKED };
enum { AP_GO_WAIT = 0, AP_GO_RUN = 1, AP_GO_ABORT = -1 };

/* How long the boot CPU waits for an AP to take its token, and then for a taken
 * AP to finish its setup. Wall time from the hardware counter: an empty loop of
 * fixed length was ~100 ms on hardware but much less on a loaded emulator, and
 * 1 s still left a CPU out of a TCG guest on a busy host; 10 s as Linux waits
 * for an AP. smp.ap_wait_ms=N on the command line sets the first (0: give every
 * AP up at once, which is how the late-arrival path is tested). */
#define AP_TAKE_WAIT_MS   10000
#define AP_SETUP_WAIT_MS  10000

static int ap_tok_cas(int cpu, int32_t from, int32_t to)
{
	int32_t want = from;
	return __atomic_compare_exchange_n(&ap_boot_sync[cpu].token, &want, to, 0,
	                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Stop here for good without touching shared state: no lock, no printing, no
 * per-CPU pointer needed. Interrupts stay off; an NMI only wakes the halt. */
static void __attribute__((noreturn)) ap_park(void)
{
	irq_disable();
	for (;;)
		arch_halt();
}

/* Spin until *flag != 0 or ms elapse; returns the flag's last value. */
static int32_t ap_wait_flag(volatile int32_t *flag, uint64_t ms)
{
	uint64_t end = mono_ns() + ms * 1000000ULL;
	while (!*flag && mono_ns() < end)
		cpu_relax();
	return *flag;
}

/* Give logical cpu id `id` to the CPU of firmware slot `slot` (IPIs to id must
 * reach it). An arch whose interrupt routing is the slot number itself can only
 * say yes when they are equal. */
__attribute__((weak)) int arch_smp_cpu_assign(int id, int slot)
{
	return id == slot ? 0 : -1;
}

__attribute__((weak)) void arch_smp_pair_reset(void) { }
__attribute__((weak)) void arch_smp_pair_boot(int cpu) { (void)cpu; }
__attribute__((weak)) void arch_smp_pair_ap(void) { }

/* 1: a CPU can be reset and started again. Not where firmware starts it once. */
__attribute__((weak)) int arch_smp_boot_restarts(void) { return 0; }
__attribute__((weak)) void arch_smp_reset_cpu(int slot) { (void)slot; }

static uint64_t ap_take_wait_ms(void)
{
	char b[16];
	const char *v = cmdline_get("smp.ap_wait_ms", b, sizeof(b));
	if (!v || !*v) return AP_TAKE_WAIT_MS;
	uint64_t n = 0;
	for (; *v >= '0' && *v <= '9'; v++) n = n * 10 + (uint64_t)(*v - '0');
	return n;
}

/* Start the AP of slot i and wait for it. 1: it is up; 0: it was given up before
 * it took its token (if it comes later, it parks); -1: it took the token but did
 * not finish, so it may still be using its cpu id: no other CPU may get that id. */
static int smp_start_ap(int i, uint64_t take_ms)
{
	ap_boot_sync[i].token = AP_TOK_OFFERED;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	/* The AP may read this entry with its caches off (pre-MMU): our writes
	 * must reach memory first, where the caches don't do that themselves */
	arch_clean_dcache((uintptr_t)&ap_boot_sync[i], sizeof(ap_boot_sync[i]));

	arch_smp_pair_reset();
	arch_smp_boot_cpu(i);

	/* The call can be lost (5 of 240 boots of a 32-CPU guest on a busy host left one
	 * out): it is made again after 250 ms, 500, 1000... The offer is taken back
	 * first, so a CPU that was only late has not begun when it is reset. */
	uint64_t end = mono_ns() + take_ms * 1000000ULL, wait = 250000000ULL, again = mono_ns() + wait;
	int calls = 1;
	while (ap_boot_sync[i].token == AP_TOK_OFFERED && mono_ns() < end) {
		cpu_relax();
		if (mono_ns() < again || !arch_smp_boot_restarts()) continue;
		if (!ap_tok_cas(i, AP_TOK_OFFERED, AP_TOK_REVOKED)) break;
		arch_smp_reset_cpu(i);
		__atomic_store_n(&ap_boot_sync[i].token, AP_TOK_OFFERED, __ATOMIC_SEQ_CST);
		arch_smp_boot_cpu(i);
		calls++;
		wait *= 2;
		again = mono_ns() + wait;
	}
	if (ap_tok_cas(i, AP_TOK_OFFERED, AP_TOK_REVOKED)) {
		kprintf(KERN_WARN "smp: cpu slot %d did not start in %lu ms, left out\n",
		        i, (unsigned long)take_ms);
		return 0;
	}
	if (calls > 1) kprintf(KERN_INFO "smp: cpu slot %d came at call %d\n", i, calls);
	/* taken: the AP is running its setup, wait for it to finish */
	if (!ap_wait_flag(&ap_boot_sync[i].ready, AP_SETUP_WAIT_MS)) {
		ap_boot_sync[i].go = AP_GO_ABORT;
		kprintf(KERN_WARN "smp: cpu slot %d started but did not finish its setup, left out\n", i);
		return -1;
	}
	arch_smp_pair_boot(ap_boot_sync[i].cpu_id);
	ap_boot_sync[i].go = AP_GO_RUN;
	return 1;
}

void smp_init(void)
{
	all_cpus[0] = arch_get_cpu_ctx();
	all_cpus[0]->online = 1;

	int ncpus = arch_smp_cpu_count();   /* the firmware's CPU list (MADT, device tree) */
	if (ncpus <= 0) ncpus = 1;
	if (ncpus > MAX_CPUS) ncpus = MAX_CPUS;

	/* Size the bulky per-CPU arrays to the detected count. If allocation fails
	 * we fall back to uniprocessor rather than risk a half-built AP. */
	if (ncpus > 1) {
		ap_cpu_ctxs       = percpu_alloc((uint64_t)ncpus * sizeof(cpu_context_t));
		ap_idle_init_ctxs = percpu_alloc((uint64_t)ncpus * sizeof(arch_context_t));
		ap_kstacks        = percpu_alloc((uint64_t)ncpus * sizeof(uint8_t *));
		ap_irq_stacks     = percpu_alloc((uint64_t)ncpus * sizeof(uint8_t *));
		ap_idle_procs     = percpu_alloc((uint64_t)ncpus * sizeof(process_t *));
		int ok = ap_cpu_ctxs && ap_idle_init_ctxs && ap_kstacks &&
		         ap_irq_stacks && ap_idle_procs;
		/* Per-CPU stacks/procs allocated individually so no single allocation
		 * caps the core count (one big array would hit the buddy's 32 MB limit
		 * near ~2048 CPUs). Each kstack is its own contiguous block. */
		for (int i = 1; ok && i < ncpus; i++) {
			ap_kstacks[i]    = percpu_alloc(KSTACK_SIZE);
			ap_irq_stacks[i] = percpu_alloc(KSTACK_SIZE);
			ap_idle_procs[i] = percpu_alloc(sizeof(process_t));
			if (!ap_kstacks[i] || !ap_irq_stacks[i] || !ap_idle_procs[i]) ok = 0;
		}
		if (!ok) {
			kprintf(KERN_WARN "smp: per-cpu alloc failed, staying uniprocessor\n");
			ncpus = 1;
		}
	}

	/* slot = the firmware's CPU entry (its boot stack, token and per-CPU memory);
	 * cpu id = the dense logical number it gets when it comes up. They differ only
	 * after a CPU was left out: ids stay 0..smp_ncpus-1 with no hole, which every
	 * "for i < smp_ncpus" loop relies on. An arch that cannot renumber (its IPI
	 * target is the hardware number) stops at the first CPU left out instead. */
	uint64_t take_ms = ap_take_wait_ms();
	for (int slot = 1; slot < ncpus; slot++) {
		int id = smp_ncpus;
		if (percpu_add(id)) {
			kprintf(KERN_WARN "smp: no memory for cpu%d's data, %d cpus not started\n", id, ncpus - slot);
			break;
		}
		if (arch_smp_cpu_assign(id, slot)) {
			kprintf(KERN_WARN "smp: cpu ids cannot skip a cpu left out here, %d more not started\n",
			        ncpus - slot);
			break;
		}
		ap_boot_sync[slot].cpu_id    = id;
		ap_boot_sync[slot].ready     = 0;
		ap_boot_sync[slot].go        = AP_GO_WAIT;
		ap_boot_sync[slot].sp_phys   = VIRT_TO_PHYS((uint64_t)(ap_kstacks[slot] + KSTACK_SIZE));

		{
			uint64_t r0 = 0, r1 = 0;
			arch_smp_ap_roots(&r0, &r1);   /* page-table roots, where the AP's trampoline takes them */
			ap_boot_sync[slot].ttbr0_phys = r0;
			ap_boot_sync[slot].ttbr1_phys = r1;
		}

		int r = smp_start_ap(slot, take_ms);
		if (r > 0)
			smp_ncpus++;
		else if (r < 0) {
			kprintf(KERN_WARN "smp: %d more cpus not started\n", ncpus - slot - 1);
			break;
		}
	}

	kprintf(KERN_INFO "smp: %d/%d cpus online\n", smp_ncpus, ncpus);
}

__attribute__((weak)) int arch_cpu_runs(int cpu, uint64_t ns) { (void)cpu; (void)ns; return -1; }

#define OFF_ASKS   10
#define OFF_ASK_NS 100000000ULL
#define OFF_TURNS  (1ULL << 28)   /* if the clock does not move */

int cpu_off_host(int cpu)
{
	for (int i = 0; i < OFF_ASKS && spin_no_line && cpu >= 0; i++) {
		uint64_t t0 = mono_ns();
		int runs = arch_cpu_runs(cpu, OFF_ASK_NS);
		if (runs != 1) return runs == 0;
		for (uint64_t n = 0; mono_ns() - t0 < OFF_ASK_NS && n < OFF_TURNS; n++) cpu_relax();
	}
	return 0;
}

void smp_ipi_resched(int cpu_id)
{
	if (cpu_id == (int)arch_get_cpu_ctx()->cpu_id) return;
	if (cpu_id < MAX_CPUS && all_cpus[cpu_id])
		all_cpus[cpu_id]->need_resched = 1;
	arch_smp_ipi_send(cpu_id);
}

static DEFINE_PER_CPU(cpumask_t, resched_to);

void smp_ipi_resched_locked(int cpu_id)
{
	cpu_context_t *me = arch_get_cpu_ctx();
	cpumask_t *to = this_cpu_ptr(&resched_to);
	if (cpu_id == (int)me->cpu_id || cpumask_test_cpu(cpu_id, to)) return;
	if (all_cpus[cpu_id]) all_cpus[cpu_id]->need_resched = 1;
	cpumask_set_cpu(cpu_id, to);
	me->resched_due++;
}

void smp_ipi_resched_flush(void)
{
	cpu_context_t *me = arch_get_cpu_ctx();
	cpumask_t *to = this_cpu_ptr(&resched_to);
	for (int i = cpumask_next(0, to); me->resched_due > 0 && i < smp_ncpus; i = cpumask_next(i + 1, to)) {
		cpumask_clear_cpu(i, to);
		me->resched_due--;
		arch_smp_ipi_send(i);
	}
}

/* membarrier(2): the reschedule IPI is reused as the barrier vehicle. The
 * broadcaster raises membarrier_req, sends an IPI to every other online CPU,
 * and waits for each handler to run a full barrier and bump membarrier_acks.
 * One in-flight broadcast at a time (membarrier_lock). */

static volatile uint32_t membarrier_req;
static volatile uint32_t membarrier_acks;

void smp_membarrier(void)
{
	if (smp_ncpus <= 1) { smp_mb(); return; }

	/* Taken with interrupts on: a CPU waiting here must still answer the IPI of the
	 * one holding it, or the holder waits out its whole timeout every time. */
	static volatile int mb_busy;
	while (__atomic_exchange_n(&mb_busy, 1, __ATOMIC_ACQUIRE))
		cpu_relax();
	int self = (int)arch_get_cpu_ctx()->cpu_id;
	uint32_t expect = 0;
	membarrier_acks = 0;
	smp_mb();
	membarrier_req = 1;
	smp_mb();
	for (int i = 0; i < MAX_CPUS; i++) {
		if (i == self || !all_cpus[i] || !all_cpus[i]->online) continue;
		expect++;
		arch_smp_ipi_send(i);
	}
	/* Bounded wait so a wedged CPU never hangs the caller; the local barrier
	 * below still orders this CPU's accesses regardless. */
	for (uint64_t t = 0; membarrier_acks < expect && t < 100000000UL; t++)
		__asm__ volatile("" ::: "memory");
	membarrier_req = 0;
	smp_mb();
	__atomic_store_n(&mb_busy, 0, __ATOMIC_RELEASE);
	smp_mb();
}

/* If a membarrier broadcast is in flight, run a full barrier and ack it. Called
 * from every IPI entry — the SGI handler below (aarch64) and the x86 IPI stub. */
void smp_ipi_membarrier_ack(void)
{
	/* every IPI comes through here: a barrier request is a function call,
	 * anything else the reschedule it shares the vector with */
	kstat_inc(membarrier_req ? KSTAT_CAL : KSTAT_RES);
	if (membarrier_req) {
		smp_mb();
		atomic_fetch_add32(&membarrier_acks, 1);
	}
}

/* SGI #0 handler — aarch64 IPI. Shared between resched and membarrier. */
void smp_ipi_handler(void)
{
	kpanic_stop_check();   /* another CPU panicked: does not return */
	smp_ipi_membarrier_ack();
	arch_get_cpu_ctx()->need_resched = 1;
	arch_smp_ipi_ack();
}

static void ap_idle_once(cpu_context_t *c)
{
	if (c->need_resched) {
		c->need_resched = 0;
		if (c->tick_slow) {
			c->tick_slow = 0;
			c->idle_run = 0;
			arch_tick_slow(0);
		}
		arch_yield();
	} else {
		sched_idle_wait(&c->need_resched, c->tick_slow);
	}
}

static void ap_idle_loop(void)
{
	/* See idle_loop() in sched.c: reschedule on need_resched instead of
	 * sleeping until the next tick. */
	for (;;) {
		ap_idle_once(arch_get_cpu_ctx());
	}
}

void secondary_cpu_main(int slot)
{
	/* First the token: an AP whose slot is not one we started, or that the boot
	 * CPU has already given up on, stops before touching anything shared. */
	if (slot <= 0 || slot >= MAX_CPUS || !ap_tok_cas(slot, AP_TOK_OFFERED, AP_TOK_TAKEN))
		ap_park();
	int cpu_id = ap_boot_sync[slot].cpu_id;   /* the logical id, fixed before the offer */

	/* per-CPU memory belongs to the slot: a CPU's own, whatever id it gets */
	cpu_context_t *cpu = &ap_cpu_ctxs[slot];
	memset(cpu, 0, sizeof(*cpu));
	cpu->self         = cpu;
	cpu->cpu_id       = (uint64_t)cpu_id;
	cpu->pcpu_off     = percpu_off[cpu_id];
	cpu->magic        = 0xCAFEBABE;
	cpu->irq_stack    = ap_irq_stacks[slot] + KSTACK_SIZE;

	process_t *p = ap_idle_procs[slot];
	memset(p, 0, sizeof(*p));
	p->pid          = 0;
	p->state        = PROC_RUNNING;
	p->on_cpu       = 1;
	p->kstack       = ap_kstacks[slot];
	memcpy(p->name, "idle", 5);

	uint8_t *sp_top = ap_kstacks[slot] + KSTACK_SIZE;
	arch_context_init(&ap_idle_init_ctxs[slot], ap_idle_loop, (uint64_t)sp_top);
	p->ctx          = &ap_idle_init_ctxs[slot];

	cpu->current    = p;
	cpu->kstack_top = sp_top;
	cpu->idle       = p;

	/* Must set all_cpus BEFORE arch_secondary_init (which reads it) */
	all_cpus[cpu_id] = cpu;

	arch_secondary_init(cpu_id);
	board_secondary_irq_init();

	/* Ensure all cpu_context_t writes and all_cpus[] are globally visible
	 * before BSP reads ready=1 and starts dispatching to this CPU. */
	smp_mb();

	ap_boot_sync[slot].ready = 1;
	arch_smp_pair_ap();
	__asm__ volatile("" ::: "memory");

	while (ap_boot_sync[slot].go == AP_GO_WAIT)
		__asm__ volatile("" ::: "memory");
	if (ap_boot_sync[slot].go != AP_GO_RUN)
		ap_park();   /* not counted: stays out of the scheduler (online stays 0) */

	stack_check();
	sched_cpu_online();   /* only a CPU the boot CPU counts takes work and IPIs */
	smp_mb();
	irq_enable();

	/* idle loop — reschedule on need_resched, else sleep until an interrupt */
	while (1) {
		ap_idle_once(arch_get_cpu_ctx());
	}
}
