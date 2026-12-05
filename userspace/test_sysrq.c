// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/sysrq-trigger as Linux's: a write-only root file (0200); a key it does
 * not handle is taken and ignored ('c', the crash, is tried on hardware, not
 * here); another user cannot open it. /proc/sys/kernel/ranix_netconsole: "off"
 * until set, a malformed setting EINVAL, one naming no device that can send
 * polled (the suite's virtio NIC cannot) ENODEV and still off. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int put(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	ssize_t n = write(fd, s, strlen(s));
	int e = n < 0 ? -errno : 0;
	close(fd);
	return e;
}

static void slurp(const char *p, char *b, size_t sz)
{
	b[0] = 0;
	int fd = open(p, O_RDONLY);
	if (fd < 0) return;
	ssize_t n = read(fd, b, sz - 1);
	if (n > 0) b[n] = 0;
	close(fd);
}

int main(void)
{
	struct stat st;
	const char *rq = "/proc/sysrq-trigger";
	CHECK(stat(rq, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0200, "%s mode %o", rq, st.st_mode);
	CHECK(put(rq, "h") == 0, "root's write of an unhandled key");
	pid_t p = fork();
	if (p == 0) {
		if (setuid(65534)) _exit(2);
		int fd = open(rq, O_WRONLY);
		_exit(fd < 0 && errno == EACCES ? 0 : 1);
	}
	int ws = 0;
	waitpid(p, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "another user opened %s", rq);

	const char *nc = "/proc/sys/kernel/ranix_netconsole";
	char b[200];
	slurp(nc, b, sizeof b);
	CHECK(!strcmp(b, "off\n"), "%s reads '%s'", nc, b);
	CHECK(put(nc, "@/,@1.2.3\n") == -EINVAL, "a malformed setting was not EINVAL");
	int r = put(nc, "@/,6666@10.0.2.2/\n");
	slurp(nc, b, sizeof b);
	if (r == 0) CHECK(strstr(b, " -> 10.0.2.2:6666 ") != NULL, "set, but it reads '%s'", b);   /* a NIC that can */
	else CHECK(r == -ENODEV && !strcmp(b, "off\n"), "no device: %d, reads '%s'", r, b);
	CHECK(put(nc, "off\n") == 0, "off");
	slurp(nc, b, sizeof b);
	CHECK(!strcmp(b, "off\n"), "after off it reads '%s'", b);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
