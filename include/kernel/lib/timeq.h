/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_TIMEQ_H
#define KERNEL_LIB_TIMEQ_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif
#include <kernel/lib/avl.h>

/* Things that come due, the earliest first. The node lives in the object that
 * waits (a task has one per thing it can wait for), so an object is in a queue
 * at most once, queueing never allocates and never finds the queue full, and
 * what is over leaves nothing behind. Setting, moving and taking out are
 * O(log n), looking at the earliest is O(1). The caller locks, except to ask when
 * the earliest is due (timeq_next). A zeroed node is a node in no queue, a zeroed
 * queue an empty one. */

struct timeq_node {
	struct avl_node n;
	uint64_t at;            /* when, in the queue's own unit (ticks, ns) */
	int queued;
};

struct timeq {
	struct avl_root root;
	struct timeq_node *first;
	volatile uint64_t next_inv;   /* ~first->at; 0 with none */
};

/* Queue t at `at`, after those due at the same time; one already queued moves there. */
void timeq_set(struct timeq *q, struct timeq_node *t, uint64_t at);
/* Take t out; nothing if it is in no queue. */
void timeq_del(struct timeq *q, struct timeq_node *t);

/* When the earliest is due; ~0 with none. It is a word of the queue, not of the
 * node, so it may be read without the lock, to see whether the lock is worth taking:
 * what is being queued right now may be missed then. */
static inline uint64_t timeq_next(const struct timeq *q)
{
	return ~q->next_inv;
}

/* the earliest if it is due at now, still queued; NULL if none is */
static inline struct timeq_node *timeq_due(const struct timeq *q, uint64_t now)
{
	return q->first && q->first->at <= now ? q->first : (struct timeq_node *)0;
}

#endif
