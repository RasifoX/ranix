// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An execute-only file runs: execve needs execute permission on the image, not
 * read (Linux open_exec, LTP prctl06: a mode 06111 helper run by nobody). Ranix
 * opened it for reading and said ENOENT. Also: /proc/self/status has
 * NoNewPrivs and Seccomp, and a file with no execute bit is still EACCES.
 * Run as root; the copy is this test, run with --child, in argv[1] (default
 * /tmp; a directory others may search, on a mount that allows exec). Prints OK
 * or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* exec path as uid 65534 in a child: its exit status, or 100 + errno */
static int run_as_nobody(const char *path)
{
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(99);
		char *argv[] = { (char *)path, "--child", NULL };
		execve(path, argv, (char *[]){ NULL });
		_exit(100 + errno);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
}

static int status_field(const char *name)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	int v = -1;
	size_t n = strlen(name);
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, name, n) && line[n] == ':') sscanf(line + n + 1, "%d", &v);
	if (f) fclose(f);
	return v;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child")) return 7;
	char p[256];
	snprintf(p, sizeof p, "%s/execonly.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	int in = open("/proc/self/exe", O_RDONLY), out = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	if (in < 0 || out < 0) { puts("FAIL setup"); return 1; }
	char b[65536];
	ssize_t n;
	while ((n = read(in, b, sizeof b)) > 0) if (write(out, b, n) != n) { puts("FAIL copy"); return 1; }
	close(in);
	close(out);

	chmod(p, 0111);
	int r = run_as_nobody(p);
	CHECK(r == 7, "execve of an execute-only file as nobody: %d (100 + errno)", r);
	chmod(p, 0644);
	r = run_as_nobody(p);
	CHECK(r == 100 + EACCES, "execve of a file with no execute bit: %d, want EACCES", r - 100);
	unlink(p);

	CHECK(status_field("NoNewPrivs") == 0, "NoNewPrivs before prctl: %d", status_field("NoNewPrivs"));
	CHECK(status_field("Seccomp") == 0, "Seccomp: %d", status_field("Seccomp"));
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	CHECK(status_field("NoNewPrivs") == 1, "NoNewPrivs after prctl: %d", status_field("NoNewPrivs"));
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
