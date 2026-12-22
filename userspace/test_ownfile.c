/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Several processes make and remove one name in one directory. An open with O_CREAT
 * and O_EXCL gives its caller the file it made, never one that another made under the
 * name since, and the file stays whole after its name is gone; O_CREAT alone gives a
 * file every time, as on Linux.
 *   test_ownfile [seconds a stage (1) [directory... (/tmp /dev/shm)]]
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAKERS 8

static double secs = 1;
static struct { long made, refused, others, last; } *sum;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* fd is a file of my own: empty until I write to it, then what I wrote */
static int mine(int fd, int me)
{
	struct stat st;
	int b = -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 0777) != 0600 || st.st_size || st.st_nlink > 1) return 0;
	if (write(fd, &me, sizeof me) != sizeof me) return 0;
	return pread(fd, &b, sizeof b, 0) == sizeof b && b == me && !fstat(fd, &st) && st.st_size == sizeof me;
}

static void maker(int me, int excl)
{
	for (double end = now() + secs; now() < end; ) {
		unlink("name");
		int fd = open("name", O_CREAT | O_RDWR | (excl ? O_EXCL : 0), 0600);
		if (fd < 0 && excl && errno == EEXIST) continue;
		if (fd < 0) {
			__atomic_fetch_add(&sum->refused, 1, __ATOMIC_RELAXED);
			sum->last = errno;
			continue;
		}
		__atomic_fetch_add(&sum->made, 1, __ATOMIC_RELAXED);
		if (excl && !mine(fd, me)) __atomic_fetch_add(&sum->others, 1, __ATOMIC_RELAXED);
		close(fd);
	}
	_exit(0);
}

static int stage(const char *dir, int excl)
{
	char d[256];
	int bad = 0;
	memset(sum, 0, sizeof *sum);
	snprintf(d, sizeof d, "%s/ownfile.XXXXXX", dir);
	if (!mkdtemp(d) || chdir(d)) { printf("FAIL %s: %s\n", d, strerror(errno)); return 1; }
	for (int i = 0; i < MAKERS; i++) if (!fork()) maker(i + 1, excl);
	for (int st; wait(&st) > 0; ) if (st) { printf("FAIL %s: a maker ended with %#x\n", dir, st); bad = 1; }
	unlink("name");
	if (chdir("/") || rmdir(d)) { printf("FAIL rmdir %s: %s\n", d, strerror(errno)); bad = 1; }
	if (!sum->made || sum->refused || sum->others) {
		printf("FAIL %s %s: %ld opened, %ld were not the caller's own file, %ld refused (last: %s)\n", dir,
		       excl ? "O_EXCL" : "O_CREAT", sum->made, sum->others, sum->refused, strerror((int)sum->last));
		bad = 1;
	}
	return bad;
}

int main(int argc, char **argv)
{
	static char *const standard[] = { "/tmp", "/dev/shm", NULL };
	int bad = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1 && atof(argv[1]) > 0) secs = atof(argv[1]);
	sum = mmap(NULL, sizeof *sum, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sum == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	for (char *const *d = argc > 2 ? argv + 2 : standard; *d; d++) bad |= stage(*d, 1) | stage(*d, 0);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
