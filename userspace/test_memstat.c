// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* memory.stat as cgroup v2's: a task in the cgroup touching 16 MB of anonymous
 * memory and 8 MB of a memfd shows anon >= 16 MB and file (and shmem) >= 8 MB,
 * and anon + file + kernel is memory.current. Ranix had no memory.stat (LTP
 * memcontrol02 broke). Root, own cgroup2 mount; Ranix only. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define M "/tmp/cgms"
#define MB (1L << 20)
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static long stat_key(const char *key)
{
	char b[2048] = {0};
	int fd = open(M "/m/memory.stat", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	size_t kl = strlen(key);
	for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n"))
		if (!strncmp(l, key, kl) && l[kl] == ' ') return atol(l + kl + 1);
	return -1;
}

static long current(void)
{
	char b[32] = {0};
	int fd = open(M "/m/memory.current", O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b - 1) <= 0) return -1;
	close(fd);
	return atol(b);
}

int main(void)
{
	int rc = 1, mounted = 0, p1[2], p2[2];
	pid_t c = -1;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (mkdir(M "/m", 0755)) FAIL("mkdir: %s", strerror(errno));
	if (pipe(p1) || pipe(p2)) FAIL("pipe");
	c = fork();
	if (c == 0) {
		char z;
		if (read(p2[0], &z, 1) != 1) _exit(1);          /* moved first */
		char *a = mmap(NULL, 16 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (a == MAP_FAILED) _exit(2);
		for (long i = 0; i < 16 * MB; i += 4096) a[i] = 1;
		int mf = (int)syscall(SYS_memfd_create, "ms", 0);
		static char pg[4096];
		for (int i = 0; i < 2048; i++) if (write(mf, pg, sizeof pg) != (ssize_t)sizeof pg) _exit(3);
		if (write(p1[1], "x", 1) != 1) _exit(4);
		pause();
		_exit(0);
	}
	char pid[16];
	snprintf(pid, sizeof pid, "%d\n", (int)c);
	int fd = open(M "/m/cgroup.procs", O_WRONLY);
	if (fd < 0 || write(fd, pid, strlen(pid)) < 0) FAIL("moving the task in");
	close(fd);
	if (write(p2[1], "x", 1) != 1) FAIL("start");
	char z;
	if (read(p1[0], &z, 1) != 1) FAIL("the task did not get its memory");
	long anon = stat_key("anon"), file = stat_key("file"), shmem = stat_key("shmem"), kern = stat_key("kernel"), cur = current();
	if (anon < 0) FAIL("no memory.stat or no anon in it");
	if (anon < 16 * MB) FAIL("anon %ld after touching 16 MB", anon);
	if (file < 8 * MB || shmem < 8 * MB) FAIL("file %ld, shmem %ld after an 8 MB memfd", file, shmem);
	if (kern < 0 || anon + file + kern > cur) FAIL("anon %ld + file %ld + kernel %ld past memory.current %ld", anon, file, kern, cur);
	rc = 0;
	puts("OK");
out:
	if (c > 0) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
	if (mounted) { usleep(100000); rmdir(M "/m"); umount(M); }
	rmdir(M);
	return rc;
}
