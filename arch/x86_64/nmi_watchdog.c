/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Hard lockup detector, as Linux's perf-based one. A CPU wedged with IRQs off
 * takes no timer interrupt, so the soft lockup check (prof_sample) never runs
 * there and the machine just freezes with nothing on screen or in pstore (the
 * Nitro freezes, 11-30). A performance counter on each CPU counts unhalted
 * cycles and raises an NMI every 2^31 of them (about a second; none while the
 * CPU idles, so an idle CPU is never suspected). The NMI comes with IRQs off:
 * if the CPU's timer interrupt has not run across NMIWD_STALE of them (10-20 s),
 * the CPU is reported with its registers and stack (panic, so pstore keeps it).
 * A CPU that spins for a lock is not the stuck one: kernel/sync.c judges the wait.
 * One that waits with interrupts off on purpose stops its counter (cpu_unwatch):
 * not every such wait halts, and a spinning one counts like a wedged one.
 *
 * The hardware is asked first: Intel architectural perfmon (CPUID 0xA: a
 * general counter and the core-cycles event), or AMD's core counters (family
 * 0x10 on, or under a hypervisor only with PerfCtrExtCore). Otherwise, or with
 * ranix.nmi_watchdog=0, it stays off and says so at boot. */
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <kernel/kout.h>
#include <kernel/smp.h>
#include <asm/cpu.h>
#include <asm/cpuid.h>

#define NMIWD_PERIOD   0x7fffffffULL   /* unhalted cycles between NMIs */
#define NMIWD_STALE    24              /* NMIs with no timer interrupt: 10-20 s at 2.5-5 GHz */
#define EVT_USR (1u << 16)
#define EVT_OS  (1u << 17)
#define EVT_INT (1u << 20)
#define EVT_EN  (1u << 22)
#define INTEL_PERFEVTSEL0     0x186
#define INTEL_PMC0            0xC1
#define INTEL_GLOBAL_CTRL     0x38F
#define INTEL_GLOBAL_OVF_CTRL 0x390
#define AMD_PERF_CTL0         0xC0010000
#define AMD_PERF_CTR0         0xC0010004

#include <asm/nmi_watchdog.h>
#include <kernel/watchdog.h>

static int nmiwd_kind;           /* 0 off, 1 Intel, 2 AMD */
static int nmiwd_intel_v2;       /* the global control MSRs exist (perfmon v2+) */
static volatile uint64_t nmiwd_ticks[MAX_CPUS], nmiwd_seen[MAX_CPUS];
static volatile uint32_t nmiwd_stale[MAX_CPUS];
static volatile uint8_t  nmiwd_armed[MAX_CPUS], nmiwd_paused[MAX_CPUS];
static volatile uint32_t nmiwd_count[MAX_CPUS];   /* NMIs taken: /proc/ranix/nmi_watchdog */

static inline uint64_t nmiwd_rd(uint32_t m)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
	return ((uint64_t)hi << 32) | lo;
}

static inline void nmiwd_wr(uint32_t m, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}

/* once, at boot: which counters, if any */
void nmi_watchdog_probe(void)
{
	char buf[8];
	if (cmdline_get("ranix.nmi_watchdog", buf, sizeof buf) && buf[0] == '0') {
		kprintf(KERN_INFO "nmi_watchdog: off (ranix.nmi_watchdog=0)\n");
		return;
	}
	uint32_t r[4];
	x86_cpuid(0, 0, r);
	int intel = r[1] == 0x756e6547, amd = r[1] == 0x68747541 || r[1] == 0x6f677948;
	uint32_t maxleaf = r[0];
	x86_cpuid(1, 0, r);
	int hyper = (r[2] >> 31) & 1;
	uint32_t family = ((r[0] >> 8) & 0xf) + (((r[0] >> 8) & 0xf) == 0xf ? ((r[0] >> 20) & 0xff) : 0);
	if (intel && maxleaf >= 0xA) {
		x86_cpuid(0xA, 0, r);
		uint32_t ver = r[0] & 0xff, ngp = (r[0] >> 8) & 0xff, evlen = (r[0] >> 24) & 0xff;
		if (ver >= 1 && ngp >= 1 && evlen >= 1 && !(r[1] & 1)) { nmiwd_kind = 1; nmiwd_intel_v2 = ver >= 2; }
	} else if (amd && family >= 0x10) {
		x86_cpuid(0x80000001, 0, r);
		if (!hyper || ((r[2] >> 23) & 1)) nmiwd_kind = 2;
	}
	kprintf(KERN_INFO "nmi_watchdog: %s\n", nmiwd_kind == 1 ? "on, Intel perfmon core cycles" :
	        nmiwd_kind == 2 ? "on, AMD core counter" : "off, no usable performance counter");
}

static void nmiwd_reload(void)
{
	if (nmiwd_kind == 1) {
		nmiwd_wr(INTEL_PMC0, (uint32_t)-(int32_t)NMIWD_PERIOD);   /* written as 32 bits, sign-extended */
		if (nmiwd_intel_v2) nmiwd_wr(INTEL_GLOBAL_OVF_CTRL, 1);
	} else {
		nmiwd_wr(AMD_PERF_CTR0, (0 - NMIWD_PERIOD) & 0xffffffffffffULL);
	}
	lapic_lvt_perf_nmi();   /* delivery masks it */
}

static void nmiwd_arm(void)
{
	if (nmiwd_kind == 1) {
		nmiwd_wr(INTEL_PERFEVTSEL0, 0);
		nmiwd_reload();
		if (nmiwd_intel_v2) nmiwd_wr(INTEL_GLOBAL_CTRL, nmiwd_rd(INTEL_GLOBAL_CTRL) | 1);
		nmiwd_wr(INTEL_PERFEVTSEL0, 0x3C | EVT_USR | EVT_OS | EVT_INT | EVT_EN);   /* unhalted core cycles */
	} else {
		nmiwd_wr(AMD_PERF_CTL0, 0);
		nmiwd_reload();
		nmiwd_wr(AMD_PERF_CTL0, 0x76 | EVT_USR | EVT_OS | EVT_INT | EVT_EN);       /* cycles not in halt */
	}
}

/* every timer interrupt on this CPU (prof_sample): proof of life, and the
 * counter is armed on the first one */
void nmi_watchdog_tick(int cpu)
{
	if (!nmiwd_kind || cpu < 0 || cpu >= MAX_CPUS) return;
	nmiwd_ticks[cpu]++;
	if (!nmiwd_armed[cpu] && !nmiwd_paused[cpu]) { nmiwd_armed[cpu] = 1; nmiwd_arm(); }
}

/* a CPU in a wait that has a judge of its own (include/kernel/watchdog.h) */
void nmi_watchdog_touch(void)
{
	if (nmiwd_kind) nmiwd_ticks[arch_get_cpu_ctx()->cpu_id]++;
}

void cpu_unwatch(void)
{
	int cpu = (int)arch_get_cpu_ctx()->cpu_id;
	if (!nmiwd_kind || cpu >= MAX_CPUS) return;
	nmiwd_paused[cpu] = 1;   /* first: an NMI already on its way is still ours */
	nmiwd_wr(nmiwd_kind == 1 ? INTEL_PERFEVTSEL0 : AMD_PERF_CTL0, 0);
}

/* Everything is written again: a sleep may have reset the counters and the LVT. */
void cpu_watch(void)
{
	int cpu = (int)arch_get_cpu_ctx()->cpu_id;
	if (!nmiwd_kind || cpu >= MAX_CPUS || !nmiwd_paused[cpu]) return;
	nmiwd_seen[cpu] = nmiwd_ticks[cpu];
	nmiwd_stale[cpu] = 0;
	nmiwd_paused[cpu] = 0;
	if (nmiwd_armed[cpu]) nmiwd_arm();
}

/* the NMIs each CPU has taken, for /proc: proof the counter fires on this
 * machine (a frozen count on a busy CPU means it does not) */
int nmi_watchdog_counts(uint32_t *out, int max)
{
	int n = 0;
	for (int i = 0; i < smp_ncpus && i < max && i < MAX_CPUS; i++) out[n++] = nmiwd_count[i];
	return nmiwd_kind ? n : -1;
}

/* An NMI: 1 when it was this counter's (handled), 0 when it was not ours. */
int nmi_watchdog_nmi(arch_context_t *ctx, int cpu)
{
	if (!nmiwd_kind || cpu < 0 || cpu >= MAX_CPUS || !nmiwd_armed[cpu]) return 0;
	uint64_t v = nmiwd_rd(nmiwd_kind == 1 ? INTEL_PMC0 : AMD_PERF_CTR0);
	if (v & (1ULL << 31)) return 0;   /* still counting up to the overflow: someone else's NMI */
	nmiwd_reload();
	nmiwd_count[cpu]++;
	if (nmiwd_paused[cpu]) return 1;
	uint64_t t = nmiwd_ticks[cpu];
	if (t != nmiwd_seen[cpu]) { nmiwd_seen[cpu] = t; nmiwd_stale[cpu] = 0; return 1; }
	if (++nmiwd_stale[cpu] < NMIWD_STALE) return 1;
	static char msg[64];
	kout_t o;
	kout_init(&o, msg, sizeof msg);
	kout_s(&o, "hard lockup: cpu");
	kout_i(&o, cpu);
	kout_s(&o, " took no timer interrupt for 10+ s (IRQs off)");
	panic_report(msg, ctx);
}
