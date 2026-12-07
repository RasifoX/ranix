// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An image run from a descriptor no path leads to, as Linux: fexecve of a
 * memfd (writable or sealed, as runc copies itself), fexecve of a descriptor
 * whose file was removed, an O_PATH descriptor that alone keeps a removed
 * file (LTP execveat03), a file whose path still
 * names it, and a #! script in a memfd (its interpreter reads /dev/fd/N; a
 * close-on-exec descriptor does not live that long: ENOENT). Ranix ran the
 * descriptor's path again: EBADF for a memfd, ENOENT for a removed file (LTP
 * execveat03). argv[1]: a directory others' files may be in. Prints OK or FAIL
 * lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* run fd with argv[1]="--child" in a child: its exit status, or 100 + errno */
static int run_fd(int fd, int how)
{
	pid_t c = fork();
	if (c == 0) {
		char *a[] = { "execfd", "--child", NULL };
		if (how == 0) fexecve(fd, a, environ);
		else syscall(SYS_execveat, fd, "", a, environ, AT_EMPTY_PATH);
		_exit(100 + errno);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
}

static void copy_self(int to)
{
	int s = open("/proc/self/exe", O_RDONLY);
	char b[65536];
	ssize_t n;
	while ((n = read(s, b, sizeof b)) > 0) if (write(to, b, n) != n) break;
	close(s);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child")) return 7;
	const char *dir = argc > 1 ? argv[1] : "/tmp";

	int m = memfd_create("execfd", MFD_ALLOW_SEALING);
	copy_self(m);
	int r = run_fd(m, 0);
	CHECK(r == 7, "fexecve of a writable memfd: %d (100 + errno)", r);
	fcntl(m, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW);
	r = run_fd(m, 1);
	CHECK(r == 7, "execveat of a sealed memfd: %d", r);
	close(m);

	char p[256];
	snprintf(p, sizeof p, "%s/execfd.%d", dir, getpid());
	int f = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	copy_self(f);
	close(f);
	int keep = open(p, O_RDONLY);
	r = run_fd(keep, 1);
	CHECK(r == 7, "execveat of a file its path still names: %d", r);
	unlink(p);
	r = run_fd(keep, 0);
	CHECK(r == 7, "fexecve of a removed file's descriptor: %d", r);
	close(keep);
	f = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	copy_self(f);
	close(f);
	int op = open(p, O_PATH);   /* the only hold on the file once its name goes */
	unlink(p);
	r = run_fd(op, 1);
	CHECK(r == 7, "execveat of a removed file's O_PATH descriptor: %d", r);
	close(op);

	int sc = memfd_create("script", 0);
	const char *body = "#!/bin/sh\nexit 9\n";
	if (write(sc, body, strlen(body)) < 0) {}
	r = run_fd(sc, 1);
	CHECK(r == 9, "a #! script in a memfd: %d, want 9", r);
	close(sc);
	sc = memfd_create("script", MFD_CLOEXEC);
	if (write(sc, body, strlen(body)) < 0) {}
	r = run_fd(sc, 1);
	CHECK(r == 100 + ENOENT, "a #! script in a close-on-exec memfd: %d, want ENOENT", r - 100);
	close(sc);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
