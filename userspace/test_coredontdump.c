// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What a core dump holds, as Linux: a range given MADV_DONTDUMP is left out,
 * and /proc/self/coredump_filter (default 00000033, inherited) chooses kinds
 * of mapping: with bit 1 cleared a shared anonymous page is left out, while a
 * private anonymous one stays. Ranix had no coredump_filter and wrote every
 * mapping whatever was asked (LTP madvise08). The filter file reads back what
 * was written and a child's change does not reach its parent. core_pattern's
 * specifiers are expanded: "core.%p.%s" names the file by pid and signal (Ranix
 * wrote it as it stood; madvise08 uses dump-%p). OK. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int readf(const char *p, char *b, size_t n)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	if (r < 0) return -1;
	b[r] = 0;
	return 0;
}

static int found(const char *buf, long n, const char *s)
{
	size_t l = strlen(s);
	for (long i = 0; i + (long)l <= n; i++) if (buf[i] == s[0] && !memcmp(buf + i, s, l)) return 1;
	return 0;
}

int main(void)
{
	char b[64], dir[64];
	if (readf("/proc/self/coredump_filter", b, sizeof b)) FAIL("/proc/self/coredump_filter: no such file");
	if (strcmp(b, "00000033\n")) FAIL("default coredump_filter '%s', want 00000033", b);
	snprintf(dir, sizeof dir, "/tmp/cdd.%d", getpid());
	if (mkdir(dir, 0755)) FAIL("mkdir");
	char pat[128] = "";
	if (readf("/proc/sys/kernel/core_pattern", pat, sizeof pat)) FAIL("core_pattern");
	int pfd = open("/proc/sys/kernel/core_pattern", O_WRONLY);
	if (pfd < 0 || write(pfd, "core.%p.%s", 10) != 10) FAIL("setting core_pattern (root): %m");
	close(pfd);
	pid_t pid = fork();
	if (pid == 0) {
		if (chdir(dir)) _exit(40);
		struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
		setrlimit(RLIMIT_CORE, &rl);
		int fd = open("/proc/self/coredump_filter", O_WRONLY);
		if (fd < 0 || write(fd, "0x31", 4) != 4) _exit(41);
		close(fd);
		char r[16];
		if (readf("/proc/self/coredump_filter", r, sizeof r) || strcmp(r, "00000031\n")) _exit(42);
		char *keep = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		char *drop = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		char *shrd = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (keep == MAP_FAILED || drop == MAP_FAILED || shrd == MAP_FAILED) _exit(43);
		/* built in place from two pieces: the binary's own pages (an ELF
		 * header page may hold the literals) never read as the whole marker,
		 * and no formatting leaves a copy on the stack, which the core holds
		 * (it did: musl's snprintf, and the shared page's marker turned up
		 * in the stack's dump) */
		memcpy(keep, "KEEP-PA", 7); memcpy(keep + 7, "GE-5e1d", 8);
		memcpy(drop, "DROP-PA", 7); memcpy(drop + 7, "GE-5e1d", 8);
		memcpy(shrd, "SHRD-PA", 7); memcpy(shrd + 7, "GE-5e1d", 8);
		if (madvise(drop, 4096, MADV_DONTDUMP)) _exit(44);
		*(volatile int *)0 = 1;
		_exit(45);
	}
	int st;
	waitpid(pid, &st, 0);
	pfd = open("/proc/sys/kernel/core_pattern", O_WRONLY);   /* put it back */
	if (pfd >= 0) { size_t l = strcspn(pat, "\n"); if (write(pfd, pat, l) < 0) {} close(pfd); }
	if (WIFEXITED(st)) FAIL("child exited %d before its fault", WEXITSTATUS(st));
	if (readf("/proc/self/coredump_filter", b, sizeof b) || strcmp(b, "00000033\n")) FAIL("the child's filter reached its parent: '%s'", b);
	char path[96];
	snprintf(path, sizeof path, "%s/core.%d.11", dir, pid);
	int fd = open(path, O_RDONLY);
	if (fd < 0) FAIL("no core at %s", path);
	static char buf[8 << 20];
	long n = 0, r;
	while (n < (long)sizeof buf && (r = read(fd, buf + n, sizeof buf - n)) > 0) n += r;
	close(fd);
	if (getenv("CDD_KEEP")) printf("core kept: %s\n", path); else { unlink(path); rmdir(dir); }
	char k[32], d[32], h[32];
	snprintf(k, sizeof k, "%s%s", "KEEP-PA", "GE-5e1d");
	snprintf(d, sizeof d, "%s%s", "DROP-PA", "GE-5e1d");
	snprintf(h, sizeof h, "%s%s", "SHRD-PA", "GE-5e1d");
	if (!found(buf, n, k)) FAIL("a private anonymous page is missing from the core");
	if (found(buf, n, d)) FAIL("a MADV_DONTDUMP page is in the core");
	if (found(buf, n, h)) FAIL("a shared anonymous page is in the core with filter bit 1 cleared");
	puts("OK");
	return 0;
}
