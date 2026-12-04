/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_AVL_H
#define KERNEL_LIB_AVL_H

/* An intrusive AVL tree: the node lives inside the object it orders, so a tree
 * costs no allocation and an object can be found, moved and freed in O(log n).
 * The caller keeps the order (it places a new node with avl_link after finding
 * its parent, as with Linux's rbtree) and may keep a value per subtree
 * ("augmented": the largest gap below a node, say) by passing an update
 * function, called on a node whenever its children change, bottom-up.
 * Heights stay within 1.44 log2(n): the depth is the same on a 64 MB modem
 * and on a server with a million entries, and lookups need no lock-free tricks.
 * No allocation, no recursion, no floating point: usable anywhere in the
 * kernel, interrupts included, on every architecture. */

struct avl_node {
	struct avl_node *left, *right, *parent;
	int height;   /* of the subtree; a leaf is 1 */
};

struct avl_root {
	struct avl_node *node;
};

/* recompute the caller's per-subtree value of n from n and its children */
typedef void (*avl_update_fn)(struct avl_node *n);

/* Put n, not yet in the tree, as the left (dir 0) or right (dir 1) child of
 * parent (NULL for an empty tree), then rebalance. */
void avl_link(struct avl_root *t, struct avl_node *n, struct avl_node *parent, int dir, avl_update_fn up);
/* Take n out and rebalance. */
void avl_erase(struct avl_root *t, struct avl_node *n, avl_update_fn up);
/* Recompute up's value from n to the root (n's own data changed in place). */
void avl_propagate(struct avl_node *n, avl_update_fn up);

/* in order */
struct avl_node *avl_first(const struct avl_root *t);
struct avl_node *avl_last(const struct avl_root *t);
struct avl_node *avl_next(const struct avl_node *n);
struct avl_node *avl_prev(const struct avl_node *n);

#define avl_entry(ptr, type, member) ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))

#endif
