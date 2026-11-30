// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A raw socket needs CAP_NET_RAW over the network namespace it is made in, as
 * Linux: root of a new user namespace may make one in a network namespace of
 * its own, an unprivileged task in the machine's may not. Ranix asked the
 * machine-wide capability and refused the first (LTP sendmsg03 through
 * tst_setup_netns: EPERM). Run unprivileged, or as root: a child drops to
 * nobody first. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -1;
	close(fd);
	return r;
}

static int child(void)
{
	if (getuid() == 0 && (setgid(65534) || setuid(65534))) return 2;
	prctl(PR_SET_DUMPABLE, 1);   /* a dropped root is not dumpable: its /proc files stay root's */
	int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	if (s >= 0 || errno != EPERM) return 3;   /* unprivileged, the machine's namespace */
	uid_t uid = getuid();
	gid_t gid = getgid();
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET)) return 4;
	char m[64];
	snprintf(m, sizeof m, "0 %u 1", (unsigned)uid);
	if (put("/proc/self/uid_map", m)) return 5;
	put("/proc/self/setgroups", "deny");
	snprintf(m, sizeof m, "0 %u 1", (unsigned)gid);
	if (put("/proc/self/gid_map", m)) return 6;
	s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	if (s < 0) return 7;   /* root of its own namespaces */
	close(s);
	return 0;
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) _exit(child());
	int w;
	waitpid(p, &w, 0);
	int c = WIFEXITED(w) ? WEXITSTATUS(w) : 99;
	const char *why[] = { "", "", "drop to nobody", "raw socket allowed unprivileged", "unshare user+net",
	                      "uid_map", "", "gid_map", "raw socket refused to root of its own namespaces" };
	if (c) { printf("FAIL %s (step %d)\n", c < 9 ? why[c == 7 ? 8 : c] : "?", c); return 1; }
	puts("OK");
	return 0;
}
