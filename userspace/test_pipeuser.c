// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fs.pipe-user-pages-soft and -hard, as Linux, for an unprivileged user: with
 * soft 64 pages its first four 16-page pipes are whole, the fifth gets 2 pages
 * (8 KB) and still works (filled, drained but a byte, written again: LTP
 * pipe15's hang), growing it is EPERM; with hard 70 pages a pipe past it is
 * ENFILE. Root is not held to them. Ranix had neither file (pipe15 TBROK).
 * Needs root; the limits are put back. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char soft[32], hard[32];
static void put(const char *f, const char *v) { int fd = open(f, O_WRONLY); if (fd >= 0) { if (write(fd, v, strlen(v)) < 0) {} close(fd); } }
static void get(const char *f, char *v) { int fd = open(f, O_RDONLY); ssize_t n = fd >= 0 ? read(fd, v, 31) : -1; v[n > 0 ? n : 0] = 0; if (fd >= 0) close(fd); }
#define S "/proc/sys/fs/pipe-user-pages-soft"
#define H "/proc/sys/fs/pipe-user-pages-hard"
#define FAIL(...) do { put(S, soft); put(H, hard); printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int child(void)
{
	if (setgid(65534) || setuid(65534)) return 2;
	int p[8][2];
	for (int i = 0; i < 4; i++) { if (pipe(p[i])) return 3; if (fcntl(p[i][1], F_GETPIPE_SZ) != 65536) return 4; }
	if (pipe(p[4])) return 5;
	int sz = fcntl(p[4][1], F_GETPIPE_SZ);
	if (sz != 8192) return 6;
	static char buf[8192];
	fcntl(p[4][1], F_SETFL, O_NONBLOCK);
	if (write(p[4][1], buf, sz) != sz || read(p[4][0], buf, sz - 1) != sz - 1 || write(p[4][1], buf, 1) != 1) return 7;
	if (fcntl(p[4][1], F_SETPIPE_SZ, 65536) != -1 || errno != EPERM) return 8;
	put(H, "70");   /* fails: not root; the parent set it already */
	if (pipe(p[5]) || pipe(p[6])) return 9;   /* 68, then 70 pages */
	if (pipe(p[7]) != -1 || errno != ENFILE) return 10;
	return 0;
}

int main(void)
{
	get(S, soft); get(H, hard);
	if (!soft[0]) { puts("FAIL no /proc/sys/fs/pipe-user-pages-soft"); return 1; }
	put(S, "64");
	put(H, "70");
	char now[32];
	get(S, now);
	if (strncmp(now, "64", 2)) FAIL("pipe-user-pages-soft reads '%s' after writing 64 (root needed)", now);
	pid_t c = fork();
	if (c == 0) _exit(child());
	int st;
	waitpid(c, &st, 0);
	int r = WIFEXITED(st) ? WEXITSTATUS(st) : 100;
	const char *why[] = { "", "", "setuid", "pipe", "a pipe under the soft limit is not 64 KB", "the fifth pipe",
	                      "the pipe past the soft limit is not 8 KB", "the small pipe blocked or lost data",
	                      "growing past the soft limit was not EPERM", "pipes up to the hard limit", "the pipe past the hard limit was not ENFILE" };
	if (r) FAIL("unprivileged user: %s (status %d)", r < 11 ? why[r] : "?", r);
	int q[2];
	if (pipe(q) || fcntl(q[1], F_GETPIPE_SZ) != 65536) FAIL("root's pipe was held to the limits");
	put(S, soft); put(H, hard);
	puts("OK");
	return 0;
}
