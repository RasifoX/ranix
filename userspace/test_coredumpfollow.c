/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A core file with a relative core_pattern ("core") is written only to a new
 * file of the dumping task's own, as Linux's do_coredump does: the old name is
 * removed, the new one made with O_EXCL and O_NOFOLLOW.
 * 1) nobody leaves "core" as a symlink to its own file and crashes there: the
 *    file the link names keeps its contents.
 * 2) nobody leaves an empty 0666 "core" in a sticky directory and root crashes
 *    there: nobody's file never receives root's memory.
 * Everything happens in a fresh directory under /tmp, removed at the end. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define NOBODY 65534
#define ROOT_MARK "RANIX-CORE-ROOT-MARK-4711"

static char pat[256], top[64], sub[96];

static int write_str(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY | O_TRUNC);
	if (fd < 0) return -1;
	ssize_t n = write(fd, s, strlen(s));
	close(fd);
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

static void cleanup(void)
{
	char p[160];
	const char *names[] = { "core", "target", 0 };
	for (int i = 0; names[i]; i++) {
		snprintf(p, sizeof p, "%s/%s", sub, names[i]); unlink(p);
		snprintf(p, sizeof p, "%s/%s", top, names[i]); unlink(p);
	}
	rmdir(sub); rmdir(top);
	if (pat[0]) write_str("/proc/sys/kernel/core_pattern", pat);
}

static void fail(const char *what)
{
	printf("FAIL %s errno=%d\n", what, errno);
	cleanup();
	exit(1);
}

/* fork a child that holds mark in its memory and aborts in dir */
static void crash_in(const char *dir, const char *mark)
{
	pid_t c = fork();
	if (c == 0) {
		volatile char buf[64];
		strcpy((char *)buf, mark);
		struct rlimit r;
		getrlimit(RLIMIT_CORE, &r);
		r.rlim_cur = r.rlim_max;
		setrlimit(RLIMIT_CORE, &r);
		if (chdir(dir)) _exit(9);
		abort();
	}
	int st;
	waitpid(c, &st, 0);
}

static int file_has(const char *p, const char *needle)
{
	static char b[1 << 20];
	int fd = open(p, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n, tot = 0;
	while (tot < (ssize_t)sizeof b && (n = read(fd, b + tot, sizeof b - tot)) > 0) tot += n;
	close(fd);
	return memmem(b, tot, needle, strlen(needle)) != NULL;
}

/* step 1, as nobody: a symlink named core must not be followed */
static int step_symlink(void)
{
	if (setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY)) return 2;
	prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
	if (chdir(sub)) return 3;
	int fd = open("target", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0 || write(fd, "ORIGINAL", 8) != 8) return 4;
	close(fd);
	if (symlink("target", "core")) return 5;
	crash_in(sub, "RANIX-CORE-OWN");
	char b[16] = "";
	fd = open("target", O_RDONLY);
	if (fd < 0) return 6;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n != 8 || memcmp(b, "ORIGINAL", 8)) {
		printf("FAIL symlink-target-written starts %02x %02x %02x %02x\n",
		       b[0] & 255, b[1] & 255, b[2] & 255, b[3] & 255);
		return 1;
	}
	/* step 2's file: nobody's, world-writable, in the sticky directory */
	char p[160];
	snprintf(p, sizeof p, "%s/core", top);
	fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0666);
	if (fd < 0) return 7;
	fchmod(fd, 0666);
	close(fd);
	return 0;
}

int main(void)
{
	if (getuid() != 0) { printf("SKIP needs root\n"); return 0; }
	int pfd = open("/proc/sys/kernel/core_pattern", O_RDONLY);
	if (pfd >= 0) {
		ssize_t n = read(pfd, pat, sizeof pat - 1);
		close(pfd);
		pat[n > 0 ? n : 0] = 0;
		pat[strcspn(pat, "\n")] = 0;
	}
	strcpy(top, "/tmp/cdfXXXXXX");
	if (!mkdtemp(top)) fail("mkdtemp");
	snprintf(sub, sizeof sub, "%s/a", top);
	if (chmod(top, 01777) || mkdir(sub, 0777) || chmod(sub, 0777)) fail("dirs");
	if (write_str("/proc/sys/kernel/core_pattern", "core")) fail("core_pattern");

	pid_t c = fork();
	if (c == 0) _exit(step_symlink());
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		if (WIFEXITED(st) && WEXITSTATUS(st) != 1) printf("FAIL setup step %d\n", WEXITSTATUS(st));
		errno = 0;
		fail("step1");
	}

	crash_in(top, ROOT_MARK);
	char p[160];
	struct stat s;
	snprintf(p, sizeof p, "%s/core", top);
	if (stat(p, &s) == 0 && s.st_uid == NOBODY && file_has(p, ROOT_MARK)) {
		printf("FAIL root core in other user's file size=%lld\n", (long long)s.st_size);
		errno = 0;
		fail("step2");
	}
	cleanup();
	printf("OK\n");
	return 0;
}
