/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/timeq.c against a plain array: 400k random sets, moves and takes
 * over 500 nodes; after each the earliest must be the array's, equal times must
 * come out in the order they were set, and an emptied queue must be empty. */
#include <stdio.h>
#include <stdlib.h>
#include <kernel/lib/timeq.h>

#define N 500
static struct timeq q;
static struct { struct timeq_node t; unsigned long at, seq; int in; } it[N];

int main(void)
{
	unsigned long seq = 0;
	int in = 0, most = 0;
	srand(7);
	for (int op = 0; op < 400000; op++) {
		int i = rand() % N;
		if (rand() % 3) {
			it[i].at = (unsigned long)(rand() % 300);
			it[i].seq = ++seq;
			timeq_set(&q, &it[i].t, it[i].at);
			in += !it[i].in;
			it[i].in = 1;
		} else {
			timeq_del(&q, &it[i].t);
			in -= it[i].in;
			it[i].in = 0;
		}
		if (in > most) most = in;
		int best = -1;
		for (int k = 0; k < N; k++)
			if (it[k].in && (best < 0 || it[k].at < it[best].at || (it[k].at == it[best].at && it[k].seq < it[best].seq))) best = k;
		if (best < 0 ? q.first != NULL : q.first != &it[best].t) { printf("FAIL: op %d: wrong first\n", op); return 1; }
		if (timeq_next(&q) != (best < 0 ? ~0ul : it[best].at)) { printf("FAIL: op %d: next\n", op); return 1; }
	}
	/* drain in order */
	unsigned long last = 0;
	struct timeq_node *n;
	int out = 0;
	if (timeq_due(&q, 0) && q.first->at != 0) { printf("FAIL: due too early\n"); return 1; }
	while ((n = timeq_due(&q, ~0ul))) {
		if (n->at < last) { printf("FAIL: drain order\n"); return 1; }
		last = n->at;
		timeq_del(&q, n);
		timeq_del(&q, n);   /* a second take is nothing */
		out++;
	}
	if (out != in || q.root.node || q.first) { printf("FAIL: %d left of %d\n", in - out, in); return 1; }
	printf("timeq: 400000 operations, up to %d queued, OK\n", most);
	return 0;
}
