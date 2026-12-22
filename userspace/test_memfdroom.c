/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A memfd takes the room the clean disk cache holds: with free memory down to
 * a sixteenth of RAM and a file's pages in the cache, writing 8 MB to a memfd
 * works, as on Linux, where reclaim gives the cache back. The first argument
 * is a directory on a disk (default /var/tmp); the file takes three quarters of
 * its free room, 64 MB at most. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define MB (1024 * 1024)
static char buf[MB];

static long meminfo(const char *key)   /* MB */
{
	char line[128];
	long v = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key)) / 1024;
	if (f) fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/memfdroom.dat", argc > 1 ? argv[1] : "/var/tmp");
	memset(buf, 'x', sizeof buf);
	int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd < 0) { printf("FAIL %s: %s\nFAIL\n", path, strerror(errno)); return 1; }
	struct statvfs sv;
	long mb = fstatvfs(fd, &sv) ? 0 : (long)((unsigned long long)sv.f_bavail * sv.f_frsize * 3 / 4 / MB);
	if (mb > 64) mb = 64;
	if (mb < 12) { printf("FAIL %s: only %ld MB for the file, 12 needed\nFAIL\n", path, mb); unlink(path); return 1; }
	for (int i = 0; i < mb; i++)
		if (write(fd, buf, MB) != MB) { printf("FAIL file: %s\nFAIL\n", strerror(errno)); unlink(path); return 1; }
	fsync(fd);
	lseek(fd, 0, SEEK_SET);
	while (read(fd, buf, MB) > 0) ;
	long low = meminfo("MemTotal:") / 16 + 2;
	while (meminfo("MemFree:") > low) {   /* private memory until free is at the edge */
		char *p = mmap(NULL, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) break;
		memset(p, 1, MB);
	}
	long nfree = meminfo("MemFree:"), cached = meminfo("Cached:");
	int m = memfd_create("room", 0), bad = 0;
	for (int i = 0; i < 8 && !bad; i++)
		if (write(m, buf, MB) != MB) {
			printf("FAIL memfd write at %d MB: %s (free %ld MB, cached %ld MB)\n", i, strerror(errno), nfree, cached);
			bad = 1;
		}
	printf("free %ld MB, cached %ld MB\n%s\n", nfree, cached, bad ? "FAIL" : "OK");
	close(fd); unlink(path);
	return bad;
}
