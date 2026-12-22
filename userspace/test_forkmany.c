// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A page mapped by more than a thousand processes is still one page, a file's
 * and a program's own alike: the child forked after them shares it like the
 * first did, MAP_SHARED stores are seen by all, and memory it only reads costs
 * it no copies (LTP msgstress01). argv[1]: a directory for the file. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; goto out; } while (0)
#define MANY 1100
#define MORE 60
#define SZ   (1024 * 1024)

static pid_t kid[MANY + MORE];

static long memfree(void)
{
	char l[128];
	long v = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "MemFree: %ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	char path[256];
	int bad = 0, n = 0, st;
	static char buf[SZ];
	snprintf(path, sizeof path, "%s/forkmany.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { printf("FAIL open %s: errno %d\n", path, errno); return 1; }
	unlink(path);
	memset(buf, 'f', SZ);
	if (write(fd, buf, SZ) != SZ) FAIL("write: errno %d", errno);
	volatile char *priv = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	volatile char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (priv == MAP_FAILED || shared == MAP_FAILED) FAIL("mmap: errno %d", errno);
	for (int i = 0; i < SZ; i += 4096) (void)priv[i];
	char *own = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (own == MAP_FAILED) FAIL("mmap: errno %d", errno);
	memset(own, 'o', SZ);
	shared[1] = 1;

	long before = 0;
	for (; n < MANY + MORE; n++) {
		if (n == MANY) before = memfree();
		if ((kid[n] = fork()) < 0) FAIL("fork %d: errno %d", n, errno);
		if (!kid[n]) { pause(); _exit(0); }
	}
	long each = (before - memfree()) / MORE;
	if (each > 512) FAIL("a child after %d others costs %ld KB, memory it shares with its parent copied", MANY, each);
	pid_t p = fork();
	if (!p) { shared[2] = 7; _exit(shared[1] == 1 ? 0 : 1); }
	if (p < 0 || waitpid(p, &st, 0) != p || st) FAIL("child: %x", st);
	if (shared[2] != 7) FAIL("a MAP_SHARED store by child %d is not seen by its parent", MANY + MORE + 1);
out:
	for (int i = 0; i < n; i++) if (kid[i] > 0) kill(kid[i], SIGKILL);
	while (wait(NULL) > 0) { }
	if (!bad) puts("OK");
	return bad;
}
