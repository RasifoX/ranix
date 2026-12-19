/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SCM_CREDENTIALS on a netlink socket, as the receiver's user namespace sees
 * the sender. On Linux netlink gives the same credentials as a unix socket
 * when SO_PASSCRED is set, and turns the sender's uid and gid into the
 * receiver's user namespace at recvmsg: an id with no mapping there reads as
 * the overflow id 65534. The kernel's own messages come from uid and gid 0,
 * so a process in a new user namespace that maps nothing sees 65534 for
 * them, and once it maps 0 outside to 0 inside it sees 0. Run as root. Prints
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* a link dump's first answer from the kernel and its credentials; pid -2:
 * no SCM_CREDENTIALS came */
static struct ucred kernel_cred(void)
{
	struct ucred u = { -2, 0, 0 };
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	int one = 1;
	if (s < 0) { printf("FAIL netlink socket: %s\n", strerror(errno)); fails++; return u; }
	setsockopt(s, SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
	struct { struct nlmsghdr h; struct rtgenmsg g; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = sizeof req;
	req.h.nlmsg_type = RTM_GETLINK;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.h.nlmsg_seq = 1;
	req.g.rtgen_family = AF_UNSPEC;
	struct sockaddr_nl k = { .nl_family = AF_NETLINK };
	if (sendto(s, &req, sizeof req, 0, (struct sockaddr *)&k, sizeof k) < 0) {
		printf("FAIL send: %s\n", strerror(errno));
		fails++;
		close(s);
		return u;
	}
	static char buf[32768];
	char ctl[CMSG_SPACE(sizeof(struct ucred))];
	struct iovec v = { buf, sizeof buf };
	struct msghdr m = { 0 };
	m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = ctl; m.msg_controllen = sizeof ctl;
	if (recvmsg(s, &m, 0) > 0)
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS)
				memcpy(&u, CMSG_DATA(c), sizeof u);
	close(s);
	return u;
}

static int write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -1;
	int ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	close(fd);
	return ok ? 0 : -1;
}

int main(void)
{
	struct ucred u = kernel_cred();
	CHECK(u.pid == 0 && u.uid == 0 && u.gid == 0, "kernel message in the first namespace: pid %d uid %u gid %u, want 0 0 0",
	      (int)u.pid, u.uid, u.gid);
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare(CLONE_NEWUSER): %s\n", strerror(errno)); _exit(1); }
		u = kernel_cred();
		CHECK(u.pid == 0 && u.uid == 65534 && u.gid == 65534,
		      "kernel message, nothing mapped: pid %d uid %u gid %u, want 0 65534 65534", (int)u.pid, u.uid, u.gid);
		if (write_file("/proc/self/uid_map", "0 0 1\n") || write_file("/proc/self/setgroups", "deny\n") ||
		    write_file("/proc/self/gid_map", "0 0 1\n")) {
			printf("FAIL writing the maps: %s\n", strerror(errno));
			_exit(1);
		}
		u = kernel_cred();
		CHECK(u.pid == 0 && u.uid == 0 && u.gid == 0, "kernel message, 0 mapped: pid %d uid %u gid %u, want 0 0 0",
		      (int)u.pid, u.uid, u.gid);
		_exit(fails != 0);
	}
	int st = 0;
	CHECK(c > 0 && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0, "user namespace child");
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
