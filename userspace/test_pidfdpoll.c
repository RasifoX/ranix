/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A pidfd polls readable when, and only when, its process has exited, as on
 * Linux. Python's asyncio watches a child through one and then calls a
 * blocking waitpid: Ranix's pidfd had no poll and so was always readable, and
 * asyncio stopped reading the child's output to wait for it; a child with more
 * than a pipe's worth to say then never finished (LTP's kirk hung five hours on
 * copy_file_range01). Here: not readable while the child lives; readable once
 * it exits; and the asyncio pattern, poll on the child's output pipe and its
 * pidfd together, reads all of 256 KB. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	pid_t c = fork();
	if (c == 0) { usleep(300000); _exit(0); }
	int pfd = (int)syscall(SYS_pidfd_open, c, 0);
	if (pfd < 0) { printf("FAIL pidfd_open: %s\n", strerror(errno)); return 1; }
	struct pollfd p = { pfd, POLLIN, 0 };
	CHECK(poll(&p, 1, 0) == 0, "pidfd readable while the child lives (revents 0x%x)", p.revents);
	CHECK(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN), "pidfd not readable within 3 s of the child's exit");
	waitpid(c, NULL, 0);
	close(pfd);

	/* the asyncio way: read the child's output until EOF, watching its pidfd too */
	int fd[2];
	pipe(fd);
	c = fork();
	if (c == 0) {
		close(fd[0]);
		static char buf[4096];
		memset(buf, 'x', sizeof buf);
		for (int i = 0; i < 64; i++) if (write(fd[1], buf, sizeof buf) != sizeof buf) _exit(1);
		_exit(0);
	}
	close(fd[1]);
	pfd = (int)syscall(SYS_pidfd_open, c, 0);
	long got = 0;
	int pid_seen = 0;
	time_t start = time(NULL);
	for (;;) {
		struct pollfd q[2] = { { fd[0], POLLIN, 0 }, { pfd, POLLIN, 0 } };
		if (poll(q, 2, 1000) < 0) break;
		if (q[1].revents & POLLIN) pid_seen = 1;
		if (q[0].revents & (POLLIN | POLLHUP)) {
			char b[8192];
			ssize_t n = read(fd[0], b, sizeof b);
			if (n <= 0) break;
			got += n;
		}
		if (pid_seen && !(q[0].revents & POLLIN)) break;   /* asyncio would now waitpid */
		if (time(NULL) - start > 10) break;
	}
	CHECK(got == 64 * 4096, "read %ld of %d bytes before the pidfd said exited", got, 64 * 4096);
	int st = 0;
	CHECK(waitpid(c, &st, WNOHANG) == c || waitpid(c, &st, 0) == c, "child not reaped");
	if (!fails) printf("OK\n");
	return fails != 0;
}
