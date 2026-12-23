/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mount moved to a directory is there for good, as one made there is: its files
 * show under the directory's name, later mount namespaces get a copy, and the
 * directory cannot be removed (EBUSY) until the mount is gone. The same on
 * cgroup2 and in /proc/PID, and with a task removing the directory all the time:
 * a move then finds it or says ENOENT. Root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int has_mark(const char *dir)
{
	char p[300];
	snprintf(p, sizeof p, "%s/mark", dir);
	return access(p, F_OK) == 0;
}

/* the mount at m goes to dir and back */
static void there_and_back(const char *what, const char *dir)
{
	if (mount("m", dir, NULL, MS_MOVE, NULL)) { FAIL("%s: move: %s", what, strerror(errno)); return; }
	if (!has_mark(dir)) FAIL("%s: the moved mount is not where it was moved to", what);
	if (has_mark("m")) FAIL("%s: the moved mount is still at its old place", what);
	for (int i = 0; i < 20; i++) {
		pid_t k = fork();
		if (k == 0) _exit(unshare(CLONE_NEWNS) ? 1 : has_mark(dir) ? 0 : 2);
		int st = 0;
		waitpid(k, &st, 0);
		if (st) { FAIL("%s: a new mount namespace: status %#x", what, st); break; }
	}
	if (mount(dir, "m", NULL, MS_MOVE, NULL)) FAIL("%s: move back: %s", what, strerror(errno));
	if (!has_mark("m")) FAIL("%s: the mount did not come back", what);
}

static void removers(void)
{
	pid_t kid[2];
	for (int i = 0; i < 2; i++) if ((kid[i] = fork()) == 0) for (;;) rmdir("t");
	unsigned moved = 0, lost = 0, tries = 0;
	for (double end = now() + 2; now() < end; tries++) {
		mkdir("t", 0755);
		if (mount("m", "t", NULL, MS_MOVE, NULL)) {
			if (errno != ENOENT) { FAIL("move beside a remove: %s", strerror(errno)); break; }
			continue;
		}
		moved++;
		if (!has_mark("t")) { lost++; break; }   /* on no path any more: nothing to move back */
		if (rmdir("t") == 0 || errno != EBUSY) { FAIL("rmdir of a mount's place: %s", strerror(errno)); break; }
		if (mount("t", "m", NULL, MS_MOVE, NULL)) { FAIL("move back beside a remove: %s", strerror(errno)); break; }
	}
	for (int i = 0; i < 2; i++) { kill(kid[i], SIGKILL); waitpid(kid[i], NULL, 0); }
	printf("%u moves in %u tries\n", moved, tries);
	if (lost) FAIL("a move beside a remove succeeded, and the mount is on no path (after %u)", moved);
}

int main(void)
{
	char proc[64];
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { perror("FAIL a mount namespace"); return 1; }
	if (mount("tmpfs", "/tmp", "tmpfs", 0, NULL) || chdir("/tmp")) { perror("FAIL tmpfs"); return 1; }
	mkdir("m", 0755); mkdir("d", 0755); mkdir("cg", 0755);
	if (mount("tmpfs", "m", "tmpfs", 0, NULL)) { perror("FAIL mount"); return 1; }
	close(open("m/mark", O_CREAT | O_WRONLY, 0644));

	there_and_back("tmpfs", "d");
	snprintf(proc, sizeof proc, "/proc/%d/fdinfo", (int)getpid());
	there_and_back("proc", proc);
	if (mount("cgroup2", "cg", "cgroup2", 0, NULL)) FAIL("cgroup2: %s", strerror(errno));
	else {
		if (mkdir("cg/moveplace", 0755) && errno != EEXIST) FAIL("a cgroup: %s", strerror(errno));
		there_and_back("cgroup2", "cg/moveplace");
		rmdir("cg/moveplace");
	}
	removers();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
