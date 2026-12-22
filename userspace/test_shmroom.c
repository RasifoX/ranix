/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Shared memory is program memory: its pages are given while the machine has
 * any. Ranix keeps SysV segments, memfds and MAP_SHARED|MAP_ANONYMOUS memory
 * in files of its ramfs, and the reserve that stops such a file's growth (a
 * sixteenth of RAM stays free, ENOSPC to the writer) was asked of a mapping's
 * first touch too, which cannot be told ENOSPC: the program got SIGBUS with
 * 90 MB free. A Windows game under Wine ended that way at its window's first
 * drawing, whose picture is a segment shared with the X server.
 *
 * A child makes the mappings, uses the memory up to below that reserve with
 * private pages, then touches every page of each. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define LEN (1L << 20)
#define PG  4096L

static sigjmp_buf out;
static void on_bus(int s) { siglongjmp(out, s); }

static long meminfo_kb(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	long v = -1;
	size_t kl = strlen(key);
	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, key, kl) && line[kl] == ':') { v = atol(line + kl + 1); break; }
	if (f) fclose(f);
	return v;
}

/* Store to each page of m, then read it back; the pages that were given */
static long touch(volatile char *m)
{
	volatile long n = 0;
	if (sigsetjmp(out, 1)) return n;
	for (long i = 0; i < LEN; i += PG) { m[i] = (char)(i / PG + 1); n = n + 1; }
	for (long i = 0; i < LEN; i += PG)
		if (m[i] != (char)(i / PG + 1)) return -1;
	return n;
}

static char *map_fd(int fd)
{
	if (fd < 0 || ftruncate(fd, LEN) != 0) return MAP_FAILED;
	char *m = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	return m;
}

static int child(void)
{
	static const char *const what[] = { "a SysV segment", "a memfd", "shared anonymous memory", "a file of /dev/shm", "private memory" };
	char *m[5];
	int bad = 0, id = shmget(IPC_PRIVATE, LEN, IPC_CREAT | 0600);
	m[0] = shmat(id, NULL, 0);
	shmctl(id, IPC_RMID, NULL);          /* removed while attached, as X clients do */
	m[1] = map_fd(memfd_create("room", 0));
	m[2] = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int fd = open("/dev/shm/room", O_RDWR | O_CREAT | O_TRUNC, 0600);
	m[3] = map_fd(fd);
	if (fd >= 0) unlink("/dev/shm/room");
	m[4] = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	fd = open("/proc/self/oom_score_adj", O_WRONLY);   /* if anyone has to go, this one */
	if (fd >= 0) { (void)!write(fd, "1000", 4); close(fd); }
	long total = meminfo_kb("MemTotal"), stop = total / 64 * 3, avail;
	while ((avail = meminfo_kb("MemAvailable")) >= stop) {
		volatile char *p = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) break;
		for (long i = 0; i < LEN; i += PG) p[i] = 1;
	}
	signal(SIGBUS, on_bus);
	signal(SIGSEGV, on_bus);
	for (int i = 0; i < 5; i++) {
		if (m[i] == MAP_FAILED) {
			if (i != 3) { printf("FAIL: %s could not be made\n", what[i]); bad++; }   /* no /dev/shm: not its test */
			continue;
		}
		long n = touch(m[i]);
		if (n == LEN / PG) continue;
		printf("FAIL: %s: %ld of %ld pages given with %ld of %ld MB available\n", what[i], n, LEN / PG, avail >> 10, total >> 10);
		bad++;
	}
	fflush(stdout);
	return bad;
}

int main(void)
{
	if (meminfo_kb("MemAvailable") > (6L << 20)) {   /* a real machine: seconds of filling, and others at work */
		printf("OK (skipped: more than 6 GB to use up)\n");
		return 0;
	}
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) _exit(child());
	int st = 0;
	waitpid(c, &st, 0);
	if (WIFSIGNALED(st)) { printf("FAILED: ended by signal %d\n", WTERMSIG(st)); return 1; }
	printf(WEXITSTATUS(st) ? "FAILED %d\n" : "OK\n", WEXITSTATUS(st));
	return st != 0;
}
