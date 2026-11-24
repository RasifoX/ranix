// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/cpuinfo "flags" as Linux prints it on x86: programs pick code paths
 * from it (and test_cstateguard reads "monitor" there). Ranix printed no flags
 * line at all. This runs CPUID itself and checks a sample of features both
 * ways: a flag is listed exactly when the CPU has it. AVX-family flags also
 * need the OS to have enabled the YMM state (XCR0 bit 2), as on Linux.
 * Also the "cpuid level", "clflush size" and "address sizes" lines. OK. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#include <cpuid.h>

static char flags[8192], line[8192];

static int listed(const char *name)
{
	size_t n = strlen(name);
	for (const char *p = flags; (p = strstr(p, name)); p += n)
		if ((p == flags || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\n' || p[n] == 0)) return 1;
	return 0;
}

static int field(const char *key, char *out, size_t sz)
{
	FILE *f = fopen("/proc/cpuinfo", "r"); size_t k = strlen(key); int ok = 0;
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, key, k) && strchr(line, ':')) { snprintf(out, sz, "%s", strchr(line, ':') + 2); ok = 1; break; }
	if (f) fclose(f);
	return ok;
}

struct feat { const char *name; unsigned leaf, sub, reg, bit; int avx; };
/* reg: 0 eax 1 ebx 2 ecx 3 edx */
static const struct feat F[] = {
	{ "fpu", 1, 0, 3, 0, 0 },   { "tsc", 1, 0, 3, 4, 0 },   { "apic", 1, 0, 3, 9, 0 },
	{ "cmov", 1, 0, 3, 15, 0 }, { "clflush", 1, 0, 3, 19, 0 }, { "sse2", 1, 0, 3, 26, 0 },
	{ "ht", 1, 0, 3, 28, 0 },
	{ "pni", 1, 0, 2, 0, 0 },   { "monitor", 1, 0, 2, 3, 0 }, { "vmx", 1, 0, 2, 5, 0 },
	{ "ssse3", 1, 0, 2, 9, 0 }, { "cx16", 1, 0, 2, 13, 0 },  { "pcid", 1, 0, 2, 17, 0 },
	{ "sse4_2", 1, 0, 2, 20, 0 }, { "x2apic", 1, 0, 2, 21, 0 }, { "popcnt", 1, 0, 2, 23, 0 },
	{ "aes", 1, 0, 2, 25, 0 },  { "xsave", 1, 0, 2, 26, 0 },  { "avx", 1, 0, 2, 28, 1 },
	{ "rdrand", 1, 0, 2, 30, 0 }, { "hypervisor", 1, 0, 2, 31, 0 },
	{ "syscall", 0x80000001, 0, 3, 11, 0 }, { "nx", 0x80000001, 0, 3, 20, 0 },
	{ "pdpe1gb", 0x80000001, 0, 3, 26, 0 }, { "rdtscp", 0x80000001, 0, 3, 27, 0 },
	{ "lm", 0x80000001, 0, 3, 29, 0 },      { "lahf_lm", 0x80000001, 0, 2, 0, 0 },
	{ "fsgsbase", 7, 0, 1, 0, 0 }, { "bmi1", 7, 0, 1, 3, 0 }, { "avx2", 7, 0, 1, 5, 1 },
	{ "smep", 7, 0, 1, 7, 0 },  { "erms", 7, 0, 1, 9, 0 },  { "invpcid", 7, 0, 1, 10, 0 },
	{ "rdseed", 7, 0, 1, 18, 0 }, { "smap", 7, 0, 1, 20, 0 }, { "clflushopt", 7, 0, 1, 23, 0 },
	{ "xsaveopt", 0xd, 1, 0, 0, 0 },
};

int main(void)
{
	if (!field("flags", flags, sizeof flags)) { puts("FAIL no flags line in /proc/cpuinfo"); return 1; }
	unsigned a, b, c, d, max, maxx;
	__cpuid(0, max, b, c, d);
	__cpuid(0x80000000, maxx, b, c, d);
	__cpuid(1, a, b, c, d);
	int ymm = 0;
	if (c & (1u << 27)) { unsigned lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); ymm = (lo & 6) == 6; }
	int bad = 0;
	for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
		unsigned r[4] = {0};
		int have_leaf = F[i].leaf >= 0x80000000 ? F[i].leaf <= maxx : F[i].leaf <= max;
		if (have_leaf) __cpuid_count(F[i].leaf, F[i].sub, r[0], r[1], r[2], r[3]);
		int has = have_leaf && (r[F[i].reg] >> F[i].bit & 1) && (!F[i].avx || ymm);
		if (has != listed(F[i].name)) {
			printf("FAIL flag %s: cpu %s, cpuinfo %s\n", F[i].name, has ? "has" : "lacks", has ? "lacks" : "lists");
			bad = 1;
		}
	}
	char v[64];
	if (!field("cpuid level", v, sizeof v) || (unsigned)strtoul(v, 0, 10) != max) { printf("FAIL cpuid level, want %u\n", max); bad = 1; }
	__cpuid(1, a, b, c, d);
	if (!field("clflush size", v, sizeof v) || (unsigned)strtoul(v, 0, 10) != ((b >> 8) & 0xff) * 8) { puts("FAIL clflush size"); bad = 1; }
	if (maxx >= 0x80000008) {
		__cpuid(0x80000008, a, b, c, d);
		char want[64]; snprintf(want, sizeof want, "%u bits physical, %u bits virtual", a & 0xff, (a >> 8) & 0xff);
		if (!field("address sizes", v, sizeof v) || strncmp(v, want, strlen(want))) { printf("FAIL address sizes, want \"%s\"\n", want); bad = 1; }
	}
	if (bad) return 1;
	puts("OK");
	return 0;
}
#else
int main(void) { puts("OK"); return 0; }   /* x86 flags only */
#endif
