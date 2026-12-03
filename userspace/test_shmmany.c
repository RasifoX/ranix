// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* SysV segments past 32 at once, as Linux's kernel.shmmni (4096): 200 small
 * segments made, each its own (a byte written through one attachment is that
 * segment's alone), then removed. On Ranix only (a live Linux host's limit is
 * not lowered), shmmni lowered to the count in use plus 3 refuses the fourth
 * new one with ENOSPC. Ranix's table was a fixed 32. OK. */
#define _GNU_SOURCE   /* struct shm_info's used_ids (musl) */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/utsname.h>
#include <unistd.h>

#define N 200
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static int ids[N], made;

static int used_now(void)
{
	struct shm_info si;
	int r = shmctl(0, SHM_INFO, (struct shmid_ds *)&si);
	return r < 0 ? -1 : si.used_ids;
}

static int put(const char *v)
{
	int fd = open("/proc/sys/kernel/shmmni", O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, v, strlen(v)) < 0 ? -1 : 0;
	close(fd);
	return r;
}

int main(void)
{
	int rc = 1;
	for (made = 0; made < N; made++) {
		ids[made] = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		if (ids[made] < 0) FAIL("segment %d: %s (Linux's shmmni is 4096)", made + 1, strerror(errno));
	}
	for (int i = 0; i < N; i += 37) {
		char *a = shmat(ids[i], NULL, 0);
		if (a == (void *)-1) FAIL("shmat %d: %s", i, strerror(errno));
		a[0] = (char)(i + 1);
		shmdt(a);
	}
	for (int i = 0; i < N; i += 37) {
		char *a = shmat(ids[i], NULL, SHM_RDONLY);
		if (a == (void *)-1 || a[0] != (char)(i + 1)) FAIL("segment %d does not hold its own byte", i);
		shmdt(a);
	}
	struct utsname u;
	if (!uname(&u) && strstr(u.release, "ranix") && getuid() == 0) {
		char old[16] = {0}, lim[16];
		int fd = open("/proc/sys/kernel/shmmni", O_RDONLY);
		if (fd < 0 || read(fd, old, sizeof old - 1) <= 0) FAIL("reading kernel.shmmni");
		close(fd);
		int inuse = used_now();
		snprintf(lim, sizeof lim, "%d\n", inuse + 3);
		if (put(lim)) FAIL("writing kernel.shmmni");
		int extra[4], e = 0, k;
		for (k = 0; k < 4; k++) { extra[k] = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600); if (extra[k] < 0) { e = errno; break; } }
		for (int j = 0; j < k; j++) shmctl(extra[j], IPC_RMID, NULL);
		put(old);
		if (k != 3 || e != ENOSPC) FAIL("under shmmni = in use + 3, %d more were made (then %s)", k, k < 4 ? strerror(e) : "none refused");
	}
	rc = 0;
	puts("OK");
out:
	for (int i = 0; i < made; i++) shmctl(ids[i], IPC_RMID, NULL);
	return rc;
}
