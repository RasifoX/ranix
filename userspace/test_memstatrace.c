/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * memory.stat read while tasks of the cgroup exit: the walk over their address
 * spaces must hold each space, not only its task, which lets go of the space
 * when it exits. Children with some memory are born and die in a cgroup for a
 * few seconds (first argument) while readers read its memory.stat. Surviving
 * it, with an anon that is never negative nor past what the children could
 * hold, is the pass. Prints OK or FAIL lines. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define M "/tmp/cgmsr"
#define READERS 3
#define BATCH 8

static void reader(void)
{
	char b[4096];
	for (;;) {
		int fd = open(M "/m/memory.stat", O_RDONLY);
		if (fd < 0) _exit(1);
		ssize_t n = read(fd, b, sizeof b - 1);
		close(fd);
		if (n <= 0) _exit(2);
		b[n] = 0;
		char *a = strstr(b, "anon ");
		long v = a ? atol(a + 5) : -1;
		if (v < 0 || v > 256L << 20) { printf("FAIL anon %ld\n", v); _exit(3); }
	}
}

/* In the cgroup: batches of short-lived children, each with 256 KB touched. */
static void breeder(int secs)
{
	time_t end = time(NULL) + secs;
	long born = 0;
	while (time(NULL) < end) {
		for (int i = 0; i < BATCH; i++) {
			pid_t c = fork();
			if (c == 0) {
				char *p = mmap(NULL, 256 << 10, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (p != MAP_FAILED) memset(p, 1, 256 << 10);
				_exit(0);
			}
			if (c > 0) born++;
		}
		while (waitpid(-1, NULL, 0) > 0) {}
	}
	_exit(born < 100 ? 1 : 0);
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5, bad = 0, st, go[2];
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	if (mkdir(M "/m", 0755) || pipe(go)) { printf("FAIL setup: %s\n", strerror(errno)); umount(M); return 1; }
	pid_t br = fork();
	if (br == 0) { char z; if (read(go[0], &z, 1) != 1) _exit(1); breeder(secs); }
	char pid[16];
	snprintf(pid, sizeof pid, "%d\n", (int)br);
	int fd = open(M "/m/cgroup.procs", O_WRONLY);
	if (fd < 0 || write(fd, pid, strlen(pid)) < 0) { printf("FAIL moving the task in: %s\n", strerror(errno)); bad = 1; }
	if (fd >= 0) close(fd);
	pid_t rd[READERS];
	for (int i = 0; i < READERS; i++) if ((rd[i] = fork()) == 0) reader();
	if (write(go[1], "x", 1) != 1) bad = 1;
	if (waitpid(br, &st, 0) != br || st) { printf("FAIL breeder status %#x\n", st); bad = 1; }
	for (int i = 0; i < READERS; i++) {
		if (waitpid(rd[i], &st, WNOHANG) == rd[i]) { printf("FAIL reader ended by itself, status %#x\n", st); bad = 1; continue; }
		kill(rd[i], SIGKILL);
		waitpid(rd[i], NULL, 0);
	}
	usleep(100000);
	rmdir(M "/m");
	umount(M);
	rmdir(M);
	if (bad) return 1;
	puts("OK");
	return 0;
}
