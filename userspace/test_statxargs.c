// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* statx refuses unknown flags, both sync-type bits at once, and the reserved
 * mask bit (EINVAL), as Linux; known flags and any other mask work. Ranix
 * ignored both (LTP statx03). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include "statx_compat.h"

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	struct statx sx;
	if (statx(AT_FDCWD, "/", -1, 0, &sx) != -1 || errno != EINVAL) FAIL("flags -1: errno %d", errno);
	if (statx(AT_FDCWD, "/", AT_STATX_FORCE_SYNC | AT_STATX_DONT_SYNC, 0, &sx) != -1 || errno != EINVAL) FAIL("both sync bits: errno %d", errno);
	if (statx(AT_FDCWD, "/", 0, 0x80000000u, &sx) != -1 || errno != EINVAL) FAIL("reserved mask: errno %d", errno);
	if (statx(AT_FDCWD, "/", 0, -1 & ~0x80000000u, &sx)) FAIL("wide mask: errno %d", errno);
	if (statx(AT_FDCWD, "/", AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_DONT_SYNC, STATX_BASIC_STATS, &sx)) FAIL("known flags: errno %d", errno);
	puts("OK");
	return 0;
}
