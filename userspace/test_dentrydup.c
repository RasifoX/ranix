/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One name, one cached entry: while one process makes and removes a name over
 * and over (mkdir/rmdir, creat/unlink, mkfifo/unlink, symlink/unlink), others
 * look it up. Once the remover is done the name must be gone for every call:
 * a second cached entry for the same name would outlive the remove, so mkdir
 * says EEXIST and stat finds a file that is not there (or another file's
 * inode). Run in a directory on the filesystem under test (argv[1]). */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOKERS 3

static int make(int kind, const char *p)
{
	switch (kind) {
	case 0: return mkdir(p, 0755);
	case 1: { int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644); if (fd < 0) return -1; close(fd); return 0; }
	case 2: return mkfifo(p, 0644);
	default: return symlink("target", p);
	}
}

static int drop(int kind, const char *p)
{
	return kind == 0 ? rmdir(p) : unlink(p);
}

static const char *kname[] = { "dir", "file", "fifo", "symlink" };

int main(int argc, char **argv)
{
	const char *base = argc > 1 ? argv[1] : ".";
	double secs = argc > 2 ? atof(argv[2]) : 3.0;
	const char *kinds = argc > 3 ? argv[3] : "0123";   /* which kinds, by number */
	char dir[512], p[600];
	snprintf(dir, sizeof dir, "%s/dentrydup.%d", base, (int)getpid());
	if (mkdir(dir, 0755) != 0) { printf("FAIL setup mkdir %s errno=%d\n", dir, errno); return 1; }
	snprintf(p, sizeof p, "%s/x", dir);

	int bad = 0;
	for (int kind = 0; kind < 4 && !bad; kind++) {
		if (!strchr(kinds, '0' + kind)) continue;
		pid_t kids[LOOKERS];
		for (int i = 0; i < LOOKERS; i++) {
			kids[i] = fork();
			if (kids[i] == 0) {
				struct stat st;
				for (;;) {
					stat(p, &st);
					lstat(p, &st);
					if (i == 0) { int fd = open(p, O_RDONLY | O_NONBLOCK); if (fd >= 0) close(fd); }
				}
			}
		}
		struct timespec t0, t;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		long rounds = 0;
		for (;;) {
			if (make(kind, p) != 0) {
				printf("FAIL %s round %ld: make errno=%d (a removed name came back)\n", kname[kind], rounds, errno);
				bad = 1; break;
			}
			if (drop(kind, p) != 0) {
				printf("FAIL %s round %ld: remove errno=%d\n", kname[kind], rounds, errno);
				bad = 1; break;
			}
			rounds++;
			clock_gettime(CLOCK_MONOTONIC, &t);
			if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 > secs) break;
		}
		for (int i = 0; i < LOOKERS; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
		if (bad) break;

		/* the name is gone: every kind of call agrees */
		struct stat st;
		if (stat(p, &st) == 0 || errno != ENOENT) {
			printf("FAIL %s after %ld rounds: stat finds the removed name (ino %lu mode %o)\n",
			       kname[kind], rounds, (unsigned long)st.st_ino, st.st_mode);
			bad = 1; break;
		}
		if (lstat(p, &st) == 0 || errno != ENOENT) {
			printf("FAIL %s after %ld rounds: lstat finds the removed name\n", kname[kind], rounds);
			bad = 1; break;
		}
		if (mkdir(p, 0755) != 0) {
			printf("FAIL %s after %ld rounds: mkdir errno=%d\n", kname[kind], rounds, errno);
			bad = 1; break;
		}
		if (rmdir(p) != 0) { printf("FAIL %s: final rmdir errno=%d\n", kname[kind], errno); bad = 1; break; }
		fprintf(stderr, "%s: %ld rounds\n", kname[kind], rounds);
	}
	/* best effort, so a failed run leaves nothing a later one trips on */
	rmdir(p); unlink(p); rmdir(dir);
	if (!bad) printf("OK\n");
	return bad;
}
