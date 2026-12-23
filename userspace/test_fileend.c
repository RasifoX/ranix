// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The end of an open file whose last holder is a message (SCM_RIGHTS): what it had
 * goes with it, as when a descriptor is the last. A lease, a lock, its place among
 * the file's writers, an epoll's watch. The message goes unread with its sockets,
 * or is received by one who left no room for the file.
 * test_fileend [DIR]: files are made there (/tmp). Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails, received;
static char path[256];
#define BAD(...) do { printf("FAIL %s: ", received ? "received without room" : "unread"); printf(__VA_ARGS__); putchar('\n'); fails++; } while (0)

static int opened(int flags)
{
	int fd = open(path, flags | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) BAD("open %s: %s", path, strerror(errno));
	return fd;
}

/* fd goes into a message and is closed; then the message goes */
static void end_in_message(int fd)
{
	int s[2];
	char c = 'x';
	union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } u = { .h = { .cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS } };
	struct iovec v = { &c, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u };
	memcpy(CMSG_DATA(&u.h), &fd, sizeof fd);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) { BAD("socketpair: %s", strerror(errno)); return; }
	if (sendmsg(s[0], &m, 0) != 1) BAD("sendmsg: %s", strerror(errno));
	close(fd);
	if (received) {
		m = (struct msghdr){ .msg_iov = &v, .msg_iovlen = 1 };
		if (recvmsg(s[1], &m, 0) != 1 || !(m.msg_flags & MSG_CTRUNC)) BAD("recvmsg: %s, flags %#x", strerror(errno), (unsigned)m.msg_flags);
	}
	close(s[0]);
	close(s[1]);
}

static void lease(void)
{
	int fd = opened(O_RDONLY), w;
	if (fcntl(fd, F_SETLEASE, F_RDLCK)) BAD("F_SETLEASE: %s", strerror(errno));
	end_in_message(fd);
	if ((w = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0) BAD("a lease is still there: %s", strerror(errno));
	else close(w);
}

static void writer(void)
{
	end_in_message(opened(O_RDWR));
	int r = opened(O_RDONLY);
	if (fcntl(r, F_SETLEASE, F_RDLCK)) BAD("still counted as a writer: %s", strerror(errno));
	close(r);
}

static void lock(void)
{
	int fd = opened(O_RDWR);
	if (flock(fd, LOCK_EX)) BAD("flock: %s", strerror(errno));
	end_in_message(fd);
	fd = opened(O_RDWR);
	if (flock(fd, LOCK_EX | LOCK_NB)) BAD("still locked: %s", strerror(errno));
	close(fd);
}

static void watch(void)
{
	int ep = epoll_create1(EPOLL_CLOEXEC), fd = eventfd(1, EFD_CLOEXEC), n;
	struct epoll_event e = { .events = EPOLLIN, .data.u32 = 1 }, got[2];
	if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e)) BAD("EPOLL_CTL_ADD: %s", strerror(errno));
	end_in_message(fd);
	if ((n = epoll_wait(ep, got, 2, 0)) != 0) BAD("%d events of a file that is gone", n);
	fd = eventfd(1, EFD_CLOEXEC);          /* likely the same number, for another file */
	e.data.u32 = 2;
	if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e)) BAD("another file: %s", strerror(errno));
	if ((n = epoll_wait(ep, got, 2, 0)) != 1 || got[0].data.u32 != 2) BAD("another file: %d events", n);
	close(fd);
	close(ep);
}

int main(int argc, char **argv)
{
	static void (*const all[])(void) = { lease, writer, lock, watch };
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGIO, SIG_IGN);                /* a lease that is broken */
	for (received = 0; received < 2; received++)
		for (unsigned i = 0; i < sizeof all / sizeof *all; i++) {
			snprintf(path, sizeof path, "%s/fileend.%d.%d.%u", argc > 1 ? argv[1] : "/tmp", (int)getpid(), received, i);
			all[i]();
			unlink(path);
		}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
