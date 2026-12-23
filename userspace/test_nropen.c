// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_NOFILE's hard limit stops at /proc/sys/fs/nr_open, root's too, as
 * Linux: nr_open + 1 and RLIM_INFINITY are EPERM, nr_open itself is taken.
 * Ranix had no nr_open and took any limit (LTP setrlimit03). Run as root. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/resource.h>

int main(void)
{
	FILE *f = fopen("/proc/sys/fs/nr_open", "r");
	unsigned long nr = 0;
	if (!f || fscanf(f, "%lu", &nr) != 1 || nr == 0) { puts("FAIL /proc/sys/fs/nr_open"); return 1; }
	/* less than a word of descriptors is no ceiling: with 0 no program could start any more */
	for (int i = 0; i < 2; i++) {
		int fd = open("/proc/sys/fs/nr_open", O_WRONLY);
		ssize_t r = write(fd, i ? "63" : "0", i ? 2 : 1);
		if (r != -1 || errno != EINVAL) {
			char b[24];
			if (pwrite(fd, b, (size_t)snprintf(b, sizeof b, "%lu", nr), 0) < 0) { }
			printf("FAIL %s taken as nr_open\n", i ? "63" : "0");
			return 1;
		}
		close(fd);
	}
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
