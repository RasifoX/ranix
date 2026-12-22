// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mincore on a file mapping says what is in memory, as Linux. File mappings
 * fill lazily (c1057): mlock of a shared file mapping left its pages unread and
 * mincore said none was resident (LTP mincore02), and a page another process
 * had faulted in was not resident for a mapping that had not touched it (LTP
 * mincore04). Here: a 4-page file mlock'ed through MAP_SHARED, all resident;
 * then a child locks a fresh file through its own mapping and the parent's
 * untouched private mapping of it reports all 4. Memory with no disk behind it
 * says the same: what a child stored to in a file of /tmp, a memfd, shared
 * anonymous memory and a SysV segment is resident for the parent, and a page
 * nobody stored to is not. Usage: test_mincorefile DIR (ext2 with 4 KB blocks).
 * OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define N 4

static int resident(void *a, size_t len)
{
	unsigned char v[N];
	if (mincore(a, len, v)) return -1;
	int r = 0;
	for (int i = 0; i < N; i++) r += v[i] & 1;
	return r;
}

enum { TMP, MEMFD, ANON, SYSV, KINDS };
static const char *const kind[KINDS] = { "a file of /tmp", "a memfd", "shared anonymous memory", "a SysV segment" };

static char *in_memory(int k, size_t len)
{
	int fd = -1;
	if (k == SYSV) {
		int id = shmget(IPC_PRIVATE, len, IPC_CREAT | 0600);
		char *m = shmat(id, NULL, 0);
		shmctl(id, IPC_RMID, NULL);
		return m;
	}
	if (k == TMP) { fd = open("/tmp/mincore-c", O_RDWR | O_CREAT | O_TRUNC, 0600); unlink("/tmp/mincore-c"); }
	if (k == MEMFD) fd = (int)syscall(SYS_memfd_create, "mincore", 0);
	if (k != ANON && ftruncate(fd, (off_t)len)) return MAP_FAILED;
	char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED | (k == ANON ? MAP_ANONYMOUS : 0), fd, 0);
	if (fd >= 0) close(fd);
	return m;
}

/* the child stores to pages 1 and 3 of its mapping, the parent has touched none */
static int stored_by_child(int k, size_t len)
{
	unsigned char v[N] = { 0 };
	int st = -1;
	char *m = in_memory(k, len);
	if (m == MAP_FAILED) { printf("FAIL mapping %s\n", kind[k]); return 1; }
	pid_t c = fork();
	if (!c) { m[len / N] = 1; m[3 * (len / N)] = 1; _exit(0); }
	waitpid(c, &st, 0);
	if (st || mincore(m, len, v) || (v[0] & 1) || !(v[1] & 1) || (v[2] & 1) || !(v[3] & 1)) {
		printf("FAIL %s: pages 1 and 3 stored to by a child, resident %d %d %d %d\n",
		       kind[k], v[0] & 1, v[1] & 1, v[2] & 1, v[3] & 1);
		return 1;
	}
	return munmap(m, len) && k != SYSV;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	long ps = sysconf(_SC_PAGESIZE);
	size_t len = (size_t)ps * N;
	char a[256], b[256], buf[4 * 4096];
	snprintf(a, sizeof a, "%s/mincore-a", dir);
	snprintf(b, sizeof b, "%s/mincore-b", dir);
	memset(buf, 42, sizeof buf);
	int fa = open(a, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fa < 0 || write(fa, buf, len) != (ssize_t)len) { puts("FAIL file a"); return 1; }
	void *ma = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fa, 0);
	if (ma == MAP_FAILED || mlock(ma, len)) { puts("FAIL mmap/mlock a"); return 1; }
	int ra = resident(ma, len);
	if (ra != N) { printf("FAIL mlock'ed shared file mapping: %d of %d resident\n", ra, N); return 1; }
	munlock(ma, len); munmap(ma, len); close(fa);

	int fb = open(b, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fb < 0 || ftruncate(fb, (off_t)len)) { puts("FAIL file b"); return 1; }
	fsync(fb);
	posix_fadvise(fb, 0, (off_t)len, POSIX_FADV_DONTNEED);
	void *mb = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fb, 0);
	if (mb == MAP_FAILED) { puts("FAIL mmap b"); return 1; }
	int p[2];
	if (pipe(p)) return 1;
	pid_t c = fork();
	if (c == 0) {
		char x = 0;
		if (mlock(mb, len)) _exit(1);
		if (write(p[1], &x, 1) != 1) _exit(1);
		sleep(2);
		_exit(0);
	}
	char x;
	if (read(p[0], &x, 1) != 1) { puts("FAIL child"); return 1; }
	int rb = resident(mb, len);
	waitpid(c, NULL, 0);
	munmap(mb, len); close(fb);
	unlink(a); unlink(b);
	if (rb != N) { printf("FAIL pages a child locked: %d of %d resident for the parent\n", rb, N); return 1; }
	int bad = 0;
	for (int k = 0; k < KINDS; k++) bad |= stored_by_child(k, len);
	if (bad) return 1;
	puts("OK");
	return 0;
}
