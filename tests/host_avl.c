/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/avl.c against a plain array: random inserts and erases (500k
 * operations, keys with repeats), and after each batch every invariant: order,
 * parent links, heights, balance within 1, an augmented subtree sum, in-order
 * walk forward and back equal to the sorted array, height under 1.45 log2 n. */
#include <stdio.h>
#include <stdlib.h>
#include <kernel/lib/avl.h>

struct item { struct avl_node node; long key; long sum; int live; };
static int fails;
#define T(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); fails++; return; } } while (0)

static void up(struct avl_node *n)
{
	struct item *it = avl_entry(n, struct item, node);
	it->sum = it->key;
	if (n->left) it->sum += avl_entry(n->left, struct item, node)->sum;
	if (n->right) it->sum += avl_entry(n->right, struct item, node)->sum;
}

static void insert(struct avl_root *t, struct item *it)
{
	struct avl_node *p = NULL, *c = t->node;
	int dir = 0;
	while (c) {
		p = c;
		dir = it->key >= avl_entry(c, struct item, node)->key;
		c = dir ? c->right : c->left;
	}
	avl_link(t, &it->node, p, dir, up);
}

static int check(struct avl_node *n, struct avl_node *parent, long *sum, int *cnt)
{
	if (!n) { *sum = 0; *cnt = 0; return 0; }
	if (n->parent != parent) { fails++; printf("FAIL: parent link\n"); }
	long ls, rs; int lc, rc;
	int lh = check(n->left, n, &ls, &lc), rh = check(n->right, n, &rs, &rc);
	struct item *it = avl_entry(n, struct item, node);
	if (n->left && avl_entry(n->left, struct item, node)->key > it->key) { fails++; printf("FAIL: order\n"); }
	if (n->right && avl_entry(n->right, struct item, node)->key < it->key) { fails++; printf("FAIL: order\n"); }
	if (lh - rh > 1 || rh - lh > 1) { fails++; printf("FAIL: balance %d/%d\n", lh, rh); }
	int hh = (lh > rh ? lh : rh) + 1;
	if (n->height != hh) { fails++; printf("FAIL: height %d != %d\n", n->height, hh); }
	*sum = ls + rs + it->key;
	*cnt = lc + rc + 1;
	if (it->sum != *sum) { fails++; printf("FAIL: augmented sum\n"); }
	return hh;
}

static void verify(struct avl_root *t, struct item *items, int n)
{
	long sum; int cnt, live = 0;
	long expect = 0;
	for (int i = 0; i < n; i++) if (items[i].live) { live++; expect += items[i].key; }
	int height = check(t->node, NULL, &sum, &cnt);
	T(cnt == live, "count %d != %d", cnt, live);
	T(sum == expect, "sum");
	double lg = 0; for (int x = live; x > 1; x >>= 1) lg += 1;
	T(height <= 1.45 * (lg + 2), "height %d for %d nodes", height, live);
	long prev = -1; int fw = 0;
	for (struct avl_node *x = avl_first(t); x; x = avl_next(x)) {
		long k = avl_entry(x, struct item, node)->key;
		T(k >= prev, "in-order walk not sorted");
		prev = k; fw++;
	}
	T(fw == live, "forward walk %d != %d", fw, live);
	int bw = 0; long nx = 1L << 60;
	for (struct avl_node *x = avl_last(t); x; x = avl_prev(x)) {
		long k = avl_entry(x, struct item, node)->key;
		T(k <= nx, "backward walk not sorted");
		nx = k; bw++;
	}
	T(bw == live, "backward walk %d != %d", bw, live);
}

int main(void)
{
	enum { N = 20000 };
	static struct item items[N];
	struct avl_root t = { 0 };
	srand(12345);
	for (int i = 0; i < N; i++) items[i].key = rand() % 5000;
	for (int round = 0; round < 25 && !fails; round++) {
		for (int k = 0; k < N; k++) {
			int i = rand() % N;
			if (items[i].live) { avl_erase(&t, &items[i].node, up); items[i].live = 0; }
			else { insert(&t, &items[i]); items[i].live = 1; }
		}
		verify(&t, items, N);
	}
	for (int i = 0; i < N; i++) if (items[i].live) { avl_erase(&t, &items[i].node, up); items[i].live = 0; }
	if (t.node) { printf("FAIL: tree not empty after erasing all\n"); fails++; }
	/* sequential keys: the worst case for an unbalanced tree */
	for (int i = 0; i < N; i++) { items[i].key = i; insert(&t, &items[i]); items[i].live = 1; }
	verify(&t, items, N);
	printf(fails ? "host_avl: %d FAIL\n" : "host_avl: OK\n", fails);
	return fails != 0;
}
