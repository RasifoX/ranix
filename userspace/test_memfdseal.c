// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* memfd seals, as Linux: without MFD_ALLOW_SEALING the memfd carries F_SEAL_SEAL;
 * with it, F_SEAL_WRITE refuses write and a writable shared mmap (EPERM) and
 * cannot be added while one exists (EBUSY); F_SEAL_SHRINK and F_SEAL_GROW refuse
 * a resize that way; F_SEAL_SEAL refuses more seals; a non-memfd is EINVAL; a
 * name past 249 bytes is EINVAL. Ranix had no seals (LTP memfd_create01-02). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
static int mfd(const char *n, unsigned fl) { return (int)syscall(SYS_memfd_create, n, fl); }

int main(void)
{
	int a = mfd("plain", 0);
	if (a < 0) FAIL("memfd_create: errno %d", errno);
	if (fcntl(a, F_GET_SEALS) != F_SEAL_SEAL) FAIL("no ALLOW_SEALING: seals %d, want F_SEAL_SEAL", fcntl(a, F_GET_SEALS));
	if (fcntl(a, F_ADD_SEALS, F_SEAL_WRITE) != -1 || errno != EPERM) FAIL("seal on a sealed memfd: errno %d", errno);
	int s = mfd("sealed", MFD_ALLOW_SEALING);
	if (s < 0 || fcntl(s, F_GET_SEALS) != 0) FAIL("ALLOW_SEALING: seals %d", fcntl(s, F_GET_SEALS));
	if (ftruncate(s, 8192) || write(s, "abc", 3) != 3) FAIL("setup");
	char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0);
	if (m == MAP_FAILED) FAIL("mmap");
	if (fcntl(s, F_ADD_SEALS, F_SEAL_WRITE) != -1 || errno != EBUSY) FAIL("F_SEAL_WRITE with a writable mapping: errno %d", errno);
	munmap(m, 8192);
	if (fcntl(s, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW)) FAIL("add seals: errno %d", errno);
	if (fcntl(s, F_GET_SEALS) != (F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW)) FAIL("seals read back %d", fcntl(s, F_GET_SEALS));
	if (write(s, "x", 1) != -1 || errno != EPERM) FAIL("write under F_SEAL_WRITE: errno %d", errno);
	if (pwrite(s, "x", 1, 0) != -1 || errno != EPERM) FAIL("pwrite under F_SEAL_WRITE: errno %d", errno);
	if (mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0) != MAP_FAILED || errno != EPERM) FAIL("writable shared mmap: errno %d", errno);
	char *ro = mmap(NULL, 8192, PROT_READ, MAP_SHARED, s, 0);
	if (ro == MAP_FAILED) FAIL("read-only mmap refused: errno %d", errno);
	if (mprotect(ro, 8192, PROT_READ | PROT_WRITE) == 0) FAIL("mprotect made a mapping of a write-sealed memfd writable");
	if (ftruncate(s, 4096) != -1 || errno != EPERM) FAIL("shrink under F_SEAL_SHRINK: errno %d", errno);
	if (ftruncate(s, 16384) != -1 || errno != EPERM) FAIL("grow under F_SEAL_GROW: errno %d", errno);
	if (fcntl(s, F_ADD_SEALS, F_SEAL_SEAL) || fcntl(s, F_ADD_SEALS, F_SEAL_GROW) != -1 || errno != EPERM)
		FAIL("seals after F_SEAL_SEAL: errno %d", errno);
	{   /* a reopen through /proc/self/fd is the same memfd, seals and all */
		char p[64];
		snprintf(p, sizeof p, "/proc/self/fd/%d", s);
		int r = open(p, O_RDWR);
		if (r < 0) FAIL("reopen through %s: errno %d", p, errno);
		if (fcntl(r, F_GET_SEALS) != fcntl(s, F_GET_SEALS)) FAIL("the reopened memfd has other seals");
		close(r);
	}
	if (fcntl(0, F_GET_SEALS) != -1 || errno != EINVAL) FAIL("F_GET_SEALS on stdin: errno %d", errno);
	char longname[260];
	memset(longname, 'a', sizeof longname - 1); longname[sizeof longname - 1] = 0;
	if (mfd(longname, 0) != -1 || errno != EINVAL) FAIL("259-byte name: errno %d", errno);
	if (mfd("x", 0x100) != -1 || errno != EINVAL) FAIL("flag 0x100: errno %d", errno);
	puts("OK");
	return 0;
}
