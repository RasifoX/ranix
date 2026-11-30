// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A process's resident size stays what it maps, however often it forks. After a
 * fork the parent's write copies a shared page; the old one is freed when the
 * child exits, and that free was taken off the child's account, so the parent's
 * count grew by a page each time and never came down: Casper's update service,
 * a shell forking sleep once a second, showed VmRSS 34 MB with VmSize 2.5 MB,
 * and its forks began failing with ENOMEM. Here: 1 MB touched, then 200 times
 * fork, the parent rewrites the 1 MB, the child exits. VmRSS must stay within
 * 4 MB of where it started, and under VmSize. OK. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static long field_kb(const char *key)
{
	FILE *f = fopen("/proc/self/status", "r");
	char l[160];
	long v = -1;
	size_t k = strlen(key);
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, key, k) && l[k] == ':') v = atol(l + k + 1);
	if (f) fclose(f);
	return v;
}

int main(void)
{
	size_t len = 1 << 20;
	char *b = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (b == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	memset(b, 1, len);
	long start = field_kb("VmRSS");
	for (int i = 0; i < 200; i++) {
		int p[2];
		if (pipe(p)) { puts("FAIL pipe"); return 1; }
		pid_t c = fork();
		if (c < 0) { printf("FAIL fork %d\n", i); return 1; }
		if (c == 0) {                      /* holds the pages shared until the parent wrote */
			char x;
			close(p[1]);
			if (read(p[0], &x, 1) < 0) _exit(1);
			_exit(0);
		}
		close(p[0]);
		memset(b, i, len);                 /* the parent copies every page */
		close(p[1]);
		waitpid(c, 0, 0);
	}
	long rss = field_kb("VmRSS"), vsz = field_kb("VmSize");
	printf("VmRSS %ld kB at the start, %ld kB after 200 forks, VmSize %ld kB\n", start, rss, vsz);
	if (start < 0 || rss < 0 || vsz < 0) { puts("FAIL no VmRSS"); return 1; }
	if (rss > start + 4096 || rss > vsz) { puts("FAIL resident size grew with the forks"); return 1; }
	puts("OK");
	return 0;
}
