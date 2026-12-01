// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* copy_file_range with offsets, as Linux: a given offset is read or written at
 * and advanced, the fd's own position stays; a missing one uses and advances
 * the fd position; overlapping ranges of one file are EINVAL. Ranix moved the
 * fd position to a given offset (LTP copy_file_range01: 1524 failures). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	char a[] = "./cfra.XXXXXX", b[] = "./cfrb.XXXXXX";
	int in = mkstemp(a), out = mkstemp(b);
	if (in < 0 || out < 0) FAIL("mkstemp");
	unlink(a); unlink(b);
	if (write(in, "0123456789abcdef", 16) != 16) FAIL("write");
	lseek(in, 2, SEEK_SET);
	if (write(out, "XXXXXXXXXXXXXXXX", 16) != 16) FAIL("write out");
	lseek(out, 5, SEEK_SET);

	off_t oi = 10, oo = 0;
	if (copy_file_range(in, &oi, out, &oo, 4, 0) != 4) FAIL("both offsets: errno %d", errno);
	if (oi != 14 || oo != 4) FAIL("offsets advanced to %lld %lld", (long long)oi, (long long)oo);
	if (lseek(in, 0, SEEK_CUR) != 2 || lseek(out, 0, SEEK_CUR) != 5) FAIL("fd positions moved: %ld %ld", (long)lseek(in, 0, SEEK_CUR), (long)lseek(out, 0, SEEK_CUR));

	oo = 8;   /* in from its position (2), out at 8 */
	if (copy_file_range(in, NULL, out, &oo, 3, 0) != 3) FAIL("in by position: errno %d", errno);
	if (lseek(in, 0, SEEK_CUR) != 5 || lseek(out, 0, SEEK_CUR) != 5 || oo != 11) FAIL("in by position: %ld %ld %lld", (long)lseek(in, 0, SEEK_CUR), (long)lseek(out, 0, SEEK_CUR), (long long)oo);

	oi = 0;   /* in at 0, out from its position (5) */
	if (copy_file_range(in, &oi, out, NULL, 2, 0) != 2) FAIL("out by position: errno %d", errno);
	if (lseek(out, 0, SEEK_CUR) != 7 || lseek(in, 0, SEEK_CUR) != 5 || oi != 2) FAIL("out by position");

	char got[17] = {0};
	if (pread(out, got, 16, 0) != 16) FAIL("pread");
	if (strcmp(got, "abcdX01X234XXXXX")) FAIL("content %s", got);

	oi = 0; oo = 2;   /* one file, overlapping */
	if (copy_file_range(in, &oi, in, &oo, 4, 0) != -1 || errno != EINVAL) FAIL("overlap: errno %d", errno);
	oi = 0; oo = 16;
	if (copy_file_range(in, &oi, in, &oo, 4, 0) != 4) FAIL("same file apart: errno %d", errno);
	puts("OK");
	return 0;
}
