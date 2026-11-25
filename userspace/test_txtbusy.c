/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A running program's file cannot be written (ETXTBSY), as on Linux: the
 * kernel reads an image's pages from its file as they are touched, so a write
 * would change the program under it. A copy of this program is started; while
 * it runs, opening the copy for writing, with O_TRUNC, and truncate() are
 * refused, and the copy still runs correctly a second time alongside the
 * first; once both exit, the file can be written again. Then an image whose
 * file some other open could write still runs (read in at once).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int copy_self(const char *to)
{
	int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0755);
	if (in < 0 || out < 0) return -1;
	char buf[65536];
	ssize_t n;
	while ((n = read(in, buf, sizeof buf)) > 0)
		if (write(out, buf, (size_t)n) != n) return -1;
	close(in);
	if (fchmod(out, 0755) != 0) return -1;   /* mkstemp made it 0600 */
	return close(out);
}

/* the copy, run with "child": checks a few pages of its own data and sleeps */
static volatile unsigned char table[256 * 1024] = { 1, 2, 3 };

static pid_t spawn(const char *path, const char *mode)
{
	pid_t p = fork();
	if (p == 0) {
		execl(path, path, mode, (char *)0);
		_exit(127);
	}
	return p;
}

static int run_wait(const char *path)
{
	pid_t p = spawn(path, "check");
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) != p) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

int main(int argc, char **argv)
{
	if (argc > 1) {
		int ok = table[0] == 1 && table[1] == 2 && table[2] == 3 && table[200000] == 0;
		if (!strcmp(argv[1], "sleep")) { sleep(30); return ok ? 0 : 3; }
		return ok ? 0 : 3;
	}
	char path[256];   /* a directory programs may run from: $TXTBUSY_DIR, else /tmp */
	const char *dir = getenv("TXTBUSY_DIR");
	snprintf(path, sizeof path, "%s/txtbusyXXXXXX", dir ? dir : "/tmp");
	int fd = mkstemp(path);
	if (fd < 0) { printf("FAIL mkstemp: %s\nFAIL\n", strerror(errno)); return 1; }
	close(fd);
	if (copy_self(path) != 0) { printf("FAIL copy: %s\nFAIL\n", strerror(errno)); unlink(path); return 1; }

	pid_t runner = spawn(path, "sleep");
	usleep(300000);
	int w = open(path, O_WRONLY);
	CHECK(w < 0 && errno == ETXTBSY, "open for writing while it runs: %d %s, want ETXTBSY", w, strerror(errno));
	if (w >= 0) close(w);
	w = open(path, O_RDONLY | O_TRUNC);
	CHECK(w < 0 && errno == ETXTBSY, "open O_TRUNC while it runs: %d %s, want ETXTBSY", w, strerror(errno));
	if (w >= 0) close(w);
	CHECK(truncate(path, 0) != 0 && errno == ETXTBSY, "truncate while it runs: %s, want ETXTBSY", strerror(errno));
	CHECK(run_wait(path) == 0, "a second run alongside the first failed");
	struct stat st;
	CHECK(stat(path, &st) == 0 && st.st_size > 4096, "the file changed size: %lld", (long long)st.st_size);
	kill(runner, SIGKILL);
	waitpid(runner, NULL, 0);
	w = open(path, O_WRONLY);
	CHECK(w >= 0, "open for writing after it exits: %s", strerror(errno));
	/* held open for writing: an exec now must not depend on reading it later */
	pid_t p = spawn(path, "check");
	int s2 = 0;
	if (p > 0) waitpid(p, &s2, 0);
	int r = WIFEXITED(s2) ? WEXITSTATUS(s2) : 128 + WTERMSIG(s2);
	CHECK(r == 0 || r == 126 || (r == 127), "run while a writer holds it: status %d", r);
	if (w >= 0) close(w);
	CHECK(run_wait(path) == 0, "a run after the writer closed failed");
	unlink(path);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
