/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/namedir.c against a model: random inserts, removes, renames and
 * look-ups across the size where the hash starts, readdir by position with and
 * without the cursor, a listing that removes (rm -r) or creates as it goes
 * seeing every name that stayed exactly once, and 20000 names found in
 * constant time. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <kernel/lib/namedir.h>

typedef struct { namedir_node_t node; char name[32]; int live; } ent_t;
#define N 3000
static ent_t e[N];
static int fails;
#define T(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	namedir_t nd;
	namedir_init(&nd);
	srand(7);
	int live = 0;
	for (int op = 0; op < 200000 && fails < 10; op++) {
		int i = rand() % N;
		switch (rand() % 4) {
		case 0: case 1:
			if (!e[i].live) { snprintf(e[i].name, sizeof e[i].name, "f%d", i); namedir_insert(&nd, &e[i].node, e[i].name); e[i].live = 1; live++; }
			break;
		case 2:
			if (e[i].live) { namedir_remove(&nd, &e[i].node); e[i].live = 0; live--; }
			break;
		case 3:   /* rename to a name that encodes the same index */
			if (e[i].live) { snprintf(e[i].name, sizeof e[i].name, "r%d_%d", op, i); namedir_renamed(&nd, &e[i].node); }
			break;
		}
		int j = rand() % N;
		namedir_node_t *f = e[j].live ? namedir_find(&nd, e[j].name) : NULL;
		if (e[j].live) T(f == &e[j].node, "find %s", e[j].name);
		char other[32]; snprintf(other, sizeof other, "absent%d", op);
		T(!namedir_find(&nd, other), "absent found");
		T(nd.count == (uint32_t)live, "count %u, model %d", nd.count, live);
		if (op % 5000 == 0) {   /* a listing by position equals the list by links */
			uint32_t pos = 0;
			for (namedir_node_t *n = nd.head; n; n = n->next) {
				namedir_node_t *g = namedir_at(&nd, pos);
				T(g == n, "at %u", pos);
				if (!g) break;
				pos = g->pos + 1;
			}
			T(!namedir_at(&nd, pos), "past the end");
			T(namedir_at(&nd, 0) == nd.head, "cursor back");
		}
	}
	/* scale: 20000 names, then look each up */
	namedir_t big;
	namedir_init(&big);
	static ent_t b[20000];
	clock_t c0 = clock();
	for (int i = 0; i < 20000; i++) { snprintf(b[i].name, sizeof b[i].name, "d%06d", i); namedir_insert(&big, &b[i].node, b[i].name); }
	for (int i = 0; i < 20000; i++) { char nm[32]; snprintf(nm, sizeof nm, "d%06d", i); T(namedir_find(&big, nm) == &b[i].node, "big find %d", i); }
	{   /* oldest first */
		uint32_t pos = 0;
		for (int i = 0; i < 20000; i++) {
			namedir_node_t *g = namedir_at(&big, pos);
			T(g == &b[i].node, "big at %d", i);
			if (!g) break;
			pos = g->pos + 1;
		}
	}
	double secs = (double)(clock() - c0) / CLOCKS_PER_SEC;
	T(secs < 0.5, "20000 names took %.2f s", secs);
	/* rm -r: read a batch of names, remove them, read on from the last
	 * answer's pos + 1, as getdents and unlink do; nothing may be left */
	{
		namedir_t d;
		namedir_init(&d);
		static ent_t r[3000];
		for (int i = 0; i < 3000; i++) { snprintf(r[i].name, sizeof r[i].name, "f%d", i); namedir_insert(&d, &r[i].node, r[i].name); }
		uint32_t pos = 0;
		for (;;) {
			namedir_node_t *batch[64];
			int nb = 0;
			namedir_node_t *g;
			while (nb < 64 && (g = namedir_at(&d, pos))) { batch[nb++] = g; pos = g->pos + 1; }
			if (!nb) break;
			for (int k = 0; k < nb; k++) namedir_remove(&d, batch[k]);
		}
		T(d.count == 0 && !d.head && !d.tail, "rm -r left %u names", d.count);
		/* names created while a listing runs: the old ones each once */
		static int seen[6000];
		for (int i = 0; i < 3000; i++) namedir_insert(&d, &r[i].node, r[i].name);
		static ent_t extra[3000];
		pos = 0;
		int k = 0;
		namedir_node_t *g;
		while ((g = namedir_at(&d, pos))) {
			pos = g->pos + 1;
			ent_t *x = (ent_t *)g;
			if (x >= r && x < r + 3000) seen[x - r]++;
			if (k < 3000) { snprintf(extra[k].name, sizeof extra[k].name, "x%d", k); namedir_insert(&d, &extra[k].node, extra[k].name); k++; }
			if (k % 7 == 0 && k / 7 < 3000) {   /* and one of the old ones goes, ahead of the listing */
				int v = 2999 - k / 7;
				if (r[v].node.pprev && v > (int)(x - r)) { namedir_remove(&d, &r[v].node); seen[v] = 1; }
			}
		}
		int bad = 0;
		for (int i = 0; i < 3000; i++) if (seen[i] != 1) bad++;
		T(!bad, "%d old names not seen exactly once while names were created", bad);
		namedir_free(&d);
	}
	namedir_free(&nd);
	namedir_free(&big);
	if (!fails) printf("host_namedir: OK\n");
	return fails != 0;
}
