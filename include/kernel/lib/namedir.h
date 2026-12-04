/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The names of an in-memory directory (tmpfs, ramfs): a list, newest first, in
 * the order readdir gives them, and beside it, once the directory is large, a
 * hash by name. A node is embedded in the filesystem's entry and points at its
 * name buffer. Each directory walked its list for every look-up, every create
 * (is the name taken?) and every readdir position: 16000 subdirectories took
 * tmpfs 15.9 s to make on Casper, a listing was quadratic too. The caller holds
 * the lock that guards the directory. */
#ifndef KERNEL_LIB_NAMEDIR_H
#define KERNEL_LIB_NAMEDIR_H
#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

typedef struct namedir_node {
	struct namedir_node  *next, **pprev;   /* the list */
	struct namedir_node  *hnext;           /* the hash chain */
	uint32_t              hval;
	const char           *name;            /* the owner's buffer */
} namedir_node_t;

typedef struct namedir {
	namedir_node_t  *head;
	uint32_t         count;
	namedir_node_t **hash;      /* NULL while small, or if memory was short */
	uint32_t         hsize;     /* a power of two */
	namedir_node_t  *cur;       /* readdir cursor: the node at index cur_idx */
	uint32_t         cur_idx;
} namedir_t;

void            namedir_init(namedir_t *nd);
namedir_node_t *namedir_find(namedir_t *nd, const char *name);
void            namedir_insert(namedir_t *nd, namedir_node_t *n, const char *name);   /* at the head */
void            namedir_remove(namedir_t *nd, namedir_node_t *n);
void            namedir_renamed(namedir_t *nd, namedir_node_t *n);   /* its name buffer changed */
namedir_node_t *namedir_at(namedir_t *nd, uint32_t idx);           /* readdir order, from 0 */
void            namedir_free(namedir_t *nd);                       /* the hash; nodes are the owner's */

#endif
