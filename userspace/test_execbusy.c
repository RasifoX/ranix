// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file someone has open for writing does not run: execve is ETXTBSY, as
 * Linux's deny_write_access (LTP execve04); once the writer closes it, it runs.
 * Ranix read such an image in at once and ran it. The file is a copy of this
 * test, run with --child. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* exec path in a child: its exit status, or 100 + errno when execve failed */
static int run(const char *path)
{
	pid_t c = fork();
	if (c == 0) {
		char *argv[] = { (char *)path, "--child", NULL };
		execve(path, argv, (char *[]){ NULL });
		_exit(100 + errno);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child")) return 0;   /* the copy, run */
	char p[64];
	snprintf(p, sizeof p, "/tmp/execbusy.%d", getpid());
	int in = open("/proc/self/exe", O_RDONLY), out = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	if (in < 0 || out < 0) { puts("FAIL setup"); return 1; }
	char b[65536];
	ssize_t n;
	while ((n = read(in, b, sizeof b)) > 0) if (write(out, b, n) != n) { puts("FAIL copy"); return 1; }
	close(in);
	int r = run(p);   /* out still open for writing */
	CHECK(r == 100 + ETXTBSY, "execve of a file open for writing: %d, want ETXTBSY", r - 100);
	close(out);
	r = run(p);
	CHECK(r == 0, "execve once the writer closed it: %d", r);
	int ro = open(p, O_RDONLY);   /* a reader is no writer */
	r = run(p);
	CHECK(r == 0, "execve while it is open read-only: %d", r);
	close(ro);
	unlink(p);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
