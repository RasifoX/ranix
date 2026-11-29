// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fsync makes one file durable, not every mount. Ranix's fsync wrote back every
 * ext2 filesystem: on the Nitro (29a) the desktop's fsync of its small settings
 * file, after the language was picked, flushed both partitions of a slow USB
 * stick and the screen froze. Leaves 2 MB unwritten on DIR (an ext2 mount),
 * fsyncs a file in /tmp: the 2 MB is still dirty (/proc/meminfo Dirty). Then
 * fsyncs the big file itself: now it is not. A few tries, as the flusher may
 * run in between. Usage: test_fsyncscope DIR. OK. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long dirty_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long v = -1;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, "Dirty:", 6)) v = atol(l + 6);
	if (f) fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	if (argc < 2) { puts("FAIL usage: test_fsyncscope DIR"); return 1; }
	char big[256];
	snprintf(big, sizeof big, "%s/fsyncscope-big", argv[1]);
	static char buf[1 << 21];
	long before = 0, after = 0, own = 0;
	int kept = 0;
	for (int t = 0; t < 4 && !kept; t++) {
		sync();
		memset(buf, 'a' + t, sizeof buf);
		int b = open(big, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		int s = open("/tmp/fsyncscope-small", O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (b < 0 || s < 0) { puts("FAIL open"); return 1; }
		if (write(b, buf, sizeof buf) != (ssize_t)sizeof buf || write(s, "x", 1) != 1) { puts("FAIL write"); return 1; }
		before = dirty_kb();
		fsync(s);
		after = dirty_kb();
		if (before >= 1024 && after >= before / 2) kept = 1;
		fsync(b);
		own = dirty_kb();
		close(b);
		close(s);
	}
	unlink(big);
	unlink("/tmp/fsyncscope-small");
	if (!kept) {
		printf("FAIL fsync of a /tmp file wrote back %s: Dirty %ld kB -> %ld kB\n", argv[1], before, after);
		return 1;
	}
	if (own > before / 2) { printf("FAIL fsync of the file itself left Dirty %ld kB (was %ld)\n", own, before); return 1; }
	printf("Dirty %ld kB kept over a /tmp fsync, %ld kB after its own\nOK\n", after, own);
	return 0;
}
