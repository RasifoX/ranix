/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program runs from its file as it is needed while others only read that file.
 * Then nobody may write it (ETXTBSY), whoever has it open for reading; opens for
 * writing that are refused never stop an exec beside them; and the counts are even
 * again afterwards: the file can be cut and written, and what was written runs.
 * A memfd runs while its own descriptor, open for writing, is still there.
 * execve(2), open(2). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
static volatile unsigned char table[1 << 20] = { 1, 2, 3, [900000] = 9 };

static int fill(int out)
{
	static char b[65536];
	int in = open("/proc/self/exe", O_RDONLY);
	ssize_t n;
	while ((n = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)n) != n) return -1;
	return close(in);
}

static pid_t start(const char *path, const char *mode)
{
	pid_t p = fork();
	if (!p) { execl(path, path, mode, (char *)0); _exit(100 + errno); }
	return p;
}

static int end(pid_t p)
{
	int st = 0;
	return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv)
{
	if (argc > 1 && argv[1][0] != '/') {
		if (!strcmp(argv[1], "sleep")) { write(1, "", 1); sleep(60); }
		return table[0] == 1 && table[2] == 3 && table[900000] == 9 && !table[500000] ? 0 : 3;
	}
	char path[64];
	snprintf(path, sizeof path, "/tmp/execread.%d", getpid());
	int w = open(path, O_CREAT | O_EXCL | O_WRONLY, 0755);
	if (w < 0 || fill(w) || close(w)) { puts("FAIL setup"); return 1; }

	int r1 = open(path, O_RDONLY), r2 = open(path, O_RDONLY);
	int up[2];
	if (pipe(up)) return 1;
	pid_t runner = fork();
	if (!runner) { dup2(up[1], 1); execl(path, path, "sleep", (char *)0); _exit(1); }
	char c;
	close(up[1]);
	CHECK(read(up[0], &c, 1) == 1, "the copy does not run while others read it");
	w = open(path, O_WRONLY);
	CHECK(w < 0 && errno == ETXTBSY, "a running program's file, read by others too, opened for writing: %d", w);
	if (w >= 0) close(w);

	/* writers that are refused, and starts of the program, side by side */
	pid_t wr[2], ex[4];
	for (int i = 0; i < 2; i++)
		if (!(wr[i] = fork())) for (;;) { int f = open(path, O_WRONLY); if (f >= 0) close(f); }
	for (int i = 0; i < 4; i++)
		if (!(ex[i] = fork())) {
			for (int k = 0; k < 150; k++) { int e = end(start(path, "x")); if (e) _exit(e > 0 ? e : 99); }
			_exit(0);
		}
	for (int i = 0; i < 4; i++) { int e = end(ex[i]); CHECK(!e, "a start beside refused writers: %d", e); }
	for (int i = 0; i < 2; i++) { kill(wr[i], SIGKILL); end(wr[i]); }
	kill(runner, SIGKILL); end(runner);

	/* nothing runs: opens for writing and starts race; a start may be ETXTBSY, never wrong */
	for (int i = 0; i < 2; i++)
		if (!(wr[i] = fork())) for (;;) { int f = open(path, O_WRONLY); if (f >= 0) close(f); }
	int ran = 0;
	for (int k = 0; k < 300; k++) {
		int e = end(start(path, "x"));
		CHECK(!e || e == 100 + ETXTBSY, "a start beside writers: %d", e);
		ran += !e;
	}
	for (int i = 0; i < 2; i++) { kill(wr[i], SIGKILL); end(wr[i]); }

	w = open(path, O_RDONLY | O_TRUNC);
	CHECK(w >= 0, "cut after all have ended: %s", strerror(errno));
	close(w);
	w = open(path, O_WRONLY);
	CHECK(w >= 0 && !fill(w), "written after all have ended: %s", strerror(errno));
	int e = end(start(path, "x"));
	CHECK(e == 100 + ETXTBSY, "started while open for writing: %d", e);
	close(w);
	e = end(start(path, "x"));
	CHECK(!e, "started after it was written again: %d", e);
	close(r1); close(r2); unlink(path);

	int m = memfd_create("prog", 0);
	CHECK(m >= 0 && !fill(m), "memfd");
	pid_t p = fork();
	if (!p) { fexecve(m, (char *[]){ "prog", "x", NULL }, (char *[]){ NULL }); _exit(100 + errno); }
	e = end(p);
	CHECK(!e, "a memfd that is open for writing: %d", e);
	printf("%d of 300 ran beside writers\n", ran);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
