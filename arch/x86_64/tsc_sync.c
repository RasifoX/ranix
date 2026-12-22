/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The time-stamp counters of the CPUs, compared as each CPU comes up.
 *
 * The clock is one TSC reading against one anchor, whichever CPU reads it, so
 * it is a clock only if all CPUs count the same. "Invariant" (CPUID
 * 80000007h) promises the rate and not the value: firmware that writes the
 * counter of one CPU leaves that CPU seconds away from the others, and then a
 * task that moves sees time jump, back as well as forth.
 *
 * The CPU that starts and the boot CPU take turns under one lock, each looks at
 * the counter after the other's last value: a smaller one is a warp, and its
 * size says how far this CPU is behind. The starting CPU moves its counter by
 * that much through IA32_TSC_ADJUST, which is exact, and the two compare again.
 * Without that register, or if they still disagree after TRIES rounds, the TSC
 * is not the clock on this machine: tsc_calibrate leaves it, and the time comes
 * from the HPET. (Writing the counter itself lands tens to hundreds of counts
 * off, and not every such warp shows in a short look.) tsc_calibrate runs after
 * all CPUs are up.
 */
#include <asm/cpu.h>
#include <asm/cpuid.h>
#include <kernel/kprintf.h>
#include <kernel/smp.h>
#include <kernel/time.h>
#include <uapi/types.h>

#define MSR_TSC_ADJUST  0x3B
#define LOOKS           2000    /* per CPU and round: about 0.3 ms */
#define SURE            6       /* rounds without a warp, one after another, once the counter was moved */
#define TRIES           12
#define MEET_NS         200000000ULL

static struct {
	volatile uint32_t lock;
	volatile uint32_t bsp, ap;      /* the round each has come to; 0 before the first */
	volatile uint32_t bsp_done, ap_done;
	volatile uint32_t over;         /* the starting CPU has its answer */
	uint64_t          last;
	uint64_t          behind, ahead;   /* the starting CPU, in counts; the largest seen */
	uint64_t          bsp_adjust;
	int64_t           moved;
	int               bad;
} sync_;
static int unsynced;

int tsc_cpus_agree(void)
{
	return !unsynced;
}

static uint64_t rd(void)
{
	uint32_t lo, hi;
	__asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
}

static uint64_t rdmsr_(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return (uint64_t)hi << 32 | lo;
}

static void wrmsr_(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static int has_adjust(void)
{
	uint32_t r[4];
	x86_cpuid(0, 0, r);
	if (r[0] < 7) return 0;
	x86_cpuid(7, 0, r);
	return (r[1] >> 1) & 1;
}

/* LOOKS turns; *warp is how far this CPU was seen behind the other. Not a
 * spinlock_t: the starting CPU has interrupts off and nothing to report to. */
static void look(uint64_t *warp)
{
	for (int i = 0; i < LOOKS; i++) {
		while (__atomic_exchange_n(&sync_.lock, 1, __ATOMIC_ACQUIRE))
			cpu_relax();
		uint64_t before = sync_.last, now = rd();
		sync_.last = now;
		if ((int64_t)(before - now) > 0 && before && before - now > *warp)
			*warp = before - now;
		__atomic_store_n(&sync_.lock, 0, __ATOMIC_RELEASE);
		cpu_relax();
	}
}

/* Wait until the other CPU's word says n. 0: it did not come. */
static int meet(volatile uint32_t *w, uint32_t n)
{
	uint64_t end = mono_ns() + MEET_NS;
	while (__atomic_load_n(w, __ATOMIC_ACQUIRE) < n) {
		if (__atomic_load_n(&sync_.over, __ATOMIC_ACQUIRE) || mono_ns() > end)
			return __atomic_load_n(w, __ATOMIC_ACQUIRE) >= n;
		cpu_relax();
	}
	return 1;
}

/* The boot CPU's side, once for each CPU that started, before that CPU runs. */
void arch_smp_pair_boot(int cpu)
{
	sync_.bsp_adjust = has_adjust() ? rdmsr_(MSR_TSC_ADJUST) : 0;
	for (uint32_t n = 1; n <= TRIES; n++) {
		__atomic_store_n(&sync_.bsp, n, __ATOMIC_RELEASE);
		if (!meet(&sync_.ap, n)) break;
		look(&sync_.ahead);
		__atomic_store_n(&sync_.bsp_done, n, __ATOMIC_RELEASE);
	}
	uint64_t end = mono_ns() + MEET_NS;
	while (!__atomic_load_n(&sync_.over, __ATOMIC_ACQUIRE) && mono_ns() < end)
		cpu_relax();
	if (!sync_.over || sync_.bad) {
		unsynced = 1;
		kprintf(KERN_WARN "tsc: cpu%d counts otherwise than cpu0 (%lu behind, %lu ahead) and stays so: not the clock\n",
		        cpu, (unsigned long)sync_.behind, (unsigned long)sync_.ahead);
	} else if (sync_.moved) {
		kprintf(KERN_INFO "tsc: cpu%d was off by %ld counts, set right\n", cpu, (long)-sync_.moved);
	}
}

/* The boot CPU, before it starts the next one. */
void arch_smp_pair_reset(void)
{
	sync_.bsp = sync_.ap = sync_.bsp_done = sync_.ap_done = sync_.over = 0;
	sync_.lock = 0;
	sync_.last = sync_.behind = sync_.ahead = 0;
	sync_.moved = 0;
	sync_.bad = 0;
	__sync_synchronize();
}

/* The starting CPU's side. A round without a warp ends it, or SURE
 * of them if this CPU's counter had to be moved. */
void arch_smp_pair_ap(void)
{
	int adjust = has_adjust();
	int good = 0, clean = 0;

	for (uint32_t n = 1; n <= TRIES; n++) {
		if (!meet(&sync_.bsp, n)) break;
		if (n == 1 && adjust) {
			int64_t d = (int64_t)(sync_.bsp_adjust - rdmsr_(MSR_TSC_ADJUST));
			if (d) {        /* both count from the same reset: this alone makes them equal */
				wrmsr_(MSR_TSC_ADJUST, sync_.bsp_adjust);
				sync_.moved += d;
			}
		}
		sync_.last = sync_.behind = sync_.ahead = 0;
		__atomic_store_n(&sync_.ap, n, __ATOMIC_RELEASE);
		look(&sync_.behind);
		__atomic_store_n(&sync_.ap_done, n, __ATOMIC_RELEASE);
		if (!meet(&sync_.bsp_done, n)) break;
		int64_t by = sync_.behind > sync_.ahead ? (int64_t)sync_.behind : -(int64_t)sync_.ahead;
		if (!by) {
			if (sync_.moved && ++clean < SURE) continue;
			good = 1;
			break;
		}
		clean = 0;
		if (n == TRIES || !adjust) break;
		sync_.moved += by;
		wrmsr_(MSR_TSC_ADJUST, rdmsr_(MSR_TSC_ADJUST) + (uint64_t)by);
	}
	sync_.bad = !good;
	__atomic_store_n(&sync_.over, 1, __ATOMIC_RELEASE);
}
