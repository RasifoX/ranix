// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mincore on a file mapping says what is in memory, as Linux. File mappings
 * fill lazily (c1057): mlock of a shared file mapping left its pages unread and
 * mincore said none was resident (LTP mincore02), and a page another process
 * had faulted in was not resident for a mapping that had not touched it (LTP
 * mincore04). Here: a 4-page file mlock'ed through MAP_SHARED, all resident;
 * then a child locks a fresh file through its own mapping and the parent's
 * untouched private mapping of it reports all 4. Usage: test_mincorefile DIR
 * (ext2 with 4 KB blocks). OK. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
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
	puts("OK");
	return 0;
}
