// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pipe() at RLIMIT_NOFILE, as Linux: it fails with EMFILE and every pair it
 * gave before is two real fds below the limit; a process calling it again and
 * again at its limit costs the kernel nothing. Ranix ignored fd_alloc's
 * result: pipe() said 0 with -24 as an fd, and leaked the pipe, its buffer,
 * inode and files each time, until the machine had no memory (LTP pipe07
 * crashed writing past its array). OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long avail_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long v = -1;
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "MemAvailable: %ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}

int main(void)
{
	struct rlimit r = { 64, 64 };
	if (setrlimit(RLIMIT_NOFILE, &r)) FAIL("setrlimit");
	int fd[2], pairs = 0;
	for (;;) {
		fd[0] = fd[1] = -1000;
		if (pipe(fd)) break;
		if (fd[0] < 0 || fd[1] < 0 || fd[0] >= 64 || fd[1] >= 64) FAIL("pipe gave fds %d %d", fd[0], fd[1]);
		if (fcntl(fd[0], F_GETFD) < 0 || fcntl(fd[1], F_GETFD) < 0) FAIL("pipe gave closed fds");
		if (++pairs > 40) FAIL("more pipes than the limit allows");
	}
	if (errno != EMFILE) FAIL("at the limit: errno %d", errno);
	long before = avail_kb();
	for (int i = 0; i < 20000; i++)
		if (pipe(fd) == 0) FAIL("pipe succeeded at the limit");
	long after = avail_kb();
	if (before > 0 && after > 0 && before - after > 8192) FAIL("20000 failed pipes took %ld kB", before - after);
	puts("OK");
	return 0;
}
