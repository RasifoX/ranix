// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* remap_file_pages, as Linux emulates it: a page of a shared file mapping shows
 * another page of the file afterwards, and writes through it reach that page;
 * a non-zero prot, a private mapping or an address outside any mapping is
 * EINVAL. Ranix had no such call (LTP remap_file_pages01/02: ENOSYS). On a
 * SysV segment IPC_RMID removed it is EIDRM (LTP shmctl05 remapped for ever). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long rfp(void *a, size_t s, int prot, size_t pg, int fl) { return syscall(SYS_remap_file_pages, a, s, prot, pg, fl); }

int main(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	char path[] = "/tmp/remapfpXXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) FAIL("mkstemp");
	unlink(path);
	char *buf = malloc(ps);
	for (int i = 0; i < 4; i++) { memset(buf, 'A' + i, ps); if (write(fd, buf, ps) != ps) FAIL("write"); }
	char *m = mmap(NULL, 4 * ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("mmap");
	if (rfp(m, ps, 0, 3, 0)) FAIL("remap_file_pages: %s", strerror(errno));
	if (m[0] != 'D' || m[ps - 1] != 'D') FAIL("page 0 shows '%c', the file's page 3 is 'D'", m[0]);
	if (m[ps] != 'B') FAIL("the next page changed: '%c'", m[ps]);
	m[1] = 'x';
	char c;
	if (pread(fd, &c, 1, 3 * ps + 1) != 1 || c != 'x') FAIL("a write through the remapped page did not reach the file's page 3");
	errno = 0;
	if (rfp(m, ps, PROT_READ, 1, 0) != -1 || errno != EINVAL) FAIL("prot != 0: %s, Linux EINVAL", strerror(errno));
	char *pv = mmap(NULL, ps, PROT_READ, MAP_PRIVATE, fd, 0);
	errno = 0;
	if (rfp(pv, ps, 0, 1, 0) != -1 || errno != EINVAL) FAIL("a private mapping: %s, Linux EINVAL", strerror(errno));
	munmap(pv, ps);
	munmap(m, 4 * ps);
	errno = 0;
	if (rfp(m, ps, 0, 1, 0) != -1 || errno != EINVAL) FAIL("an unmapped address: %s, Linux EINVAL", strerror(errno));
	int id = shmget(IPC_PRIVATE, ps, IPC_CREAT | 0600);
	if (id < 0) FAIL("shmget: %s", strerror(errno));
	char *sm = shmat(id, NULL, 0);
	if (sm == (void *)-1) FAIL("shmat: %s", strerror(errno));
	if (rfp(sm, ps, 0, 0, 0)) FAIL("remap of a live segment: %s", strerror(errno));
	shmctl(id, IPC_RMID, NULL);
	errno = 0;
	long r = rfp(sm, ps, 0, 0, 0);
	if (r != -1 || (errno != EIDRM && errno != EINVAL)) FAIL("remap of a removed segment: %s, Linux EIDRM", r ? strerror(errno) : "taken");
	shmdt(sm);
	puts("OK");
	return 0;
}
