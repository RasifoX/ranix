/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a TCP sender does about loss, against a peer made by hand (tcppeer.h).
 * again: a segment is lost, sent again and lost again while later ones are SACKed: it goes
 *   a third time by what the SACKs say, not by the 200 ms timer (RFC 8985);
 * tail: the last two segments are lost: the last goes again after some round trips;
 * lies: SACK blocks of what was never sent, of long ago, turned round or cut across a
 *   segment change nothing: what is missing still goes again and the stream ends whole;
 * broken promise: what was SACKed and is not acknowledged is sent again (RFC 2018, 8).
 * end: the FIN is lost: it goes again as a last segment does, and once it is acknowledged
 *   nothing more comes.
 * Root. */
#include "tcppeer.h"

/* What is under way until all of want bytes were seen: the highest end */
static unsigned drain(unsigned want)
{
	unsigned top = 0, n;
	for (long q; top < want && (q = next(1000000, &n)) >= 0; ) if (q + n > top) top = q + n;
	return top;
}

static void again(void)
{
	int s = peer_connect(-1, 65000, 0, 1), seen = 0;
	unsigned top = 0, n;
	double t = 0;
	feed(s, 6);
	while (seen < 3) {
		long q = next(1000000, &n);
		if (q < 0) { CHECK(0, "again: %d copies of the lost segment", seen); close(s); return; }
		if (q == 0) {                               /* lost, both times */
			if (++seen == 2) { t = now(); feed(s, 4); }
			continue;
		}
		if (q + n > top) top = q + n;
		usleep(1000);
		sack(0, 65000, MSS, top);
	}
	t = now() - t;
	CHECK(t < 0.12, "again: the third copy took %.0f ms", t * 1e3);
	ack(top, 65000);
	CHECK(top >= 10 * MSS || drain(10 * MSS) == 10 * MSS, "again: the rest");
	ack(10 * MSS, 65000);
	close(s);
}

static void tail(void)
{
	int s = peer_connect(-1, 65000, 0, 1);
	unsigned n;
	for (int i = 0; i < 3; i++) { feed(s, 1); next(1000000, &n); usleep(2000); ack((i + 1) * MSS, 65000); }   /* round trips to know */
	double t = now();
	feed(s, 4);
	CHECK(drain(7 * MSS) == 7 * MSS, "tail: not all went");
	ack(5 * MSS, 65000);
	long q = next(1000000, &n);
	t = now() - t;
	CHECK(q + n == 7 * MSS, "tail: not the last one again, but %ld", q);
	CHECK(t < 0.12, "tail: it took %.0f ms", t * 1e3);
	ack(7 * MSS, 65000);
	close(s);
}

static void lies(void)
{
	static const unsigned blk[][2] = {
		{ 90 * MSS, 91 * MSS }, { MSS, 90 * MSS }, { -5000u, -4000u }, { 4 * MSS, 2 * MSS }, { MSS, MSS }, { 0x7fffffff, 0x80000010 },
		{ 2 * MSS + 1, 3 * MSS - 1 }, { -1u, 1 } };
	int s = peer_connect(-1, 65000, 0, 1), first = 0;
	unsigned n;
	feed(s, 6);
	CHECK(drain(6 * MSS) == 6 * MSS, "lies: not all went");
	for (int k = 0; k < 5; k++) for (unsigned i = 0; i < sizeof blk / sizeof *blk; i++) sack(0, 65000, blk[i][0], blk[i][1]);
	for (long q; (q = next(600000, &n)) >= 0 && !first; ) first = q == 0;
	CHECK(first, "lies: the first segment never went again");
	CHECK(info(s).tcpi_state == TCP_ESTABLISHED, "lies: the connection is over");
	ack(6 * MSS, 65000);
	feed(s, 2);
	unsigned top = 0;
	for (long q; top < 8 * MSS && (q = next(1000000, &n)) >= 0; ) if (q + n > top) top = q + n;
	CHECK(top == 8 * MSS, "lies: the stream stands at %u", top);
	ack(8 * MSS, 65000);
	close(s);
}

static void promise(void)
{
	int s = peer_connect(-1, 65000, 0, 1);
	unsigned n, got = 0;
	feed(s, 6);
	CHECK(drain(6 * MSS) == 6 * MSS, "promise: not all went");
	sack(0, 65000, MSS, 6 * MSS);
	for (double e = now() + 8; got < 6 * MSS && now() < e; ) {   /* what it said it had it has thrown away */
		long q = next(100000, &n);
		if (q == (long)got) { got += n; ack(got, 65000); }
	}
	CHECK(got == 6 * MSS, "promise: only %u came again", got);
	close(s);
}

static void end_lost(void)
{
	int s = peer_connect(-1, 65000, 0, 1);
	unsigned n;
	for (int i = 0; i < 3; i++) { feed(s, 1); next(1000000, &n); usleep(2000); ack((i + 1) * MSS, 65000); }
	usleep(2000);
	shutdown(s, SHUT_WR);
	double t = now();
	CHECK(next_end(1000000) == 3 * MSS, "end: no FIN");
	CHECK(next_end(1000000) == 3 * MSS, "end: the FIN does not go again");
	t = now() - t;
	CHECK(t < 0.4, "end: it took %.0f ms", t * 1e3);
	ack(3 * MSS + 1, 65000);
	usleep(5000);
	CHECK(info(s).tcpi_state == TCP_FIN_WAIT2, "end: state %d", info(s).tcpi_state);
	CHECK(next_end(500000) < 0, "end: a FIN after its ACK");
	close(s);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!peer_up()) return 1;
	again(); tail(); lies(); promise(); end_lost();
	if (!bad) puts("OK tcprack");
	return bad != 0;
}
