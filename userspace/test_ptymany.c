/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Many terminals at once, as on Linux (kernel.pty.max 4096): the pool was eight
 * pairs, and the ninth terminal window, ssh session or test harness got "out of
 * pty devices" (Casper, 12-07). 300 pairs open together, each carrying a byte
 * both ways; pts/300's device number is 136:300 in Linux's encoding; nr counts
 * them and /dev/pts lists exactly the open ones; closed, they are gone from both;
 * at kernel.pty.max the next open fails with ENOSPC; the lowest free number is
 * given out again. Run as root (it lowers pty/max for a moment). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/resource.h>
#include <sys/ioctl.h>

#define N 300

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static long rd_long(const char *p)
{
	char b[32] = {0};
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	int n = (int)read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? strtol(b, NULL, 10) : -1;
}

static int wr_long(const char *p, long v)
{
	char b[32];
	int n = snprintf(b, sizeof(b), "%ld\n", v);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	int r = (int)write(fd, b, (size_t)n);
	close(fd);
	return r == n ? 0 : -1;
}

static int pts_listed(void)
{
	DIR *d = opendir("/dev/pts");
	if (!d) return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d)))
		if (e->d_name[0] >= '0' && e->d_name[0] <= '9') n++;
	closedir(d);
	return n;
}

static int open_pair(int *m, int *s, int *num)
{
	*m = posix_openpt(O_RDWR | O_NOCTTY);
	if (*m < 0) return -1;
	if (grantpt(*m) || unlockpt(*m) || ioctl(*m, TIOCGPTN, num)) { close(*m); return -1; }
	char path[32];
	snprintf(path, sizeof(path), "/dev/pts/%d", *num);
	*s = open(path, O_RDWR | O_NOCTTY);
	if (*s < 0) { close(*m); return -1; }
	struct termios t;
	tcgetattr(*s, &t);
	cfmakeraw(&t);
	tcsetattr(*s, TCSANOW, &t);
	return 0;
}

int main(void)
{
	struct rlimit rl = { 4096, 4096 };
	setrlimit(RLIMIT_NOFILE, &rl);
	static int m[N], s[N], num[N];
	long nr0 = rd_long("/proc/sys/kernel/pty/nr");
	long max0 = rd_long("/proc/sys/kernel/pty/max");
	int listed0 = pts_listed();
	check("pty/max is Linux's 4096", max0 == 4096);
	check("pty/nr readable", nr0 >= 0);

	int opened = 0;
	for (int i = 0; i < N; i++) {
		if (open_pair(&m[i], &s[i], &num[i]) != 0) { printf("FAIL open pair %d (errno %d)\n", i, errno); fails++; break; }
		opened++;
	}
	check("all 300 pairs open together", opened == N);
	check("pty/nr counts them", rd_long("/proc/sys/kernel/pty/nr") == nr0 + opened);
	int listed1 = pts_listed();
	if (listed1 != listed0 + opened) printf("listed %d, expected %d + %d\n", listed1, listed0, opened);
	check("/dev/pts lists them", listed1 == listed0 + opened);

	int moved = 0, hi = -1;
	for (int i = 0; i < opened; i++) {
		char c = (char)('a' + i % 26), got = 0;
		if (write(m[i], &c, 1) == 1 && read(s[i], &got, 1) == 1 && got == c &&
		    write(s[i], &c, 1) == 1 && read(m[i], &got, 1) == 1 && got == c) moved++;
		if (num[i] >= 256 && hi < 0) hi = i;
	}
	check("every pair carries a byte both ways", moved == opened);
	if (hi >= 0) {
		struct stat st;
		char path[32];
		snprintf(path, sizeof(path), "/dev/pts/%d", num[hi]);
		check("a pts past 255 stats", stat(path, &st) == 0);
		check("its device number is 136:N (new_encode_dev)",
		      major(st.st_rdev) == 136 && minor(st.st_rdev) == (unsigned)num[hi]);
		check("its owner and mode are a used slave's", (st.st_mode & 07777) == 0620);
	} else {
		check("a number past 255 was given", 0);
	}

	/* one node, one inode number: fstat on the open slave, stat by name and readdir
	 * agree, and ttyname() finds the terminal by comparing them (ssh's sessions) */
	{
		struct stat a, b;
		char want[32];
		snprintf(want, sizeof(want), "/dev/pts/%d", num[0]);
		check("fstat and stat give the slave one inode", fstat(s[0], &a) == 0 && stat(want, &b) == 0 &&
		      a.st_ino == b.st_ino && a.st_rdev == b.st_rdev);
		const char *tn = ttyname(s[0]);
		check("ttyname finds the slave", tn && strcmp(tn, want) == 0);
		DIR *d = opendir("/dev/pts");
		struct dirent *e;
		ino_t dino = 0;
		char nm[16];
		snprintf(nm, sizeof(nm), "%d", num[0]);
		while (d && (e = readdir(d))) if (!strcmp(e->d_name, nm)) dino = e->d_ino;
		if (d) closedir(d);
		check("readdir gives it the same inode", dino == a.st_ino);
	}

	/* the lowest free number comes back */
	int freed = num[5];
	close(s[5]); close(m[5]);
	int m2, s2, n2;
	check("a pair opens after one is closed", open_pair(&m2, &s2, &n2) == 0);
	check("it gets the lowest free number", n2 == freed);
	m[5] = m2; s[5] = s2; num[5] = n2;

	/* kernel.pty.max: the next open past it is ENOSPC, as Linux */
	long cur = rd_long("/proc/sys/kernel/pty/nr");
	check("pty/max can be lowered by root", wr_long("/proc/sys/kernel/pty/max", cur) == 0);
	/* open(2) itself: musl's posix_openpt turns ENOSPC into POSIX's EAGAIN */
	errno = 0;
	int x = open("/dev/ptmx", O_RDWR | O_NOCTTY);
	check("past pty/max: ENOSPC", x < 0 && errno == ENOSPC);
	if (x >= 0) close(x);
	check("pty/max above the build's limit is refused", wr_long("/proc/sys/kernel/pty/max", 1 << 21) != 0);
	check("pty/max restored", wr_long("/proc/sys/kernel/pty/max", max0) == 0 &&
	      rd_long("/proc/sys/kernel/pty/max") == max0);

	for (int i = 0; i < opened; i++) { close(s[i]); close(m[i]); }
	check("pty/nr back to where it was", rd_long("/proc/sys/kernel/pty/nr") == nr0);
	check("/dev/pts lists only the open ones again", pts_listed() == listed0);
	char path[32];
	snprintf(path, sizeof(path), "/dev/pts/%d", num[opened - 1]);
	struct stat st;
	errno = 0;
	check("a closed pair's node is gone", stat(path, &st) != 0 && errno == ENOENT);

	puts(fails ? "FAIL" : "OK");
	return 0;
}
