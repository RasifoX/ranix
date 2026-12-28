/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A queue of things by the time they are due (include/kernel/lib/timeq.h), on
 * the AVL tree of kernel/lib/avl.c with the earliest kept at hand. */
#include <kernel/lib/timeq.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

#define node_of(a) avl_entry(a, struct timeq_node, n)

static void set_first(struct timeq *q, struct timeq_node *t)
{
	q->first = t;
	q->next_inv = t ? ~t->at : 0;
}

void timeq_del(struct timeq *q, struct timeq_node *t)
{
	if (!t->queued) return;
	if (q->first == t) {
		struct avl_node *next = avl_next(&t->n);
		set_first(q, next ? node_of(next) : NULL);
	}
	avl_erase(&q->root, &t->n, NULL);
	t->queued = 0;
}

/* Is `at` still between t's neighbours. A timer set again before it runs mostly is
 * (a timeout pushed on, the earliest made earlier), and then nothing moves,
 * however many others wait. */
static int stays(const struct timeq *q, const struct timeq_node *t, uint64_t at)
{
	struct avl_node *next = avl_next(&t->n), *prev = q->first == t ? NULL : avl_prev(&t->n);
	return (!next || at < node_of(next)->at) && (!prev || at >= node_of(prev)->at);
}

void timeq_set(struct timeq *q, struct timeq_node *t, uint64_t at)
{
	if (t->queued && stays(q, t, at)) {
		t->at = at;
		if (q->first == t) set_first(q, t);
		return;
	}
	timeq_del(q, t);
	struct avl_node *parent = NULL, *c = q->root.node;
	int right = 0;
	while (c) {
		parent = c;
		right = at >= node_of(c)->at;   /* the same time: in the order they came */
		c = right ? c->right : c->left;
	}
	t->at = at;
	t->queued = 1;
	avl_link(&q->root, &t->n, parent, right, NULL);
	if (!q->first || at < q->first->at) set_first(q, t);
}
