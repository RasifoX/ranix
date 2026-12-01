// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fallocate(PUNCH_HOLE | KEEP_SIZE) on a memfd (tmpfs), as Linux: the range
 * reads zeros, the bytes around it stay, the size does not change, a mapping
 * sees the zeros; PUNCH_HOLE without KEEP_SIZE is EOPNOTSUPP, and a write-sealed
 * memfd refuses it. Ranix said EOPNOTSUPP to any hole (LTP memfd_create01). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int fd = (int)syscall(SYS_memfd_create, "hole", MFD_ALLOW_SEALING);
	char buf[4 * 4096];
	memset(buf, 'x', sizeof buf);
	if (fd < 0 || write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) FAIL("setup");
	char *m = mmap(NULL, sizeof buf, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("mmap");
	(void)m[5000];
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE, 100, 100) != -1 || errno != EOPNOTSUPP) FAIL("PUNCH_HOLE without KEEP_SIZE: errno %d", errno);
	/* from 100 into the middle of page 2: partial, whole page 1, partial */
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 100, 2 * 4096)) FAIL("punch: errno %d", errno);
	char got[sizeof buf];
	if (pread(fd, got, sizeof got, 0) != (ssize_t)sizeof got) FAIL("pread");
	for (int i = 0; i < (int)sizeof got; i++) {
		char want = (i >= 100 && i < 100 + 2 * 4096) ? 0 : 'x';
		if (got[i] != want) FAIL("byte %d is %d, want %d", i, got[i], want);
	}
	if (m[5000] != 0 || m[99] != 'x') FAIL("the mapping does not see the hole");
	struct stat st;
	if (fstat(fd, &st) || st.st_size != (off_t)sizeof buf) FAIL("size changed to %ld", (long)st.st_size);
	munmap(m, sizeof buf);
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE)) FAIL("seal");
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 10) != -1 || errno != EPERM) FAIL("punch under F_SEAL_WRITE: errno %d", errno);
	{   /* F_SEAL_SHRINK: O_TRUNC through /proc/self/fd is refused */
		char p[64];
		if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK)) FAIL("seal shrink");
		snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
		if (open(p, O_RDWR | O_TRUNC) != -1 || errno != EPERM) FAIL("O_TRUNC reopen of a sealed memfd: errno %d", errno);
	}
	{   /* an end past the largest offset: EFBIG, also with KEEP_SIZE */
		int g = (int)syscall(SYS_memfd_create, "big", 0);
		long long big = 0x7fffffffffffffffLL - 1023;
		if (fallocate(g, FALLOC_FL_KEEP_SIZE, big, 1024) != -1 || errno != EFBIG) FAIL("KEEP_SIZE past the end: errno %d", errno);
		if (fallocate(g, FALLOC_FL_KEEP_SIZE, 1024, big) != -1 || errno != EFBIG) FAIL("KEEP_SIZE long length: errno %d", errno);
		close(g);
	}
	puts("OK");
	return 0;
}
