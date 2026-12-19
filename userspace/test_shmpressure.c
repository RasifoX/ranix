/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Shared memory (a memfd, MAP_SHARED anonymous) written while memory is short
 * and the cache is full of dirty file data: the fault waits for writeback and
 * gets its page, as Linux; it never ends in SIGSEGV. QEMU's display buffer died
 * so on Casper. test_shmpressure DIR (a disk-backed directory) [hog MB]. OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	long mem = sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE);
	size_t dirty = (size_t)mem / 5, hog = argc > 2 ? strtoull(argv[2], 0, 0) << 20 : (size_t)mem / 2;
	char path[256];
	snprintf(path, sizeof path, "%s/shmpressure.%d", dir, (int)getpid());
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	static char buf[1 << 20];
	memset(buf, 7, sizeof buf);
	for (size_t w = 0; fd >= 0 && w < dirty; w += sizeof buf) if (write(fd, buf, sizeof buf) <= 0) break;   /* the cache fills, dirty */
	pid_t c = fork();
	if (!c) {
		char *h = mmap(0, hog, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (size_t i = 0; h != MAP_FAILED && i < hog; i += 4096) h[i] = 1;   /* memory short */
		for (int r = 0; r < 60; r++) {
			int m = memfd_create("shmpressure", 0);
			if (m < 0 || ftruncate(m, 0x384000)) _exit(3);
			char *p = mmap(0, 0x384000, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
			char *q = mmap(0, 0x384000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
			if (p == MAP_FAILED || q == MAP_FAILED) _exit(4);
			memset(p, r, 0x384000); memset(q, r, 0x384000);
			munmap(p, 0x384000); munmap(q, 0x384000); close(m);
		}
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (fd >= 0) { close(fd); unlink(path); }
	/* the OOM killer may end the hog (SIGKILL), as on Linux; SIGSEGV or SIGBUS is the bug */
	if (WIFSIGNALED(st) && WTERMSIG(st) != SIGKILL) { printf("FAIL shared memory under pressure: signal %d\n", WTERMSIG(st)); return 1; }
	if (WIFEXITED(st) && WEXITSTATUS(st)) { printf("FAIL setup %d\n", WEXITSTATUS(st)); return 1; }
	puts("OK");
	return 0;
}
