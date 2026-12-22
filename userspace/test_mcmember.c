// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* IPv4 multicast membership per socket, as Linux: joining a group twice is
 * EADDRINUSE, leaving one never joined EADDRNOTAVAIL, a unicast address EINVAL;
 * a socket accept() makes has none of its listener's groups. Ranix took and
 * forgot the options, so any leave succeeded (LTP accept02). A socket holds as
 * many groups as igmp_max_memberships says, also after threads joined and left at
 * the same time. OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void grp(struct group_req *g, const char *ip)
{
	memset(g, 0, sizeof *g);
	struct sockaddr_in *a = (struct sockaddr_in *)&g->gr_group;
	a->sin_family = AF_INET;
	inet_pton(AF_INET, ip, &a->sin_addr);
}

enum { THREADS = 4, ROUNDS = 20000, GROUPS = 32 };

static int shared, odd;

static int member(int fd, int opt, int i)
{
	struct ip_mreq m = { .imr_multiaddr.s_addr = htonl(0xEF010200u + i), .imr_interface.s_addr = htonl(INADDR_LOOPBACK) };
	return setsockopt(fd, IPPROTO_IP, opt, &m, sizeof m) ? errno : 0;
}

static void *joiner(void *arg)
{
	unsigned seed = (unsigned)(long)arg;
	for (int i = 0; i < ROUNDS; i++) {
		int join = rand_r(&seed) & 1, e = member(shared, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, rand_r(&seed) % GROUPS);
		if (e && e != (join ? EADDRINUSE : EADDRNOTAVAIL) && !(join && e == ENOBUFS)) __atomic_store_n(&odd, e, __ATOMIC_RELAXED);
	}
	return NULL;
}

static int threads(void)
{
	pthread_t t[THREADS];
	int max = 0, n = 0, e = 0;
	FILE *f = fopen("/proc/sys/net/ipv4/igmp_max_memberships", "r");
	if (!f || fscanf(f, "%d", &max) != 1 || max < 1 || max > 200) max = 20;
	if (f) fclose(f);
	shared = socket(AF_INET, SOCK_DGRAM, 0);
	for (long i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, joiner, (void *)(i + 1));
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < GROUPS; i++) member(shared, IP_DROP_MEMBERSHIP, i);
	while (n <= max && !(e = member(shared, IP_ADD_MEMBERSHIP, n))) n++;
	if (odd || n != max || e != ENOBUFS) { printf("FAIL threads: %d groups fit, then errno %d, want %d; odd errno %d\n", n, e, max, odd); return 1; }
	while (n > 0 && !member(shared, IP_DROP_MEMBERSHIP, n - 1)) n--;
	if (n) { printf("FAIL threads: %d groups cannot be left\n", n); return 1; }
	close(shared);
	return 0;
}

int main(void)
{
	struct group_req g;
	grp(&g, "224.0.0.123");
	int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (setsockopt(l, IPPROTO_IP, MCAST_JOIN_GROUP, &g, sizeof g)) { printf("FAIL join: errno %d\n", errno); return 1; }
	if (setsockopt(l, IPPROTO_IP, MCAST_JOIN_GROUP, &g, sizeof g) != -1 || errno != EADDRINUSE) { printf("FAIL join twice: errno %d, want EADDRINUSE\n", errno); return 1; }
	if (bind(l, (void *)&a, sizeof a) || listen(l, 1) || getsockname(l, (void *)&a, &al)) { puts("FAIL listen"); return 1; }
	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c, (void *)&a, sizeof a)) { puts("FAIL connect"); return 1; }
	int s = accept(l, NULL, NULL);
	if (s < 0) { puts("FAIL accept"); return 1; }
	if (setsockopt(s, IPPROTO_IP, MCAST_LEAVE_GROUP, &g, sizeof g) != -1 || errno != EADDRNOTAVAIL) { printf("FAIL accepted socket left its listener's group: errno %d, want EADDRNOTAVAIL\n", errno); return 1; }
	if (setsockopt(l, IPPROTO_IP, MCAST_LEAVE_GROUP, &g, sizeof g)) { printf("FAIL leave: errno %d\n", errno); return 1; }
	if (setsockopt(l, IPPROTO_IP, MCAST_LEAVE_GROUP, &g, sizeof g) != -1 || errno != EADDRNOTAVAIL) { printf("FAIL leave twice: errno %d, want EADDRNOTAVAIL\n", errno); return 1; }
	struct ip_mreq m = { .imr_interface.s_addr = htonl(INADDR_ANY) };
	inet_pton(AF_INET, "10.1.2.3", &m.imr_multiaddr);
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	if (setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) != -1 || errno != EINVAL) { printf("FAIL a unicast group: errno %d, want EINVAL\n", errno); return 1; }
	inet_pton(AF_INET, "239.1.2.3", &m.imr_multiaddr);
	if (setsockopt(u, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) || setsockopt(u, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof m)) { printf("FAIL ip_mreq join/drop: errno %d\n", errno); return 1; }
	close(u); close(s); close(c); close(l);
	if (threads()) return 1;
	puts("OK");
	return 0;
}
