/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A connect() to an address on the local subnet that no neighbour answers fails
 * with EHOSTUNREACH in a few seconds, as Linux's (3 ARP probes a second apart,
 * then "No route to host", 3.1 s on the Pi). Ranix asked once and the connect
 * sat through every SYN retry (over 200 s on the Casper; a modem's wget to a
 * host that had moved hung its shell). The address is .250 of the first IPv4
 * interface that is up and not loopback; argv[1] names another. Fails past 8 s:
 * SO_SNDTIMEO bounds the connect, as on Linux (EINPROGRESS once it runs out),
 * and an alarm bounds a kernel that ignores that too.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

static void on_alarm(int s) { (void)s; }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9) };
	if (argc > 1) inet_pton(AF_INET, argv[1], &to.sin_addr);
	else {
		struct ifaddrs *ifs, *i;
		if (getifaddrs(&ifs) != 0) { printf("FAIL getifaddrs\nFAIL\n"); return 1; }
		for (i = ifs; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK) ||
			    !(i->ifa_flags & IFF_UP) || !i->ifa_netmask) continue;
			uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
			uint32_t m = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
			if (m == 0xffffffff || !a) continue;
			uint32_t t = (a & m) | (250 & ~m);
			if (t == a) t = (a & m) | (249 & ~m);
			to.sin_addr.s_addr = htonl(t);
			break;
		}
		freeifaddrs(ifs);
		if (!to.sin_addr.s_addr) { printf("skip: no IPv4 interface\nOK\n"); return 0; }
	}
	char txt[32];
	inet_ntop(AF_INET, &to.sin_addr, txt, sizeof txt);
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct timeval tv = { .tv_sec = 8 };
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	signal(SIGALRM, SIG_IGN);
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGALRM, &sa, NULL);   /* no SA_RESTART: connect returns EINTR */
	alarm(12);
	double t0 = now();
	int r = connect(s, (struct sockaddr *)&to, sizeof to);
	int e = errno;
	double dt = now() - t0;
	close(s);
	int fails = 0;
	if (r == 0 || e != EHOSTUNREACH || dt > 8.0) {
		printf("FAIL connect %s: %s after %.1f s, want EHOSTUNREACH within 8 s\n", txt, r ? strerror(e) : "connected", dt);
		fails++;
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
