// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* SysV shared memory as Linux's: a segment past 32 MB (Ranix's was one
 * contiguous block, 32 MB at most), its pages coming on first touch, shared
 * with a fork child both ways, shm_nattch counting the attachments (2 after a
 * fork, 1 after the child goes, 0 after shmdt), shmat over a mapped range
 * EINVAL without SHM_REMAP, SHM_RDONLY not made writable by mprotect, and
 * (on Ranix only: a live Linux host's limit is not lowered) kernel.shmmax
 * holding a new segment to it. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)
#define BIG (64UL << 20)

static long PG;

static int resident(void *a, size_t len)
{
	size_t n = len / PG;
	unsigned char *v = malloc(n);
	if (!v || mincore(a, len, v)) { free(v); return -1; }
	int c = 0;
	for (size_t i = 0; i < n; i++) c += v[i] & 1;
	free(v);
	return c;
}

static long nattch(int id)
{
	struct shmid_ds ds;
	return shmctl(id, IPC_STAT, &ds) ? -1 : (long)ds.shm_nattch;
}

static int big(void)
{
	int id = shmget(IPC_PRIVATE, BIG, IPC_CREAT | 0600);
	if (id < 0) FAIL("shmget 64 MB: %s", strerror(errno));
	char *a = shmat(id, NULL, 0);
	if (a == (void *)-1) { shmctl(id, IPC_RMID, NULL); FAIL("shmat: %s", strerror(errno)); }
	int r = resident(a, BIG);
	if (r != 0) { shmctl(id, IPC_RMID, NULL); FAIL("%d of %lu untouched segment pages in memory", r, BIG / PG); }
	a[0] = 1; a[BIG / 2] = 2; a[BIG - 1] = 3;
	if ((r = resident(a, BIG)) != 3) { shmctl(id, IPC_RMID, NULL); FAIL("%d pages in memory after touching 3", r); }
	if (nattch(id) != 1) { shmctl(id, IPC_RMID, NULL); FAIL("nattch %ld with one attachment", nattch(id)); }
	int p1[2], p2[2];
	if (pipe(p1) || pipe(p2)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) {
		char z;
		a[1000 * PG] = 0x41;
		if (write(p1[1], "x", 1) != 1) _exit(1);
		if (read(p2[0], &z, 1) != 1) _exit(1);
		_exit(a[2000 * PG] == 0x42 ? 0 : 2);
	}
	char z;
	if (read(p1[0], &z, 1) != 1) FAIL("sync");
	long n2 = nattch(id);
	if (a[1000 * PG] != 0x41) { shmctl(id, IPC_RMID, NULL); FAIL("the child's store is not the parent's"); }
	a[2000 * PG] = 0x42;
	if (write(p2[1], "x", 1) != 1) FAIL("sync");
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { shmctl(id, IPC_RMID, NULL); FAIL("the parent's store is not the child's"); }
	if (n2 != 2) { shmctl(id, IPC_RMID, NULL); FAIL("nattch %ld with the child attached too, Linux 2", n2); }
	if (nattch(id) != 1) { shmctl(id, IPC_RMID, NULL); FAIL("nattch %ld after the child went", nattch(id)); }
	/* a range in use: EINVAL, unless SHM_REMAP */
	char *m = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (shmat(id, m, 0) != (void *)-1 || errno != EINVAL) { shmctl(id, IPC_RMID, NULL); FAIL("shmat over a mapped range without SHM_REMAP was not EINVAL"); }
	char *b = shmat(id, m, SHM_REMAP);
	if (b != m) { shmctl(id, IPC_RMID, NULL); FAIL("shmat with SHM_REMAP: %s", strerror(errno)); }
	if (b[BIG / 2] != 2) { shmctl(id, IPC_RMID, NULL); FAIL("the second attachment does not see the bytes"); }
	if (nattch(id) != 2) { shmctl(id, IPC_RMID, NULL); FAIL("nattch %ld with two attachments", nattch(id)); }
	shmdt(b); shmdt(a);
	if (nattch(id) != 0) { shmctl(id, IPC_RMID, NULL); FAIL("nattch %ld after both shmdt", nattch(id)); }
	/* read-only stays so */
	char *ro = shmat(id, NULL, SHM_RDONLY);
	if (ro == (void *)-1) { shmctl(id, IPC_RMID, NULL); FAIL("SHM_RDONLY: %s", strerror(errno)); }
	if (ro[0] != 1) { shmctl(id, IPC_RMID, NULL); FAIL("a read-only attachment does not see the bytes"); }
	if (mprotect(ro, PG, PROT_READ | PROT_WRITE) == 0) { shmctl(id, IPC_RMID, NULL); FAIL("mprotect made a SHM_RDONLY attachment writable"); }
	shmdt(ro);
	shmctl(id, IPC_RMID, NULL);
	return 0;
}

/* Ranix only: kernel.shmmax lowered holds a new segment to it (EINVAL past) */
static int shmmax(void)
{
	struct utsname u;
	if (uname(&u) || !strstr(u.release, "ranix") || getuid() != 0) return 0;
	char old[32] = {0};
	int fd = open("/proc/sys/kernel/shmmax", O_RDONLY);
	if (fd < 0 || read(fd, old, sizeof old - 1) <= 0) FAIL("reading kernel.shmmax");
	close(fd);
	fd = open("/proc/sys/kernel/shmmax", O_WRONLY);
	if (fd < 0 || write(fd, "1048576\n", 8) != 8) FAIL("writing kernel.shmmax: %s", strerror(errno));
	close(fd);
	int id = shmget(IPC_PRIVATE, 2 << 20, IPC_CREAT | 0600), e = errno;
	if (id >= 0) shmctl(id, IPC_RMID, NULL);
	int ok = shmget(IPC_PRIVATE, 1 << 20, IPC_CREAT | 0600);
	if (ok >= 0) shmctl(ok, IPC_RMID, NULL);
	fd = open("/proc/sys/kernel/shmmax", O_WRONLY);
	if (fd < 0 || write(fd, old, strlen(old)) < 0) FAIL("restoring kernel.shmmax");
	close(fd);
	if (id >= 0 || e != EINVAL) FAIL("a 2 MB segment under shmmax 1 MB: %s", id >= 0 ? "made" : strerror(e));
	if (ok < 0) FAIL("a 1 MB segment under shmmax 1 MB refused");
	return 0;
}

int main(void)
{
	PG = sysconf(_SC_PAGESIZE);
	if (big() || shmmax()) return 1;
	puts("OK");
	return 0;
}
