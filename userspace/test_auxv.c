/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/self/auxv: the vector the image started with, as getauxval sees it.
 * gdb reads it to place a PIE and to find ld.so; without it breakpoints in
 * a PIE land at unrelocated addresses and no shared library is seen.
 * And what is in it: the caller's ids (they were all 0), the platform, the
 * signal frame's size; PID 1, which the kernel starts itself, gets the same
 * entries as a program run by execve (it had seven, no vDSO among them, and on
 * aarch64 no handler of it could return). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif

static int check(const char *who)
{
	unsigned long v[128];   /* the ABI's word: 32-bit pairs on a 32-bit arch, as Linux */
	int fd = open("/proc/self/auxv", O_RDONLY);
	if (fd < 0) { printf("FAIL %s open\n", who); return 1; }
	ssize_t n = read(fd, v, sizeof v);
	close(fd);
	if (n < (ssize_t)(4 * sizeof(long)) || n % (2 * sizeof(long))) { printf("FAIL %s size %zd\n", who, n); return 1; }
	int ent = 0, ph = 0, pg = 0, end = 0;
	for (int i = 0; i + 1 < n / (ssize_t)sizeof(long); i += 2) {
		if (v[i] == AT_NULL) { end = 1; break; }
		if (v[i] == AT_ENTRY) ent = v[i + 1] == getauxval(AT_ENTRY);
		if (v[i] == AT_PHDR) ph = v[i + 1] == getauxval(AT_PHDR);
		if (v[i] == AT_PAGESZ) pg = v[i + 1] == 4096;
	}
	if (!(ent && ph && pg && end)) { printf("FAIL %s entry=%d phdr=%d pagesz=%d end=%d\n", who, ent, ph, pg, end); return 1; }
	return 0;
}

/* the ids this process has, in its own vector */
static int ids(void)
{
	unsigned long u = getauxval(AT_UID), e = getauxval(AT_EUID), g = getauxval(AT_GID), h = getauxval(AT_EGID);
	if (u == getuid() && e == geteuid() && g == getgid() && h == getegid()) return 0;
	printf("FAIL ids %lu %lu %lu %lu, not %d %d %d %d\n", u, e, g, h, getuid(), geteuid(), getgid(), getegid());
	return 1;
}

/* one bit per entry type below 64 */
static unsigned long long types(const char *path)
{
	unsigned long v[128];
	unsigned long long t = 0;
	int fd = open(path, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, v, sizeof v);
	close(fd);
	for (int i = 0; i + 1 < n / (ssize_t)sizeof(long) && v[i] != AT_NULL; i += 2)
		if (v[i] < 64) t |= 1ULL << v[i];
	return t;
}

static int contents(const char *self)
{
	if (ids()) return 1;
	pid_t c = fork();
	if (c == 0) {
		if (setgid(1234) || setuid(1235)) _exit(0);   /* not root: nothing more to see */
		execl(self, self, "ids", NULL);
		_exit(0);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return 1;
	unsigned long long mine = types("/proc/self/auxv"), first = types("/proc/1/auxv");
	if (!(mine >> AT_FLAGS & 1)) { printf("FAIL no AT_FLAGS\n"); return 1; }
	if (first && first != mine) { printf("FAIL PID 1 has entries %#llx, not %#llx\n", first, mine); return 1; }
#ifndef __mips__
	struct utsname un;
	uname(&un);
	const char *pl = (const char *)getauxval(AT_PLATFORM);
	if (!pl || strcmp(pl, un.machine)) { printf("FAIL AT_PLATFORM %s\n", pl ? pl : "none"); return 1; }
	if (getauxval(AT_MINSIGSTKSZ) < 1024) { printf("FAIL AT_MINSIGSTKSZ %lu\n", getauxval(AT_MINSIGSTKSZ)); return 1; }
#endif
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1 && !strcmp(argv[1], "ids")) return ids();
	if (check("self")) return 0;
	pid_t c = fork();
	if (c == 0) _exit(check("child"));
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return 0;
	if (contents(argv[0])) return 0;
	printf("OK\n");
	return 0;
}
