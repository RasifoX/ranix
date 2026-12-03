// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* vm.max_map_count, as Linux: with the limit set just above the regions the
 * process holds, new mappings stop with ENOMEM at it; at the limit a munmap
 * that would punch a hole in one region (making two) and an mprotect of part
 * of one are ENOMEM and change nothing, while one that covers a whole region
 * still goes. Ranix had no count and the file was a constant (LTP munmap04).
 * Needs root; the limit is put back. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static char old[32];
static void put(const char *v) { int fd = open("/proc/sys/vm/max_map_count", O_WRONLY); if (fd >= 0) { if (write(fd, v, strlen(v)) < 0) {} close(fd); } }
#define FAIL(...) do { put(old); printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* lines of /proc/self/maps, read without malloc: at the limit stdio's
 * buffer is itself a mapping that would be refused */
static int regions(void)
{
	static char buf[1 << 16];
	int fd = open("/proc/self/maps", O_RDONLY), n = 0;
	ssize_t r;
	if (fd < 0) return -1;
	while ((r = read(fd, buf, sizeof buf)) > 0)
		for (ssize_t i = 0; i < r; i++) n += buf[i] == '\n';
	close(fd);
	return n;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	int fd = open("/proc/sys/vm/max_map_count", O_RDONLY);
	if (fd < 0) { puts("FAIL no /proc/sys/vm/max_map_count"); return 1; }
	ssize_t n = read(fd, old, sizeof old - 1);
	close(fd);
	if (n <= 0) { puts("FAIL reading max_map_count"); return 1; }
	old[n] = 0;
	/* a 3-page region to cut later, made before the limit goes down */
	char *three = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (three == MAP_FAILED) FAIL("mmap three");
	char lim[32];
	int limit = regions() + 20;
	snprintf(lim, sizeof lim, "%d", limit);
	put(lim);
	fd = open("/proc/sys/vm/max_map_count", O_RDONLY);
	char back[32] = "";
	if (fd >= 0) { n = read(fd, back, sizeof back - 1); if (n > 0) back[n] = 0; close(fd); }
	if (atoi(back) != limit) FAIL("max_map_count reads '%s' after writing %d (root needed)", back, limit);
	/* one-page mappings, alternating protection so none merge, until refused */
	int made = 0;
	for (int i = 0; i < 200; i++) {
		void *p = mmap(NULL, pg, (i & 1) ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) {
			if (errno != ENOMEM) FAIL("mmap refused with errno %d, want ENOMEM", errno);
			break;
		}
		made++;
	}
	if (made >= 200) FAIL("200 mappings past a limit of %d: never refused", limit);
	int at = regions();
	if (at < limit - 2 || at > limit + 2) FAIL("refused at %d regions, the limit is %d", at, limit);
	if (munmap(three + pg, pg) != -1 || errno != ENOMEM) FAIL("munmap of the middle page at the limit: errno %d, want ENOMEM", errno);
	if (mprotect(three + pg, pg, PROT_READ) != -1 || errno != ENOMEM) FAIL("mprotect of the middle page at the limit: errno %d, want ENOMEM", errno);
	three[pg] = 7;   /* still mapped and writable */
	if (munmap(three, 3 * pg)) FAIL("munmap of the whole region at the limit: %d", errno);
	put(old);
	puts("OK");
	return 0;
}
