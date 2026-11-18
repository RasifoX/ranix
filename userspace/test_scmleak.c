/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file passed over an AF_UNIX socket (SCM_RIGHTS) and never received must be
 * closed when the message goes. test_fuzz handed its own log file, grown to
 * gigabytes on the ram root, to a socket nobody read: when the socket closed the
 * file stayed open with no fd anywhere, and deleting it gave nothing back.
 *
 * Each case passes a fresh 32 MB file, closes and unlinks it, then lets the
 * message go a different way. The memory must come back.
 *   unread:   both ends close with the message still queued
 *   read:     read() takes the bytes; the files ride along and are dropped
 *   self:     a socket sent through itself, then closed (Linux unix_gc)
 *   chain:    sockets nested inside each other many levels deep, then closed
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define FILE_MB 32

static int failed;

static long memfree_kb(void)
{
	char b[4096];
	int fd = open("/proc/meminfo", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = '\0';
	char *p = strstr(b, "MemFree:");
	return p ? strtol(p + 8, NULL, 10) : -1;
}

static int send_fd(int sock, int fd)
{
	char byte = 'x';
	struct iovec iov = { &byte, 1 };
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
	memset(&u, 0, sizeof(u));
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof(u.b) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return sendmsg(sock, &m, 0) == 1 ? 0 : -1;
}

/* a 32 MB file on the ram root, open, already unlinked: only the fd keeps it */
static int big_file(void)
{
	char path[] = "/tmp/scmleak-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) return -1;
	unlink(path);
	static char chunk[1 << 16];
	memset(chunk, 'a', sizeof(chunk));
	for (int i = 0; i < FILE_MB * 16; i++)
		if (write(fd, chunk, sizeof(chunk)) != (ssize_t)sizeof(chunk)) { close(fd); return -1; }
	return fd;
}

static void settle(void) { usleep(200000); }

static void expect_back(const char *name, long before)
{
	settle();
	long after = memfree_kb();
	long lost = before - after;
	if (lost > FILE_MB * 1024 / 2) {
		printf("FAIL: %s: %ld kB still gone after the socket closed\n", name, lost);
		failed = 1;
	} else {
		printf("PASS: %s\n", name);
	}
}

static void case_unread(void)
{
	long before = memfree_kb();
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { printf("FAIL: socketpair: %s\n", strerror(errno)); failed = 1; return; }
	int fd = big_file();
	if (fd < 0 || send_fd(sv[0], fd)) { printf("FAIL: unread: setup: %s\n", strerror(errno)); failed = 1; return; }
	close(fd);
	close(sv[0]);
	close(sv[1]);
	expect_back("unread", before);
}

static void case_read(void)
{
	long before = memfree_kb();
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { printf("FAIL: socketpair: %s\n", strerror(errno)); failed = 1; return; }
	int fd = big_file();
	if (fd < 0 || send_fd(sv[0], fd)) { printf("FAIL: read: setup: %s\n", strerror(errno)); failed = 1; return; }
	close(fd);
	char b;
	if (read(sv[1], &b, 1) != 1) { printf("FAIL: read: %s\n", strerror(errno)); failed = 1; }
	close(sv[0]);
	close(sv[1]);
	expect_back("read", before);
}

static void case_self(void)
{
	long before = memfree_kb();
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { printf("FAIL: socketpair: %s\n", strerror(errno)); failed = 1; return; }
	int fd = big_file();
	/* the file waits in sv[1]'s queue, and sv[1] itself waits in its own queue */
	if (fd < 0 || send_fd(sv[0], fd) || send_fd(sv[0], sv[1])) {
		printf("FAIL: self: setup: %s\n", strerror(errno));
		failed = 1;
		return;
	}
	close(fd);
	/* the collector runs when a socket is released, as Linux's does: the end
	 * whose last reference goes last sets it off */
	close(sv[1]);
	close(sv[0]);
	expect_back("self", before);
}

/* each pair's receiving end goes into the next pair's queue: closing the last
 * releases them all, one inside the other, and must not run the kernel out of
 * stack doing it */
static void case_chain(void)
{
	enum { DEPTH = 2000 };
	long before = memfree_kb();
	int fd = big_file();
	int prev = -1;
	for (int i = 0; i < DEPTH; i++) {
		int sv[2];
		if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { printf("FAIL: chain: socketpair %d: %s\n", i, strerror(errno)); failed = 1; return; }
		int r = send_fd(sv[0], i == 0 ? fd : prev);
		if (r && errno == ETOOMANYREFS) {   /* a nesting limit, as Linux has: fine, stop here */
			close(sv[0]); close(sv[1]);
			break;
		}
		if (r) { printf("FAIL: chain: send %d: %s\n", i, strerror(errno)); failed = 1; return; }
		if (i == 0) close(fd); else close(prev);
		close(sv[0]);
		prev = sv[1];
	}
	if (prev >= 0) close(prev);
	expect_back("chain", before);
}

int main(void)
{
	case_unread();
	case_read();
	case_self();
	case_chain();
	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
