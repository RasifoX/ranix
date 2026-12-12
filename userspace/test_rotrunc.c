/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* O_TRUNC is a write: an open with O_RDONLY|O_TRUNC needs write permission on
 * the file, as Linux (build_open_flags adds MAY_WRITE).
 *
 * On /tmp and /dev/shm, as nobody:
 *   root's 0644 file, O_RDONLY|O_TRUNC: EACCES, the file keeps its 4 bytes
 *   its own 0444 file, the same: EACCES, the file keeps its bytes
 *   a directory with O_TRUNC: EISDIR (a write, as O_WRONLY would be)
 * Root (CAP_DAC_OVERRIDE) still truncates: the control.
 * Run as root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int failed;

static void fail(const char *what, long r)
{
	printf("FAIL: %s: r=%ld errno=%d (%s)\n", what, r, errno, strerror(errno));
	fflush(stdout);
	failed = 1;
}

static int mkfile(const char *p, const char *data, mode_t m)
{
	unlink(p);
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, m);
	if (fd < 0) return -1;
	int ok = write(fd, data, strlen(data)) == (ssize_t)strlen(data) && fchmod(fd, m) == 0;
	close(fd);
	return ok ? 0 : -1;
}

static long size_of(const char *p)
{
	struct stat st;
	return stat(p, &st) ? -1 : (long)st.st_size;
}

/* open(p, flags) must fail with err */
static void refused(const char *what, const char *p, int flags, int err)
{
	errno = 0;
	int fd = open(p, flags);
	if (fd >= 0) { close(fd); errno = 0; fail(what, fd); }
	else if (errno != err) fail(what, fd);
}

static const char *dirs[] = { "/tmp", "/dev/shm" };

int main(void)
{
	char root[2][64], own[2][64], dir[2][64];
	for (int i = 0; i < 2; i++) {
		snprintf(root[i], sizeof root[i], "%s/rotrunc-root", dirs[i]);
		snprintf(own[i], sizeof own[i], "%s/rotrunc-own", dirs[i]);
		snprintf(dir[i], sizeof dir[i], "%s/rotrunc-dir", dirs[i]);
		if (mkfile(root[i], "DATA", 0644)) { fail("setup", -1); goto out; }
		rmdir(dir[i]);
		if (mkdir(dir[i], 0777) || chmod(dir[i], 0777)) { fail("setup dir", -1); goto out; }
	}
	pid_t pid = fork();
	if (pid == 0) {
		if (setgroups(0, NULL) || setgid(65534) || setuid(65534)) { fail("drop to nobody", -1); _exit(1); }
		for (int i = 0; i < 2; i++) {
			char what[128];
			snprintf(what, sizeof what, "O_RDONLY|O_TRUNC of root's 0644 %s", root[i]);
			refused(what, root[i], O_RDONLY | O_TRUNC, EACCES);
			if (size_of(root[i]) != 4) { snprintf(what, sizeof what, "%s emptied", root[i]); fail(what, size_of(root[i])); }
			if (mkfile(own[i], "MINE", 0444)) { fail("own file", -1); continue; }
			snprintf(what, sizeof what, "O_RDONLY|O_TRUNC of its own 0444 %s", own[i]);
			refused(what, own[i], O_RDONLY | O_TRUNC, EACCES);
			if (size_of(own[i]) != 4) { snprintf(what, sizeof what, "%s emptied", own[i]); fail(what, size_of(own[i])); }
			unlink(own[i]);
			snprintf(what, sizeof what, "O_RDONLY|O_TRUNC of directory %s", dir[i]);
			refused(what, dir[i], O_RDONLY | O_TRUNC, EISDIR);
		}
		_exit(failed);
	}
	int st;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) failed = 1;
	/* control: root may */
	int fd = open(root[0], O_RDONLY | O_TRUNC);
	if (fd < 0) fail("root's O_RDONLY|O_TRUNC", fd);
	else { close(fd); if (size_of(root[0]) != 0) fail("root's O_TRUNC left bytes", size_of(root[0])); }
out:
	for (int i = 0; i < 2; i++) { unlink(root[i]); unlink(own[i]); rmdir(dir[i]); }
	puts(failed ? "FAIL" : "OK");
	return failed;
}
