/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What several CPUs send at the same time, to a neighbour whose address is just
 * being learned, all leaves. Threads send short UDP datagrams, a few
 * microseconds apart, to an address nobody has asked for yet: the first wait in
 * the neighbour queue, some reach it just as the answer empties it, and the
 * rest go to the driver from every CPU at once. 200 addresses are tried, with
 * fewer datagrams to each than the queue holds, so none may be missing. IPv4
 * only: neighbour discovery asks again on every miss and a later answer hides a
 * loss. The far end is a peer outside the guest on the first non-loopback
 * interface (QEMU -netdev socket and a host script): it answers ARP for
 * 10.0.2.2 and 10.0.2.20-219 at once and counts the datagrams to port 9 by
 * address; asked on 10.0.2.2 port 7003 it replies with the byte it was sent and
 * the 200 counts, one byte each. Without the peer it prints "skip" and OK.
 * Root; two processors or more. Prints FAIL lines, then OK or FAIL. */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ADDRS   200
#define FIRST   20
#define THREADS 3
#define EACH    60      /* THREADS * EACH packets wait at most: under the queue's 256 */

static pthread_barrier_t bar;
static int refused;

static int set_addr(int s, const char *name, unsigned long req, uint32_t a)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", name);
	struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(a);
	return ioctl(s, req, &r);
}

static long now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000L + t.tv_nsec;
}

static void *sender(void *arg)
{
	(void)arg;
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	for (int a = 0; a < ADDRS; a++) {
		struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9),
					  .sin_addr.s_addr = htonl(0x0a000200u + FIRST + a) };
		pthread_barrier_wait(&bar);
		for (int i = 0; i < EACH; i++) {
			if (sendto(u, "n", 1, 0, (struct sockaddr *)&to, sizeof to) != 1)
				__atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
			for (long t = now_ns() + (a % 8 + 1) * 2000; now_ns() < t; ) ;   /* 0.1 to 1 ms in all: the answer comes meanwhile */
		}
		pthread_barrier_wait(&bar);
		usleep(10000);   /* the answer and what waited for it are through */
	}
	close(u);
	return NULL;
}

/* the peer's counts, 0 when it does not answer */
static int ask(int s, unsigned char *n)
{
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7003), .sin_addr.s_addr = htonl(0x0a000202) };
	unsigned char b[512];
	static unsigned char q;
	q++;   /* each question has its number, repeated in the answer */
	for (int t = 0; t < 4; t++) {
		sendto(s, &q, 1, 0, (struct sockaddr *)&to, sizeof to);
		struct pollfd p = { s, POLLIN, 0 };
		while (poll(&p, 1, 1000) > 0)
			if (recv(s, b, sizeof b, 0) == ADDRS + 1 && b[0] == q) {
				memcpy(n, b + 1, ADDRS);
				return 1;
			}
	}
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (geteuid() != 0) { puts("skip: needs root\nOK"); return 0; }
	if (sysconf(_SC_NPROCESSORS_ONLN) < 2) { puts("skip: needs two processors\nOK"); return 0; }
	char ifn[IFNAMSIZ] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *a = l; l && a->if_index && !ifn[0]; a++)
		if (strcmp(a->if_name, "lo")) snprintf(ifn, sizeof ifn, "%s", a->if_name);
	if (l) if_freenameindex(l);
	if (!ifn[0]) { puts("skip: no interface\nOK"); return 0; }
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", ifn);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) { r.ifr_flags |= IFF_UP; ioctl(s, SIOCSIFFLAGS, &r); }
	if (set_addr(s, ifn, SIOCSIFADDR, 0x0a00020f) || set_addr(s, ifn, SIOCSIFNETMASK, 0xffffff00u)) {
		printf("FAIL address on %s: %s\nFAIL\n", ifn, strerror(errno));
		return 1;
	}
	unsigned char n0[ADDRS], n1[ADDRS];
	if (!ask(s, n0)) { set_addr(s, ifn, SIOCSIFADDR, 0); puts("skip: no peer answered\nOK"); return 0; }
	pthread_t t[THREADS];
	pthread_barrier_init(&bar, NULL, THREADS);
	for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, sender, NULL);
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	sleep(1);
	int fail = 0, lost = 0, addrs = 0;
	if (!ask(s, n1)) { puts("FAIL the peer stopped answering"); fail = 1; }
	else for (int a = 0; a < ADDRS; a++) {
		int miss = THREADS * EACH - (unsigned char)(n1[a] - n0[a]);
		if (miss) { addrs++; lost += miss; }
	}
	if (refused) { printf("FAIL %d datagrams refused by sendto\n", refused); fail = 1; }
	if (lost) { printf("FAIL %d of %d datagrams never left, to %d of %d addresses\n", lost, ADDRS * THREADS * EACH, addrs, ADDRS); fail = 1; }
	set_addr(s, ifn, SIOCSIFADDR, 0);
	puts(fail ? "FAIL" : "OK");
	return fail;
}
