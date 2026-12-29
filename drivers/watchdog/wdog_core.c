/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Watchdog policy: arm from the cmdline, decide when the machine has earned a
 * pet, and make every panic end in a reset. The hardware is the board's
 * (board_watchdog: itco.c on a PC, the SoC timer on the BCM63168 modem).
 *
 * What a pet means. The timer is reloaded only by a kernel thread, so a dead
 * scheduler or a stopped tick stops the pets with no further logic. That alone
 * misses a CPU wedged in a non-preemptible kernel loop while its neighbours run
 * fine, so one canary thread is pinned to each CPU and the pet thread refuses to
 * pet while any canary has gone stale. A canary beat is proof that CPU's run queue
 * was dispatched, which a tick counter is not: ticks keep arriving on a CPU stuck
 * in a kernel loop with IRQs on.
 *
 * During boot the threads do not pet. The non-preemptible boot path holds CPU0,
 * so the boot path itself pets with watchdog_touch(); a stall there stops the pets
 * even while a secondary CPU is perfectly healthy.
 */

#include <kernel/percpu.h>
#include <uapi/types.h>
#include <kernel/board.h>
#include <kernel/cmdline.h>
#include <kernel/cpumask.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/pstore.h>
#include <kernel/smp.h>
#include <kernel/sync.h>
#include <kernel/sysrq.h>
#include <kernel/lib/string.h>
#include <kernel/watchdog.h>
#include <kernel/time.h>
#include <asm/cpu.h>
#include <kernel/tick.h>


#define WD_SECS_MIN        10
#define PANIC_DELAY_DEF    5      /* seconds on screen before an automatic reset */
#define PANIC_HW_MARGIN    6      /* TCO backstop, seconds after the software reset */
#define WD_COUNT_CHECK_SECS 3     /* several 0.6 s ticks, short of any timeout */

static const wdog_hw_t *wd_hw;
static unsigned wd_secs;
static int      wd_armed;
static uint64_t wd_stale_ms;
static volatile int wd_stop_pets;
static volatile int wd_boot_finished;
static volatile int wd_reported_stale;

static DEFINE_PER_CPU(volatile uint64_t, canary_beat);
static volatile uint32_t canary_next;

static unsigned parse_uint(const char *s, int *ok)
{
	unsigned v = 0;
	*ok = *s != '\0';
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || v > 100000) { *ok = 0; return 0; }
		v = v * 10 + (unsigned)(*s - '0');
	}
	return v;
}

void watchdog_init(void)
{
	char buf[16];
	int ok, asked = cmdline_get("ranix.watchdog", buf, sizeof(buf)) != NULL;
	unsigned secs = 0;
	if (asked) {
		secs = parse_uint(buf, &ok);
		if (!ok) {
			kprintf(KERN_WARN "wdog: bad ranix.watchdog='%s', staying off\n", buf);
			return;
		}
		if (secs == 0) {
			kprintf(KERN_INFO "wdog: off (ranix.watchdog=0)\n");
			return;
		}
	}
	const wdog_hw_t *hw = board_watchdog(asked);
	if (!asked) {
		if (!hw || !hw->default_secs) return;   /* only when asked */
		secs = hw->default_secs;
	}
	if (!hw) {
		kprintf(KERN_WARN "wdog: hardware timer unavailable, panic reset still active\n");
		return;
	}
	if (secs < WD_SECS_MIN) secs = WD_SECS_MIN;
	if (secs > hw->max_secs) secs = hw->max_secs;
	if (hw->fired_last_boot)
		kprintf(KERN_WARN "wdog: the previous reset was a %s timeout\n", hw->name);
	if (hw->start(secs) != 0) return;

	wd_hw = hw;
	wd_secs = secs;
	wd_stale_ms = (uint64_t)(secs / 2) * 1000;
	wd_armed = 1;
	kprintf(KERN_INFO "wdog: armed (%s), reset %u s after the last pet\n", hw->name, secs);
}

/* Canary ages in real time. The HPET is independent of the tick, whose rate is
 * exactly what a sick or miscalibrated timer gets wrong; a wrong rate here would
 * turn into false resets. Machines without one fall back to the tick. */
static uint64_t wd_now_ms(void)
{
	uint64_t ns = arch_wdog_ns();
	return ns ? ns / 1000000 : kernel_ticks * (1000 / TIMER_HZ);
}

void watchdog_touch(void)
{
	if (wd_armed && !wd_stop_pets) wd_hw->pet();
}

void watchdog_boot_done(void)
{
	if (!wd_armed) return;
	uint64_t now = wd_now_ms();
	for (int i = 0; i < smp_ncpus; i++) per_cpu(canary_beat, i) = now;
	wd_hw->pet();
	smp_mb();
	wd_boot_finished = 1;
}

static void pin_self_to(int cpu)
{
	task_cpus_t m;
	task_cpus_only(&m, cpu);
	task_affinity_swap(task_current(), &m, NULL);
	if ((int)arch_get_cpu_ctx()->cpu_id != cpu) yield();
}

static void canary_thread(void)
{
	int cpu = (int)atomic_fetch_add32(&canary_next, 1);
	pin_self_to(cpu);
	for (;;) {
		/* Stamp the CPU we really ran on: a mis-pinned canary must not vouch
		 * for a CPU it never touched. */
		*this_cpu_ptr(&canary_beat) = wd_now_ms();
		task_sleep_until(kernel_ticks + TIMER_HZ);
	}
}

static int cpus_dispatching(uint64_t now)
{
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (!c || !c->online) continue;
		uint64_t beat = per_cpu(canary_beat, i);
		uint64_t age = now > beat ? now - beat : 0;
		if (age > wd_stale_ms) {
			if (!wd_reported_stale) {
				wd_reported_stale = 1;
				process_t *cur = c->current;
				kprintf(KERN_ERR "wdog: cpu%d not dispatching for %llu s, on-cpu pid=%d (%s), not petting\n",
				        i, age / 1000, cur ? (int)cur->pid : -1, cur ? cur->name : "-");
			}
			return 0;
		}
	}
	if (wd_reported_stale) {
		wd_reported_stale = 0;
		kprintf(KERN_WARN "wdog: all cpus dispatching again, petting resumed\n");
	}
	return 1;
}

/* A timer that does not count is no protection, and on some Sunrise Point
 * chipsets the TCO counter stands still with TMR_HLT clear, under Linux's driver too. The
 * log says so; pets go on, harmless on a dead register and right if it ever runs. */
static void hw_timer_check(void)
{
	if (!wd_hw->counter) return;
	wd_hw->pet();
	unsigned before = wd_hw->counter();
	task_sleep_until(kernel_ticks + WD_COUNT_CHECK_SECS * TIMER_HZ);
	unsigned left = wd_hw->counter();

	if (left < before) {
		kprintf(KERN_DEBUG "wdog: hardware timer counting (%u -> %u)\n",
		        (unsigned)before, (unsigned)left);
		return;
	}
	kprintf(KERN_WARN "wdog: hardware timer does not count (%u -> %u in %u s), NO hardware "
	        "reset on this machine; a hang resets only through ranix.deadline\n",
	        (unsigned)before, (unsigned)left, WD_COUNT_CHECK_SECS);
}

static void pet_thread(void)
{
	uint64_t period = (uint64_t)(wd_secs / 4) * TIMER_HZ;

	while (!wd_boot_finished)
		task_sleep_until(kernel_ticks + TIMER_HZ);
	if (!wd_stop_pets) hw_timer_check();

	for (;;) {
		task_sleep_until(kernel_ticks + period);
		if (wd_stop_pets) continue;
		if (cpus_dispatching(wd_now_ms())) {
			wd_hw->pet();
			klog_pstore_beat(kernel_ticks);
		}
	}
}

/* Fault injection for the QEMU tests:
 *   ranix.wdtest=hang     IRQs off, spin: all ticks on this CPU stop
 *   ranix.wdtest=irqoff   the same with no hardware watchdog armed: what the
 *                         NMI hard lockup detector sees (tests/nmiboot.sh)
 *   ranix.wdtest=spin     kernel loop with IRQs on: ticks live, run queue dead
 *   ranix.wdtest=panic    plain panic
 *   ranix.wdtest=nested   fault while printing the panic
 *   ranix.wdtest=boothang stall the boot path with a secondary CPU healthy
 *   ranix.wdtest=stack    the stack pointer on an unmapped page, then a push:
 *                         the fault cannot push its frame, a double fault
 *                         (x86_64: it must panic on its own stack, not reset)
 *   ranix.wdtest=irqdeep  this thread's stack filled to ~1 KB of its end, then
 *                         a few timer ticks: an interrupt must not land there
 *                         (x86_64 runs it on the CPU's IRQ stack)
 *   ranix.wdtest=mutex    a lock held 7 s while another thread waits: the
 *                         wait report must name both places in the code
 *   ranix.wdtest=spinhold a spinlock held 35 s, IRQs off, by a CPU that waits
 *                         on nothing while another CPU spins for it: what a
 *                         vCPU off the host CPU looks like. The waiter must
 *                         note the wait and get the lock, not panic
 *   ranix.wdtest=spinwedge the same, but it never lets go: it runs, so the
 *                         waiter must panic after a minute, in a guest too
 *   ranix.wdtest=deep     a call chain that runs off this thread's stack
 *                         (x86_64: into the guard page, a named panic)
 *   ranix.wdtest=canary   what a stack overflow leaves at the base of this
 *                         thread's stack, a return address over the canary:
 *                         the check must panic and name it */
/* 512 bytes a frame, never inlined, never a tail call: each level is a frame
 * on the stack until one lands below its base */
static __attribute__((noinline)) int wdtest_deep(int n)
{
	volatile char frame[512];
	frame[0] = (char)n;
	frame[511] = (char)n;
	if (frame[0] == 1 && n < 0) return 0;   /* never: a volatile read the compiler cannot see through */
	return wdtest_deep(n + 1) + frame[0] + frame[511];
}

/* Small frames down to within 1000-1100 bytes of the stack's base, then wait
 * out a few timer ticks with interrupts on, then come back up. An interrupt's
 * saved frame (about 950 bytes, pushed before any handler runs) fits there; the
 * frame and its handler's calls do not. */
static __attribute__((noinline)) int wdtest_irqdeep(uintptr_t base)
{
	volatile char frame[48];
	frame[0] = 1;
	uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
	if (sp - base > 1100) return wdtest_irqdeep(base) + frame[0] - 1;
	uint64_t until = kernel_ticks + 4;
	while (kernel_ticks < until) cpu_relax();
	return 4 + frame[0] - 1;
}

static mutex_t wdtest_mutex = MUTEX_INIT;
static spinlock_t wdtest_spin = SPINLOCK_INIT;

static volatile uint32_t wdtest_waiters;

/* On CPU 0 where there are two. Where there are more, one on each CPU between it
 * and the holder's: CPU 0 then has its tick, which says what goes on meanwhile. */
static void wdtest_spin_waiter(void)
{
	pin_self_to(smp_ncpus == 2 ? 0 : 1 + (int)atomic_fetch_add32(&wdtest_waiters, 1));
	task_sleep_until(kernel_ticks + TIMER_HZ);   /* the holder takes it first */
	uint64_t f = spin_lock_irq(&wdtest_spin);
	spin_unlock_irq(&wdtest_spin, f);
	kprintf(KERN_WARN "wdog: test spinhold waiter got the lock\n");
	task_exit();
}

/* The holder's side: on the last CPU, IRQs off, 35 s of work under the lock
 * (longer than the 10 s at which a waiter asks why, and than the hard lockup
 * detector waits). */
static __attribute__((noinline)) void wdtest_spinhold(uint64_t secs)
{
	if (smp_ncpus < 2) { kprintf(KERN_WARN "wdog: test spinhold needs 2 cpus\n"); return; }
	pin_self_to(smp_ncpus - 1);
	for (int i = 1; i == 1 || i < smp_ncpus - 1; i++) proc_create("wdtest-spin", wdtest_spin_waiter);
	uint64_t f = spin_lock_irq(&wdtest_spin);
	uint64_t end = mono_ns() + secs * 1000000000ULL;
	while (mono_ns() < end) { nmi_watchdog_touch(); cpu_relax(); }   /* no lockup of its own: a stopped vCPU counts no cycles */
	spin_unlock_irq(&wdtest_spin, f);
	kprintf(KERN_WARN "wdog: test spinhold released\n");
}

static void wdtest_mutex_waiter(void)
{
	mutex_lock(&wdtest_mutex);
	mutex_unlock(&wdtest_mutex);
	task_exit();
}

static void test_thread(void)
{
	char buf[16];
	cmdline_get("ranix.wdtest", buf, sizeof(buf));
	/* panic and stack need no hardware watchdog to be watched by */
	while (!wd_boot_finished && strcmp(buf, "panic") != 0 && strcmp(buf, "stack") != 0 &&
	       strcmp(buf, "canary") != 0 && strcmp(buf, "deep") != 0 && strcmp(buf, "mutex") != 0 &&
	       strcmp(buf, "irqdeep") != 0 && strcmp(buf, "irqoff") != 0 && strcmp(buf, "spinhold") != 0 &&
	       strcmp(buf, "spinwedge") != 0)
		task_sleep_until(kernel_ticks + TIMER_HZ);
	task_sleep_until(kernel_ticks + 3 * TIMER_HZ);

	kprintf(KERN_WARN "wdog: test injecting %s\n", buf);
	if (strcmp(buf, "hang") == 0 || strcmp(buf, "irqoff") == 0) {
		irq_disable();
		for (;;) cpu_relax();
	} else if (strcmp(buf, "spin") == 0) {
		pin_self_to(smp_ncpus - 1);
		for (;;) cpu_relax();
	} else if (strcmp(buf, "panic") == 0) {
		kpanic("wdtest: injected panic");
	} else if (strcmp(buf, "nested") == 0) {
		kpanic((const char *)0xDEAD000000000000UL);   /* non-canonical: must fault */
	} else if (strcmp(buf, "stack") == 0) {
		arch_wdtest_bad_stack();
	} else if (strcmp(buf, "irqdeep") == 0) {
		int r = wdtest_irqdeep((uintptr_t)task_current()->kstack);
		kprintf(KERN_WARN "wdog: test irqdeep survived %d timer ticks at the end of its stack\n", r);
	} else if (strcmp(buf, "mutex") == 0) {
		mutex_lock(&wdtest_mutex);
		proc_create("wdtest-waiter", wdtest_mutex_waiter);
		task_sleep_until(kernel_ticks + 7 * TIMER_HZ);
		mutex_unlock(&wdtest_mutex);
		kprintf(KERN_WARN "wdog: test mutex released\n");
	} else if (strcmp(buf, "spinhold") == 0) {
		wdtest_spinhold(35);
	} else if (strcmp(buf, "spinwedge") == 0) {
		wdtest_spinhold(3600);
	} else if (strcmp(buf, "deep") == 0) {
		wdtest_deep(0);
		kpanic("wdtest: deep: the call chain came back");
	} else if (strcmp(buf, "canary") == 0) {
		uintptr_t *base = (uintptr_t *)task_current()->kstack;
		if (base) {
			base[0] = (uintptr_t)test_thread + 8;
			kstack_check();
		}
		kpanic("wdtest: canary: this thread has no checked stack");
	}
	task_exit();
}

/* ranix.deadline=N: reset N seconds after boot, whatever userspace is doing. The
 * TCO only proves the kernel schedules; a hung script on a machine nobody can
 * reach leaves the kernel healthy and the watchdog fed forever.
 *
 * The disks are the owner's: what was written reaches them first and their file
 * systems are left clean, by the emergency worker (a tick cannot wait for a
 * disk). That thread is not there yet early in the boot, and a dead disk can
 * keep it waiting, so this tick resets by itself DEADLINE_SYNC_SECS later. */
#define DEADLINE_SYNC_SECS 15
static volatile uint64_t deadline_tick;
static uint64_t deadline_reset_tick;

static void deadline_check(void)
{
	uint64_t now = kernel_ticks;
	if (deadline_reset_tick && now >= deadline_reset_tick) {
		kprintf(KERN_WARN "wdog: the disks did not sync in %d s, resetting\n", DEADLINE_SYNC_SECS);
		deadline_reset_tick = 0;
		board_reset();
	}
	if (!deadline_tick || now < deadline_tick) return;
	deadline_tick = 0;
	deadline_reset_tick = now + DEADLINE_SYNC_SECS * TIMER_HZ;
	kprintf(KERN_WARN "wdog: deadline reached, syncing the disks and resetting\n");
	emergency_act(EMERG_REBOOT, DEADLINE_SYNC_SECS);
}

/* Suspend (kernel/suspend.c). Asleep, nothing pets: the timer is halted, and
 * after the resume every canary counts as fresh (their age is HPET time, which
 * the sleep may have moved on) before the timer runs again. */
void watchdog_sleep(void)
{
	if (!wd_armed) return;
	wd_stop_pets = 1;
	smp_mb();
	wd_hw->halt();
}

/* The system ends here, by a restart, a power-off or a jump to another kernel.
 * The timer counts on over a reset and nobody after us knows of it: it would
 * reset the boot menu or the next system. Any context, a panic's too. */
void watchdog_off(void)
{
	watchdog_sleep();
}

/* ranix.resetwd=SECONDS, with ranix.watchdog: a reset that hangs is ended by the hardware.
 * Only for a machine that starts by itself in less than that, with nobody in its boot menu
 * or its setup: there the timer would strike too. No locks, as cmdline_get. */
void watchdog_over_reset(void)
{
	char buf[16];
	int ok = 0;
	unsigned secs = wd_armed && cmdline_get("ranix.resetwd", buf, sizeof(buf)) ? parse_uint(buf, &ok) : 0;
	watchdog_sleep();
	if (!ok || !secs) return;
	if (secs < WD_SECS_MIN) secs = WD_SECS_MIN;
	wd_hw->start(secs > wd_hw->max_secs ? wd_hw->max_secs : secs);
}

void watchdog_wake(void)
{
	if (!wd_armed) return;
	uint64_t now = wd_now_ms();
	for (int i = 0; i < smp_ncpus; i++) per_cpu(canary_beat, i) = now;
	wd_hw->start(wd_secs);
	smp_mb();
	wd_stop_pets = 0;
}

static int deadline_registered;

/* /proc/sys/kernel/ranix_deadline: 0 disarms, N resets N seconds from now. A boot
 * that proves itself healthy (network and SSH up) turns the deadline off, so a
 * short deadline only catches boots that never get that far. */
int wdog_deadline_set(unsigned secs)
{
	if (secs > 7 * 24 * 3600) return -22;
	if (!secs) { deadline_tick = 0; kprintf(KERN_INFO "wdog: deadline off\n"); return 0; }
	deadline_tick = kernel_ticks + (uint64_t)secs * TIMER_HZ;
	if (!deadline_registered) { deadline_registered = 1; tick_register(deadline_check); }
	kprintf(KERN_INFO "wdog: deadline reset in %u s\n", secs);
	return 0;
}

unsigned wdog_deadline_left(void)
{
	uint64_t t = deadline_tick, now = kernel_ticks;
	if (!t) return 0;
	if (t <= now) return 1;
	return (unsigned)((t - now + TIMER_HZ - 1) / TIMER_HZ);
}

static void deadline_init(void)
{
	char buf[16];
	int ok;
	if (!cmdline_get("ranix.deadline", buf, sizeof(buf))) return;
	unsigned secs = parse_uint(buf, &ok);
	if (!ok || !secs) { kprintf(KERN_WARN "wdog: bad deadline value '%s'\n", buf); return; }
	wdog_deadline_set(secs);
}

void watchdog_start(void)
{
	deadline_init();
	if (cmdline_has("ranix.wdtest")) {
		char buf[16];
		cmdline_get("ranix.wdtest", buf, sizeof(buf));
		if (strcmp(buf, "boothang") == 0) {
			kprintf(KERN_WARN "wdog: test stalling the boot path\n");
			for (;;) cpu_relax();
		}
		proc_create("wdtest", test_thread);
	}
	if (!wd_armed) return;

	uint64_t now = wd_now_ms();
	for (int i = 0; i < smp_ncpus; i++) {
		per_cpu(canary_beat, i) = now;
		proc_create("wd_canary", canary_thread);
	}
	proc_create("wd_pet", pet_thread);
}

/* ── panic ──────────────────────────────────────────────────────────────────
 * Linux's panic=N names the delay; panic=0 means stay frozen, a negative value
 * resets at once. Without panic=, asking for a watchdog asks for an unattended
 * machine, so it implies a short delay. Plain boots keep the old frozen screen.
 * Read from the cmdline at panic time: cmdline_get takes no locks. */
static int panic_delay_secs(void)
{
	char buf[16];
	int ok;

	if (cmdline_get("panic", buf, sizeof(buf))) {
		if (buf[0] == '-') return 0;
		unsigned v = parse_uint(buf, &ok);
		if (ok && v > 3600) v = 3600;
		return (ok && v) ? (int)v : -1;
	}
	if (cmdline_get("ranix.watchdog", buf, sizeof(buf))) {
		unsigned v = parse_uint(buf, &ok);
		if (ok && v) return PANIC_DELAY_DEF;
	}
	return -1;
}

int panic_will_reset(void) { return panic_delay_secs() >= 0; }

void panic_reset_begin(const char *msg)
{
	wd_stop_pets = 1;
	pstore_end(PSTORE_STATE_PANIC, msg);

	/* Backstop for a panic that wedges while printing: the banner path takes the
	 * framebuffer lock and walks possibly corrupt memory. */
	int delay = panic_delay_secs();
	if (wd_armed && delay >= 0)
		wd_hw->set_secs((unsigned)delay + PANIC_HW_MARGIN);
}

void panic_reset_nested(void)
{
	if (panic_will_reset()) board_reset();
}

/* No timers here: IRQs are off and the tick is dead. The watchdog's clock when
 * the machine has one; a bounded loop of short waits (about 1 us each) caps it
 * either way. */
static void panic_delay(int secs)
{
	uint64_t start = arch_wdog_ns();
	uint64_t target = (uint64_t)secs * 1000000000ULL;
	uint64_t limit = (uint64_t)secs * 1000000ULL;

	for (uint64_t i = 0; i < limit; i++) {
		arch_wdog_delay_us();
		if (start && arch_wdog_ns() - start >= target) break;
	}
}

void panic_reset_finish(void)
{
	int delay = panic_delay_secs();
	if (delay < 0) return;
	panic_delay(delay);
	board_reset();
}
