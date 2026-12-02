// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/meminfo lists the hugetlb pool as Linux does (HugePages_Total, _Free,
 * _Rsvd, _Surp, Hugepagesize) and /proc/sys/vm/nr_hugepages reads it; on
 * Ranix, as root, writing nr_hugepages grows the pool and meminfo follows (the
 * write is done only on Ranix: on a live Linux box it would take real memory).
 * Ranix listed none of it (LTP's tst_hugepage: futex_wake04, cachestat03).
 * OK. */
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long mi(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long v = -1;
	size_t kl = strlen(key);
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, key, kl) && sscanf(l + kl, "%ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}

static long nr(void)
{
	FILE *f = fopen("/proc/sys/vm/nr_hugepages", "r");
	long v = -1;
	if (f && fscanf(f, "%ld", &v) != 1) v = -1;
	if (f) fclose(f);
	return v;
}

int main(void)
{
	long tot = mi("HugePages_Total:"), fr = mi("HugePages_Free:"), sz = mi("Hugepagesize:");
	if (tot < 0 || fr < 0 || mi("HugePages_Rsvd:") < 0 || mi("HugePages_Surp:") < 0) FAIL("HugePages_* missing");
	if (sz <= 0) FAIL("Hugepagesize missing");
	if (nr() != tot) FAIL("nr_hugepages %ld, HugePages_Total %ld", nr(), tot);
	struct utsname u;
	if (geteuid() == 0 && uname(&u) == 0 && strstr(u.release, "ranix")) {
		if (sz != 2048) FAIL("Hugepagesize %ld kB, want 2048", sz);
		FILE *w = fopen("/proc/sys/vm/nr_hugepages", "w");
		if (!w) FAIL("open nr_hugepages for writing");
		fprintf(w, "%ld\n", tot + 2);
		fclose(w);
		if (mi("HugePages_Total:") != tot + 2 || mi("HugePages_Free:") != fr + 2 || nr() != tot + 2)
			FAIL("pool after +2: total %ld free %ld", mi("HugePages_Total:"), mi("HugePages_Free:"));
		w = fopen("/proc/sys/vm/nr_hugepages", "w");
		if (w) { fprintf(w, "%ld\n", tot); fclose(w); }
		if (nr() != tot) FAIL("pool not restored: %ld", nr());
	}
	puts("OK");
	return 0;
}
