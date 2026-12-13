/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * access(), faccessat(), chmod(), chown() and truncate() with a trailing
 * slash on a file that is not a directory: ENOTDIR, as on Linux (test_trailslash covers open and stat). A
 * directory with one is fine, a missing name ENOENT. systemd up to v247 finds
 * a command in $PATH by access("dir/name", X_OK), then requires
 * access("dir/name/", X_OK) to fail with ENOTDIR; anything else and there was
 * no command (Debian 11: ExecStart=udevadm ..., 203/EXEC).
 * FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	int bad = 0;
	errno = 0;
	if (access("/bin/sh/", X_OK) == 0 || errno != ENOTDIR) { printf("FAIL access sh/: %s\n", strerror(errno)); bad = 1; }
	errno = 0;
	if (faccessat(AT_FDCWD, "/bin/sh/", F_OK, AT_EACCESS) == 0 || errno != ENOTDIR) { printf("FAIL faccessat sh/: %s\n", strerror(errno)); bad = 1; }
	/* the other calls on an existing file, on a file of our own */
	int fd = open("/tmp/accessslash-f", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd >= 0) close(fd);
	errno = 0;
	if (chmod("/tmp/accessslash-f/", 0600) == 0 || errno != ENOTDIR) { printf("FAIL chmod f/: %s\n", strerror(errno)); bad = 1; }
	errno = 0;
	if (chown("/tmp/accessslash-f/", -1, -1) == 0 || errno != ENOTDIR) { printf("FAIL chown f/: %s\n", strerror(errno)); bad = 1; }
	errno = 0;
	if (truncate("/tmp/accessslash-f/", 0) == 0 || errno != ENOTDIR) { printf("FAIL truncate f/: %s\n", strerror(errno)); bad = 1; }
	unlink("/tmp/accessslash-f");
	if (access("/bin/", X_OK)) { printf("FAIL access /bin/: %s\n", strerror(errno)); bad = 1; }
	errno = 0;
	if (access("/nonexistent-as/", F_OK) == 0 || errno != ENOENT) { printf("FAIL missing: %s\n", strerror(errno)); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
