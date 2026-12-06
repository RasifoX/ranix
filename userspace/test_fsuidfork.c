// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A forked child keeps its parent's filesystem ids: after setfsuid(65534) a
 * root process may not open a 0600 root file, and neither may its child (LTP
 * setfsuid04: the child opened it, its fsuid back at its euid). Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* open p for read-write in a forked child: 0, or the errno */
static int child_open(const char *p)
{
	pid_t c = fork();
	if (c == 0) {
		int fd = open(p, O_RDWR);
		_exit(fd >= 0 ? 0 : errno);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
}

int main(int argc, char **argv)
{
	char p[256];
	snprintf(p, sizeof p, "%s/fsuidfork.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { puts("FAIL setup"); return 1; }
	close(fd);

	setfsuid(65534);
	int r = open(p, O_RDWR) < 0 ? errno : 0;
	CHECK(r == EACCES, "open after setfsuid(65534): %d, want EACCES", r);
	r = child_open(p);
	CHECK(r == EACCES, "a forked child's open after setfsuid(65534): %d, want EACCES", r);
	setfsuid(0);
	r = child_open(p);
	CHECK(r == 0, "a child's open after setfsuid(0): %d", r);
	unlink(p);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
