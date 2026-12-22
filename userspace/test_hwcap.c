/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* aarch64: what the kernel says the CPU can do, in three places that must
 * agree: AT_HWCAP and AT_HWCAP2, /proc/cpuinfo's Features, and the ID registers
 * a program reads with mrs (HWCAP_CPUID; glibc and OpenSSL choose their
 * routines by midr_el1). Each extension it names then runs. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__aarch64__)
#include <asm/hwcap.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define MRS(r) ({ uint64_t v_; __asm__ volatile("mrs %0, " r : "=r"(v_)); v_; })

static const char *running = "?";
static void ill(int s)
{
	(void)s;
	printf("FAIL %s: illegal instruction\n", running);
	_exit(1);
}

static char info[65536];
static unsigned long field(const char *name)   /* of the first CPU */
{
	char *p = strstr(info, name);
	return p ? strtoul(strchr(p, ':') + 1, NULL, 0) : ~0UL;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
	signal(SIGILL, ill);
	CHECK((hw & (HWCAP_FP | HWCAP_ASIMD | HWCAP_CPUID)) == (HWCAP_FP | HWCAP_ASIMD | HWCAP_CPUID), "AT_HWCAP %#lx", hw);

	FILE *f = fopen("/proc/cpuinfo", "r");
	size_t n = f ? fread(info, 1, sizeof info - 1, f) : 0;
	info[n] = 0;
	char *l = strstr(info, "Features");
	CHECK(l != NULL, "no Features line");
	int names = 0;
	if (l) {
		char *e = strchr(l, '\n'), line[2048];
		snprintf(line, sizeof line, "%.*s", (int)(e - l), l);
		strtok(line, " :\t");
		while (strtok(NULL, " :\t")) names++;
	}
	CHECK(names == __builtin_popcountl(hw) + __builtin_popcountl(hw2), "%d names in cpuinfo, AT_HWCAP %#lx %#lx", names, hw, hw2);

	cpu_set_t one;
	CPU_ZERO(&one); CPU_SET(0, &one);
	sched_setaffinity(0, sizeof one, &one);
	running = "mrs of an ID register";
	uint64_t midr = MRS("midr_el1"), isar0 = MRS("id_aa64isar0_el1"), pfr0 = MRS("id_aa64pfr0_el1");
	CHECK((midr >> 24) == field("CPU implementer") && (midr >> 4 & 0xfff) == field("CPU part") &&
	      (midr >> 20 & 15) == field("CPU variant") && (midr & 15) == field("CPU revision"), "midr %#lx is not cpuinfo's", (unsigned long)midr);
	CHECK((isar0 >> 4 & 15) == (hw & HWCAP_PMULL ? 2 : hw & HWCAP_AES ? 1 : 0), "isar0 AES %#lx, AT_HWCAP %#lx", (unsigned long)isar0, hw);
	CHECK((isar0 >> 16 & 15) == !!(hw & HWCAP_CRC32), "isar0 CRC32 %#lx", (unsigned long)isar0);
	CHECK((isar0 >> 20 & 15) == (hw & HWCAP_ATOMICS ? 2 : 0), "isar0 Atomic %#lx", (unsigned long)isar0);
	CHECK((pfr0 & 0xff) == 0x11, "pfr0 %#lx: EL0 and EL1", (unsigned long)pfr0);
	CHECK(MRS("mpidr_el1") == 1UL << 31 && MRS("revidr_el1") == 0, "mpidr %#lx revidr %#lx", (unsigned long)MRS("mpidr_el1"), (unsigned long)MRS("revidr_el1"));
	(void)MRS("id_aa64isar1_el1"); (void)MRS("id_aa64mmfr2_el1"); (void)MRS("S3_0_C0_C7_7");

	if (hw & HWCAP_CRC32) {
		uint32_t c = ~0U;
		running = "crc32";
		__asm__(".arch_extension crc\n crc32x %w0, %w0, %1" : "+r"(c) : "r"(0x0123456789abcdefUL));
		CHECK(c != ~0U, "crc32x left %#x", c);
	}
	if (hw & HWCAP_AES) {
		running = "aese";
		__asm__(".arch_extension crypto\n movi v0.16b, #1\n movi v1.16b, #2\n aese v0.16b, v1.16b" ::: "v0", "v1");
	}
	if (hw & HWCAP_ATOMICS) {
		uint64_t m = 5, r;
		running = "ldadd";
		__asm__(".arch_extension lse\n ldadd %2, %0, %1" : "=&r"(r), "+Q"(m) : "r"(3UL));
		CHECK(r == 5 && m == 8, "ldadd: %lu %lu", (unsigned long)r, (unsigned long)m);
	}
	if (hw & HWCAP_DCPOP) {
		static char line[256];
		running = "dc cvap";
		__asm__("sys #3, c7, c12, #1, %0" :: "r"(line));
	}
	/* a wait for an event nobody sends ends with the timer's event stream */
	if (hw & HWCAP_EVTSTRM) { alarm(5); __asm__("sevl\n wfe\n wfe"); alarm(0); }
	if (!fails) puts("OK");
	return fails != 0;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
