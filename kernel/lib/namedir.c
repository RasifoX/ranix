/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Directory names in memory: list plus hash (see include/kernel/lib/namedir.h). */
#include <kernel/lib/namedir.h>
#ifdef HOST_TEST
#include <stdlib.h>
#include <string.h>
#define kmalloc(n) calloc(1, (n))
#define kfree(p) free(p)
#else
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#endif

#define NAMEDIR_HASH_FROM 32u   /* below this many names the list is read */

static uint32_t name_hash(const char *s)
{
	uint32_t h = 2166136261u;   /* FNV-1a */
	for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
	return h;
}

void namedir_init(namedir_t *nd)
{
	nd->head = NULL;
	nd->count = 0;
	nd->hash = NULL;
	nd->hsize = 0;
	nd->cur = NULL;
	nd->cur_idx = 0;
}

static void hash_put(namedir_t *nd, namedir_node_t *n)
{
	namedir_node_t **b = &nd->hash[n->hval & (nd->hsize - 1)];
	n->hnext = *b;
	*b = n;
}

/* a table of size buckets with every name; without memory the old one stays
 * (or none: names are then found by the list) */
static void hash_grow(namedir_t *nd, uint32_t size)
{
	namedir_node_t **t = kmalloc((size_t)size * sizeof(*t));
	if (!t) return;
	kfree(nd->hash);
	nd->hash = t;
	nd->hsize = size;
	for (namedir_node_t *n = nd->head; n; n = n->next) hash_put(nd, n);
}

static void hash_drop(namedir_t *nd, namedir_node_t *n)
{
	if (!nd->hash) return;
	for (namedir_node_t **pp = &nd->hash[n->hval & (nd->hsize - 1)]; *pp; pp = &(*pp)->hnext)
		if (*pp == n) { *pp = n->hnext; break; }
	n->hnext = NULL;
}

namedir_node_t *namedir_find(namedir_t *nd, const char *name)
{
	if (!nd->hash) {
		for (namedir_node_t *n = nd->head; n; n = n->next)
			if (strcmp(n->name, name) == 0) return n;
		return NULL;
	}
	uint32_t h = name_hash(name);
	for (namedir_node_t *n = nd->hash[h & (nd->hsize - 1)]; n; n = n->hnext)
		if (n->hval == h && strcmp(n->name, name) == 0) return n;
	return NULL;
}

void namedir_insert(namedir_t *nd, namedir_node_t *n, const char *name)
{
	n->name = name;
	n->hval = name_hash(name);
	n->next = nd->head;
	if (n->next) n->next->pprev = &n->next;
	nd->head = n;
	n->pprev = &nd->head;
	nd->count++;
	nd->cur = NULL;   /* every position moved by one */
	n->hnext = NULL;
	if (nd->count >= NAMEDIR_HASH_FROM && (!nd->hash || nd->count > nd->hsize)) {
		uint32_t old = nd->hsize, size = old ? old * 2 : 64;
		while (size < nd->count) size *= 2;
		hash_grow(nd, size);                      /* a new table holds n too */
		if (nd->hash && nd->hsize == old) hash_put(nd, n);   /* no memory: the old one, longer chains */
	} else if (nd->hash) {
		hash_put(nd, n);
	}
}

void namedir_remove(namedir_t *nd, namedir_node_t *n)
{
	if (!n->pprev) return;
	hash_drop(nd, n);
	*n->pprev = n->next;
	if (n->next) n->next->pprev = n->pprev;
	n->pprev = NULL;
	n->next = NULL;
	nd->count--;
	nd->cur = NULL;
}

void namedir_renamed(namedir_t *nd, namedir_node_t *n)
{
	hash_drop(nd, n);
	n->hval = name_hash(n->name);
	if (nd->hash) hash_put(nd, n);
}

/* The node at idx in list order. A listing asks for 0, 1, 2...: the cursor
 * makes each step one move instead of a walk from the head. */
namedir_node_t *namedir_at(namedir_t *nd, uint32_t idx)
{
	namedir_node_t *n = nd->head;
	uint32_t i = 0;
	if (nd->cur && nd->cur_idx <= idx) { n = nd->cur; i = nd->cur_idx; }
	for (; n && i < idx; i++) n = n->next;
	if (n) { nd->cur = n; nd->cur_idx = idx; }
	return n;
}

void namedir_free(namedir_t *nd)
{
	kfree(nd->hash);
	nd->hash = NULL;
	nd->hsize = 0;
	nd->cur = NULL;
}
