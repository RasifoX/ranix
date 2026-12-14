/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/sys/kernel/{overflowuid,overflowgid,cap_last_cap}: bubblewrap reads
 * the first two before it maps ids, systemd the last to size its capability
 * sets. 65534, 65534 and 40, as Linux. FAIL lines, then OK or FAILED n. */
#include <stdio.h>
#include <string.h>

static int fails;

static void want(const char *path, const char *v)
{
	char b[32] = "";
	FILE *f = fopen(path, "r");
	if (!f || !fgets(b, sizeof b, f)) { printf("FAIL %s: unreadable\n", path); fails++; if (f) fclose(f); return; }
	fclose(f);
	b[strcspn(b, "\n")] = 0;
	if (strcmp(b, v)) { printf("FAIL %s: '%s', want '%s'\n", path, b, v); fails++; }
}

int main(void)
{
	want("/proc/sys/kernel/overflowuid", "65534");
	want("/proc/sys/kernel/overflowgid", "65534");
	want("/proc/sys/kernel/cap_last_cap", "40");
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
