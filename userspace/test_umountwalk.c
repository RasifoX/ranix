/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A filesystem may be unmounted while others walk through it: they reach the
 * file or are told it is not there, and what the walk stands on stays until it is
 * done. For each type a mount comes and goes for a second under four tasks that
 * look names up in it, open its root and list it.
 * test_umountwalk [TYPE...] (proc sysfs tmpfs ramfs devtmpfs). Root. Prints FAIL
 * lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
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

#define WALKERS 4

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* a name each type has, and one none has */
static void walk(void)
{
	static const char *const names[] = { "self/status", "sys/kernel/ostype", "kernel", "null", "d/f", "none" };
	for (unsigned i = 0; ; i++) {
		char p[64];
		struct stat st;
		snprintf(p, sizeof p, "m/%s", names[i % (sizeof names / sizeof names[0])]);
		if (stat(p, &st) && errno != ENOENT && errno != ENOTDIR) { printf("FAIL %s: %s\n", p, strerror(errno)); _exit(1); }
		if (i % 16) continue;
		DIR *d = opendir("m");
		if (!d) continue;
		for (int n = 0; n < 8 && readdir(d); n++) ;
		closedir(d);
	}
}

static void one_type(const char *type)
{
	pid_t kid[WALKERS];
	for (int i = 0; i < WALKERS; i++) if ((kid[i] = fork()) == 0) walk();
	unsigned n = 0;
	for (double end = now() + 1; now() < end; n++) {
		if (mount("none", "m", type, 0, NULL)) { FAIL("mount %u of %s: %s", n, type, strerror(errno)); break; }
		if (!strcmp(type, "tmpfs") || !strcmp(type, "ramfs")) {
			mkdir("m/d", 0755);
			close(open("m/d/f", O_CREAT | O_WRONLY, 0644));
		}
		if (umount2("m", MNT_DETACH)) { FAIL("umount %u of %s: %s", n, type, strerror(errno)); break; }
	}
	for (int i = 0; i < WALKERS; i++) {
		int st = 0;
		if (kid[i] <= 0) { FAIL("fork"); continue; }
		kill(kid[i], SIGKILL);
		waitpid(kid[i], &st, 0);
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) FAIL("a task that walks through %s ended by itself: %#x", type, st);
	}
	printf("%s: %u mounts\n", type, n);
}

int main(int argc, char **argv)
{
	static char *all[] = { "", "proc", "sysfs", "tmpfs", "ramfs", "devtmpfs" };
	char top[64];
	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(top, sizeof top, "/tmp/umountwalk.%d", getpid());
	if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL)) FAIL("a mount namespace: %s", strerror(errno));
	if (mkdir(top, 0755) || chdir(top) || mkdir("m", 0755)) FAIL("%s: %s", top, strerror(errno));
	if (argc < 2) { argc = sizeof all / sizeof all[0]; argv = all; }
	for (int i = 1; i < argc && !fails; i++) one_type(argv[i]);
	rmdir("m");
	if (chdir("/") || rmdir(top)) FAIL("rmdir: %s", strerror(errno));
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
