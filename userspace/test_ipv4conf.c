/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/sys/net/ipv4/conf, per network namespace, as Linux's devinet sysctls
 * (LTP clone09 opened conf/lo/tag and there was no conf/). all, default and lo
 * are listed; all/forwarding is net.ipv4.ip_forward; a child in a new namespace
 * reads its own lo/tag, started from that namespace's default (inherited from the
 * first namespace), and what it writes stays there; a user without CAP_NET_ADMIN
 * cannot write (EACCES at open, as Linux). Restores what it changed. Run as root. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/wait.h>

#define C "/proc/sys/net/ipv4/conf/"

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static long rd(const char *p)
{
	char b[32] = {0};
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -99999;
	int n = (int)read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? strtol(b, NULL, 10) : -99999;
}

static int wr(const char *p, long v)
{
	char b[32];
	int n = snprintf(b, sizeof(b), "%ld\n", v);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	int r = (int)write(fd, b, (size_t)n);
	close(fd);
	return r == n ? 0 : -1;
}

/* in a new network namespace: report lo/tag and default/tag, then write lo/tag */
static int child_newnet(long *lo, long *def, long write_lo)
{
	int pfd[2];
	if (pipe(pfd)) return -1;
	pid_t c = fork();
	if (c == 0) {
		long v[2] = { -1, -1 };
		if (unshare(CLONE_NEWNET) == 0) {
			v[0] = rd(C "lo/tag");
			v[1] = rd(C "default/tag");
			if (write_lo >= 0) wr(C "lo/tag", write_lo);
		}
		if (write(pfd[1], v, sizeof(v)) != sizeof(v)) _exit(1);
		_exit(0);
	}
	long v[2] = { -1, -1 };
	close(pfd[1]);
	if (read(pfd[0], v, sizeof(v)) != sizeof(v)) v[0] = v[1] = -1;
	close(pfd[0]);
	waitpid(c, NULL, 0);
	*lo = v[0]; *def = v[1];
	return 0;
}

int main(void)
{
	long lo0 = rd(C "lo/tag"), def0 = rd(C "default/tag"), all0 = rd(C "all/tag");
	check("lo/tag reads", lo0 != -99999);
	check("default/tag reads", def0 != -99999);
	check("all/tag reads", all0 != -99999);
	check("all/forwarding is ip_forward",
	      rd(C "all/forwarding") == rd("/proc/sys/net/ipv4/ip_forward"));

	int seen = 0;
	DIR *d = opendir(C);
	struct dirent *e;
	while (d && (e = readdir(d)))
		if (!strcmp(e->d_name, "all") || !strcmp(e->d_name, "default") || !strcmp(e->d_name, "lo")) seen++;
	if (d) closedir(d);
	check("conf lists all, default and lo", seen == 3);

	/* the parent's lo/tag does not reach a new namespace */
	check("lo/tag can be written", wr(C "lo/tag", lo0 + 7) == 0 && rd(C "lo/tag") == lo0 + 7);
	long clo, cdef;
	child_newnet(&clo, &cdef, 1234);
	check("a new namespace has its own lo/tag", clo != lo0 + 7);
	check("its lo/tag starts at its default", clo == cdef && cdef == def0);
	check("what it wrote stayed there", rd(C "lo/tag") == lo0 + 7);

	/* the default is inherited by a new namespace and given to its lo */
	check("default/tag can be written", wr(C "default/tag", def0 + 5) == 0);
	child_newnet(&clo, &cdef, -1);
	check("a new namespace inherits default/tag", cdef == def0 + 5 && clo == def0 + 5);

	/* without CAP_NET_ADMIN */
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		errno = 0;
		/* EACCES at open (the file is 0644 root's, as Linux's), or EPERM at write */
		_exit(wr(C "lo/tag", 99) != 0 && (errno == EACCES || errno == EPERM) ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	check("a user cannot write it (EACCES/EPERM)", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("its value is unchanged", rd(C "lo/tag") == lo0 + 7);

	wr(C "lo/tag", lo0);
	wr(C "default/tag", def0);
	check("restored", rd(C "lo/tag") == lo0 && rd(C "default/tag") == def0);
	puts(fails ? "FAIL" : "OK");
	return 0;
}
