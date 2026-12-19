/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SO_PEERGROUPS, SO_PEERPIDFD and SO_PASSPIDFD on AF_UNIX, as Linux does them
 * (sd-bus asks the first two of every connection):
 *  - SO_PEERGROUPS gives the peer's supplementary groups as they were at
 *    connect() or socketpair() (the client gets the listener's, taken at
 *    listen()). A buffer too short gets ERANGE and the size needed in optlen.
 *    No peer: ENODATA.
 *  - SO_PEERPIDFD gives a new close-on-exec pidfd of the peer process; ESRCH
 *    once that process is gone, ENODATA with no peer.
 *  - SO_PASSPIDFD makes recvmsg add an SCM_PIDFD message with a pidfd of the
 *    sender.
 *  - SO_PEERSEC is ENOPROTOOPT when no security module labels sockets. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <grp.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#ifndef SO_PEERSEC
#define SO_PEERSEC 31
#endif
#ifndef SO_PEERGROUPS
#define SO_PEERGROUPS 59
#endif
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD 76
#endif
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif
#ifndef SCM_PIDFD
#define SCM_PIDFD 0x04
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)

/* the groups a socket's peer has, sorted is not promised: compare as sets */
static int groups_are(int fd, const gid_t *want, int n)
{
	gid_t got[64];
	socklen_t len = sizeof(got);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERGROUPS, got, &len) != 0) return -errno;
	if (len != n * sizeof(gid_t)) return -1000 - (int)len;
	for (int i = 0; i < n; i++) {
		int found = 0;
		for (int j = 0; j < n; j++) if (got[j] == want[i]) found = 1;
		if (!found) return -2000 - (int)want[i];
	}
	return 0;
}

/* the "Pid:" line of a pidfd's fdinfo */
static int pidfd_pid(int pfd)
{
	char path[64], buf[512];
	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pfd);
	int f = open(path, O_RDONLY);
	if (f < 0) return -1;
	ssize_t n = read(f, buf, sizeof(buf) - 1);
	close(f);
	if (n <= 0) return -1;
	buf[n] = 0;
	char *p = strstr(buf, "Pid:");
	return p ? atoi(p + 4) : -1;
}

/* SO_PEERPIDFD and SO_PASSPIDFD came with Linux 6.5: an older host has
 * neither (ENOPROTOOPT), and those checks are skipped there only */
static int before_pidfd_opts(void)
{
	struct utsname un;
	int ma = 0, mi = 0;
	if (uname(&un) != 0 || sscanf(un.release, "%d.%d", &ma, &mi) != 2) return 0;
	return ma * 100 + mi < 605;
}

int main(void)
{
	gid_t a[3] = { 100, 200, 300 }, b[2] = { 5, 6 }, none[1] = { 0 };
	if (setgroups(3, a) != 0) { printf("OK (skip: setgroups needs root: %s)\n", strerror(errno)); return 0; }

	/* socketpair: both ends see the caller's groups at that moment */
	int sp[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) FAIL("socketpair: %s", strerror(errno));
	if (setgroups(2, b) != 0) FAIL("setgroups b: %s", strerror(errno));
	int r = groups_are(sp[0], a, 3);
	if (r) FAIL("socketpair SO_PEERGROUPS: %d (want 100 200 300)", r);
	printf("ok socketpair peer groups taken at creation\n");

	/* too short: ERANGE and the size needed; NULL with 0 asks the size too */
	gid_t one[1];
	socklen_t len = sizeof(one);
	errno = 0;
	if (getsockopt(sp[1], SOL_SOCKET, SO_PEERGROUPS, one, &len) != -1 || errno != ERANGE)
		FAIL("short buffer: errno %d, want ERANGE", errno);
	if (len != 3 * sizeof(gid_t)) FAIL("short buffer: optlen %u, want 12", (unsigned)len);
	len = 0;
	errno = 0;
	if (getsockopt(sp[1], SOL_SOCKET, SO_PEERGROUPS, NULL, &len) != -1 || errno != ERANGE || len != 12)
		FAIL("NULL buffer: errno %d optlen %u, want ERANGE 12", errno, (unsigned)len);
	printf("ok short buffer ERANGE with optlen 12\n");

	/* no groups at all: success with length 0 */
	if (setgroups(0, none) != 0) FAIL("setgroups 0: %s", strerror(errno));
	int sz[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sz) != 0) FAIL("socketpair dgram: %s", strerror(errno));
	len = sizeof(one);
	if (getsockopt(sz[0], SOL_SOCKET, SO_PEERGROUPS, one, &len) != 0 || len != 0)
		FAIL("no groups: %s optlen %u", strerror(errno), (unsigned)len);
	close(sz[0]); close(sz[1]);

	/* no peer: ENODATA for both */
	int u = socket(AF_UNIX, SOCK_STREAM, 0);
	len = sizeof(one);
	errno = 0;
	if (getsockopt(u, SOL_SOCKET, SO_PEERGROUPS, one, &len) != -1 || errno != ENODATA)
		FAIL("unconnected SO_PEERGROUPS: errno %d, want ENODATA", errno);
	int pv;
	len = sizeof(pv);
	errno = 0;
	int old_host = 0;
	if (getsockopt(u, SOL_SOCKET, SO_PEERPIDFD, &pv, &len) == -1 && errno == ENOPROTOOPT && before_pidfd_opts())
		old_host = 1;
	else if (errno != ENODATA)
		FAIL("unconnected SO_PEERPIDFD: errno %d, want ENODATA", errno);
	printf("ok unconnected ENODATA\n");

	/* listen with a, connect with b: the client sees a, the accepted end b */
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path + 1, sizeof(sa.sun_path) - 1, "test_peergroups.%d", (int)getpid());
	socklen_t salen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(sa.sun_path + 1));
	if (setgroups(3, a) != 0) FAIL("setgroups a: %s", strerror(errno));
	if (bind(u, (struct sockaddr *)&sa, salen) != 0 || listen(u, 4) != 0) FAIL("bind/listen: %s", strerror(errno));
	if (setgroups(2, b) != 0) FAIL("setgroups b: %s", strerror(errno));
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&sa, salen) != 0) FAIL("connect: %s", strerror(errno));
	int acc = accept(u, NULL, NULL);
	if (acc < 0) FAIL("accept: %s", strerror(errno));
	if ((r = groups_are(c, a, 3))) FAIL("client sees %d, want the listener's 100 200 300", r);
	if ((r = groups_are(acc, b, 2))) FAIL("server sees %d, want the client's 5 6", r);
	printf("ok connect: each end sees the other's groups\n");
	close(c); close(acc);
	int st = 0;
	if (old_host) {
		printf("ok (skip SO_PEERPIDFD and SO_PASSPIDFD: kernel before 6.5)\n");
		goto peersec;
	}

	/* SO_PEERPIDFD: a pidfd of the child that connected */
	int go[2];
	if (pipe(go) != 0) FAIL("pipe");
	pid_t kid = fork();
	if (kid < 0) FAIL("fork: %s", strerror(errno));
	if (kid == 0) {
		int k = socket(AF_UNIX, SOCK_STREAM, 0);
		if (connect(k, (struct sockaddr *)&sa, salen) != 0) _exit(2);
		char x;
		(void)read(go[0], &x, 1);   /* stay until told */
		_exit(0);
	}
	acc = accept(u, NULL, NULL);
	if (acc < 0) FAIL("accept child: %s", strerror(errno));
	int pfd = -1;
	len = sizeof(pfd);
	if (getsockopt(acc, SOL_SOCKET, SO_PEERPIDFD, &pfd, &len) != 0) FAIL("SO_PEERPIDFD: %s", strerror(errno));
	if (len != sizeof(int) || pfd < 0) FAIL("SO_PEERPIDFD: fd %d optlen %u", pfd, (unsigned)len);
	if (pidfd_pid(pfd) != kid) FAIL("pidfd names %d, want child %d", pidfd_pid(pfd), (int)kid);
	if (!(fcntl(pfd, F_GETFD) & FD_CLOEXEC)) FAIL("pidfd is not close-on-exec");
	if (syscall(SYS_pidfd_send_signal, pfd, SIGKILL, NULL, 0) != 0) FAIL("pidfd_send_signal: %s", strerror(errno));
	if (waitpid(kid, &st, 0) != kid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL)
		FAIL("child not killed through the pidfd (status %#x)", st);
	close(pfd);
	printf("ok SO_PEERPIDFD names the peer\n");
	len = sizeof(pfd);
	errno = 0;
	if (getsockopt(acc, SOL_SOCKET, SO_PEERPIDFD, &pfd, &len) != -1 || errno != ESRCH)
		FAIL("peer reaped: SO_PEERPIDFD errno %d, want ESRCH", errno);
	printf("ok SO_PEERPIDFD of a reaped peer: ESRCH\n");
	close(acc);

	/* SO_PASSPIDFD: settable, read back, and recvmsg gives SCM_PIDFD */
	int one_i = 1, got = 0;
	if (setsockopt(sp[0], SOL_SOCKET, SO_PASSPIDFD, &one_i, sizeof(one_i)) != 0)
		FAIL("set SO_PASSPIDFD: %s", strerror(errno));
	len = sizeof(got);
	if (getsockopt(sp[0], SOL_SOCKET, SO_PASSPIDFD, &got, &len) != 0 || got != 1)
		FAIL("get SO_PASSPIDFD: %s value %d", strerror(errno), got);
	kid = fork();
	if (kid == 0) {
		(void)write(sp[1], "x", 1);
		char x;
		(void)read(go[0], &x, 1);
		_exit(0);
	}
	char data;
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int)) * 4]; } cbuf;
	struct iovec iov = { &data, 1 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf.b, .msg_controllen = sizeof(cbuf.b) };
	if (recvmsg(sp[0], &m, 0) != 1) FAIL("recvmsg: %s", strerror(errno));
	int spfd = -1;
	for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_PIDFD) memcpy(&spfd, CMSG_DATA(h), sizeof(int));
	if (spfd < 0) FAIL("no SCM_PIDFD (value %d)", spfd);
	if (pidfd_pid(spfd) != kid) FAIL("SCM_PIDFD names %d, want sender %d", pidfd_pid(spfd), (int)kid);
	close(spfd);
	(void)write(go[1], "gg", 2);
	waitpid(kid, &st, 0);
	printf("ok SO_PASSPIDFD gives SCM_PIDFD of the sender\n");

peersec:
	/* SO_PEERSEC: no security module, no label (a module may give one) */
	char lab[256];
	len = sizeof(lab);
	errno = 0;
	if (getsockopt(sp[0], SOL_SOCKET, SO_PEERSEC, lab, &len) != 0 && errno != ENOPROTOOPT)
		FAIL("SO_PEERSEC: errno %d, want ENOPROTOOPT", errno);

	close(sp[0]); close(sp[1]); close(u);
	printf("OK\n");
	return 0;
}
