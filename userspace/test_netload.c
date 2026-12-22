/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A frame from outside is taken in at once also while another CPU is busy with
 * the machine's own packets: echo requests to the user-mode network's gateway
 * (10.0.2.2), one at a time, while a process sends datagrams to 127.0.0.1 as
 * fast as it can. In Ranix one CPU at a time works through the received packets,
 * and a round of the network card asked for meanwhile was forgotten: the answer
 * lay in the card until the receive thread's 10 ms timer. That takes a sender on
 * another CPU than the thread's, so it sends from each CPU in turn; and it has
 * many sockets open, so that finding the one a datagram is for takes a while.
 *
 * On a crowded host an answer is late too when a virtual CPU was not running. So
 * a thread on every CPU wakes each millisecond, and a late answer is excused
 * when one of them was held up while it was under way. Of the answers at most 1
 * in 50 may take longer than 5 ms without that excuse.
 * Run under QEMU with a network card on -netdev user. Gives eth0 10.0.2.15/24
 * when it has no address (Linux without configuration). Root. Prints OK, or FAIL
 * and why. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SENT     400
#define FIRST    3        /* not counted: the first asks for the gateway's address */
#define GAP_US   2000
#define LATE_US  5000
#define STALL_US 3500     /* a sleep of 1 ms that took longer: the CPU was not running */
#define CPUS     64
#define SOCKETS  900      /* the sender's; fewer when the process may not have so many */
#define STAY     25       /* echo requests before the sender moves to the next CPU */

static volatile double woke[CPUS], stalled[CPUS];   /* a watcher's last wake-up, and its last late one */
static int ncpu;

static double now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

static void *watch(void *arg)
{
	int cpu = (int)(intptr_t)arg;
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof s, &s);
	woke[cpu] = now_us();
	for (;;) {
		usleep(1000);
		double t = now_us();
		if (t - woke[cpu] > STALL_US) stalled[cpu] = t;
		woke[cpu] = t;
	}
	return NULL;
}

/* was a CPU held up since t? */
static int host_took(double t)
{
	double n = now_us();
	for (int i = 0; i < ncpu; i++)
		if (stalled[i] >= t || n - woke[i] > STALL_US) return 1;
	return 0;
}

static uint16_t csum(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t s = 0;
	for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(b[i] << 8 | b[i + 1]);
	while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
	return htons((uint16_t)~s);
}

static void ensure_addr(const char *name, const char *addr, const char *mask)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, name);
	struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
	if (ioctl(s, SIOCGIFADDR, &r) != 0 || !a->sin_addr.s_addr) {
		a->sin_family = AF_INET;
		inet_pton(AF_INET, addr, &a->sin_addr);
		ioctl(s, SIOCSIFADDR, &r);
		inet_pton(AF_INET, mask, &a->sin_addr);
		ioctl(s, SIOCSIFNETMASK, &r);
	}
	ioctl(s, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
}

/* Sends to the first and the last of its own sockets in turn, and never reads: when their
 * buffers are full, what comes is looked up and thrown away. */
static void flood(void)
{
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	struct sockaddr_in a, first, last;
	int s = -1;
	for (int i = 0; i < SOCKETS; i++) {
		int n = socket(AF_INET, SOCK_DGRAM, 0);
		if (n < 0) break;
		s = n;
		a = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		socklen_t len = sizeof last;
		if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&last, &len)) _exit(1);
		if (!i) first = last;
	}
	if (s < 0) _exit(1);
	for (unsigned n = 0;; n++) sendto(s, "x", 1, 0, (struct sockaddr *)(n & 1 ? &first : &last), sizeof a);
}

static void move_to(pid_t p, int cpu)
{
	cpu_set_t c;
	CPU_ZERO(&c);
	CPU_SET(cpu, &c);
	sched_setaffinity(p, sizeof c, &c);
}

/* One echo request: the time to its answer, or a negative number. */
static double ping(int s, int seq)
{
	struct sockaddr_in to = { .sin_family = AF_INET };
	inet_pton(AF_INET, "10.0.2.2", &to.sin_addr);
	uint8_t pkt[64] = { 0 }, in[256];
	struct icmphdr *h = (struct icmphdr *)pkt;
	h->type = ICMP_ECHO;
	h->un.echo.id = htons((uint16_t)getpid());
	h->un.echo.sequence = htons((uint16_t)seq);
	h->checksum = csum(pkt, sizeof pkt);
	double t0 = now_us();
	sendto(s, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to);
	struct pollfd pf = { s, POLLIN, 0 };
	while (poll(&pf, 1, 500) > 0) {
		ssize_t n = recv(s, in, sizeof in, 0);
		int ihl = (in[0] & 15) * 4;
		struct icmphdr *r = (struct icmphdr *)(in + ihl);
		if (n >= ihl + 8 && r->type == ICMP_ECHOREPLY && r->un.echo.sequence == h->un.echo.sequence)
			return now_us() - t0;
	}
	return -1;
}

int main(void)
{
	if (if_nametoindex("eth0") == 0) { puts("SKIP no eth0\nOK"); return 0; }
	ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpu < 2) { puts("SKIP one CPU\nOK"); return 0; }
	if (ncpu > CPUS) ncpu = CPUS;
	ensure_addr("lo", "127.0.0.1", "255.0.0.0");
	ensure_addr("eth0", "10.0.2.15", "255.255.255.0");
	int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	if (s < 0) { perror("FAIL raw ICMP socket"); return 1; }
	pid_t busy = fork();
	if (!busy) flood();
	for (int i = 0; i < ncpu; i++) {
		pthread_t t;
		pthread_create(&t, NULL, watch, (void *)(intptr_t)i);
	}
	usleep(200000);              /* the sender has its sockets */
	int answered = 0, late = 0, excused = 0;
	double worst = 0;
	for (int seq = 0; seq < FIRST + SENT; seq++) {
		if (seq % STAY == 0) move_to(busy, seq / STAY % ncpu);
		double t0 = now_us(), took = ping(s, seq);
		usleep(GAP_US);              /* a watcher that was held up has said so by now */
		if (seq < FIRST || took < 0) continue;
		answered++;
		if (took > LATE_US && host_took(t0)) { excused++; continue; }
		late += took > LATE_US;
		if (took > worst) worst = took;
	}
	int alive = !waitpid(busy, NULL, WNOHANG);
	if (alive) { kill(busy, SIGKILL); waitpid(busy, NULL, 0); }
	printf("%d of %d answered: %d took over %d us (the longest %.0f us), %d more while a CPU was held up\n",
	       answered, SENT, late, LATE_US, worst, excused);
	if (!alive) { puts("FAIL the sender ended"); return 1; }
	if (answered < SENT * 3 / 4) { printf("FAIL %d of %d echo requests to the gateway answered\n", answered, SENT); return 1; }
	if (late > answered / 50) { printf("FAIL %d of %d answers waited for a timer\n", late, answered); return 1; }
	if (excused > answered / 2) puts("SKIP the host is too busy to tell");
	puts("OK");
	return 0;
}
