// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* renameat2's flag checks in Linux's order: an unknown flag, NOREPLACE with
 * EXCHANGE, and WHITEOUT with EXCHANGE are EINVAL before anything is looked up
 * (Ranix said EOPNOTSUPP for the last, LTP renameat201 case 6). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE  2
#define RENAME_WHITEOUT  4
#endif

static int try(unsigned flags)
{
	errno = 0;
	long r = syscall(SYS_renameat2, AT_FDCWD, "/nonexistent-a", AT_FDCWD, "/nonexistent-b", flags);
	return r == -1 ? errno : 0;
}

int main(void)
{
	struct { unsigned f; const char *what; } c[] = {
		{ 0x80, "an unknown flag" },
		{ RENAME_NOREPLACE | RENAME_EXCHANGE, "NOREPLACE|EXCHANGE" },
		{ RENAME_WHITEOUT | RENAME_EXCHANGE, "WHITEOUT|EXCHANGE" },
	};
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		int e = try(c[i].f);
		if (e != EINVAL) { printf("FAIL renameat2 with %s: errno %d, want EINVAL\n", c[i].what, e); return 1; }
	}
	puts("OK");
	return 0;
}
