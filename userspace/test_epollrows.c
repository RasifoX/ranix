/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Epolls that watch epolls: five in a row, no circle, and only so many rows above one
 * file, as every event of it goes up all of them. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <unistd.h>

static int bad;

static int add(int ep, int fd)
{
	struct epoll_event e = { .events = EPOLLIN };
	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) ? errno : 0;
}

static void want(const char *what, int got, int is)
{
	if (got == is) return;
	printf("FAIL %s: %s, not %s\n", what, got ? strerror(got) : "taken", is ? strerror(is) : "taken");
	bad = 1;
}

int main(void)
{
	static const int most[] = { 0, 500, 100, 50, 10 };
	struct rlimit r = { 2000, 2000 };
	setrlimit(RLIMIT_NOFILE, &r);
	/* a file under a row of len epolls: so many may watch the topmost, not one more */
	for (int len = 1; len <= 4; len++) {
		int ep[5], file = eventfd(0, 0), n = 0, err = 0;
		ep[0] = epoll_create1(0);
		want("the file", add(ep[0], file), 0);
		for (int i = 1; i < len; i++) {
			ep[i] = epoll_create1(0);
			want("the next in the row", add(ep[i], ep[i - 1]), 0);
		}
		int top[501];
		for (; n <= most[len] && !err; n++) {
			top[n] = epoll_create1(0);
			err = add(top[n], ep[len - 1]);
		}
		if (n != most[len] + 1 || err != EINVAL) {
			printf("FAIL %d in a row: %d on top, then %s\n", len + 1, err ? n - 1 : n, err ? strerror(err) : "still more");
			bad = 1;
		}
		/* an event still arrives through all of them */
		struct epoll_event e;
		eventfd_write(file, 1);
		if (epoll_wait(top[n - 2], &e, 1, 1000) != 1) { printf("FAIL %d in a row: no event\n", len + 1); bad = 1; }
		while (n--) close(top[n]);
		for (int i = 0; i < len; i++) close(ep[i]);
		close(file);
	}
	int ep[6];
	for (int i = 0; i < 6; i++) ep[i] = epoll_create1(0);
	want("itself", add(ep[0], ep[0]), EINVAL);
	for (int i = 1; i < 5; i++) want("in a row", add(ep[i], ep[i - 1]), 0);
	want("a sixth in the row", add(ep[5], ep[4]), ELOOP);
	want("a circle", add(ep[0], ep[3]), ELOOP);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
