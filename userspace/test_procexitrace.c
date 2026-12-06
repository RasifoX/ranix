// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID files read while PID exits: maps, smaps, smaps_rollup, status,
 * statm and stat, from readers that spin on a stream of short-lived children.
 * Reading the task's address space in place (p->vm) panicked the kernel when
 * the exit cleared it between the reader's lock and unlock. Any user can do
 * this, so the test runs for a few seconds; surviving it is the pass. Prints
 * OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *files[] = { "maps", "smaps", "smaps_rollup", "status", "statm", "stat" };

static void reader(volatile int *cur, int which)
{
	char path[64], buf[8192];
	for (;;) {
		int pid = *cur;
		if (pid <= 0) continue;
		snprintf(path, sizeof path, "/proc/%d/%s", pid, files[which % 6]);
		int fd = open(path, O_RDONLY);
		if (fd < 0) continue;
		while (read(fd, buf, sizeof buf) > 0) {}
		close(fd);
	}
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5;
	volatile int *cur = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (cur == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	pid_t rd[6];
	for (int i = 0; i < 6; i++) if ((rd[i] = fork()) == 0) { reader(cur, i); _exit(0); }
	time_t end = time(NULL) + secs;
	long born = 0;
	while (time(NULL) < end) {
		pid_t c = fork();
		if (c == 0) {   /* a few mappings, then gone */
			for (int k = 0; k < 8; k++) mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			_exit(0);
		}
		if (c > 0) { *cur = c; waitpid(c, NULL, 0); born++; }
	}
	for (int i = 0; i < 6; i++) { kill(rd[i], SIGKILL); waitpid(rd[i], NULL, 0); }
	if (born < 10) { printf("FAIL only %ld children in %d s\n", born, secs); return 1; }
	puts("OK");
	return 0;
}
