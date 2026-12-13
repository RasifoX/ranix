/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * An epoll watch added with no events still reports EPOLLERR and EPOLLHUP,
 * as Linux: a pipe's write end whose reader closed reports EPOLLERR, its
 * read end after the writer closed reports EPOLLHUP; /sys/class/tty/tty0/
 * active, read once, reports EPOLLERR after a VT switch (sysfs_notify), which
 * is how systemd-logind learns of the switch and starts a getty there. An
 * EPOLLONESHOT watch that fired stays silent, even for EPOLLHUP, until
 * EPOLL_CTL_MOD. Ranix took "no events" for "disarmed" and reported nothing.
 * Measured the same on Linux 5.15. Root (VT switch). FAIL lines, then OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/vt.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

static unsigned wait1(int ep)
{
	struct epoll_event e;
	int n = epoll_wait(ep, &e, 1, 300);
	return n == 1 ? e.events : 0;
}

int main(void)
{
	int p[2];
	struct epoll_event e = { 0 };
	/* the write end, nobody reading */
	pipe(p);
	int ep = epoll_create1(0);
	e.events = 0; e.data.fd = p[1];
	epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &e);
	if (wait1(ep)) FAIL("events 0: reported before anything happened");
	close(p[0]);
	if (!(wait1(ep) & EPOLLERR)) FAIL("events 0: no EPOLLERR on a pipe with its reader gone");
	close(p[1]); close(ep);
	/* the read end, the writer gone */
	pipe(p);
	ep = epoll_create1(0);
	e.events = 0; e.data.fd = p[0];
	epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e);
	close(p[1]);
	if (!(wait1(ep) & EPOLLHUP)) FAIL("events 0: no EPOLLHUP on a pipe with its writer gone");
	close(p[0]); close(ep);
	/* ONESHOT: fired once, then silent even for HUP, until MOD */
	pipe(p);
	ep = epoll_create1(0);
	e.events = EPOLLIN | EPOLLONESHOT; e.data.fd = p[0];
	epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e);
	write(p[1], "x", 1);
	if (!(wait1(ep) & EPOLLIN)) FAIL("oneshot: first EPOLLIN missing");
	close(p[1]);
	if (wait1(ep)) FAIL("oneshot: reported again before EPOLL_CTL_MOD");
	epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &e);
	if (!(wait1(ep) & (EPOLLIN | EPOLLHUP))) FAIL("oneshot: nothing after EPOLL_CTL_MOD");
	close(p[0]); close(ep);
	/* tty0/active, as logind watches it */
	int t = open("/dev/tty6", O_RDWR | O_NOCTTY), a = open("/sys/class/tty/tty0/active", O_RDONLY);
	if (t >= 0 && a >= 0) {
		char b[16];
		pread(a, b, sizeof b, 0);
		ep = epoll_create1(0);
		e.events = 0; e.data.fd = a;
		epoll_ctl(ep, EPOLL_CTL_ADD, a, &e);
		if (wait1(ep)) FAIL("tty0/active: reported before a switch");
		struct vt_stat st;
		ioctl(t, VT_GETSTATE, &st);
		int was = st.v_active, to = was == 6 ? 5 : 6;
		ioctl(t, VT_ACTIVATE, to); ioctl(t, VT_WAITACTIVE, to);
		if (!(wait1(ep) & EPOLLERR)) FAIL("tty0/active: no EPOLLERR after a VT switch");
		ioctl(t, VT_ACTIVATE, was); ioctl(t, VT_WAITACTIVE, was);
		close(ep);
	} else printf("note: no VTs here, tty0/active not checked\n");
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
