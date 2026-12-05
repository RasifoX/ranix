// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A FIFO opened and removed gives its pipe buffer back. On ext2 the inode's
 * release did not free the pipe's pages: 64 KB lost per FIFO, 1.2 GB in 20000
 * rounds. test_fifoleak DIR: 2000 rounds of mkfifo, open, write, close, unlink
 * in DIR; memory free afterwards must be within 16 MB of before. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static long memfree_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[256];
	long v = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "MemFree: %ld", &v) == 1) break;
	fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	char path[512];
	snprintf(path, sizeof path, "%s/fifoleak.%d", dir, (int)getpid());
	/* a few rounds first: whatever is allocated once (caches, the dir block) */
	for (int i = 0; i < 50; i++) {
		if (mkfifo(path, 0644) != 0) { printf("FAIL mkfifo %s\n", path); return 1; }
		int fd = open(path, O_RDWR);
		if (fd >= 0) close(fd);
		unlink(path);
	}
	long before = memfree_kb();
	for (int i = 0; i < 2000; i++) {
		if (mkfifo(path, 0644) != 0) { printf("FAIL mkfifo round %d\n", i); return 1; }
		int fd = open(path, O_RDWR);
		if (fd < 0) { printf("FAIL open round %d\n", i); unlink(path); return 1; }
		if (write(fd, "x", 1) != 1) { printf("FAIL write round %d\n", i); }
		close(fd);
		unlink(path);
	}
	long after = memfree_kb();
	long lost = before - after;
	if (before < 0 || after < 0) { printf("FAIL no /proc/meminfo\n"); return 1; }
	if (lost > 16 * 1024) { printf("FAIL %ld KB lost in 2000 FIFOs\n", lost); return 1; }
	printf("OK\n");
	return 0;
}
