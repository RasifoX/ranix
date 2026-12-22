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
 * O(log n), looking at the earliest is O(1). The caller locks. A zeroed node is
 * a node in no queue, a zeroed queue an empty one. */

struct timeq_node {
	struct avl_node n;
	uint64_t at;            /* when, in the queue's own unit (ticks, ns) */
	int queued;
};

struct timeq {
	struct avl_root root;
	struct timeq_node *first;
};

/* Queue t at `at`, after those due at the same time; one already queued moves there. */
void timeq_set(struct timeq *q, struct timeq_node *t, uint64_t at);
/* Take t out; nothing if it is in no queue. */
void timeq_del(struct timeq *q, struct timeq_node *t);

/* when the earliest is due; ~0 with none */
static inline uint64_t timeq_next(const struct timeq *q)
{
	return q->first ? q->first->at : ~(uint64_t)0;
}

/* the earliest if it is due at now, still queued; NULL if none is */
static inline struct timeq_node *timeq_due(const struct timeq *q, uint64_t now)
{
	return q->first && q->first->at <= now ? q->first : (struct timeq_node *)0;
}

#endif
