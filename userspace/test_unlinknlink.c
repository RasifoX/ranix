// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* test_unlinknlink DIR: a file removed while open says 0 links through fstat,
 * as on Linux, and a second name keeps the count right (2, then 1, then 0).
 * Ranix showed 1 on ext2, vfat and exfat: the filesystems said 0 but the VFS
 * takes a bare 0 for "no link count" and shows 1. Prints OK last. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static unsigned long links(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? 99 : (unsigned long)st.st_nlink;
}

int main(int argc, char **argv)
{
	char a[512], b[512];
	snprintf(a, sizeof a, "%s/nl-a.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	snprintf(b, sizeof b, "%s/nl-b.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(a, O_CREAT | O_RDWR | O_EXCL, 0600);
	if (fd < 0) FAIL("open %s: %s", a, strerror(errno));
	if (links(fd) != 1) FAIL("new file: %lu links", links(fd));
	int hard = link(a, b) == 0;   /* vfat and exfat have no hard links */
	if (hard && links(fd) != 2) FAIL("after link: %lu", links(fd));
	if (unlink(a)) FAIL("unlink: %s", strerror(errno));
	if (hard && links(fd) != 1) FAIL("one name left: %lu", links(fd));
	if (hard && unlink(b)) FAIL("unlink second: %s", strerror(errno));
	if (links(fd) != 0) FAIL("removed, open: %lu links", links(fd));
	if (write(fd, "x", 1) != 1) FAIL("write after unlink");
	close(fd);
	puts("OK");
	return 0;
}
