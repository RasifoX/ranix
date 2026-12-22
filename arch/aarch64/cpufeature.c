/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/cpufeature.h>
#include <kernel/hal.h>
#include <kernel/smp.h>
#include <kernel/sync.h>

enum { ISAR0, ISAR1, ISAR2, PFR0, PFR1, MMFR0, MMFR1, MMFR2, ID_REGS };

/* where EL0 finds each of them: op0 3, op1 0, CRn 0, and this CRm and op2 */
static const struct { uint8_t crm, op2; } id_reg[ID_REGS] = {
	[ISAR0] = { 6, 0 }, [ISAR1] = { 6, 1 }, [ISAR2] = { 6, 2 },
	[PFR0]  = { 4, 0 }, [PFR1]  = { 4, 1 },
	[MMFR0] = { 7, 0 }, [MMFR1] = { 7, 1 }, [MMFR2] = { 7, 2 },
};

/* A capability is a 4-bit ID register field that has at least this value. The
 * ones that need more from a kernel than leaving them alone (SVE, SME, MTE,
 * pointer authentication, BTI) are not here until that is there. The order is
 * AT_HWCAP's, and /proc/cpuinfo's. FP and AdvSIMD count from 15, "none", up. */
#define NO_FIELD 0xFF   /* the kernel's own: always there */
#define HWCAP_EVTSTRM_BIT 2
static const struct cap { uint8_t reg, shift, min, word, bit; char name[11]; } caps[] = {
	{ PFR0,  16, 0, 0,  0, "fp" },        { PFR0,  20, 0, 0,  1, "asimd" },
	{ NO_FIELD, 0, 0, 0, HWCAP_EVTSTRM_BIT, "evtstrm" },
	{ ISAR0,  4, 1, 0,  3, "aes" },       { ISAR0,  4, 2, 0,  4, "pmull" },
	{ ISAR0,  8, 1, 0,  5, "sha1" },      { ISAR0, 12, 1, 0,  6, "sha2" },
	{ ISAR0, 16, 1, 0,  7, "crc32" },     { ISAR0, 20, 2, 0,  8, "atomics" },
	{ PFR0,  16, 1, 0,  9, "fphp" },      { PFR0,  20, 1, 0, 10, "asimdhp" },
	{ NO_FIELD, 0, 0, 0, 11, "cpuid" },
	{ ISAR0, 28, 1, 0, 12, "asimdrdm" },  { ISAR1, 12, 1, 0, 13, "jscvt" },
	{ ISAR1, 16, 1, 0, 14, "fcma" },      { ISAR1, 20, 1, 0, 15, "lrcpc" },
	{ ISAR1,  0, 1, 0, 16, "dcpop" },     { ISAR0, 32, 1, 0, 17, "sha3" },
	{ ISAR0, 36, 1, 0, 18, "sm3" },       { ISAR0, 40, 1, 0, 19, "sm4" },
	{ ISAR0, 44, 1, 0, 20, "asimddp" },   { ISAR0, 12, 2, 0, 21, "sha512" },
	{ ISAR0, 48, 1, 0, 23, "asimdfhm" },  { PFR0,  48, 1, 0, 24, "dit" },
	{ MMFR2, 32, 1, 0, 25, "uscat" },     { ISAR1, 20, 2, 0, 26, "ilrcpc" },
	{ ISAR0, 52, 1, 0, 27, "flagm" },     { PFR1,   4, 2, 0, 28, "ssbs" },
	{ ISAR1, 36, 1, 0, 29, "sb" },
	{ ISAR1,  0, 2, 1,  0, "dcpodp" },    { ISAR0, 52, 2, 1,  7, "flagm2" },
	{ ISAR1, 32, 1, 1,  8, "frint" },     { ISAR1, 52, 1, 1, 13, "i8mm" },
	{ ISAR1, 44, 1, 1, 14, "bf16" },      { ISAR1, 48, 1, 1, 15, "dgh" },
	{ ISAR0, 60, 1, 1, 16, "rng" },       { MMFR0, 60, 1, 1, 19, "ecv" },
	{ MMFR1, 44, 1, 1, 20, "afp" },       { ISAR2,  4, 1, 1, 21, "rpres" },
};
#define NCAPS (sizeof(caps) / sizeof(caps[0]))

static uint64_t id_safe[ID_REGS];   /* each field above at the least any CPU has; the rest 0 */
static uint64_t hwcap[2];
static uint64_t midr[MAX_CPUS];
static int      seen;
static spinlock_t lock = SPINLOCK_INIT;

/* a field's rank: FP and AdvSIMD have 15 for "none", below 0 */
static int field(int reg, int shift, uint64_t v)
{
	int f = (int)(v >> shift) & 15;
	return reg == PFR0 && shift <= 20 && f == 15 ? -1 : f;
}

/* the generic timer's event stream wakes a wfe about every 100 us, so a
 * program that waits with wfe never waits longer than that for a lost event */
#define EVENT_STREAM_HZ 10000
static void event_stream_on(void)
{
	uint64_t frq, ctl;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	__asm__ volatile("mrs %0, cntkctl_el1" : "=r"(ctl));
	int bit = 0;
	while (bit < 15 && (frq / EVENT_STREAM_HZ) >> (bit + 1)) bit++;
	/* EVNTEN, and an event at each rising edge of the virtual count's bit EVNTI */
	ctl = (ctl & ~(0xFUL << 4 | 1UL << 3)) | (uint64_t)bit << 4 | 1UL << 2;
	__asm__ volatile("msr cntkctl_el1, %0; isb" :: "r"(ctl));
}

void cpu_features_init(int cpu)
{
	uint64_t r[ID_REGS], m;
	/* by number: an older assembler has no name for the newer ones */
	__asm__ volatile("mrs %0, S3_0_C0_C6_0" : "=r"(r[ISAR0]));
	__asm__ volatile("mrs %0, S3_0_C0_C6_1" : "=r"(r[ISAR1]));
	__asm__ volatile("mrs %0, S3_0_C0_C6_2" : "=r"(r[ISAR2]));
	__asm__ volatile("mrs %0, S3_0_C0_C4_0" : "=r"(r[PFR0]));
	__asm__ volatile("mrs %0, S3_0_C0_C4_1" : "=r"(r[PFR1]));
	__asm__ volatile("mrs %0, S3_0_C0_C7_0" : "=r"(r[MMFR0]));
	__asm__ volatile("mrs %0, S3_0_C0_C7_1" : "=r"(r[MMFR1]));
	__asm__ volatile("mrs %0, S3_0_C0_C7_2" : "=r"(r[MMFR2]));
	__asm__ volatile("mrs %0, midr_el1" : "=r"(m));
	event_stream_on();

	uint64_t f = spin_lock_irq(&lock);
	if (cpu >= 0 && cpu < MAX_CPUS) midr[cpu] = m;
	uint64_t words[2] = { 0, 0 };
	for (unsigned i = 0; i < NCAPS; i++) {
		const struct cap *c = &caps[i];
		if (c->reg != NO_FIELD) {
			int v = field(c->reg, c->shift, r[c->reg]);
			int was = seen ? field(c->reg, c->shift, id_safe[c->reg]) : v;
			if (v > was) v = was;
			id_safe[c->reg] = (id_safe[c->reg] & ~(15UL << c->shift)) | (uint64_t)(v & 15) << c->shift;
			if (v < c->min) continue;
		}
		words[c->word] |= 1UL << c->bit;
	}
	/* each word at once: an exec on another CPU reads them without the lock */
	__atomic_store_n(&hwcap[0], words[0], __ATOMIC_RELAXED);
	__atomic_store_n(&hwcap[1], words[1], __ATOMIC_RELAXED);
	seen = 1;
	spin_unlock_irq(&lock, f);
}

uint64_t arch_elf_hwcap(int word) { return __atomic_load_n(&hwcap[word], __ATOMIC_RELAXED); }

int cpu_has_hwcap(int word, int bit) { return (hwcap[word] >> bit) & 1; }

/* mrs xN, S3_0_C0_CRm_op2 from EL0, which HWCAP_CPUID promises: glibc and
 * OpenSSL read midr_el1 to choose a routine. The architecture leaves the space
 * to the kernel; a register this kernel says nothing about reads as zero. */
#define INSN_MRS_ID       0xD5380000u   /* mrs, op0 3, op1 0, CRn 0 */
#define INSN_MRS_ID_MASK  0xFFFFF000u
#define PFR0_EL0_EL1_64   0x11UL        /* EL0 and EL1 run AArch64 only */
#define MPIDR_RES1        (1UL << 31)
int cpu_emulate_mrs(arch_context_t *tf, uint32_t insn)
{
	if ((insn & INSN_MRS_ID_MASK) != INSN_MRS_ID) return 0;
	unsigned crm = (insn >> 8) & 15, op2 = (insn >> 5) & 7, rt = insn & 31;
	uint64_t v = 0;
	if (crm == 0) {
		if (op2 == 0) __asm__ volatile("mrs %0, midr_el1" : "=r"(v));
		else if (op2 == 5) v = MPIDR_RES1;      /* no topology: a program may move */
		else if (op2 != 6) return 0;            /* 6, revidr_el1: 0 */
	} else if (crm > 7) {
		return 0;
	}
	for (int i = 0; i < ID_REGS; i++)
		if (id_reg[i].crm == crm && id_reg[i].op2 == op2)
			v = id_safe[i] | (i == PFR0 ? PFR0_EL0_EL1_64 : 0);
	if (rt != 31) tf->regs[rt] = v;
	tf->elr += 4;
	tf->spsr &= ~PSTATE_SS;      /* and a tracer's step over it is done */
	return 1;
}

static void put_hex(arch_text_t *t, uint64_t v, int digits)
{
	char s[20] = "0x";
	for (int i = 0; i < digits; i++) s[2 + i] = "0123456789abcdef"[(v >> (4 * (digits - 1 - i))) & 15];
	s[2 + digits] = 0;
	t->str(t->c, s);
}

/* /proc/cpuinfo after "processor", under Linux's arm64 field names */
void arch_cpuinfo(arch_text_t *t, int cpu)
{
	uint64_t frq, m = midr[cpu];
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	/* the delay loop counts the generic timer: two "MIPS" a tick */
	uint64_t bogo = frq * 2 / 10000;        /* in hundredths */
	t->str(t->c, "BogoMIPS\t: ");
	t->u64(t->c, bogo / 100);
	t->str(t->c, bogo % 100 < 10 ? ".0" : ".");
	t->u64(t->c, bogo % 100);
	t->str(t->c, "\nFeatures\t:");
	for (unsigned i = 0; i < NCAPS; i++)
		if (cpu_has_hwcap(caps[i].word, caps[i].bit)) {
			t->str(t->c, " ");
			t->str(t->c, caps[i].name);
		}
	t->str(t->c, "\nCPU implementer\t: ");
	put_hex(t, m >> 24 & 0xFF, 2);
	t->str(t->c, "\nCPU architecture: 8\nCPU variant\t: ");
	put_hex(t, m >> 20 & 0xF, 1);
	t->str(t->c, "\nCPU part\t: ");
	put_hex(t, m >> 4 & 0xFFF, 3);
	t->str(t->c, "\nCPU revision\t: ");
	t->u64(t->c, m & 0xF);
	t->str(t->c, "\n\n");
}
