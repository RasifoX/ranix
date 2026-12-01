// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_NOFILE's hard limit stops at /proc/sys/fs/nr_open, root's too, as
 * Linux: nr_open + 1 and RLIM_INFINITY are EPERM, nr_open itself is taken.
 * Ranix had no nr_open and took any limit (LTP setrlimit03). Run as root. OK. */
#include <errno.h>
#include <stdio.h>
#include <sys/resource.h>

int main(void)
{
	FILE *f = fopen("/proc/sys/fs/nr_open", "r");
	unsigned long nr = 0;
	if (!f || fscanf(f, "%lu", &nr) != 1 || nr == 0) { puts("FAIL /proc/sys/fs/nr_open"); return 1; }
	fclose(f);
	struct rlimit old, r;
	getrlimit(RLIMIT_NOFILE, &old);
	r.rlim_cur = old.rlim_cur;
	r.rlim_max = nr + 1;
	if (setrlimit(RLIMIT_NOFILE, &r) != -1 || errno != EPERM) { printf("FAIL hard limit nr_open+1: errno %d, want EPERM\n", errno); return 1; }
	r.rlim_max = RLIM_INFINITY;
	if (setrlimit(RLIMIT_NOFILE, &r) != -1 || errno != EPERM) { printf("FAIL hard limit infinity: errno %d, want EPERM\n", errno); return 1; }
	r.rlim_max = nr;
	if (r.rlim_cur > nr) r.rlim_cur = nr;
	if (setrlimit(RLIMIT_NOFILE, &r)) { printf("FAIL hard limit nr_open: errno %d\n", errno); return 1; }
	puts("OK");
	return 0;
}
