// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* O_APPEND on tmpfs, as Linux: the position starts at 0 (a read reads from the
 * start), a write lands at the end and leaves the position there. Ranix put the
 * position at the end on open (LTP open12 on tmpfs). OK. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	char p[] = "/tmp/apos.XXXXXX";
	int w = mkstemp(p);
	if (w < 0 || write(w, "0123456789", 10) != 10) FAIL("setup");
	close(w);
	int fd = open(p, O_RDWR | O_APPEND);
	unlink(p);
	if (fd < 0) FAIL("open");
	if (lseek(fd, 0, SEEK_CUR) != 0) FAIL("start position %ld", (long)lseek(fd, 0, SEEK_CUR));
	char b[4] = { 0 };
	if (read(fd, b, 3) != 3 || memcmp(b, "012", 3)) FAIL("read from the start: %s", b);
	if (write(fd, "ab", 2) != 2) FAIL("write");
	if (lseek(fd, 0, SEEK_CUR) != 12) FAIL("after write at %ld", (long)lseek(fd, 0, SEEK_CUR));
	char all[13] = { 0 };
	if (pread(fd, all, 12, 0) != 12 || strcmp(all, "0123456789ab")) FAIL("content %s", all);
	puts("OK");
	return 0;
}
