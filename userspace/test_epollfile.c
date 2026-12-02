// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* epoll watches open files, as Linux: a watch is a (file, fd) pair, so a
 * closed fd's number reused by another file is not watched (Ranix re-read the
 * number on every scan and reported the new file), a dup keeps the watch alive
 * after the watched fd is closed, the file's last close drops it, and DEL or
 * MOD on a reused number is ENOENT. An epoll takes more than 64 watches (the
 * old table's ENOSPC). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int wait0(int e, uint32_t *data)
{
	struct epoll_event out;
	int n = epoll_wait(e, &out, 1, 50);
	if (n == 1 && data) *data = out.data.u32;
	return n;
}

int main(void)
{
	struct rlimit rl = { 1024, 1024 };
	setrlimit(RLIMIT_NOFILE, &rl);
	/* many watches */
	int e = epoll_create1(0), p[2], added = 0;
	for (int i = 0; i < 300; i++) {
		if (pipe(p)) break;
		struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (uint32_t)i };
		if (epoll_ctl(e, EPOLL_CTL_ADD, p[0], &ev)) FAIL("watch %d: errno %d", i, errno);
		added++;
		if (i == 299 && write(p[1], "x", 1) != 1) FAIL("write");
	}
	uint32_t d = 0;
	if (added != 300 || wait0(e, &d) != 1 || d != 299) FAIL("300 watches: the last one not reported (%u)", d);
	close(e);

	/* a closed fd's number reused by another pipe */
	int a[2], b[2];
	e = epoll_create1(0);
	if (pipe(a)) FAIL("pipe");
	struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 1 };
	if (epoll_ctl(e, EPOLL_CTL_ADD, a[0], &ev)) FAIL("add");
	int num = a[0];
	close(a[0]);
	close(a[1]);
	if (pipe(b)) FAIL("pipe");
	if (b[0] != num && (dup2(b[0], num) < 0 || close(b[0]))) FAIL("dup2");
	if (write(b[1], "x", 1) != 1) FAIL("write");
	if (wait0(e, NULL) != 0) FAIL("a reused fd number is watched in the closed one's place");
	errno = 0;
	if (epoll_ctl(e, EPOLL_CTL_DEL, num, NULL) != -1 || errno != ENOENT) FAIL("DEL on a reused number: errno %d, want ENOENT", errno);
	ev.data.u32 = 2;
	if (epoll_ctl(e, EPOLL_CTL_ADD, num, &ev)) FAIL("adding the new file at that number: errno %d", errno);
	if (wait0(e, &d) != 1 || d != 2) FAIL("the new file's watch does not report");
	close(e);

	/* a dup keeps the watch: closing the watched fd alone does not drop it */
	int c[2];
	e = epoll_create1(0);
	if (pipe(c)) FAIL("pipe");
	ev.data.u32 = 3;
	if (epoll_ctl(e, EPOLL_CTL_ADD, c[0], &ev)) FAIL("add");
	int keep = dup(c[0]);
	close(c[0]);
	if (write(c[1], "y", 1) != 1) FAIL("write");
	if (wait0(e, &d) != 1 || d != 3) FAIL("the watch went with the fd while a dup keeps the file");
	close(keep);   /* the last reference: the watch goes */
	if (wait0(e, NULL) != 0) FAIL("the watch outlived its file");
	close(c[1]);
	close(e);
	puts("OK");
	return 0;
}
