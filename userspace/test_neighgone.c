/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A network namespace that goes while a question about a neighbour is still
 * open on its loopback: the question goes with it. The retries come a second
 * apart (RFC 4861, 10: RETRANS_TIMER), so the parent stays past three of them,
 * makes other namespaces meanwhile and reads the neighbour table.
 * network_namespaces(7), socket(7), arp(7). As root or an ordinary user. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int new_ns(void)
{
	if (unshare(CLONE_NEWNET) == 0) return 0;
	return unshare(CLONE_NEWUSER | CLONE_NEWNET);
}

/* 0 done, 2 no namespaces for this user */
static int child(int ask)
{
	if (new_ns()) return errno == EPERM || errno == ENOSPC || errno == EINVAL ? 2 : 1;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), on = 1;
	if (s < 0) return 1;
	struct ifreq r = { .ifr_name = "lo" };
	struct sockaddr_in *sa = (struct sockaddr_in *)&r.ifr_addr;
	sa->sin_family = AF_INET;
	sa->sin_addr.s_addr = htonl(0x0a090801);                     /* 10.9.8.1/24 */
	if (ioctl(s, SIOCSIFADDR, &r)) return errno == EPERM ? 2 : 1;
	sa->sin_addr.s_addr = htonl(0xffffff00);
	if (ioctl(s, SIOCSIFNETMASK, &r)) return 1;
	if (ioctl(s, SIOCGIFFLAGS, &r)) return 1;
	r.ifr_flags |= IFF_UP;
	if (ioctl(s, SIOCSIFFLAGS, &r)) return errno == EPERM ? 2 : 1;
	if (!ask) return 0;
	if (setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof on)) return 1;
	if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3)) return 1;
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_BROADCAST) };
	/* they may leave or not */
	sendto(s, "x", 1, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
	to.sin_addr.s_addr = htonl(0x0a090802 + ask);
	sendto(s, "x", 1, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
	return 0;
}

static int run(int ask)
{
	pid_t p = fork();
	if (p == 0) _exit(child(ask));
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st)) return 1;
	return WEXITSTATUS(st);
}

int main(void)
{
	struct timespec a, b;
	for (int i = 0; i < 6; i++) {
		int r = run(i + 1);
		if (r == 2) { puts("skip: no network namespaces"); puts("OK"); return 0; }
		if (r) { puts("FAIL: a namespace with loopback up"); return 1; }
	}
	clock_gettime(CLOCK_MONOTONIC, &a);
	do {
		char buf[4096];
		if (run(0)) { puts("FAIL: a namespace later"); return 1; }
		int f = open("/proc/net/arp", O_RDONLY);
		if (f < 0 || read(f, buf, sizeof buf) <= 0) { puts("FAIL: /proc/net/arp"); return 1; }
		close(f);
		usleep(5000);
		clock_gettime(CLOCK_MONOTONIC, &b);
	} while (b.tv_sec - a.tv_sec < 5);
	puts("OK");
	return 0;
}
