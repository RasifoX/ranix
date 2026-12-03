// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kernel.shm_next_id and msg_next_id as Linux's (CRIU): written N, the next
 * segment or queue gets id N, the first free one above it when N is taken, and
 * the file reads -1 after. Ranix had neither (LTP shmget05/06, msgget04/05).
 * Past IPCMNI Ranix's table-index ids cannot follow Linux's sequence numbers:
 * EINVAL there. Root; not run on a live Linux host (system-wide). OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/shm.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

static int put(const char *f, const char *v)
{
	int fd = open(f, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static long get(const char *f)
{
	char b[32] = {0};
	int fd = open(f, O_RDONLY);
	if (fd < 0) return -100;
	if (read(fd, b, sizeof b - 1) < 0) b[0] = 0;
	close(fd);
	return strtol(b, NULL, 10);
}

static int mk(int shm) { return shm ? shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600) : msgget(IPC_PRIVATE, IPC_CREAT | 0600); }
static void rm(int shm, int id) { if (shm) shmctl(id, IPC_RMID, NULL); else msgctl(id, IPC_RMID, NULL); }

static int one(int shm)
{
	const char *f = shm ? "/proc/sys/kernel/shm_next_id" : "/proc/sys/kernel/msg_next_id";
	const char *k = shm ? "shm" : "msg";
	if (get(f) != -1) FAIL("%s_next_id reads %ld, Linux -1", k, get(f));
	int e;
	if ((e = put(f, "57\n"))) FAIL("writing %s_next_id 57: %s", k, strerror(-e));
	int a = mk(shm);
	if (a != 57) { rm(shm, a); FAIL("%s: id %d after next_id 57", k, a); }
	if (get(f) != -1) { rm(shm, a); FAIL("%s_next_id reads %ld after use, Linux -1", k, get(f)); }
	put(f, "57\n");
	int b = mk(shm);   /* 57 is taken: the first free above */
	if (b != 58) { rm(shm, a); rm(shm, b); FAIL("%s: id %d with 57 taken, Linux 58", k, b); }
	rm(shm, a); rm(shm, b);
	if (put(f, "-5\n") != -EINVAL) FAIL("%s_next_id -5 accepted", k);
	if (put(f, "40000\n") != -EINVAL) FAIL("%s_next_id 40000 accepted (past IPCMNI)", k);
	return 0;
}

int main(void)
{
	if (getuid() != 0) FAIL("needs root");
	if (one(1) || one(0)) return 1;
	puts("OK");
	return 0;
}
