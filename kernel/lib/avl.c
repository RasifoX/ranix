/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/avl.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

static int h(const struct avl_node *n) { return n ? n->height : 0; }

static void fix_height(struct avl_node *n)
{
	int l = h(n->left), r = h(n->right);
	n->height = (l > r ? l : r) + 1;
}

/* n's parent points at to instead of n (or the root does) */
static void replace_child(struct avl_root *t, struct avl_node *parent, struct avl_node *n, struct avl_node *to)
{
	if (!parent) t->node = to;
	else if (parent->left == n) parent->left = to;
	else parent->right = to;
	if (to) to->parent = parent;
}

/* rotate n down to the left: its right child takes its place; returns it */
static struct avl_node *rot_left(struct avl_root *t, struct avl_node *n, avl_update_fn up)
{
	struct avl_node *r = n->right;
	replace_child(t, n->parent, n, r);
	n->right = r->left;
	if (r->left) r->left->parent = n;
	r->left = n;
	n->parent = r;
	fix_height(n);
	if (up) up(n);
	fix_height(r);
	if (up) up(r);
	return r;
}

static struct avl_node *rot_right(struct avl_root *t, struct avl_node *n, avl_update_fn up)
{
	struct avl_node *l = n->left;
	replace_child(t, n->parent, n, l);
	n->left = l->right;
	if (l->right) l->right->parent = n;
	l->right = n;
	n->parent = l;
	fix_height(n);
	if (up) up(n);
	fix_height(l);
	if (up) up(l);
	return l;
}

/* From n to the root: heights, the caller's values, and the rotations that
 * keep every node's children within one of each other's height. */
static void rebalance(struct avl_root *t, struct avl_node *n, avl_update_fn up)
{
	while (n) {
		int bal = h(n->left) - h(n->right);
		if (bal > 1) {
			if (h(n->left->left) < h(n->left->right)) rot_left(t, n->left, up);
			n = rot_right(t, n, up);
		} else if (bal < -1) {
			if (h(n->right->right) < h(n->right->left)) rot_right(t, n->right, up);
			n = rot_left(t, n, up);
		} else {
			fix_height(n);
			if (up) up(n);
		}
		n = n->parent;
	}
}

void avl_link(struct avl_root *t, struct avl_node *n, struct avl_node *parent, int dir, avl_update_fn up)
{
	n->left = n->right = NULL;
	n->parent = parent;
	n->height = 1;
	if (up) up(n);
	if (!parent) t->node = n;
	else if (dir) parent->right = n;
	else parent->left = n;
	rebalance(t, parent, up);
}

void avl_erase(struct avl_root *t, struct avl_node *n, avl_update_fn up)
{
	struct avl_node *from;   /* the lowest node whose subtree changed */
	if (n->left && n->right) {
		/* its successor (leftmost of the right subtree) takes its place */
		struct avl_node *s = n->right;
		while (s->left) s = s->left;
		if (s->parent == n) {
			from = s;
		} else {
			from = s->parent;
			from->left = s->right;
			if (s->right) s->right->parent = from;
			s->right = n->right;
			n->right->parent = s;
		}
		s->left = n->left;
		n->left->parent = s;
		replace_child(t, n->parent, n, s);
		s->height = n->height;
	} else {
		struct avl_node *c = n->left ? n->left : n->right;
		from = n->parent;
		replace_child(t, n->parent, n, c);
	}
	n->left = n->right = n->parent = NULL;
	rebalance(t, from, up);
}

void avl_propagate(struct avl_node *n, avl_update_fn up)
{
	for (; n && up; n = n->parent) up(n);
}

struct avl_node *avl_first(const struct avl_root *t)
{
	struct avl_node *n = t->node;
	while (n && n->left) n = n->left;
	return n;
}

struct avl_node *avl_last(const struct avl_root *t)
{
	struct avl_node *n = t->node;
	while (n && n->right) n = n->right;
	return n;
}

struct avl_node *avl_next(const struct avl_node *n)
{
	if (n->right) {
		n = n->right;
		while (n->left) n = n->left;
		return (struct avl_node *)n;
	}
	while (n->parent && n->parent->right == n) n = n->parent;
	return n->parent;
}

struct avl_node *avl_prev(const struct avl_node *n)
{
	if (n->left) {
		n = n->left;
		while (n->right) n = n->right;
		return (struct avl_node *)n;
	}
	while (n->parent && n->parent->left == n) n = n->parent;
	return n->parent;
}
