/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* random(4): /dev/random and /dev/urandom are 0666 and take what any user
 * writes, whole, from good memory only; reads go on giving different bytes.
 * Last line OK, or the number of failures. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void one(const char *dev)
{
	static char b[70000];
	char x[32], y[32];
	struct stat st;
	ssize_t n;
	if (stat(dev, &st) || (st.st_mode & 07777) != 0666) FAIL("%s: mode %o", dev, st.st_mode & 07777);
	int fd = open(dev, O_RDWR);
	if (fd < 0) { FAIL("%s: open: %s", dev, strerror(errno)); return; }
	memset(b, 'a', sizeof b);
	if ((n = write(fd, b, sizeof b)) != (ssize_t)sizeof b) FAIL("%s: wrote %zd of %zu", dev, n, sizeof b);
	if (write(fd, (void *)8, 16) != -1 || errno != EFAULT) FAIL("%s: bad memory: errno %d", dev, errno);
	if (read(fd, x, 32) != 32 || write(fd, b, 32) != 32 || read(fd, y, 32) != 32) FAIL("%s: read", dev);
	if (!memcmp(x, y, 32)) FAIL("%s: the same bytes twice", dev);
	close(fd);
}

int main(void)
{
	int st;
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		if (setgid(65534) || setuid(65534)) FAIL("setuid");
		one("/dev/urandom");
		one("/dev/random");
		if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
		fflush(stdout);
		_exit(fails != 0);
	}
	waitpid(p, &st, 0);
	return st != 0;
}
