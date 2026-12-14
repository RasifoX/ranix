/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* asess's own limits on what a caller asks for: a memory limit past what a
 * long holds (2^63, 2^64-1) is "no limit of its own", read back as a large
 * positive value, never as none or zero; a root path with no NUL within
 * PATH_MAX is ENAMETOOLONG, never cut short into another directory. Root.
 * FAIL lines, then OK or FAILED n. Reported by a reader of the source. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdlib.h>
#include "asess_test.h"

static long create(unsigned long long mem_max, const char *root)
{
	struct asess_attr a;
	memset(&a, 0, sizeof(a));
	a.size = sizeof(a);
	a.uid = UID;
	a.gid = GID;
	a.root = (unsigned long long)(unsigned long)root;
	a.mem_max = mem_max;
	return asess(ASESS_CREATE, -1, &a, sizeof(a));
}

static void big(unsigned long long m, unsigned long long want_min, const char *what)
{
	long sfd = create(m, "/");
	if (sfd < 0) { printf("FAIL %s: create errno %d\n", what, errno); fails++; return; }
	struct asess_info in;
	memset(&in, 0, sizeof(in));
	if (asess(ASESS_INFO, (int)sfd, &in, sizeof(in)) != 0) { printf("FAIL %s: info errno %d\n", what, errno); fails++; }
	else if (in.mem_max < want_min || in.mem_max > (unsigned long long)LONG_MAX) { printf("FAIL %s: mem_max read back as %llu\n", what, in.mem_max); fails++; }
	close((int)sfd);
}

int main(void)
{
	big(1ULL << 63, 1ULL << 62, "2^63");
	big(~0ULL, 1ULL << 62, "2^64-1");
	big(4ULL << 30, 4ULL << 30, "4 GiB");
	/* "/tmp" then slashes past PATH_MAX, then a name that does not exist: cut
	 * at PATH_MAX it would be a valid "/tmp////...", a different directory */
	char *p = malloc(PATH_MAX + 64);
	memset(p, '/', PATH_MAX + 64);
	memcpy(p, "/tmp", 4);
	memcpy(p + PATH_MAX + 50, "nosuchdir", 9);
	p[PATH_MAX + 63] = '\0';
	long r = create(0, p);
	if (r >= 0) { printf("FAIL over-long root: a session was made (cut short to /tmp)\n"); fails++; close((int)r); }
	else if (errno != ENAMETOOLONG) { printf("FAIL over-long root: errno %d, want ENAMETOOLONG\n", errno); fails++; }
	free(p);
	return finish();
}
