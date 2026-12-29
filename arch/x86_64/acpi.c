/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/cpuid.h>
#include <uapi/types.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/smp.h>
#include <asm/mmu.h>
#include <asm/io.h>
#include <kernel/proc.h>
#include <kernel/board.h>
#include <kernel/hwdiag.h>
#include <kernel/watchdog.h>
#include <kernel/time.h>
#include <asm/cpu.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/sleep.h>
#include <kernel/sync.h>
#include <kernel/lib/fwcheck.h>

/* ── CMOS / RTC ("BIOS clock") → Unix epoch seconds ───────────── */
/* The register is named at one port and moved at the other: nobody else in between
 * (the time read by any program, the alarm and its interrupt in sleep.c). */
static spinlock_t cmos_lock = SPINLOCK_INIT;

uint8_t cmos_read(uint8_t reg)
{
	uint64_t f = spin_lock_irq(&cmos_lock);
	outb(0x70, reg);
	uint8_t v = inb(0x71);
	spin_unlock_irq(&cmos_lock, f);
	return v;
}

void cmos_write(uint8_t reg, uint8_t val)
{
	uint64_t f = spin_lock_irq(&cmos_lock);
	outb(0x70, reg);
	outb(0x71, val);
	spin_unlock_irq(&cmos_lock, f);
}

static uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v & 0x0F) + (v >> 4) * 10); }

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

struct rsdp;
static struct rsdp *find_rsdp(void);
static void *find_table(struct rsdp *r, const char *sig);
static uint8_t *fadt_get(struct rsdp *r);
#define FADT_CENTURY 108          /* CMOS index of the century, 0 if the RTC has none */

/* Where the century is kept, as the FADT says (Linux: acpi_gbl_FADT.century). Not
 * every board keeps one, and there 0x32 is some other byte of the firmware's
 * NVRAM: reading it gives a wrong year, writing it breaks a firmware setting. */
static uint8_t rtc_century_reg(void)
{
	static int known;
	static uint8_t reg;
	if (known) return reg;
	known = 1;
	struct rsdp *r = find_rsdp();
	uint8_t *f = r ? fadt_get(r) : NULL;
	if (f && ((const uint32_t *)f)[1] > FADT_CENTURY) reg = f[FADT_CENTURY];
	if (reg < 0x0E || reg > 0x7F) reg = 0;   /* inside the clock's own registers, or past the bank */
	if (reg) kprintf(KERN_INFO "rtc: century in CMOS 0x%x (FADT)\n", reg);
	else     kprintf(KERN_INFO "rtc: no century register (FADT), years taken as 20yy\n");
	return reg;
}

struct cmos_time { uint8_t s, mi, h, d, mo, y, cent; };

static void cmos_time_read(struct cmos_time *t, uint8_t creg)
{
	for (int i = 0; i < 1000000; i++) if (!(cmos_read(0x0A) & 0x80)) break;
	t->s = cmos_read(0x00); t->mi = cmos_read(0x02); t->h = cmos_read(0x04);
	t->d = cmos_read(0x07); t->mo = cmos_read(0x08); t->y = cmos_read(0x09);
	t->cent = creg ? cmos_read(creg) : 0;
}

int64_t arch_rtc_read(void)
{
	/* an update may land between two registers (23:59:59 read as 00:59:59 of the
	 * same day): read until two passes agree, as Linux mc146818_get_time */
	uint8_t creg = rtc_century_reg();
	struct cmos_time a, b;
	cmos_time_read(&a, creg);
	for (int i = 0; i < 10; i++) {
		cmos_time_read(&b, creg);
		if (!memcmp(&a, &b, sizeof(a))) break;
		a = b;
	}
	uint8_t s = a.s, mi = a.mi, h = a.h, d = a.d, mo = a.mo, y = a.y, cent = a.cent;
	uint8_t regb = cmos_read(0x0B);
	if (!(regb & 0x04)) { /* BCD → binary */
		s = bcd2bin(s); mi = bcd2bin(mi);
		h = (uint8_t)(((h & 0x0F) + ((h & 0x70) >> 4) * 10) | (h & 0x80));
		d = bcd2bin(d); mo = bcd2bin(mo); y = bcd2bin(y); cent = bcd2bin(cent);
	}
	if (!(regb & 0x02) && (h & 0x80)) h = (uint8_t)(((h & 0x7F) % 12) + 12); /* 12h PM */
	else if (!(regb & 0x02))          h = (uint8_t)(h % 12);
	int64_t year = (cent >= 19 && cent <= 21) ? (int64_t)cent * 100 + y : 2000 + y;
	if (mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
	int64_t days = days_from_civil(year, mo, d);
	return days * 86400 + (int64_t)h * 3600 + (int64_t)mi * 60 + s;
}

static uint8_t bin2bcd(unsigned v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

/* persist epoch seconds to the CMOS RTC (hwclock --systohc) */
void arch_rtc_write(int64_t epoch)
{
	if (epoch <= 0) return;
	int64_t days = epoch / 86400, rem = epoch % 86400;
	unsigned hh = (unsigned)(rem / 3600), mm = (unsigned)((rem % 3600) / 60), ss = (unsigned)(rem % 60);
	/* civil_from_days (inverse of days_from_civil) */
	int64_t z = days + 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = (int64_t)yoe + era * 400;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	unsigned dd = doy - (153 * mp + 2) / 5 + 1;
	unsigned mo = mp < 10 ? mp + 3 : mp - 9;
	y += (mo <= 2);

	uint8_t regb = cmos_read(0x0B);
	int bcd = !(regb & 0x04);
	cmos_write(0x0B, (uint8_t)(regb | 0x80));   /* SET: halt updates during write */
	cmos_write(0x00, bcd ? bin2bcd(ss) : (uint8_t)ss);
	cmos_write(0x02, bcd ? bin2bcd(mm) : (uint8_t)mm);
	cmos_write(0x04, bcd ? bin2bcd(hh) : (uint8_t)hh);
	cmos_write(0x07, bcd ? bin2bcd(dd) : (uint8_t)dd);
	cmos_write(0x08, bcd ? bin2bcd(mo) : (uint8_t)mo);
	cmos_write(0x09, bcd ? bin2bcd((unsigned)(y % 100)) : (uint8_t)(y % 100));
	uint8_t creg = rtc_century_reg();
	if (creg) cmos_write(creg, bcd ? bin2bcd((unsigned)(y / 100)) : (uint8_t)(y / 100));
	cmos_write(0x0B, regb);                     /* clear SET: resume */
}

struct rsdp {
	char     signature[8];      /* "RSD PTR " */
	uint8_t  checksum;
	char     oemid[6];
	uint8_t  revision;          /* 0 = ACPI 1.0, >=2 = ACPI 2.0+ */
	uint32_t rsdt_addr;
	uint32_t length;
	uint64_t xsdt_addr;
	uint8_t  ext_checksum;
	uint8_t  reserved[3];
} __attribute__((packed));

struct sdt_header {
	char     signature[4];
	uint32_t length;
	uint8_t  revision;
	uint8_t  checksum;
	char     oemid[6];
	char     oem_table_id[8];
	uint32_t oem_revision;
	uint32_t creator_id;
	uint32_t creator_revision;
} __attribute__((packed));

struct madt {
	struct sdt_header h;
	uint32_t local_apic_addr;
	uint32_t flags;
	uint8_t  entries[];
} __attribute__((packed));

#define MADT_LAPIC    0   /* Processor Local APIC */
#define MADT_X2APIC   9   /* Processor Local x2APIC */

uint64_t mb2_get_rsdp(void);
uint32_t mb2_get_rsdp_len(void);

/* APIC IDs of detected CPUs, logical index -> physical APIC id. Index 0 is the
 * BSP. Filled by acpi_detect_cpus; arch_smp_boot_cpu/IPI use these as the LAPIC
 * destination rather than assuming apic_id == logical index. */
uint32_t cpu_apic_id[MAX_CPUS];
static int acpi_ncpus = 0;

/* Every table the firmware hands over is checked before use, as Linux's
 * ACPICA does (kernel/lib/fwcheck.c): the RSDP by its checksums, a table by
 * a header that is whole (36 bytes or more) and a length the walks stay
 * inside. A table checksum that does not add up is reported and the table
 * still used, as Linux does (ACPI_CHECKSUM_ABORT is off there): many boards
 * ship one. */
static struct rsdp *find_rsdp(void)
{
	uint64_t phys = mb2_get_rsdp();
	if (phys) {
		struct rsdp *r = (struct rsdp *)PHYS_TO_VIRT(phys);
		if (fw_acpi_rsdp_ok((const uint8_t *)r, mb2_get_rsdp_len()))
			return r;
	}

	/* Fallback: scan the EBDA (first 1 KB) and the BIOS ROM area on 16-byte
	 * boundaries — the legacy locations the spec mandates. */
	uint64_t ebda = (uint64_t)(*(uint16_t *)PHYS_TO_VIRT(0x40EUL)) << 4;
	uint64_t ranges[2][2] = { { ebda, ebda + 1024 }, { 0xE0000, 0x100000 } };
	for (int rg = 0; rg < 2; rg++) {
		if (ranges[rg][0] == 0) continue;
		for (uint64_t a = ranges[rg][0]; a + 20 <= ranges[rg][1]; a += 16) {
			struct rsdp *r = (struct rsdp *)PHYS_TO_VIRT(a);
			if (fw_acpi_rsdp_ok((const uint8_t *)r, (uint32_t)(ranges[rg][1] - a)))
				return r;
		}
	}
	return 0;
}

static void parse_madt(struct madt *m)
{
	const uint8_t *t = (const uint8_t *)m;
	uint32_t len = fw_acpi_len(t);
	for (uint32_t off = fw_madt_next(t, len, 0); off; off = fw_madt_next(t, len, off + t[off + 1])) {
		const uint8_t *e = t + off;
		if (!fw_madt_entry_ok(e)) continue;
		uint32_t id, flags;
		if (e[0] == MADT_LAPIC) { id = e[3]; memcpy(&flags, e + 4, 4); }
		else if (e[0] == MADT_X2APIC) { memcpy(&id, e + 4, 4); memcpy(&flags, e + 8, 4); }
		else continue;
		if ((flags & 1) && acpi_ncpus < (int)(sizeof(cpu_apic_id) / sizeof(cpu_apic_id[0])))
			cpu_apic_id[acpi_ncpus++] = id;
	}
}

/* the table at pa when its header is whole, else NULL; a bad checksum is said once */
static struct sdt_header *sdt_at(uint64_t pa)
{
	if (!pa) return NULL;
	struct sdt_header *t = (struct sdt_header *)PHYS_TO_VIRT(pa);
	uint32_t len = fw_acpi_len((const uint8_t *)t);
	if (!len) return NULL;
	if (!fw_acpi_sum_ok((const uint8_t *)t, len))
		kprintf(KERN_WARN "acpi: %.4s at 0x%llx: checksum does not add up (firmware bug), used as Linux does\n",
		        t->signature, (unsigned long long)pa);
	return t;
}

static void *find_table(struct rsdp *r, const char *sig)
{
	/* the XSDT when there is a whole one, else the RSDT, as Linux falls back */
	struct sdt_header *root = r->revision >= 2 && r->xsdt_addr ? sdt_at(r->xsdt_addr) : NULL;
	int use_xsdt = root != NULL;
	if (!root) root = sdt_at(r->rsdt_addr);
	if (!root) return 0;

	uint32_t n = (root->length - sizeof(struct sdt_header)) / (use_xsdt ? 8 : 4);
	uint8_t *ptrs = (uint8_t *)root + sizeof(struct sdt_header);

	for (uint32_t i = 0; i < n; i++) {
		uint64_t pa;
		if (use_xsdt) memcpy(&pa, ptrs + i * 8, 8);
		else { uint32_t p32; memcpy(&p32, ptrs + i * 4, 4); pa = p32; }
		if (!pa) continue;
		struct sdt_header *h = (struct sdt_header *)PHYS_TO_VIRT(pa);
		if (memcmp(h->signature, sig, 4) != 0) continue;
		struct sdt_header *t = sdt_at(pa);
		if (t) return t;
	}
	return 0;
}

/* The FADT as Linux's acpi_tb_create_local_fadt keeps it: a zeroed copy of
 * the current table size with the firmware's table over its start, so a field
 * past the end of a short (older) table reads 0, never the bytes after it.
 * Its header keeps the firmware's length. */
#define FADT_LOCAL_SIZE 276
static uint8_t *fadt_get(struct rsdp *r)
{
	static uint8_t local[FADT_LOCAL_SIZE];
	static int state;   /* 0 not looked, 1 have it, -1 none */
	if (!state) {
		struct sdt_header *f = find_table(r, "FACP");
		state = f ? 1 : -1;
		if (f) memcpy(local, f, f->length < FADT_LOCAL_SIZE ? f->length : FADT_LOCAL_SIZE);
	}
	return state > 0 ? local : NULL;
}

/* a FACS at pa: its signature and at least the 64 bytes the spec gives it */
static uint8_t *facs_at(uint64_t pa)
{
	if (!pa) return NULL;
	uint8_t *facs = (uint8_t *)PHYS_TO_VIRT(pa);
	uint32_t flen;
	memcpy(&flen, facs + 4, 4);
	return !memcmp(facs, "FACS", 4) && flen >= 64 ? facs : NULL;
}

/* the DSDT the FADT names, when it is whole and says it is one */
static struct sdt_header *dsdt_at(uint64_t pa)
{
	struct sdt_header *h = sdt_at(pa);
	return h && !memcmp(h->signature, "DSDT", 4) ? h : NULL;
}

/* ── HPET: high-resolution monotonic counter (a Linux clocksource) ──────────
 * The HPET ACPI table gives an MMIO base; CAP[63:32] is the tick period in
 * femtoseconds, MAIN_COUNTER (0xF0) a free-running 64-bit count. We enable it
 * and expose hpet_now_ns() so x86 clock_gettime/mono_time get ns resolution
 * instead of the 10 ms tick (aarch64 already has cntvct). */
static volatile uint8_t *hpet_base;
static uint64_t          hpet_period_fs;
static int64_t           hpet_off;      /* ns: the HPET re-anchored after a sleep (S3 resets it) */

static uint64_t hpet_raw_ns(void);

static void hpet_init_from(struct rsdp *r)
{
	struct sdt_header *t = find_table(r, "HPET");
	/* the table holds its base address (GAS at 40, address at 44), in
	 * memory space, as Linux's hpet_table_parse requires */
	if (!t || t->length < 56 || ((uint8_t *)t)[40] != 0) return;
	uint64_t base;
	memcpy(&base, (uint8_t *)t + 44, 8);
	if (!base) return;
	hpet_base = (volatile uint8_t *)PHYS_TO_VIRT(base);
	hpet_period_fs = (*(volatile uint64_t *)hpet_base) >> 32;
	if (!hpet_period_fs || hpet_period_fs > 100000000ULL) { hpet_base = 0; return; }
	*(volatile uint64_t *)(hpet_base + 0x10) |= 1;      /* ENABLE_CNF */
	/* the clocks start here, as Linux's do at boot: the counter has run since
	 * the firmware enabled it, and CLOCK_MONOTONIC, /proc/uptime and the boot
	 * epoch carried the firmware and boot loader's seconds (about 10 s on
	 * Casper), which the log's tick stamps do not */
	hpet_off = -(int64_t)hpet_raw_ns();
}

static uint64_t hpet_raw_ns(void)
{
	uint64_t cnt = *(volatile uint64_t *)(hpet_base + 0xF0);
	/* ns = cnt * period_fs / 1e6, split to avoid 64-bit overflow */
	return (cnt / 1000000ULL) * hpet_period_fs + ((cnt % 1000000ULL) * hpet_period_fs) / 1000000ULL;
}

uint64_t hpet_now_ns(void)
{
	if (!hpet_base) return 0;
	return hpet_raw_ns() + (uint64_t)hpet_off;
}

/* The watchdog's clocks (include/kernel/watchdog.h): the HPET, independent of
 * the tick (0 without one: the tick then), and a port-0x80 write, about 1 us. */
uint64_t arch_wdog_ns(void) { return hpet_now_ns(); }
void arch_wdog_delay_us(void) { io_wait(); }

/* S3 powered the HPET down: its counter is 0 again and stopped. */
void hpet_resume(void)
{
	if (hpet_base) *(volatile uint64_t *)(hpet_base + 0x10) |= 1;      /* ENABLE_CNF */
}

/* The TSC, timed against the HPET once. Reading the HPET is an uncached bus cycle
 * and a syscall around it; a browser asks the time thousands of times a second.
 * Only an invariant TSC qualifies: it ticks at one rate in every power state. */
uint64_t tsc_mult;                      /* ns = delta * mult >> 28 */
static uint64_t tsc0, tsc_ns0;

static inline uint64_t rdtsc_(void)
{
	uint32_t lo, hi;
	__asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
}

/* kvm-clock (pvclock), as a Linux guest uses it: under KVM the guest is often not
 * told the TSC is invariant (QEMU's -cpu host leaves invtsc out), and without a
 * TSC every clock read was the HPET, a trap to the VMM's user space: 12 us a
 * clock_gettime on a Kaby Lake laptop, the vDSO off, and the idle path's own clock reads made
 * 2.5 ms sleeps end 0.25-0.4 ms late (test_clockfast, test_sleeptail). KVM gives
 * the TSC's exact rate in the pvclock page; with its "stable" feature the TSC is
 * the same on every vCPU, so it can be used as the invariant one is. Returns the
 * ns = delta * mult >> 28 factor, or 0 when not under KVM / not stable. */
#define KVM_CPUID_SIG        0x40000000U
#define KVM_CPUID_FEATURES   0x40000001U
#define KVM_FEATURE_CLOCKSOURCE2        (1U << 3)
#define KVM_FEATURE_CLOCKSOURCE_STABLE  (1U << 24)
#define MSR_KVM_SYSTEM_TIME_NEW 0x4b564d01U

struct pvclock_vcpu_time_info {
	volatile uint32_t version;
	uint32_t pad0;
	volatile uint64_t tsc_timestamp;
	volatile uint64_t system_time;
	volatile uint32_t tsc_to_system_mul;
	volatile int8_t   tsc_shift;
	volatile uint8_t  flags;
	uint8_t  pad[2];
} __attribute__((packed));

static struct pvclock_vcpu_time_info kvm_pvti __attribute__((aligned(64)));

static inline void wrmsr_(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

int kvm_clock;   /* 1: the TSC rate came from kvm-clock */

static uint64_t kvm_clock_mult(void)
{
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
	if (!(c & (1U << 31))) return 0;                     /* no hypervisor */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(KVM_CPUID_SIG));
	if ((a && a < KVM_CPUID_FEATURES) || b != 0x4b4d564bU || c != 0x564b4d56U || d != 0x0000004dU)
		return 0;                                        /* "KVMKVMKVM\0\0\0" */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(KVM_CPUID_FEATURES));
	if (!(a & KVM_FEATURE_CLOCKSOURCE2) || !(a & KVM_FEATURE_CLOCKSOURCE_STABLE))
		return 0;
	wrmsr_(MSR_KVM_SYSTEM_TIME_NEW, VIRT_TO_PHYS(&kvm_pvti) | 1);
	uint32_t ver, mul = 0; int8_t shift = 0;
	for (int tries = 0; tries < 1000; tries++) {
		ver = kvm_pvti.version;
		__asm__ volatile("" ::: "memory");
		mul = kvm_pvti.tsc_to_system_mul;
		shift = kvm_pvti.tsc_shift;
		__asm__ volatile("" ::: "memory");
		if (!(ver & 1) && ver == kvm_pvti.version && mul) break;
		mul = 0;
	}
	wrmsr_(MSR_KVM_SYSTEM_TIME_NEW, 0);                  /* the rate is all we keep */
	if (!mul) return 0;
	/* pvclock: ns = ((delta << shift, or >> -shift) * mul) >> 32 */
	uint64_t m = shift >= 0 ? ((uint64_t)mul << shift) >> 4 : ((uint64_t)mul >> -shift) >> 4;
	return m;
}

void tsc_calibrate(void)
{
	uint32_t r[4];
	if (!tsc_cpus_agree())
		return;
	x86_cpuid(0x80000007U, 0, r);
	uint32_t d = r[3];
	if (!(d & (1U << 8)) && hpet_base) {
		uint64_t m = kvm_clock_mult();
		if (m) {
			uint64_t h = hpet_now_ns(), t = rdtsc_();
			tsc0 = t;
			tsc_ns0 = h;
			kvm_clock = 1;
			kprintf(KERN_INFO "tsc: kvm-clock, %lu Hz\n", (unsigned long)((1000000000ULL << 28) / m));
			__sync_synchronize();
			tsc_mult = m;
		}
		return;
	}
	if (!(d & (1U << 8)) || !hpet_base)
		return;
	uint64_t h0 = hpet_now_ns(), t0 = rdtsc_(), h1;
	do { h1 = hpet_now_ns(); } while (h1 - h0 < 20000000ULL);
	uint64_t t1 = rdtsc_();
	if (t1 <= t0)
		return;
	tsc0 = t1;
	tsc_ns0 = h1;
	uint64_t mult = ((h1 - h0) << 28) / (t1 - t0);
	/* The CPU can say its TSC rate exactly: crystal times a ratio (CPUID 15h).
	 * 20 ms against the HPET came out 0.28 % off on a Kaby Lake laptop, ten seconds an hour.
	 * The crystal is left out on Sky Lake and Kaby Lake clients: 24 MHz there. */
	uint32_t eax, ebx, ecx, edx, max;
	__asm__ volatile("cpuid" : "=a"(max), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0));
	if (max >= 0x15) {
		__asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x15), "c"(0));
		uint64_t crystal = ecx;
		if (!crystal) {
			uint32_t a1, b1, c1, d1;
			__asm__ volatile("cpuid" : "=a"(a1), "=b"(b1), "=c"(c1), "=d"(d1) : "a"(1));
			uint32_t fam = (a1 >> 8) & 15, model = ((a1 >> 4) & 15) | ((a1 >> 12) & 0xF0);
			if (fam == 6 && (model == 0x4E || model == 0x5E || model == 0x8E || model == 0x9E ||
			                 model == 0xA5 || model == 0xA6))
				crystal = 24000000;
		}
		if (eax && ebx && crystal) {
			uint64_t hz = crystal * ebx / eax;
			uint64_t exact = (1000000000ULL << 28) / hz;
			/* trust it only near the measurement: a hypervisor may report junk */
			if (exact > mult - mult / 50 && exact < mult + mult / 50) {
				kprintf(KERN_INFO "tsc: %lu Hz from cpuid (measured %lu)\n", (unsigned long)hz,
				        (unsigned long)((1000000000ULL << 28) / mult));
				mult = exact;
			}
		}
	}
	__sync_synchronize();
	tsc_mult = mult;
}

/* tsc0/tsc_ns0 change after boot only in arch_clock_rebase (the resume). A reader
 * parked by the sleep IPI between its loads came back to a TSC read before the
 * sleep against the anchor after it: 2^64 ns. tsc_seq
 * makes it read again; a count before the anchor is the anchor, never a wrap. */
static volatile uint32_t tsc_seq;

static uint64_t tsc_ns_from(uint64_t tsc, uint64_t t0, uint64_t ns0)
{
	if ((int64_t)(tsc - t0) < 0)
		return ns0;
	return ns0 + (uint64_t)(((unsigned __int128)(tsc - t0) * tsc_mult) >> 28);
}

/* The clock at a TSC value already read. The vDSO's vvar takes its base count
 * and its clock from ONE read through this: read twice, an SMI between the two
 * (~16 us on a Kaby Lake laptop, IRQs off do not stop it) put a whole 10 ms vvar period that
 * far ahead, and a 2.5 ms sleep across its end measured 7-14 us short in user
 * space (test_sleeptail 3/60000 on bare metal, 0 under KVM). */
uint64_t tsc_ns_at(uint64_t tsc)
{
	if (!tsc_mult)
		return 0;
	uint32_t s;
	uint64_t t0, ns0;
	do {
		s = tsc_seq;
		__asm__ volatile("" ::: "memory");
		t0 = tsc0;
		ns0 = tsc_ns0;
		__asm__ volatile("" ::: "memory");
	} while ((s & 1) || s != tsc_seq);
	return tsc_ns_from(tsc, t0, ns0);
}

/* The TSC value at monotonic ns (the inverse of tsc_ns_at), for a TSC-deadline
 * timer; 0 without a trusted TSC. */
uint64_t tsc_at_ns(uint64_t ns)
{
	if (!tsc_mult)
		return 0;
	uint32_t s;
	uint64_t t0, ns0;
	do {
		s = tsc_seq;
		__asm__ volatile("" ::: "memory");
		t0 = tsc0;
		ns0 = tsc_ns0;
		__asm__ volatile("" ::: "memory");
	} while ((s & 1) || s != tsc_seq);
	if (ns <= ns0)
		return t0;
	/* (ns - ns0) << 28 / mult in two 64-bit steps: no 128-bit divide here; the
	 * remainder is below mult (about 2^27), so its shift does not overflow */
	uint64_t d = ns - ns0, q = d / tsc_mult, r = d % tsc_mult;
	return t0 + (q << 28) + (r << 28) / tsc_mult;
}

uint64_t tsc_now_ns(void)
{
	if (!tsc_mult)
		return 0;
	uint32_t s;
	uint64_t t, t0, ns0;
	do {
		s = tsc_seq;
		__asm__ volatile("" ::: "memory");
		t = rdtsc_();
		t0 = tsc0;
		ns0 = tsc_ns0;
		__asm__ volatile("" ::: "memory");
	} while ((s & 1) || s != tsc_seq);
	return tsc_ns_from(t, t0, ns0);
}

/* ── Suspend: the clocks after a sleep ──────────────────────────────────────
 * The raw clock (TSC, else HPET) is what CLOCK_MONOTONIC is. After a sleep it
 * restarts at ns, the monotonic time of the entry: in s2idle the TSC kept
 * counting, in S3 it was reset; the same anchor serves both, and MONOTONIC does
 * not count the sleep (kernel/suspend.c adds it to BOOTTIME and REALTIME). Only
 * with every other CPU parked: tsc0 and tsc_ns0 are read without a lock. */
uint64_t arch_clock_raw_ns(void)
{
	uint64_t t = tsc_now_ns();
	return t ? t : hpet_now_ns();
}

void arch_clock_rebase(uint64_t ns)
{
	if (hpet_base) hpet_off = (int64_t)(ns - hpet_raw_ns());
	if (tsc_mult) {
		tsc_seq++;
		__sync_synchronize();
		tsc0 = rdtsc_();
		tsc_ns0 = ns;
		__sync_synchronize();
		tsc_seq++;
	}
	__sync_synchronize();
}

/* ── FADT reset register ────────────────────────────────────────────────────
 * Parsed at boot, not at panic: the panic path must not walk firmware tables. */
#define FADT_FLAGS        112
#define FADT_RESET_REG    116     /* generic address structure, 12 bytes */
#define FADT_RESET_VALUE  128
#define FADT_RESET_SUP    (1u << 10)
#define GAS_SPACE_MEM     0
#define GAS_SPACE_IO      1

static int      fadt_reset_ok;
static uint8_t  fadt_reset_space, fadt_reset_val;
static uint64_t fadt_reset_addr;

static void fadt_reset_init(struct rsdp *r)
{
	uint8_t *f = fadt_get(r);
	if (!f || ((struct sdt_header *)f)->length <= FADT_RESET_VALUE) return;

	uint32_t flags;
	memcpy(&flags, f + FADT_FLAGS, sizeof(flags));
	if (!(flags & FADT_RESET_SUP)) return;

	uint64_t addr;
	memcpy(&addr, f + FADT_RESET_REG + 4, sizeof(addr));
	uint8_t space = f[FADT_RESET_REG];
	if (!addr || (space != GAS_SPACE_IO && space != GAS_SPACE_MEM)) {
		kprintf(KERN_WARN "acpi: reset register in unsupported space %d\n", space);
		return;
	}
	fadt_reset_space = space;
	fadt_reset_addr  = addr;
	fadt_reset_val   = f[FADT_RESET_VALUE];
	fadt_reset_ok    = 1;
	kprintf(KERN_DEBUG "acpi: reset register %s 0x%llx value 0x%x\n",
	        space == GAS_SPACE_IO ? "io" : "mem", addr, fadt_reset_val);
}

/* ── S5: soft off ──────────────────────────────
 * The sleep type for S5 is in the DSDT, in AML: Name (_S5_, Package () {a, b, ...}).
 * A real AML interpreter is not needed to read one constant package. */
static uint16_t pm1a_cnt, pm1b_cnt, slp_typa, slp_typb;
static uint16_t sci_int;          /* and these for acpi_events.c */
static uint32_t gpe0_blk;
static uint8_t  gpe0_len;
static const uint8_t *dsdt_aml;
static uint32_t dsdt_len;

static uint32_t smi_cmd;
static uint8_t  acpi_enable_val;
static int      s5_ok;
static uint16_t pm1a_evt;
static uint8_t  pm1_len;

static void s5_init(struct rsdp *r)
{
	uint8_t *f = fadt_get(r);
	if (!f || ((struct sdt_header *)f)->length < 76) return;
	uint32_t dsdt, a, b, smi, evt;
	memcpy(&evt,  f + 56, 4);
	if (((struct sdt_header *)f)->length > 88 && evt && evt <= 0xFFFF) {
		pm1a_evt = (uint16_t)evt;
		pm1_len = f[88];
	}
	memcpy(&dsdt, f + 40, 4);
	memcpy(&smi,  f + 48, 4);
	memcpy(&sci_int, f + 46, 2);
	if (((struct sdt_header *)f)->length > 92) {
		uint32_t g;
		memcpy(&g, f + 80, 4);
		if (g && g <= 0xFFFF && f[92] >= 2) { gpe0_blk = g; gpe0_len = f[92]; }
	}
	smi_cmd  = smi;
	memcpy(&a,    f + 64, 4);
	memcpy(&b,    f + 68, 4);
	acpi_enable_val = f[52];
	if (!a || a > 0xFFFF || b > 0xFFFF) return;
	struct sdt_header *h = dsdt_at(dsdt);
	if (!h) return;
	dsdt_aml = (const uint8_t *)h;
	dsdt_len = h->length;
	/* the same bounded reader the S3 code uses (kernel/lib/sleep_math.c) */
	uint8_t ta, tb;
	if (acpi_sleep_type(dsdt_aml, dsdt_len, 5, &ta, &tb) == SLEEP_TYPE_NONE) return;
	pm1a_cnt = (uint16_t)a;
	pm1b_cnt = (uint16_t)b;
	slp_typa = ta;
	slp_typb = tb;
	smi_cmd  = smi;
	s5_ok    = 1;
	kprintf(KERN_INFO "acpi: S5 sleep type %u/%u, PM1 control 0x%x\n", ta, tb, a);
}

static uint16_t inw_port(uint16_t port)
{
	uint16_t v;
	__asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

static void outw_port(uint16_t port, uint16_t v)
{
	__asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(port));
}

/* Returns only if the machine did not go off */
void acpi_poweroff(void)
{
	if (!s5_ok) return;
	if (!(inw_port(pm1a_cnt) & 1) && smi_cmd && acpi_enable_val) {   /* SCI_EN clear: legacy */
		__asm__ volatile("outb %0, %1" :: "a"(acpi_enable_val), "Nd"((uint16_t)smi_cmd));
		for (int i = 0; i < 3000000 && !(inw_port(pm1a_cnt) & 1); i++) ;
	}
	/* the type first, then the enable: some chipsets take them only in two writes */
	uint16_t a = (uint16_t)((inw_port(pm1a_cnt) & ~0x3C00u) | (slp_typa << 10));
	outw_port(pm1a_cnt, a);
	if (pm1b_cnt) {
		uint16_t b = (uint16_t)((inw_port(pm1b_cnt) & ~0x3C00u) | (slp_typb << 10));
		outw_port(pm1b_cnt, b);
		outw_port(pm1b_cnt, (uint16_t)(b | 0x2000u));
	}
	outw_port(pm1a_cnt, (uint16_t)(a | 0x2000u));
	for (int i = 0; i < 30000000; i++) __asm__ volatile("pause");
}

/* What acpi_events.c needs: the PM1 event block, the SCI line, the GPE0 block
 * and the DSDT, all from the FADT parsed here. 0, or -1 when there is no PM1. */

int acpi_events_info(acpi_ev_info_t *o)
{
	if (!pm1a_evt) return -1;
	o->pm1a_evt = pm1a_evt;
	o->pm1_len = pm1_len;
	o->pm1a_cnt = pm1a_cnt;
	o->sci_int = sci_int;
	o->gpe0_blk = gpe0_blk;
	o->gpe0_len = gpe0_len;
	o->smi_cmd = smi_cmd;
	o->acpi_enable = acpi_enable_val;
	o->dsdt = dsdt_aml;
	o->dsdt_len = dsdt_len;
	return 0;
}

void acpi_reset(void)
{
	if (!fadt_reset_ok) return;
	if (fadt_reset_space == GAS_SPACE_IO)
		outb((uint16_t)fadt_reset_addr, fadt_reset_val);
	else
		*(volatile uint8_t *)PHYS_TO_VIRT(fadt_reset_addr) = fadt_reset_val;
}

/* ── Firmware: the global lock and the DSDT's name ─────────────────────────
 * AML fields declared "Lock" are shared with firmware (SMM): whoever touches them
 * holds the global lock, a dword in the FACS (bit 1 owned, bit 0 pending). Ranix
 * takes it only when it is free and never sets pending, so it needs no SCI. If
 * firmware set pending while Ranix held the lock, GBL_RLS in PM1 control tells
 * it the lock is free again (ACPI 6.4, 5.2.10.1). */
#define FADT_FIRMWARE_CTRL   36
#define FADT_PM1A_CNT        64
#define FADT_X_FIRMWARE_CTRL 132
#define FACS_GLOBAL_LOCK     16
#define GL_PENDING           1u
#define GL_OWNED             2u
#define PM1_GBL_RLS          0x0004u
#define PM1_SLP_EN           0x2000u

static volatile uint32_t *fw_glock;
static uint16_t fw_pm1a_cnt;
static char fw_oem[7], fw_table[9];

static void fw_init(struct rsdp *r)
{
	uint8_t *f = fadt_get(r);
	if (!f) return;
	uint32_t len = ((struct sdt_header *)f)->length, fc32 = 0, pm1 = 0, dsdt = 0;
	uint64_t fc = 0;
	memcpy(&fc32, f + FADT_FIRMWARE_CTRL, 4);
	memcpy(&pm1, f + FADT_PM1A_CNT, 4);
	memcpy(&dsdt, f + 40, 4);
	if (len >= FADT_X_FIRMWARE_CTRL + 8) memcpy(&fc, f + FADT_X_FIRMWARE_CTRL, 8);
	if (!fc) fc = fc32;
	uint8_t *facs = fc && pm1 && pm1 <= 0xFFFF ? facs_at(fc) : NULL;
	if (facs) {
		fw_glock = (volatile uint32_t *)(facs + FACS_GLOBAL_LOCK);
		fw_pm1a_cnt = (uint16_t)pm1;
	}
	struct sdt_header *h = dsdt_at(dsdt);
	if (h) {
		memcpy(fw_oem, h->oemid, 6);
		memcpy(fw_table, h->oem_table_id, 8);
	}
}

int arch_fw_lock(uint32_t timeout_ms)
{
	if (!fw_glock) return 0;
	uint64_t until = kernel_ticks + (uint64_t)timeout_ms * TIMER_HZ / 1000 + 1;
	for (;;) {
		uint32_t old = *fw_glock;
		if (!(old & GL_OWNED) &&
		    __sync_bool_compare_and_swap(fw_glock, old, (old & ~GL_PENDING) | GL_OWNED))
			return 0;
		if (kernel_ticks >= until) return -EBUSY;
		task_sleep_until(kernel_ticks + 1);
	}
}

void arch_fw_unlock(void)
{
	if (!fw_glock) return;
	uint32_t old;
	do old = *fw_glock;
	while (!__sync_bool_compare_and_swap(fw_glock, old, old & ~(GL_OWNED | GL_PENDING)));
	if (old & GL_PENDING)
		outw_port(fw_pm1a_cnt, (uint16_t)((inw_port(fw_pm1a_cnt) & ~PM1_SLP_EN) | PM1_GBL_RLS));
}

/* What arch/x86_64/sleep.c needs for S3: the FACS (waking vector), the PM1
 * control blocks and the FADT flags. -1 without them. */
int acpi_sleep_info(acpi_sleep_info_t *o)
{
	struct rsdp *r = find_rsdp();
	if (!r) return -1;
	uint8_t *f = fadt_get(r);
	if (!f || ((struct sdt_header *)f)->length < 116) return -1;
	uint32_t len = ((struct sdt_header *)f)->length, fc32 = 0, a = 0, b = 0, evt = 0, flags = 0;
	uint64_t fc = 0;
	memcpy(&fc32, f + FADT_FIRMWARE_CTRL, 4);
	if (len >= FADT_X_FIRMWARE_CTRL + 8) memcpy(&fc, f + FADT_X_FIRMWARE_CTRL, 8);
	if (!fc) fc = fc32;
	memcpy(&a, f + 64, 4);
	memcpy(&b, f + 68, 4);
	memcpy(&evt, f + 56, 4);
	memcpy(&flags, f + FADT_FLAGS, 4);
	memset(o, 0, sizeof(*o));
	o->facs = facs_at(fc);
	o->pm1a_cnt = a <= 0xFFFF ? (uint16_t)a : 0;
	o->pm1b_cnt = b <= 0xFFFF ? (uint16_t)b : 0;
	o->pm1a_evt = evt <= 0xFFFF ? (uint16_t)evt : 0;
	o->pm1_len = f[88];
	o->fadt_flags = flags;
	o->dsdt = dsdt_aml;
	o->dsdt_len = dsdt_len;
	return o->pm1a_cnt && o->pm1a_evt ? 0 : -1;
}

int arch_fw_oem(char oem[7], char table[9])
{
	memcpy(oem, fw_oem, 7);
	memcpy(table, fw_table, 9);
	return fw_oem[0] ? 0 : -ENODEV;
}

/* Returns the number of enabled CPUs from the ACPI MADT, 0 if no MADT. */
int acpi_detect_cpus(void)
{
	if (acpi_ncpus) return acpi_ncpus;

	struct rsdp *r = find_rsdp();
	if (!r) return 0;

	hpet_init_from(r);   /* independent of the MADT */
	fadt_reset_init(r);
	s5_init(r);
	fw_init(r);

	struct madt *m = find_table(r, "APIC");
	if (!m) return 0;

	parse_madt(m);
	return acpi_ncpus;
}
