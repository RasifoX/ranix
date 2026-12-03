// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A task in a small cgroup resizing pipes (F_SETPIPE_SZ, 1 MB, 128 times, and
 * closing them) leaves its cgroup whole: the task is still listed in it, its
 * memory.current is back near where it was, and it can be removed once the
 * task goes. Each resize charged the new buffer without a reference and
 * released the old one with one: the cgroup was parked while still in use
 * and reused, and Casper reset under an unprivileged loop of resized pipes
 * (found by LTP setsockopt11, which resizes pipes; in the test boots tasks run
 * in the root cgroup, whose references never reached 0). Root, own cgroup2
 * mount; Ranix only. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define M "/tmp/cgpr"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static long readl(const char *f)
{
	char b[64] = {0};
	int fd = open(f, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	return n > 0 ? atol(b) : -2;
}

int main(void)
{
	int rc = 1, mounted = 0, p1[2], p2[2];
	pid_t c = -1;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (mkdir(M "/r", 0755)) FAIL("mkdir: %s", strerror(errno));
	if (pipe(p1) || pipe(p2)) FAIL("pipe");
	c = fork();
	if (c == 0) {
		char z;
		if (read(p2[0], &z, 1) != 1) _exit(1);   /* moved first */
		for (int it = 0; it < 64; it++) {
			int a[2], b[2];
			if (pipe(a) || pipe(b)) _exit(2);
			fcntl(a[1], F_SETPIPE_SZ, 1 << 20);
			fcntl(b[1], F_SETPIPE_SZ, 1 << 20);
			if (write(a[1], "x", 1) != 1) _exit(3);
			close(a[0]); close(a[1]); close(b[0]); close(b[1]);
		}
		if (write(p1[1], "x", 1) != 1) _exit(4);
		pause();
		_exit(0);
	}
	char pid[16];
	snprintf(pid, sizeof pid, "%d\n", (int)c);
	int fd = open(M "/r/cgroup.procs", O_WRONLY);
	if (fd < 0 || write(fd, pid, strlen(pid)) < 0) FAIL("moving the task in");
	close(fd);
	long before = readl(M "/r/memory.current");
	if (write(p2[1], "x", 1) != 1) FAIL("start");
	char z;
	if (read(p1[0], &z, 1) != 1) FAIL("the task died resizing pipes");
	long procs = readl(M "/r/cgroup.procs"), after = readl(M "/r/memory.current");
	if (procs != c) FAIL("the cgroup lists %ld, not its task %d, after the resizes", procs, (int)c);
	if (after < 0 || after > before + (4L << 20)) FAIL("memory.current %ld after closing the pipes (%ld before)", after, before);
	kill(c, SIGKILL); waitpid(c, NULL, 0); c = -1;
	usleep(100000);
	if (rmdir(M "/r")) FAIL("rmdir once the task went: %s", strerror(errno));
	if (mkdir(M "/r", 0755) || rmdir(M "/r")) FAIL("the cgroup's name could not be used again");
	rc = 0;
	puts("OK");
out:
	if (c > 0) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
	if (mounted) { usleep(100000); rmdir(M "/r"); umount(M); }
	rmdir(M);
	return rc;
}
