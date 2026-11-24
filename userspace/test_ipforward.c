// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* net.ipv4.ip_forward, as Linux: /proc/sys/net/ipv4/ip_forward reads 0 at
 * boot, root writes 1 or 0 (anything else EINVAL), an unprivileged write is
 * EPERM, and a new network namespace starts with its own 0 whatever the
 * host's is. Forwarding itself needs two links (proven on the modem). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define F "/proc/sys/net/ipv4/ip_forward"

static int rd(void)
{
	char b[8] = {0};
	int fd = open(F, O_RDONLY);
	if (fd < 0) return -1;
	int n = (int)read(fd, b, sizeof b - 1);
	close(fd);
	return n == 2 && b[1] == '\n' ? b[0] - '0' : -2;
}

static int wr(const char *v)
{
	int fd = open(F, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

int main(void)
{
	int bad = 0;
	if (rd() != 0) { printf("FAIL ip_forward at boot: %d, want 0\n", rd()); return 1; }
	if (wr("1\n") || rd() != 1) { puts("FAIL root could not set 1"); bad = 1; }
	if (wr("7") != -EINVAL || rd() != 1) { puts("FAIL 7 not refused"); bad = 1; }
	pid_t c = fork();
	if (c == 0) {                              /* a new namespace: its own, 0 */
		if (unshare(CLONE_NEWNET)) _exit(2);
		_exit(rd() == 0 ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL a new net namespace saw %s\n", WEXITSTATUS(st) == 2 ? "no unshare" : "the host's 1"); bad = 1; }
	c = fork();
	if (c == 0) {                              /* not root */
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(wr("0") == -EPERM || wr("0") == -EACCES ? 0 : 1);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { puts("FAIL an unprivileged write was not refused"); bad = 1; }
	if (rd() != 1) { puts("FAIL the unprivileged write changed it"); bad = 1; }
	if (wr("0") || rd() != 0) { puts("FAIL root could not set 0 again"); bad = 1; }
	if (bad) return 1;
	puts("OK");
	return 0;
}
