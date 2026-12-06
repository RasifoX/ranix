// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/sys/kernel/domainname is written as hostname is (Linux
 * proc_do_uts_string): root sets it, getdomainname and the file read it back;
 * another user is EPERM. It said EPERM to root (LTP splice06). The old name is
 * put back. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
#define F "/proc/sys/kernel/domainname"

static int put(const char *s)
{
	int fd = open(F, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, s, strlen(s)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

int main(void)
{
	char old[80] = "", got[80] = "", file[80] = "";
	getdomainname(old, sizeof old);
	CHECK(put("ranix-test\n") == 0, "root's write of " F ": %s", strerror(errno));
	getdomainname(got, sizeof got);
	CHECK(!strcmp(got, "ranix-test"), "getdomainname after the write: '%s'", got);
	int fd = open(F, O_RDONLY);
	if (fd >= 0) { ssize_t n = read(fd, file, sizeof file - 1); if (n > 0) file[n] = 0; close(fd); }
	CHECK(!strcmp(file, "ranix-test\n"), F " reads '%s'", file);
	pid_t c = fork();
	if (c == 0) { if (setuid(65534)) _exit(2); _exit(put("x\n") == -EPERM || put("x\n") == -EACCES ? 0 : 1); }
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "another user's write was not refused");
	char back[90];
	snprintf(back, sizeof back, "%s\n", old[0] ? old : "(none)");
	put(back);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
