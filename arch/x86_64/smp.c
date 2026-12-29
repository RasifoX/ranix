/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/watchdog.h>
#include <kernel/kstat.h>
#include <kernel/hal.h>
#include <kernel/smp.h>
#include <kernel/percpu.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/config.h>
#include <asm/gdt.h>
#include <asm/idt.h>
#include <asm/mmu.h>
#include <asm/io.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <asm/cpu.h>
#include <asm/sleep.h>
#include <kernel/sync.h>
void pic8259_mask(uint32_t irq);
#include <kernel/board.h>
#include <kernel/sync.h>
#include <kernel/irq.h>
#include <kernel/cpumask.h>
#include <kernel/cmdline.h>
#include <asm/nmi_watchdog.h>
#include <kernel/ksyms.h>
#include <asm/cpuid.h>

/* LAPIC register offsets */
#define LAPIC_ID         0x020
#define LAPIC_EOI        0x0B0
#define LAPIC_SPIV       0x0F0
#define LAPIC_LVT_TIMER  0x320
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0
#define LAPIC_ICR_LO     0x300
#define LAPIC_ICR_HI     0x310

#define LVT_TIMER_PERIODIC 0x20000
#define LVT_MASKED         0x10000
#define LAPIC_LVT_LINT0    0x350
#define LAPIC_LVT_LINT1    0x360
#define LAPIC_LVT_PERF     0x340
#define LVT_DM_EXTINT      0x700
#define LVT_DM_NMI         0x400
#define VEC_LAPIC_TIMER    0xF1

/* ICR delivery mode bits */
#define ICR_INIT         0x00004500
#define ICR_SIPI         0x00004600
#define ICR_ASSERT       0x00004000
#define ICR_LEVEL        0x00008000
#define ICR_FIXED        0x00000000

#define LAPIC_PHYS       0xFEE00000UL
#define TRAMP_PHYS       0x7000UL
#define DATA_OFF         0xF00UL

#define TDATA_PML4    0x00   /* layout: trampoline.S */
#define TDATA_APICIDS 0x08
#define TDATA_KSTACKS 0x10
#define TDATA_NCPUS   0x18
#define TDATA_KSSIZE  0x1C

static volatile uint32_t *lapic;

/* logical cpu index -> physical APIC id (filled by ACPI MADT parse) */

/* x2APIC (SDM 10.12): the same registers as MSRs 0x800 + offset/16, and the ICR
 * one 64-bit write with a 32-bit destination. Used when CPUID offers it, as
 * Linux does: an IPI is one write instead of two (nothing can slip between
 * them), there is no delivery-status wait, and under a hypervisor each access
 * is a plain MSR exit instead of a decoded MMIO one. Firmware that hands over in
 * x2APIC mode leaves no choice: the MMIO page is dead then. ranix.nox2apic (or
 * nox2apic, Linux's name) keeps the MMIO page. */
#define MSR_APIC_BASE    0x1B
#define APIC_BASE_EXTD   (1ULL << 10)
#define APIC_BASE_EN     (1ULL << 11)
#define X2APIC_MSR(reg)  (0x800u + ((reg) >> 4))

static int x2apic;

static inline uint64_t msr_get(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline void msr_put(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}

static inline uint32_t lapic_read(uint32_t reg)
{
	return x2apic ? (uint32_t)msr_get(X2APIC_MSR(reg)) : lapic[reg / 4];
}

static inline void lapic_write(uint32_t reg, uint32_t val)
{
	if (x2apic) msr_put(X2APIC_MSR(reg), val);
	else        lapic[reg / 4] = val;
}

/* the performance counter's LVT as an NMI (the hard lockup detector); its
 * delivery masks it, so the NMI handler writes it again */
void lapic_lvt_perf_nmi(void)
{
	if (lapic || x2apic) lapic_write(LAPIC_LVT_PERF, LVT_DM_NMI);
}

/* An IPI: lo is the ICR's low word (mode, vector), apic_id the destination. */
static void lapic_icr(uint32_t apic_id, uint32_t lo)
{
	if (x2apic) {
		/* A WRMSR to an x2APIC register is not serializing (SDM 10.12.3): the
		 * IPI can reach the target while this CPU's earlier stores still sit
		 * in its store buffer, and the target then finds the work it was sent
		 * for not there yet (need_resched still 0, an empty runqueue) and
		 * sleeps on. Linux fences first (weak_wrmsr_fence: MFENCE; LFENCE). The
		 * xAPIC MMIO write below is uncached and ordered after them anyway. */
		__asm__ volatile("mfence; lfence" ::: "memory");
		msr_put(X2APIC_MSR(LAPIC_ICR_LO), ((uint64_t)apic_id << 32) | lo);
		return;
	}
	uint64_t f = irq_save();   /* an interrupt sending its own IPI between the two writes */
	while (lapic[LAPIC_ICR_LO / 4] & (1u << 12))   /* the last one still in delivery */
		__asm__ volatile("pause" ::: "memory");
	lapic[LAPIC_ICR_HI / 4] = apic_id << 24;
	lapic[LAPIC_ICR_LO / 4] = lo;
	irq_restore(f);
}

/* This CPU's APIC into x2APIC mode, if that is the mode (from xAPIC with the
 * APIC enabled: SDM 10.12.5; after S3 or INIT it comes back as xAPIC). */
static void x2apic_enter(void)
{
	if (!x2apic) return;
	uint64_t b = msr_get(MSR_APIC_BASE);
	if ((b & (APIC_BASE_EN | APIC_BASE_EXTD)) != (APIC_BASE_EN | APIC_BASE_EXTD))
		msr_put(MSR_APIC_BASE, b | APIC_BASE_EN | APIC_BASE_EXTD);
}

static void x2apic_choose(void)
{
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	int have = (c >> 21) & 1;
	int on = have && (msr_get(MSR_APIC_BASE) & APIC_BASE_EXTD);
	int off = cmdline_has("ranix.nox2apic") || cmdline_has("nox2apic");
	if (on) {
		x2apic = 1;
		kprintf(KERN_INFO "apic: x2APIC, left on by the firmware\n");
	} else if (have && !off) {
		x2apic = 1;
		kprintf(KERN_INFO "apic: x2APIC\n");
	} else {
		kprintf(KERN_INFO "apic: xAPIC (%s)\n", have ? "nox2apic" : "no x2APIC in CPUID");
	}
	x2apic_enter();
}

/* An interrupt that was on its way when the kernel before this one ended stays
 * in the APIC (kexec: Linux's timer, vector 0xEC) and would come with the first
 * sti. In service first, then pending; the 8259 is kept out meanwhile. */
static int lapic_dropped;
void lapic_drop(void)
{
	lapic_dropped++;
	lapic_write(LAPIC_EOI, 0);
}
__asm__(".text\nlapic_drop_stub:\n"
	"push %rax\n push %rcx\n push %rdx\n push %rsi\n push %rdi\n push %r8\n push %r9\n push %r10\n push %r11\n"
	"push %rbp\n mov %rsp, %rbp\n and $-16, %rsp\n cld\n call lapic_drop\n mov %rbp, %rsp\n pop %rbp\n"
	"pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdi\n pop %rsi\n pop %rdx\n pop %rcx\n pop %rax\n iretq\n");

static void lapic_drain(void)
{
	int waits = 0;
	for (uint32_t r = 0; r < 8; r++) {
		for (int n = 0; n < 32 && lapic_read(0x100 + r * 0x10); n++) lapic_drop();
	}
	for (uint32_t r = 0; r < 8; r++) waits |= lapic_read(0x200 + r * 0x10) != 0;
	if (waits) {
		uint64_t f = irq_save();
		lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
		lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
		idt_take_all(lapic_drop_stub);
		irq_restore(f);
	}
	if (lapic_dropped) kprintf(KERN_INFO "apic: %d interrupts left by the kernel before, dropped\n", lapic_dropped);
}

static void lapic_init_bsp(void)
{
	x2apic_choose();
	lapic = (volatile uint32_t *)ioremap(LAPIC_PHYS, 0x1000,
	                                     VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	lapic_write(LAPIC_SPIV, lapic_read(LAPIC_SPIV) | 0x100 | 0xFF);
	lapic_drain();
	/* Firmware is free to leave these masked. The 8259 reaches the BSP only
	 * through LINT0 as ExtINT, so without this no legacy IRQ arrives. */
	lapic_write(LAPIC_LVT_LINT0, LVT_DM_EXTINT);
	lapic_write(LAPIC_LVT_LINT1, LVT_DM_NMI);
}

static void io_delay(void)
{
	for (volatile int i = 0; i < 100000; i++)
		__asm__ volatile("nop");
}

/* Periodic LAPIC-timer init count for one TIMER_HZ tick, measured against the
 * PIT once on the BSP. Each CPU has its own local timer but they run at the
 * same frequency, so one calibration serves all. */
static uint32_t lapic_timer_initcnt;

static void lapic_timer_calibrate(void)
{
	if (!lapic || lapic_timer_initcnt) return;

	uint64_t flags = irq_save();
	lapic_write(LAPIC_TIMER_DIV, 0x3);                 /* divide by 16 */

	/* PIT channel 2, mode 0 (one-shot), count = 1/TIMER_HZ second. */
	uint16_t pit_cnt = (uint16_t)(1193182UL / TIMER_HZ);
	outb(0x61, (inb(0x61) & 0xFC) | 0x01);             /* gate on, speaker off */
	outb(0x43, 0xB0);                                  /* ch2, lo/hi, mode 0 */
	outb(0x42, pit_cnt & 0xFF);
	outb(0x42, pit_cnt >> 8);

	lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);
	uint64_t guard = 0;
	while (!(inb(0x61) & 0x20))                         /* wait PIT ch2 OUT high */
		if (++guard > 100000000UL) break;
	uint32_t remaining = lapic_read(LAPIC_TIMER_CUR);
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);

	lapic_timer_initcnt = 0xFFFFFFFF - remaining;
	/* From Sky Lake on, the local timer runs from the core crystal, which CPUID 15h
	 * names (or which is 24 MHz on the clients that leave it out). One PIT period
	 * measured it 0.4 % off on a Kaby Lake laptop: every sleep and the uptime ran slow. */
	{
		uint32_t a, b, c, d, max;
		__asm__ volatile("cpuid" : "=a"(max), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
		uint64_t crystal = 0;
		if (max >= 0x15) {
			__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x15), "c"(0));
			crystal = c;
			if (!crystal && a && b) {
				uint32_t a1, b1, c1, d1;
				__asm__ volatile("cpuid" : "=a"(a1), "=b"(b1), "=c"(c1), "=d"(d1) : "a"(1));
				uint32_t fam = (a1 >> 8) & 15, model = ((a1 >> 4) & 15) | ((a1 >> 12) & 0xF0);
				if (fam == 6 && (model == 0x4E || model == 0x5E || model == 0x8E || model == 0x9E ||
				                 model == 0xA5 || model == 0xA6))
					crystal = 24000000;
			}
		}
		uint32_t exact = crystal ? (uint32_t)(crystal / 16 / TIMER_HZ) : 0;
		uint32_t m = lapic_timer_initcnt;
		if (exact && exact > m - m / 50 && exact < m + m / 50) {
			kprintf(KERN_INFO "timer: lapic from the %lu Hz crystal (measured %u)\n",
			        (unsigned long)crystal, m);
			lapic_timer_initcnt = exact;
		}
	}
	irq_restore(flags);
	kprintf(KERN_INFO "timer: lapic %u ticks per %d Hz\n", lapic_timer_initcnt, TIMER_HZ);
}

/* One-shot mode: with a nanosecond clock (TSC or HPET) each CPU's timer is set
 * for whichever comes first, its next tick or its earliest fine wakeup
 * (hrtimer_next). Ticks keep their absolute times, so they do not drift; a
 * timer interrupt that comes for a wakeup does no tick work. Without such a
 * clock the timer stays periodic and sleeps end on the tick. */
struct lapic_tick {
	uint64_t due_ns;    /* its next tick */
	uint64_t set_for;   /* what the timer is set for; 0: nothing, or it has gone off */
	uint8_t  oneshot;   /* a CPU still periodic must not be re-armed */
	uint8_t  dl;        /* its LVT is in TSC-deadline mode */
};
static DEFINE_PER_CPU(struct lapic_tick, lapic_tick);

/* TSC-deadline mode (SDM 10.5.4.1): the timer fires when the TSC reaches the
 * value written to IA32_TSC_DEADLINE, so an end is set in one write with
 * nothing to convert or measure. Used when CPUID offers it and the TSC is the
 * clock, as Linux does; not on the parts whose early microcode loses deadlines
 * (Linux's deadline_match table: Haswell to Coffee Lake client parts below the
 * fixed revision; the server parts of those years are left on the counter).
 * Under a hypervisor the table does not apply. ranix.notscdeadline turns it off. */
#define MSR_TSC_DEADLINE   0x6E0
#define LVT_TSC_DEADLINE   (2U << 17)
static int tsc_deadline;   /* 0 not decided, 1 used, -1 not */


static int tsc_deadline_errata(void)
{
	static const struct { uint8_t model; uint32_t rev; } fixed[] = {
		{ 0x3C, 0x22 }, { 0x45, 0x20 }, { 0x46, 0x17 },   /* Haswell */
		{ 0x3D, 0x25 }, { 0x47, 0x17 },                   /* Broadwell */
		{ 0x4E, 0xB2 }, { 0x5E, 0xB2 },                   /* Skylake */
		{ 0x8E, 0x52 }, { 0x9E, 0x52 },                   /* Kaby Lake, Coffee Lake */
	};
	static const uint8_t server[] = { 0x3F, 0x4F, 0x56, 0x55 };
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
	if (b != 0x756E6547) return 0;   /* "Genu"ineIntel only */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	if (c & (1U << 31)) return 0;    /* a hypervisor's */
	uint32_t fam = (a >> 8) & 15, model = ((a >> 4) & 15) | ((a >> 12) & 0xF0);
	if (fam != 6) return 0;
	for (unsigned i = 0; i < sizeof(server); i++)
		if (model == server[i]) return 1;
	for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
		if (model != fixed[i].model) continue;
		msr_put(0x8B, 0);                              /* BIOS_SIGN_ID: the loaded revision, */
		__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));   /* after CPUID */
		uint32_t rev = (uint32_t)(msr_get(0x8B) >> 32);
		if (rev < fixed[i].rev) {
			kprintf(KERN_INFO "timer: no TSC-deadline, microcode 0x%x below 0x%x (erratum)\n", rev, fixed[i].rev);
			return 1;
		}
		return 0;
	}
	return 0;
}

static int tsc_deadline_ok(void)
{
	if (tsc_deadline) return tsc_deadline > 0;
	if (!tsc_now_ns()) return 0;   /* the boot CPU goes one-shot before the TSC is calibrated: later */
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	int have = (c >> 24) & 1;
	if (have && !cmdline_has("ranix.notscdeadline") && !tsc_deadline_errata()) {
		tsc_deadline = 1;
		kprintf(KERN_INFO "timer: TSC-deadline\n");
	} else {
		tsc_deadline = -1;
	}
	return tsc_deadline > 0;
}
static uint64_t lapic_cnt_per_ms;          /* local timer counts per ms of mono_ns, measured */

static uint64_t tick_period_ns(void)
{
	return 1000000000ULL / TIMER_HZ * (arch_get_cpu_ctx()->tick_slow ? TICK_SLOW : 1);
}

void arch_timer_reprogram(void)
{
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	if (!lt->oneshot) return;
	uint64_t now = mono_ns(), due = lt->due_ns, hr = hrtimer_program_at(now);
	uint64_t at = hr < due ? hr : due;
	/* set for it already: most sleeps end after the next tick, and setting it is
	 * an exit to the hypervisor in a guest */
	if (at == lt->set_for && at > now) return;
	lt->set_for = at;
	uint64_t delta = at > now ? at - now : 0;
	if (delta < 2000) delta = 2000;   /* not sooner than the interrupt can be taken */
	if (!lt->dl && tsc_deadline_ok()) {   /* this CPU's first end since the TSC is the clock */
		lapic_write(LAPIC_LVT_TIMER, VEC_LAPIC_TIMER | LVT_TSC_DEADLINE);
		__asm__ volatile("mfence" ::: "memory");   /* the LVT write before the deadline (SDM 10.5.4.1) */
		lt->dl = 1;
	}
	if (lt->dl) {
		/* the store that set this end must be seen before the timer (Linux: an
		 * MFENCE; LFENCE pair before the WRMSR, which does not order them) */
		__asm__ volatile("mfence; lfence" ::: "memory");
		msr_put(MSR_TSC_DEADLINE, tsc_at_ns(now + delta));
		return;
	}
	uint64_t cnt = delta * lapic_cnt_per_ms / 1000000ULL;
	if (cnt < 1) cnt = 1;
	if (cnt > 0xFFFFFFFFULL) cnt = 0xFFFFFFFFULL;
	lapic_write(LAPIC_TIMER_INIT, (uint32_t)cnt);
}

/* This CPU's timer to one-shot, once a nanosecond clock (TSC or HPET) is there:
 * the BSP starts before ACPI has found the HPET, and switches on a later tick. */
/* The local timer's rate against the clock the ends are on (mono_ns), measured
 * once over 2 ms: the PIT- or crystal-derived count is a little off (KVM's is
 * 1.4 %), and a one-shot set with it fires that much late, 350 us on 25 ms. */
static void lapic_measure_rate(void)
{
	uint64_t f = irq_save();
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);
	uint64_t t0 = mono_ns();
	uint32_t c0 = lapic_read(LAPIC_TIMER_CUR);
	while (mono_ns() - t0 < 2000000ULL) { }
	uint32_t c1 = lapic_read(LAPIC_TIMER_CUR);
	uint64_t t1 = mono_ns();
	irq_restore(f);
	uint64_t r = (uint64_t)(c0 - c1) * 1000000ULL / (t1 - t0);
	uint64_t m = lapic_timer_initcnt;   /* trust it only near the calibrated one */
	lapic_cnt_per_ms = (r > m - m / 10 && r < m + m / 10) ? r : m;
	kprintf(KERN_INFO "timer: one-shot, lapic %lu counts per ms of the clock\n", (unsigned long)lapic_cnt_per_ms);
}

static int lapic_go_oneshot(void)
{
	if (!tsc_now_ns() && !hpet_now_ns()) return 0;
	if (!lapic_cnt_per_ms) lapic_measure_rate();   /* once, on the first CPU to switch */
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	lt->due_ns = mono_ns() + tick_period_ns();
	lt->oneshot = 1;
	hrtimer_on = 1;
	lt->dl = 0;
	lt->set_for = 0;
	lapic_write(LAPIC_LVT_TIMER, VEC_LAPIC_TIMER);   /* one-shot; arch_timer_reprogram moves it to TSC-deadline */
	arch_timer_reprogram();
	return 1;
}

/* Start this CPU's local timer. Calibrates lazily on first use. */
void lapic_timer_start(void)
{
	if (!lapic) return;
	if (!lapic_timer_initcnt) lapic_timer_calibrate();
	if (!lapic_timer_initcnt) return;
	lapic_write(LAPIC_TIMER_DIV, 0x3);
	if (lapic_go_oneshot()) return;
	lapic_write(LAPIC_LVT_TIMER, VEC_LAPIC_TIMER | LVT_TIMER_PERIODIC);
	lapic_write(LAPIC_TIMER_INIT, lapic_timer_initcnt);
}

void arch_tick_slow(int slow)
{
	if (!lapic || !lapic_timer_initcnt) return;
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	if (lt->oneshot) {   /* tick_slow is already set: the next tick moves */
		lt->due_ns = mono_ns() + tick_period_ns();
		arch_timer_reprogram();
		return;
	}
	lapic_write(LAPIC_TIMER_INIT, lapic_timer_initcnt * (slow ? TICK_SLOW : 1));
}

/* Move the BSP's global tick from the PIT to its LAPIC timer, so the tick
 * survives chipsets that gate the 8254 and shares one path with the APs. On any
 * failure the PIT stays in charge. */
void lapic_bsp_tick_takeover(void)
{
	if (!lapic) lapic_init_bsp();
	lapic_timer_calibrate();
	if (!lapic_timer_initcnt || lapic_timer_initcnt == 0xFFFFFFFF) {
		lapic_timer_initcnt = 0;
		kprintf(KERN_WARN "timer: lapic calibration failed, keeping pit tick\n");
		return;
	}
	pic8259_mask(0);
	lapic_timer_start();
}

/* ── Suspend (arch/x86_64/sleep.c) ───────────────────────────────────────── */

void lapic_timer_mask(void)
{
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	lt->dl = 0;
	lt->set_for = 0;
	if (lapic) lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
}

/* For another kernel (kexec): no interrupt of this APIC's own any more. */
void lapic_quiet(void)
{
	cpu_unwatch();
	lapic_timer_mask();
	if (lapic) lapic_write(LAPIC_LVT_PERF, LVT_MASKED);
}

/* The BSP's timer while it sleeps in s2idle: one shot after ns (the poll for a
 * button that has no SCI), or none with ns = 0. No tick work is done for it. */
void lapic_sleep_arm(uint64_t ns)
{
	if (!lapic || !lapic_cnt_per_ms) return;
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	lt->dl = 0;   /* a count again */
	lt->set_for = 0;
	lapic_write(LAPIC_LVT_TIMER, ns ? VEC_LAPIC_TIMER : LVT_MASKED);
	lapic_write(LAPIC_TIMER_DIV, 0x3);
	if (ns && tsc_deadline_ok()) {   /* what this CPU's idle has always been ended by */
		lapic_write(LAPIC_LVT_TIMER, VEC_LAPIC_TIMER | LVT_TSC_DEADLINE);
		__asm__ volatile("mfence; lfence" ::: "memory");
		msr_put(MSR_TSC_DEADLINE, tsc_at_ns(mono_ns() + ns));
		return;
	}
	uint64_t cnt = ns * lapic_cnt_per_ms / 1000000ULL;
	if (cnt > 0xFFFFFFFFULL) cnt = 0xFFFFFFFFULL;
	lapic_write(LAPIC_TIMER_INIT, ns ? (uint32_t)(cnt ? cnt : 1) : 0);
}

/* After S3 the local APIC is reset: the BSP's as at boot (the APs set theirs in
 * arch_secondary_init's path, which their resume repeats). */
void lapic_resume_cpu(void)
{
	if (!lapic) return;
	x2apic_enter();   /* S3 brings it back as xAPIC */
	lapic_write(LAPIC_SPIV, lapic_read(LAPIC_SPIV) | 0x100 | 0xFF);
	if (arch_get_cpu_ctx()->cpu_id == 0) {
		lapic_write(LAPIC_LVT_LINT0, LVT_DM_EXTINT);
		lapic_write(LAPIC_LVT_LINT1, LVT_DM_NMI);
	}
}

/* INIT: the CPU stops wherever it is and waits for a SIPI */
static void lapic_init_ipi(uint32_t apic_id)
{
	lapic_icr(apic_id, ICR_INIT | ICR_ASSERT | ICR_LEVEL);
	io_delay();
	lapic_icr(apic_id, ICR_INIT | ICR_LEVEL);
	io_delay();
}

/* An AP back from S3: INIT, then SIPI to the wake page (sleep.c fills it). */
void arch_smp_wake_cpu(int cpu_id, uint64_t page_phys)
{
	uint32_t apic_id = cpu_apic_id[cpu_id];
	lapic_init_ipi(apic_id);
	for (int i = 0; i < 2; i++) {
		lapic_icr(apic_id, ICR_SIPI | (uint32_t)(page_phys >> 12));
		io_delay();
	}
}

/* Vector 0xF3: park this CPU for a sleep (sleep.c). */
void arch_smp_park_send(int cpu_id)
{
	if (!lapic) return;
	lapic_icr(cpu_apic_id[cpu_id], ICR_FIXED | 0xF3);
}

/* Vector 0xF1 handler — scheduler tick. The BSP's carries the global tick. */
void lapic_timer_irq(void)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	kstat_inc(KSTAT_LOC);
	if (sleep_frozen && c->cpu_id == 0) {   /* asleep: no tick, no timers; the loop looks */
		sleep_timer_fired = 1;
		lapic_write(LAPIC_EOI, 0);
		return;
	}
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	if (!lt->oneshot) {
		if (c->cpu_id == 0) tick_notify();
		else tick_notify_local();
		if (lapic_timer_initcnt) lapic_go_oneshot();   /* the clock may have come since */
		lapic_write(LAPIC_EOI, 0);
		return;
	}
	lt->set_for = 0;
	uint64_t now = mono_ns();
	uint64_t *due = &lt->due_ns;
	if (now + 20000 >= *due) {   /* the tick (a few us early is the tick, not a second interrupt) */
		*due += tick_period_ns();
		if (*due <= now) *due = now + tick_period_ns();   /* fell behind: no burst */
		if (c->cpu_id == 0) tick_notify();
		else tick_notify_local();
	}
	hrtimer_run(mono_ns());
	arch_timer_reprogram();
	lapic_write(LAPIC_EOI, 0);
}


/* The firmware's CPU list as found, by slot: the trampoline looks a starting AP
 * up here. cpu_apic_id[] is by cpu id and is renumbered when a CPU is left out
 * (arch_smp_cpu_assign), this copy never changes. */
static uint32_t cpu_boot_apic_id[MAX_CPUS];

/* Written once, before the first AP starts, and the same for every AP: each one
 * looks its own slot up by APIC id (trampoline.S), so a late AP can never pick
 * up the slot or stack meant for the AP started after it. */
static void setup_trampoline(void)
{
	static int done;
	if (done) return;
	done = 1;

	int n = arch_smp_cpu_count();
	if (n > MAX_CPUS) n = MAX_CPUS;
	for (int i = 0; i < n; i++)
		cpu_boot_apic_id[i] = cpu_apic_id[i];

	uint64_t tramp_virt = PHYS_TO_VIRT(TRAMP_PHYS);
	size_t   len = (size_t)(trampoline_end - trampoline_start);
	memcpy((void *)tramp_virt, trampoline_start, len);

	uint8_t *data = (uint8_t *)(tramp_virt + DATA_OFF);

	/* Top-level table the AP loads into CR3 — PML5 under 5-level, else PML4.
	 * Same VIRT_TO_PHYS convention as the BSP path that already boots APs. */
	uint64_t pml4_phys = arch_vm_la57() ? VIRT_TO_PHYS((uint64_t)pml5)
	                                   : VIRT_TO_PHYS((uint64_t)pml4);

	*(uint64_t *)(data + TDATA_PML4)    = pml4_phys;
	*(uint64_t *)(data + TDATA_APICIDS) = (uint64_t)cpu_boot_apic_id;
	*(uint64_t *)(data + TDATA_KSTACKS) = (uint64_t)ap_kstacks;
	*(uint32_t *)(data + TDATA_NCPUS)   = (uint32_t)n;
	*(uint32_t *)(data + TDATA_KSSIZE)  = (uint32_t)KSTACK_SIZE;
	__asm__ volatile("mfence" ::: "memory");
}

/* IPIs, NMIs and S3 wake-up address a cpu id through cpu_apic_id[]: point it at
 * the slot's APIC */
int arch_smp_cpu_assign(int id, int slot)
{
	setup_trampoline();
	if (id < 0 || slot < 0 || id >= MAX_CPUS || slot >= MAX_CPUS) return -1;
	cpu_apic_id[id] = cpu_boot_apic_id[slot];
	return 0;
}

void arch_smp_boot_cpu(int slot)
{
	if (!lapic) lapic_init_bsp();
	lapic_timer_calibrate();   /* once, on the BSP, before any AP starts */

	setup_trampoline();

	uint32_t apic_id = cpu_boot_apic_id[slot];

	/* INIT-SIPI-SIPI sequence per Intel spec */
	lapic_init_ipi(apic_id);

	lapic_icr(apic_id, ICR_SIPI | (TRAMP_PHYS >> 12));
	io_delay();
	lapic_icr(apic_id, ICR_SIPI | (TRAMP_PHYS >> 12));
}

int arch_smp_boot_restarts(void) { return 1; }

void arch_smp_reset_cpu(int slot)
{
	lapic_init_ipi(cpu_boot_apic_id[slot]);
	uint64_t end = mono_ns() + 10000000ULL;   /* the 10 ms Intel's manual gives it to stop */
	while (mono_ns() < end) cpu_relax();
}

void arch_secondary_init(int cpu_id)
{
	cpu_context_t *cpu = all_cpus[cpu_id];

	/* Set both GS_BASE and KERNEL_GS_BASE */
	uint64_t gs_base = (uint64_t)cpu;
	__asm__ volatile(
		"movl $0xC0000101, %%ecx\n"
		"movq %0, %%rax\n"
		"movq %%rax, %%rdx\n"
		"shrq $32, %%rdx\n"
		"wrmsr\n"
		"movl $0xC0000102, %%ecx\n"
		"wrmsr\n"
		:: "r"(gs_base) : "rax", "ecx", "rdx"
	);
	seg_forget();   /* KERNEL_GS_BASE holds the kernel's now, not a task's */

	/* Load per-CPU GDT and shared IDT */
	gdt_init(cpu_id);
	idt_load();

	/* Enable SSE; CR0.WP so ring-0 stores honour the read-only PTE bit (see
	 * arch_cpu_init — kernel writes to COW user pages must fault, not write through). */
	uint64_t cr0, cr4_val;
	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
	cr0 &= ~(1ULL << 2);
	cr0 |= (1ULL << 1) | (1ULL << 16);
	__asm__ volatile("mov %0, %%cr0" :: "r"(cr0));
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4_val));
	cr4_val |= (3ULL << 9);
	/* The entry stubs touch ymm on every CPU once the boot CPU has switched AVX on */
	arch_pat_init();
	arch_hwp_init();
	if (avx_on) cr4_val |= (1ULL << 18);
	/* SMEP as on the boot CPU: the APs ran without it, so a kernel jump into a
	 * user page faulted only on CPU 0 */
	if (smep_on) cr4_val |= (1ULL << 20);
	__asm__ volatile("mov %0, %%cr4" :: "r"(cr4_val));
	if (avx_on)
		__asm__ volatile("xsetbv" :: "a"(7), "d"(0), "c"(0));

	/* Enable AP LAPIC so it can receive IPIs (in the boot CPU's mode) */
	if (lapic) {
		x2apic_enter();
		lapic_write(LAPIC_SPIV, lapic_read(LAPIC_SPIV) | 0x100 | 0xFF);
	}

	/* Enable syscall instruction on this AP (EFER.SCE + LSTAR/STAR/SFMASK) */
	arch_syscall_init();

	/* Per-CPU periodic timer — the PIT only reaches the BSP, so without this a
	 * task on a secondary is never preempted and never returns to the kernel to
	 * take a pending signal. */
	lapic_timer_start();
}

void lapic_eoi(void)
{
	lapic_write(LAPIC_EOI, 0);
}

uint32_t lapic_self_id(void)
{
	return x2apic ? lapic_read(LAPIC_ID) : lapic_read(LAPIC_ID) >> 24;   /* x2APIC: all 32 bits */
}

void arch_smp_ipi_send(int cpu_id)
{
	if (!lapic) return;
	lapic_icr(cpu_apic_id[cpu_id], ICR_FIXED | 0xF0);
}

/* NMI to every CPU but this one (ICR shorthand "all excluding self",
 * delivery mode NMI): exc_dispatch calls kpanic_stop_check */
int arch_smp_stop_others(void)
{
	if (!lapic) return 0;
	lapic_icr(0, 0x000C0000u | 0x400u | ICR_ASSERT);
	return 1;
}

void arch_smp_ipi_ack(void)
{
	if (lapic) lapic_write(LAPIC_EOI, 0);
}

/*
 * Cross-CPU TLB shootdown (vector 0xF2). x86 invlpg/CR3 are CPU-local, so a
 * PTE downgrade (unmap, COW write-protect, mprotect) leaves the CPUs that run
 * other threads of the address space with stale TLB entries, and such a thread
 * could keep writing through one. Each of those CPUs is interrupted and drops
 * the entries before the caller goes on.
 *
 * Only they are: a CPU's vm_tag names the space its CR3 has loaded, and one that
 * loads the space later starts without its entries (arch_vm_switch). The tag is
 * written before CR3, and read here after the page table was changed, so a CPU
 * not seen with the tag walks the changed table.
 *
 * Requests of different CPUs do not wait for each other. A request sits in a
 * slot of its own; every CPU has an inbox, a word with a bit per slot. A target
 * takes the whole word at once, flushes, and counts itself off in each slot it
 * found there; an inbox that was not empty has its interrupt on the way already.
 *
 * The body runs with interrupts on: a CPU that waits here still answers the
 * others, and a target with interrupts off is in a short spin_lock_irq section.
 * Callers MUST NOT hold a spinlock a target may be spinning on with interrupts
 * off (vs->fault_lock above all): it could not answer.
 */
#define VEC_TLB_SHOOTDOWN 0xF2
#define TLB_SLOTS         64    /* the bits of an inbox */
#define TLB_PAGES_MAX     32    /* more pages than this: the whole TLB goes, cheaper than one by one */

static struct tlb_req {
	volatile uint32_t busy;
	volatile uint32_t left;     /* targets that have not flushed yet */
	uint32_t          tag;      /* the space, or 0 for the kernel's own mappings */
	uint64_t          start, end;
} __attribute__((aligned(64))) tlb_reqs[TLB_SLOTS];

static void tlb_flush_local(void)
{
	uint64_t cr3;
	__asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
}

/* Vector 0xF2 handler: drop what the requests in this CPU's inbox name. */
void tlb_shootdown_handler(void)
{
	kstat_inc(KSTAT_TLB);
	cpu_context_t *c = arch_get_cpu_ctx();
	uint64_t in = __atomic_exchange_n(&c->tlb_inbox, 0, __ATOMIC_SEQ_CST), m;
	int whole = 0;
	for (m = in; m && !whole; m &= m - 1) {
		const struct tlb_req *r = &tlb_reqs[__builtin_ctzll(m)];
		if (r->tag && r->tag != c->vm_tag) continue;   /* switched away since: CR3 was loaded */
		whole = r->end <= r->start || r->end - r->start > TLB_PAGES_MAX * PAGE_SIZE;
		for (uint64_t va = r->start; !whole && va < r->end; va += PAGE_SIZE)
			__asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
	}
	if (whole) tlb_flush_local();
	for (m = in; m; m &= m - 1)
		atomic_sub_fetch32(&tlb_reqs[__builtin_ctzll(m)].left, 1);
	if (lapic) lapic_write(LAPIC_EOI, 0);
}

/* A free slot, taken. Each CPU has at most one request out, so only a machine
 * with more CPUs than slots can find them all in use. */
static struct tlb_req *tlb_req_get(int self)
{
	for (uint32_t i = (uint32_t)self;; i++) {
		struct tlb_req *r = &tlb_reqs[i % TLB_SLOTS];
		if (!r->busy && !__atomic_exchange_n(&r->busy, 1, __ATOMIC_ACQUIRE)) return r;
		cpu_relax();
	}
}

/* A CPU that has not looked at request r yet, or -1. */
static int tlb_late(const struct tlb_req *r)
{
	for (int i = 0; i < smp_ncpus; i++)
		if (all_cpus[i] && (all_cpus[i]->tlb_inbox >> (r - tlb_reqs)) & 1) return i;
	return -1;
}

/* The other CPUs that have space tag loaded (0: all of them) drop their entries
 * for [start, end), all entries when the range is empty. */
void arch_tlb_shootdown(uint32_t tag, uint64_t start, uint64_t end)
{
	if (!lapic || smp_ncpus <= 1) return;

	uint64_t f = irq_save();
	/* Turning IRQs on under a caller's IRQ-off spinlock lets the timer tick
	 * take that same lock on this CPU. Callers must drop such locks first. */
	if (!(f & 0x200) && spin_held_count() > 0) {
		spin_note_violation(tlb_reqs, __builtin_return_address(0));
		static int told;
		if (told++ < 3) {          /* who holds what: the note alone names only us */
			kprintf(KERN_ERR "tlb: shootdown with IRQs off under a lock, from %p %p\n",
			        __builtin_return_address(0), __builtin_return_address(1));
			spin_dump_held();
		}
	}
	irq_enable();
	smp_mb();      /* the changed page table before the tags */

	int self = (int)arch_get_cpu_ctx()->cpu_id;
	struct tlb_req *r = NULL;
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (i == self || !c || !c->online) continue;
		if (tag && __atomic_load_n(&c->vm_tag, __ATOMIC_RELAXED) != tag) continue;
		if (!r) {
			r = tlb_req_get(self);
			r->tag = tag; r->start = start & PAGE_MASK; r->end = end; r->left = 0;
		}
		atomic_fetch_add32(&r->left, 1);
		if (!__atomic_fetch_or(&c->tlb_inbox, 1ULL << (r - tlb_reqs), __ATOMIC_SEQ_CST))
			lapic_icr(cpu_apic_id[i], ICR_FIXED | VEC_TLB_SHOOTDOWN);
	}
	/* A target answers within a bounded spin_lock_irq window, or at once in user
	 * mode, a syscall's body or an idle halt; the guard only avoids a hard wedge
	 * during bring-up. A slot given up on is never used again: its late target
	 * would count itself off in somebody else's request. */
	uint64_t t = 0;
	while (r && r->left) {
		cpu_relax();
		if (++t <= 5000000000UL) continue;
		int late = tlb_late(r);
		if (cpu_off_host(late)) {
			kprintf(KERN_WARN "smp: tlb shootdown waits on for cpu%d, which the hypervisor is not running\n", late);
			t = 0;
		} else if (r->left) {
			kprintf(KERN_ERR "smp: tlb shootdown stuck, %u acks pending\n", r->left);
			r = NULL;
		}
	}
	if (r) __atomic_store_n(&r->busy, 0, __ATOMIC_RELEASE);
	irq_restore(f);
}

/* the ACPI MADT: one enabled Local APIC per CPU */
int arch_smp_cpu_count(void)
{
	int n = acpi_detect_cpus();
	return n > 0 ? n : 1;
}

/* the real-mode trampoline loads its own CR3 */
void arch_smp_ap_roots(uint64_t *root0, uint64_t *root1)
{
	*root0 = 0;
	*root1 = 0;
}

/*
 * A CPU asked by another whether it runs (arch_cpu_runs), and one that takes no
 * tick asked why (arch_cpu_probe, for kernel/sched.c wd_check). Time alone
 * cannot tell an IRQ-off loop from a timer that is not armed, a LAPIC whose
 * in-service register blocks the tick, or a vCPU the host does not run. An NMI
 * gets through all of them but the last: the CPU writes down where it was and
 * its timer and interrupt state, and the observer prints it. No answer to the
 * NMI is itself the answer for the last case.
 *
 * A question is open while asked is one ahead of answered. Several CPUs may ask
 * at once: who opens the question sends its NMI, and the answer is for all who
 * wait. A question left behind by one that gave up stays open, so its NMI is
 * known when it comes at last. After PROBE_AGAIN_NS another is sent, since the
 * first can be lost with the CPU's state (S3); spare says there may be two.
 */
#define MSR_TSC_DEADLINE_RD 0x6E0
#define PROBE_AGAIN_NS 1000000000ULL
#define PROBE_TURNS (1ULL << 28)   /* if the clock does not move */
struct cpu_probe {
	volatile uint32_t asked, answered;
	volatile uint64_t sent;      /* the clock at the last NMI */
	volatile int spare;
	uint64_t rip, cs, rflags;
	uint32_t isr[8], irr[8], tpr, ppr, lvt, init, cur;
	uint64_t dl, tsc, due, now;
};
static DEFINE_PER_CPU(struct cpu_probe, cpu_probes);

/* NMI path (exc_dispatch): 1 when the NMI was a probe's. */
int arch_cpu_probe_nmi(arch_context_t *ctx)
{
	struct cpu_probe *p = this_cpu_ptr(&cpu_probes);
	struct lapic_tick *lt = this_cpu_ptr(&lapic_tick);
	uint32_t asked = p->asked;
	if (asked == p->answered) return __atomic_exchange_n(&p->spare, 0, __ATOMIC_ACQ_REL);
	p->rip = ctx->rip; p->cs = ctx->cs; p->rflags = ctx->rflags;
	for (int i = 0; i < 8; i++) {
		p->isr[i] = lapic_read(0x100 + 0x10 * (uint32_t)i);
		p->irr[i] = lapic_read(0x200 + 0x10 * (uint32_t)i);
	}
	p->tpr = lapic_read(0x080); p->ppr = lapic_read(0x0A0);
	p->lvt = lapic_read(LAPIC_LVT_TIMER);
	p->init = lapic_read(LAPIC_TIMER_INIT); p->cur = lapic_read(LAPIC_TIMER_CUR);
	p->dl = lt->dl ? msr_get(MSR_TSC_DEADLINE_RD) : 0;
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	p->tsc = ((uint64_t)hi << 32) | lo;
	p->due = lt->due_ns; p->now = mono_ns();
	__atomic_store_n(&p->answered, asked, __ATOMIC_RELEASE);
	return 1;
}

/* 1: cpu answered a question within ns. */
static int cpu_ask(int cpu, uint64_t ns)
{
	struct cpu_probe *p = per_cpu_ptr(&cpu_probes, cpu);
	uint32_t was = p->answered;
	uint64_t t0 = mono_ns(), sent = p->sent;
	int send = 0;
	if (atomic_cmpxchg32(&p->asked, was, was + 1) == was) {
		p->sent = t0;
		send = 1;
	} else if (t0 - sent > PROBE_AGAIN_NS && atomic_cmpxchg64(&p->sent, sent, t0) == sent) {
		p->spare = 1;
		send = 1;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (send) lapic_icr(cpu_apic_id[cpu], LVT_DM_NMI);   /* delivery mode NMI, vector ignored */
	for (uint64_t n = 0; __atomic_load_n(&p->answered, __ATOMIC_ACQUIRE) == was; n++) {
		if (mono_ns() - t0 > ns || n > PROBE_TURNS) return 0;
		__asm__ volatile("pause" ::: "memory");
	}
	return 1;
}

int arch_cpu_runs(int cpu, uint64_t ns)
{
	if ((!lapic && !x2apic) || cpu < 0 || cpu >= smp_ncpus) return -1;
	return cpu_ask(cpu, ns);
}

static void cpu_probe_print_vecs(const char *name, const uint32_t *w)
{
	kprintf(" %s", name);
	int any = 0;
	for (int i = 0; i < 256; i++)
		if (w[i / 32] & (1u << (i % 32))) { kprintf("%s%02x", any ? "," : "=", i); any = 1; }
	if (!any) kprintf("=-");
}

/* From the observer: three NMIs 20 ms apart, each answer on one line. 1 when
 * the CPU answered, 0 when it did not: a CPU takes an NMI whatever it runs,
 * IRQs off included, so no answer means it is not running at all. On bare
 * metal that is a dead CPU; under a hypervisor (CPUID.1:ECX[31]) it is a vCPU
 * the host does not run, and the guest cannot wedge or mend that. */
int arch_cpu_probe(int cpu)
{
	if ((!lapic && !x2apic) || cpu < 0 || cpu >= smp_ncpus) return -1;
	uint32_t id[4];
	x86_cpuid(1, 0, id);
	int virt = (id[2] >> 31) & 1;
	struct cpu_probe *p = per_cpu_ptr(&cpu_probes, cpu);
	for (int s = 0; s < 3; s++) {
		if (!cpu_ask(cpu, 100000000ULL)) {
			kprintf(KERN_ERR "probe: cpu%d did not answer an NMI in 100 ms: not running%s\n", cpu,
			        virt ? " (a vCPU the hypervisor is not running)" : "");
			return virt ? 0 : 2;
		}
		uint64_t off = 0;
		const char *s_ = ksym_lookup(p->rip, &off);
		kprintf(KERN_ERR "probe: cpu%d at ", cpu);
		if (s_ && (p->cs & 3) == 0) kprintf("%s+0x%lx", s_, (unsigned long)off);
		else kprintf("%p", (void *)p->rip);
		kprintf(" %s IF=%d tpr=%x ppr=%x", (p->cs & 3) ? "user" : "kernel",
		        (int)((p->rflags >> 9) & 1), p->tpr, p->ppr);
		cpu_probe_print_vecs("isr", p->isr);
		cpu_probe_print_vecs("irr", p->irr);
		kprintf(" lvt=%x init=%u cur=%u", p->lvt, p->init, p->cur);
		if (per_cpu(lapic_tick, cpu).dl)
			kprintf(" deadline %s%ld kcycles", p->dl ? "in " : "off ",
			        p->dl ? (long)((int64_t)(p->dl - p->tsc) / 1000) : 0L);
		kprintf(" tick due in %ld us\n", (long)((int64_t)(p->due - p->now) / 1000));
		uint64_t t1 = mono_ns();
		while (mono_ns() - t1 < 20000000ULL) __asm__ volatile("pause" ::: "memory");
	}
	return 1;
}
