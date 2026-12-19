/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SCM_CREDENTIALS and SO_PEERCRED as the receiver sees the sender. On Linux
 * the kernel keeps the sender's pid and ids and turns them into the
 * receiver's numbers at recvmsg: the pid in the receiver's pid namespace, 0
 * when the sender is not visible from there (an outer process seen from a
 * new pid namespace), and uid and gid in the receiver's user namespace, the
 * overflow id 65534 when they have no mapping there. A container's init
 * reading credentials from the host then gets 0, not a host pid that means
 * some other process inside. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* one message's credentials, or pid -2 when none came */
static struct ucred recv_cred(int s)
{
	struct ucred u = { -2, 0, 0 };
	char buf[8], ctl[CMSG_SPACE(sizeof(struct ucred))];
	struct iovec v = { buf, sizeof buf };
	struct msghdr m = { 0 };
	m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = ctl; m.msg_controllen = sizeof ctl;
	if (recvmsg(s, &m, 0) <= 0) return u;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS)
			memcpy(&u, CMSG_DATA(c), sizeof u);
	return u;
}

static struct ucred peer_cred(int s)
{
	struct ucred u = { -2, 0, 0 };
	socklen_t l = sizeof u;
	getsockopt(s, SOL_SOCKET, SO_PEERCRED, &u, &l);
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

/* exit status of a child: 0 when its checks passed */
static int reap(pid_t c)
{
	int st = 0;
	if (waitpid(c, &st, 0) != c) return 1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static int pair(int sv[2])
{
	int one = 1;
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return -1;
	setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
	setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
	return 0;
}

/* The receiver is the init of a new pid namespace: the parent is outside it,
 * so its pid reads 0; what the init sends reaches the parent with the init's
 * pid as the parent knows it. */
static void pid_namespace(void)
{
	int sv[2];
	if (pair(sv)) { printf("FAIL socketpair\n"); fails++; return; }
	if (unshare(CLONE_NEWPID)) { printf("FAIL unshare(CLONE_NEWPID)\n"); fails++; return; }
	pid_t c = fork();
	if (c == 0) {
		int bad = 0;
		struct ucred u = recv_cred(sv[1]);
		if (u.pid != 0) { printf("FAIL init of a new pid ns sees the outer sender as pid %d, want 0\n", (int)u.pid); bad = 1; }
		if (u.uid != getuid() || u.gid != getgid()) { printf("FAIL ids %u/%u, want %u/%u\n", u.uid, u.gid, getuid(), getgid()); bad = 1; }
		u = peer_cred(sv[1]);
		if (u.pid != 0) { printf("FAIL SO_PEERCRED from a new pid ns: pid %d, want 0\n", (int)u.pid); bad = 1; }
		if (getpid() != 1) { printf("FAIL child is pid %d in its namespace, want 1\n", (int)getpid()); bad = 1; }
		send(sv[1], "i", 1, 0);
		_exit(bad);
	}
	if (c < 0) { printf("FAIL fork\n"); fails++; return; }
	send(sv[0], "p", 1, 0);
	struct ucred u = recv_cred(sv[0]);
	CHECK(u.pid == c, "parent sees its child (init of a new pid ns) as pid %d, want %d", (int)u.pid, (int)c);
	CHECK(reap(c) == 0, "pid namespace child");
	close(sv[0]);
	close(sv[1]);
}

/* The receiver moves into a new user namespace. Before it maps anything the
 * sender's ids read 65534; once it maps its own uid to 100 and gid to 200 the
 * sender's (the same) ids read 100 and 200. Its pid namespace is unchanged, so
 * the pid is the sender's own. */
static void user_namespace(void)
{
	int sv[2];
	if (pair(sv)) { printf("FAIL socketpair\n"); fails++; return; }
	uid_t uid = getuid();
	gid_t gid = getgid();
	pid_t me = getpid();
	int go[2];
	if (pipe(go)) { printf("FAIL pipe\n"); fails++; return; }
	pid_t c = fork();
	if (c == 0) {
		int bad = 0;
		char b;
		close(go[1]);
		if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare(CLONE_NEWUSER)\n"); _exit(1); }
		if (read(go[0], &b, 1) != 1) _exit(1);
		struct ucred u = recv_cred(sv[1]);
		if (u.pid != me || u.uid != 65534 || u.gid != 65534) {
			printf("FAIL unmapped sender reads pid %d uid %u gid %u, want %d 65534 65534\n",
			       (int)u.pid, u.uid, u.gid, (int)me);
			bad = 1;
		}
		u = peer_cred(sv[1]);
		if (u.uid != 65534 || u.gid != 65534) { printf("FAIL SO_PEERCRED unmapped: %u/%u\n", u.uid, u.gid); bad = 1; }
		char map[64];
		snprintf(map, sizeof map, "100 %u 1\n", (unsigned)uid);
		if (write_file("/proc/self/uid_map", map)) { printf("FAIL uid_map\n"); _exit(1); }
		if (write_file("/proc/self/setgroups", "deny\n")) { printf("FAIL setgroups\n"); _exit(1); }
		snprintf(map, sizeof map, "200 %u 1\n", (unsigned)gid);
		if (write_file("/proc/self/gid_map", map)) { printf("FAIL gid_map\n"); _exit(1); }
		if (read(go[0], &b, 1) != 1) _exit(1);
		u = recv_cred(sv[1]);
		if (u.pid != me || u.uid != 100 || u.gid != 200) {
			printf("FAIL mapped sender reads pid %d uid %u gid %u, want %d 100 200\n",
			       (int)u.pid, u.uid, u.gid, (int)me);
			bad = 1;
		}
		u = peer_cred(sv[1]);
		if (u.uid != 100 || u.gid != 200) { printf("FAIL SO_PEERCRED mapped: %u/%u\n", u.uid, u.gid); bad = 1; }
		_exit(bad);
	}
	if (c < 0) { printf("FAIL fork\n"); fails++; return; }
	close(go[0]);
	send(sv[0], "a", 1, 0);
	usleep(100000);                 /* the child is in its namespace before it reads */
	if (write(go[1], "1", 1) != 1) fails++;
	send(sv[0], "b", 1, 0);
	if (write(go[1], "2", 1) != 1) fails++;
	CHECK(reap(c) == 0, "user namespace child");
	close(go[1]);
	close(sv[0]);
	close(sv[1]);
}

int main(void)
{
	pid_t c = fork();               /* the unshared pid namespace stays in a child */
	if (c == 0) { pid_namespace(); _exit(fails != 0); }
	CHECK(c > 0 && reap(c) == 0, "pid namespace part");
	user_namespace();
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
