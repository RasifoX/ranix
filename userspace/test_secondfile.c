/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A second file on what has no name: a message queue's descriptor or a pipe's end
 * opened again through /proc/self/fd/N, taken as a place (O_PATH, open_tree) or only
 * asked about (statfs). Whichever of the files closes first, the others go on, and
 * what they stand on is still the same thing. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#define ROUNDS 60

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; if (fails < 20) { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fflush(stdout); } } } while (0)

static const char *link_of(int fd)
{
	static char p[40];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	return p;
}

/* take up what has just been freed */
static void churn(void)
{
	int fd[24];
	for (int i = 0; i < 24; i++) fd[i] = i & 1 ? eventfd(i, 0) : socket(AF_UNIX, SOCK_DGRAM, 0);
	for (int i = 0; i < 24; i++) if (fd[i] >= 0) close(fd[i]);
}

static mqd_t queue(const char *name, long maxmsg)
{
	struct mq_attr a = { .mq_maxmsg = maxmsg, .mq_msgsize = 16 };
	return mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, &a);
}

static int says(mqd_t q, const char *w)
{
	char b[16] = "";
	ssize_t n = mq_receive(q, b, sizeof b, NULL);
	return n == (ssize_t)strlen(w) && !memcmp(b, w, (size_t)n);
}

/* how: 0 a second open, 1 a place, 2 only a question */
static int second(int fd, int how)
{
	struct statfs s;
	if (how == 0) return open(link_of(fd), O_RDWR | O_NONBLOCK);
	if (how == 1) return open(link_of(fd), O_PATH);
	return statfs(link_of(fd), &s) ? -1 : dup(0);
}

static void queues(int round)
{
	static const char *const what[] = { "open", "O_PATH", "statfs" };
	char name[40], other[40];
	snprintf(name, sizeof name, "/ownfile%d", (int)getpid());
	snprintf(other, sizeof other, "/ownfile%d.b", (int)getpid());
	for (int how = 0; how < 3; how++) {
		mqd_t q = queue(name, 3);
		CHECK(q >= 0, "mq_open");
		if (q < 0) return;
		struct stat a, b;
		CHECK(!fstat(q, &a) && a.st_uid == geteuid() && a.st_gid == getegid(), "fstat of a queue: owner %d:%d", a.st_uid, a.st_gid);
		int f = second(q, how);
		CHECK(f >= 0, "%s of a queue's descriptor", what[how]);
		if (f >= 0 && how < 2) CHECK(!fstat(f, &b) && b.st_ino == a.st_ino && b.st_mode == a.st_mode, "%s: another file", what[how]);
		/* the second goes first */
		CHECK(!close(f), "close");
		churn();
		CHECK(!mq_send(q, "one", 3, 0) && says(q, "one"), "%s closed: the queue's own descriptor, round %d", what[how], round);
		/* the first goes first */
		CHECK(!mq_send(q, "two", 3, 0), "mq_send");
		f = second(q, how);
		mq_unlink(name);
		CHECK(!mq_close(q), "mq_close");
		churn();
		mqd_t n = queue(other, 5);   /* gets the room of a queue that is gone */
		CHECK(n >= 0, "another queue");
		if (how < 2) {
			struct mq_attr at = { 0 };
			mqd_t g = how == 0 ? f : open(link_of(f), O_RDWR | O_NONBLOCK);
			CHECK(g >= 0, "a queue opened again from its place");
			CHECK(!mq_getattr(g, &at) && at.mq_maxmsg == 3 && at.mq_curmsgs == 1, "%s: maxmsg %ld, %ld messages of a queue of 3 with 1", what[how], at.mq_maxmsg, at.mq_curmsgs);
			CHECK(says(g, "two"), "%s: the message left in the queue, round %d", what[how], round);
			if (how) close(g);
		}
		close(f);
		mq_unlink(other);
		if (n >= 0) mq_close(n);
	}
}

static void pipes(int round)
{
	static const char *const what[] = { "O_PATH", "open_tree", "open to read", "open to write", "statfs" };
	for (int how = 0; how < 5; how++) for (int order = 0; order < 3; order++) {
		int p[2];
		char c = 0;
		struct stat a, b;
		struct statfs s;
		if (pipe(p)) { CHECK(0, "pipe"); return; }
		CHECK(!fstat(p[0], &a) && S_ISFIFO(a.st_mode), "fstat of a pipe");
		int f = how == 0 ? open(link_of(p[order & 1]), O_PATH)
		      : how == 1 ? (int)syscall(SYS_open_tree, AT_FDCWD, link_of(p[order & 1]), 0)
		      : how == 2 ? open(link_of(p[0]), O_RDONLY | O_NONBLOCK)
		      : how == 3 ? open(link_of(p[1]), O_WRONLY | O_NONBLOCK)
		      : statfs(link_of(p[0]), &s) ? -1 : dup(0);
		CHECK(f >= 0, "%s of a pipe", what[how]);
		CHECK(write(p[1], "a", 1) == 1, "%s: write", what[how]);
		if (order == 0) {   /* the second file goes first */
			close(f);
			churn();
			CHECK(read(p[0], &c, 1) == 1 && c == 'a', "%s closed: read", what[how]);
			CHECK(write(p[1], "b", 1) == 1 && read(p[0], &c, 1) == 1 && c == 'b', "%s closed: the pipe, round %d", what[how], round);
			close(p[0]);
			close(p[1]);
			continue;
		}
		/* the ends go first, in both orders */
		close(p[order == 1]);
		close(p[order != 1]);
		churn();
		if (how < 4 && f >= 0)
			CHECK(!fstat(f, &b) && b.st_ino == a.st_ino && b.st_mode == a.st_mode, "%s: a pipe whose ends are gone, mode %o, round %d", what[how], b.st_mode, round);
		if (how == 2) CHECK(read(f, &c, 1) == 1 && c == 'a' && read(f, &c, 1) == 0, "%s: what was left in the pipe", what[how]);
		if (how == 3) CHECK(write(f, "c", 1) == -1 && errno == EPIPE, "%s: a pipe with no reader", what[how]);
		close(f);
	}
}

/* what no open can come to: the number's link answers stat (and is a place, on Linux) */
static void others(void)
{
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	int fd[] = { eventfd(7, 0), epoll_create1(0), timerfd_create(CLOCK_MONOTONIC, 0), signalfd(-1, &m, 0),
	             inotify_init1(0), socket(AF_INET, SOCK_DGRAM, 0), (int)syscall(434 /* pidfd_open */, getpid(), 0) };
	for (unsigned i = 0; i < sizeof fd / sizeof *fd; i++) {
		struct stat a, b;
		struct statfs s;
		CHECK(fd[i] >= 0, "file %u", i);
		if (fd[i] < 0) continue;
		int g = open(link_of(fd[i]), O_RDONLY | O_NONBLOCK);
		CHECK(g < 0 && (errno == ENXIO || (errno == EACCES && geteuid())), "open of file %u gave %d", i, g);
		if (g >= 0) close(g);
		g = open(link_of(fd[i]), O_PATH);
		if (g >= 0) close(g);
		CHECK(!statfs(link_of(fd[i]), &s), "statfs of file %u", i);
		churn();
		CHECK(!fstat(fd[i], &a) && !stat(link_of(fd[i]), &b) && a.st_mode == b.st_mode, "file %u after them", i);
		CHECK(!close(fd[i]), "close of file %u", i);
	}
	uint64_t v = 0;
	int e = eventfd(7, 0), g = open(link_of(e), O_PATH);
	if (g >= 0) close(g);
	churn();
	CHECK(read(e, &v, 8) == 8 && v == 7, "an eventfd's count");
	close(e);
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	for (int r = 0; r < ROUNDS && fails < 20; r++) {
		queues(r);
		pipes(r);
		others();
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
