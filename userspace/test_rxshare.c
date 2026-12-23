/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Packets that keep coming do not keep a program from its CPU. A packet socket
 * puts frames on lo faster than they are taken up, from a real-time thread that
 * has the last CPU to itself, so there is always work for the network's receive
 * side; a loop runs on each of the other CPUs. Where the two meet each is owed half
 * of the CPU, and the loop must have had a quarter. Shares and not times: a host
 * that takes the CPU away for a while takes it from both. The best of a few rounds
 * counts. Then the same with thousands of sockets there, as a server has them: each
 * packet's search and the timers that go over them all do not add up to a CPU.
 * Needs root and two CPUs. Prints OK, or FAIL lines and FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PORT   47301
#define ROUNDS 4
#define ROUND  0.5      /* seconds */
#define SHARE  0.25
#define CPUS   64
#define MANY   10000

static double end, share[CPUS];
static volatile long sent, taken;

static double clk(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static double now(void) { return clk(CLOCK_MONOTONIC); }

static void to_cpu(int c)
{
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(c, &set);
	sched_setaffinity(0, sizeof set, &set);
}

static void *look(void *arg)
{
	int c = (int)(long)arg;
	to_cpu(c);
	double had = clk(CLOCK_THREAD_CPUTIME_ID), from = now();
	while (now() < end) { }
	had = clk(CLOCK_THREAD_CPUTIME_ID) - had;
	share[c] = had / (now() - from);
	return NULL;
}

/* An Ethernet frame with a UDP datagram for [::1]:PORT. By IPv4 Linux takes
 * 127.0.0.1 from no packet socket. */
static size_t frame(uint8_t *f)
{
	enum { DATA = 64, IP = 14, UDP = IP + 40, LEN = UDP + 8 + DATA };
	memset(f, 0, LEN);
	f[12] = ETH_P_IPV6 >> 8;
	f[13] = ETH_P_IPV6 & 255;
	f[IP] = 0x60;
	f[IP + 5] = 8 + DATA;
	f[IP + 6] = IPPROTO_UDP;
	f[IP + 7] = 64;
	f[IP + 23] = f[IP + 39] = 1;        /* from ::1 to ::1 */
	f[UDP] = f[UDP + 2] = PORT >> 8;
	f[UDP + 1] = f[UDP + 3] = PORT & 255;
	f[UDP + 5] = 8 + DATA;
	uint32_t s = IPPROTO_UDP + 8 + DATA;    /* the checksum: addresses, length, protocol, datagram */
	for (int i = IP + 8; i < LEN; i += 2) s += (uint32_t)(f[i] << 8 | f[i + 1]);
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	f[UDP + 6] = (uint8_t)(~s >> 8);
	f[UDP + 7] = (uint8_t)~s;
	return LEN;
}

/* It stops by its own clock: nobody may get to tell it. */
static void *send_all(void *arg)
{
	to_cpu((int)(long)arg);
	struct sched_param rt = { .sched_priority = 1 };
	pthread_setschedparam(pthread_self(), SCHED_FIFO, &rt);
	uint8_t f[256];
	size_t n = frame(f);
	int s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IPV6));
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IPV6),
	                          .sll_ifindex = (int)if_nametoindex("lo"), .sll_halen = 6 };
	while (now() < end) if (sendto(s, f, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n) sent++;
	close(s);
	return NULL;
}

static void *take(void *arg)
{
	char b[256];
	for (;;) if (recv((int)(long)arg, b, sizeof b, 0) > 0) taken++;
	return NULL;
}

/* 0 if programs keep their CPUs while packets come in without end */
static int crowded(int cpus, const char *how)
{
	pthread_t w[CPUS];
	double best = 0;
	sent = taken = 0;
	for (int k = 0; k < ROUNDS && best < SHARE; k++) {
		double least = 1;
		end = now() + ROUND;
		for (long i = 0; i < cpus; i++) pthread_create(&w[i], NULL, i == cpus - 1 ? send_all : look, (void *)i);
		for (int i = 0; i < cpus; i++) pthread_join(w[i], NULL);
		for (int i = 0; i < cpus - 1; i++) if (share[i] < least) least = share[i];
		printf("%s, round %d: a program had %.0f%% of its CPU at least\n", how, k, least * 100);
		if (least > best) best = least;
	}
	printf("%ld frames sent, %ld taken up\n", sent, taken);
	if (!taken) puts("FAIL nothing arrived");
	if (best < SHARE) printf("FAIL %s, a program has %.0f%% of its CPU while packets come in\n", how, best * 100);
	return best < SHARE || !taken;
}

int main(int argc, char **argv)
{
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (cpus < 2) { puts("skipped: one CPU\nOK"); return 0; }
	if (cpus > CPUS) cpus = CPUS;
	int r = socket(AF_INET6, SOCK_DGRAM, 0);
	struct ifreq lo = { .ifr_name = "lo", .ifr_flags = IFF_UP | IFF_RUNNING };
	ioctl(r, SIOCSIFFLAGS, &lo);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(PORT), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	if (bind(r, (struct sockaddr *)&a, sizeof a) < 0) { printf("FAIL bind: %s\nFAIL\n", strerror(errno)); return 1; }
	pthread_t t;
	pthread_create(&t, NULL, take, (void *)(long)r);
	int bad = crowded(cpus, "alone");
	int n = 0, many = argc > 1 ? atoi(argv[1]) : MANY;
	struct rlimit files = { (rlim_t)many + 100, (rlim_t)many + 100 };
	setrlimit(RLIMIT_NOFILE, &files);
	for (; n < many; n++) {
		struct sockaddr_in any = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		int s = socket(AF_INET, SOCK_STREAM, 0);
		if (s < 0 || bind(s, (struct sockaddr *)&any, sizeof any) < 0) break;
	}
	if (n < many) printf("only %d sockets: %s\n", n, strerror(errno));
	bad |= crowded(cpus, "beside thousands of sockets");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
