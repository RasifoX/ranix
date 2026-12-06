// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* splice with a directory at either end is EINVAL, as Linux (a directory has
 * no splice_read or splice_write); Ranix reached the read and said EISDIR
 * (LTP splice07). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
	int fails = 0, p[2];
	if (pipe(p)) { puts("FAIL pipe"); return 1; }
	int d = open("/", O_RDONLY | O_DIRECTORY);
	long r = splice(d, NULL, p[1], NULL, 16, 0);
	if (!(r == -1 && (errno == EINVAL || errno == EBADF))) { printf("FAIL splice from a directory: %ld %s\n", r, strerror(errno)); fails++; }
	write(p[1], "x", 1);
	r = splice(p[0], NULL, d, NULL, 1, 0);
	if (!(r == -1 && (errno == EINVAL || errno == EBADF))) { printf("FAIL splice into a directory: %ld %s\n", r, strerror(errno)); fails++; }
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
