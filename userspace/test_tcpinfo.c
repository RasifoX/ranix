// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* getsockopt(TCP_INFO) in Linux's terms: the state by Linux's numbers in each place a
 * program can hold a connection (it was Ranix's own: 4 for an established one), a
 * listener's queue and backlog, times in microseconds, sizes in segments of this
 * connection, all 104 bytes of the structure; and a socket never connected has no stream
 * to end (ENOTCONN, by every way to read). Prints OK or FAIL lines; passes on Linux 6.1. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int fails;
#define IS(expr, want) do { long got = (expr), exp = (want); if (got != exp) { printf("FAIL line %d: %s is %ld, not %ld\n", __LINE__, #expr, got, exp); fails++; } } while (0)
#define TRUE(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static struct tcp_info info(int s)
{
	struct tcp_info i;
	socklen_t l = sizeof i;
	memset(&i, 0xee, sizeof i);
	if (getsockopt(s, IPPROTO_TCP, TCP_INFO, &i, &l)) { perror("TCP_INFO"); exit(1); }
	IS(l, sizeof i);
	return i;
}
static int state(int s) { return info(s).tcpi_state; }
/* until it is there: the other end's segment may be on its way */
static int becomes(int s, int want) { int st = -1; for (int i = 0; i < 2000 && (st = state(s)) != want; i++) usleep(1000); return st; }
static int number(int s, int opt) { int v = -1; socklen_t l = sizeof v; getsockopt(s, IPPROTO_TCP, opt, &v, &l); return v; }
/* by every way to read */
static void no_stream(int s, int why)
{
	char b[4];
	int p[2];
	struct iovec v = { b, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	if (pipe2(p, O_CLOEXEC)) { perror("pipe"); exit(1); }
	IS(read(s, b, 1) < 0 ? errno : 0, why);
	IS(recv(s, b, 1, 0) < 0 ? errno : 0, why);
	IS(recv(s, b, 1, MSG_PEEK) < 0 ? errno : 0, why);
	IS(recv(s, b, 1, MSG_DONTWAIT) < 0 ? errno : 0, why);
	IS(recvmsg(s, &m, 0) < 0 ? errno : 0, why);
	IS(splice(s, NULL, p[1], NULL, 1, 0) < 0 ? errno : 0, why);
	close(p[0]); close(p[1]);
}
static int fresh(void) { return socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); }

int main(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof a;
	char b[16];
	int ls = fresh(), c = fresh(), d = fresh(), s;

	alarm(60);
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* no connection, or none any more: no stream to read */
	IS(state(c), TCP_CLOSE);
	IS(number(c, TCP_MAXSEG), 536);
	no_stream(c, ENOTCONN);
	if (bind(ls, (void *)&a, l) || getsockname(ls, (void *)&a, &l)) { perror("bind"); return 1; }
	IS(connect(d, (void *)&a, l) < 0 ? errno : 0, ECONNREFUSED);  /* bound, and nobody listens */
	IS(state(d), TCP_CLOSE);
	no_stream(d, ENOTCONN);
	s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	no_stream(s, EINVAL);
	close(s);
	s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	no_stream(s, ENOTCONN);
	close(s);

	/* a listener: who waits, and how many may */
	if (listen(ls, 5)) { perror("listen"); return 1; }
	no_stream(ls, ENOTCONN);
	IS(state(ls), TCP_LISTEN);
	IS(info(ls).tcpi_unacked, 0);
	IS(info(ls).tcpi_sacked, 5);
	if (connect(c, (void *)&a, l) || connect(d, (void *)&a, l)) { perror("connect"); return 1; }
	for (int i = 0; i < 2000 && info(ls).tcpi_unacked != 2; i++) usleep(1000);
	IS(info(ls).tcpi_unacked, 2);
	if ((s = accept4(ls, NULL, NULL, SOCK_CLOEXEC)) < 0) { perror("accept"); return 1; }
	IS(info(ls).tcpi_unacked, 1);

	/* connected: both ends, before and after data */
	IS(state(c), TCP_ESTABLISHED);
	IS(state(s), TCP_ESTABLISHED);
	for (int i = 0; i < 20; i++) if (write(c, "ping", 4) != 4 || read(s, b, 4) != 4 || write(s, "pong", 4) != 4 || read(c, b, 4) != 4) { perror("ping"); return 1; }
	struct tcp_info i = info(c);
	IS(i.tcpi_snd_mss, number(c, TCP_MAXSEG));
	TRUE(i.tcpi_rto >= 100000 && i.tcpi_rto <= 3000000);          /* microseconds: 200 ms at least on Linux */
	TRUE(i.tcpi_rtt > 0 && i.tcpi_rtt < 100000);
	TRUE(i.tcpi_rttvar < 100000);
	TRUE(i.tcpi_snd_cwnd >= 2 && i.tcpi_snd_cwnd < 100000);       /* segments */
	TRUE(i.tcpi_rcv_mss > 0 && i.tcpi_advmss > 0 && i.tcpi_pmtu > i.tcpi_snd_mss);
	TRUE(i.tcpi_rcv_space > 0);
	IS(i.tcpi_total_retrans, 0);
	IS(i.tcpi_retransmits, 0);
	TRUE(i.tcpi_options & TCPI_OPT_WSCALE);
	TRUE(i.tcpi_last_data_sent < 60000 && i.tcpi_last_data_recv < 60000 && i.tcpi_last_ack_recv < 60000);   /* ms */

	/* data nobody has acknowledged: none after a moment */
	for (int n = 0; n < 2000 && info(c).tcpi_unacked; n++) usleep(1000);
	IS(info(c).tcpi_unacked, 0);

	/* one end shut, then the other: every state a program can see */
	shutdown(c, SHUT_WR);
	IS(becomes(c, TCP_FIN_WAIT2), TCP_FIN_WAIT2);
	IS(becomes(s, TCP_CLOSE_WAIT), TCP_CLOSE_WAIT);
	shutdown(s, SHUT_WR);
	IS(becomes(s, TCP_CLOSE), TCP_CLOSE);
	IS(becomes(c, TCP_CLOSE), TCP_CLOSE);                         /* what lasts in TIME_WAIT is no longer the program's */
	IS(read(c, b, 1), 0);                                         /* it had a stream, and that has its end */

	close(c); close(d); close(s); close(ls);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
