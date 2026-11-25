/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/mem as Linux has it with STRICT_DEVMEM: root maps a device's registers
 * (busybox devmem), RAM never, and a user cannot open it at all. With an
 * address argument it maps that page and prints the 32-bit word there, as
 * devmem does (board bring-up). Prints FAIL lines, then OK or FAIL. Root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv)
{
	long pg = sysconf(_SC_PAGESIZE);
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) { printf("FAIL open /dev/mem as root: %s\nFAIL\n", strerror(errno)); return 1; }

	if (argc > 1) {   /* devmem ADDR: read one register */
		uint64_t a = strtoull(argv[1], NULL, 0);
		void *m = mmap(NULL, (size_t)pg, PROT_READ, MAP_SHARED, fd, (off_t)(a & ~(uint64_t)(pg - 1)));
		if (m == MAP_FAILED) { printf("FAIL mmap 0x%llx: %s\n", (unsigned long long)a, strerror(errno)); return 1; }
		printf("0x%08llx = 0x%08x\n", (unsigned long long)a,
		       *(volatile uint32_t *)((char *)m + (a & (uint64_t)(pg - 1))));
		munmap(m, (size_t)pg);
		return 0;
	}

	/* RAM is never mapped: 16 MB in is RAM on every machine this runs on */
	void *r = mmap(NULL, (size_t)pg, PROT_READ, MAP_SHARED, fd, 16 << 20);
	CHECK(r == MAP_FAILED, "a RAM page at 16 MB was mapped");
	if (r != MAP_FAILED) munmap(r, (size_t)pg);
	close(fd);

	pid_t c = fork();
	if (c == 0) {
		if (setuid(1000) != 0) _exit(2);
		int u = open("/dev/mem", O_RDONLY);
		_exit(u < 0 && (errno == EACCES || errno == EPERM) ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a user opened /dev/mem");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
