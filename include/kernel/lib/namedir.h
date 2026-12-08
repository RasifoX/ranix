/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The names of an in-memory directory (tmpfs, ramfs): a list, oldest first, in
 * the order readdir gives them, and beside it, once the directory is large, a
 * hash by name. A node is embedded in the filesystem's entry and points at its
 * name buffer. Each directory walked its list for every look-up, every create
 * (is the name taken?) and every readdir position: 16000 subdirectories took
 * tmpfs 15.9 s to make on Casper, a listing was quadratic too. The caller holds
 * the lock that guards the directory.
 *
 * A name's readdir position is its pos, a number given at insert and never
 * reused while the directory lives (Linux's simple_offset): a listing that
 * removes as it reads, as rm -r does, or that runs while names are created,
 * neither skips nor repeats a name that stayed. With positions by index every
 * removal moved the rest back by one: rm -rf of 3000 files on tmpfs left 1468
 * and failed "Directory not empty". */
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
	uint32_t              pos;             /* readdir position, rising along the list */
} namedir_node_t;

typedef struct namedir {
	namedir_node_t  *head, *tail;
	uint32_t         count;
	uint32_t         next_pos;
	namedir_node_t **hash;      /* NULL while small, or if memory was short */
	uint32_t         hsize;     /* a power of two */
	namedir_node_t  *cur;       /* readdir cursor: every node before it has pos < cur_bound */
	uint32_t         cur_bound;
} namedir_t;

void            namedir_init(namedir_t *nd);
namedir_node_t *namedir_find(namedir_t *nd, const char *name);
void            namedir_insert(namedir_t *nd, namedir_node_t *n, const char *name);   /* at the tail, next pos */
void            namedir_remove(namedir_t *nd, namedir_node_t *n);
void            namedir_renamed(namedir_t *nd, namedir_node_t *n);   /* its name buffer changed */
namedir_node_t *namedir_at(namedir_t *nd, uint32_t pos);           /* the first name at pos or after; next: its pos + 1 */
void            namedir_free(namedir_t *nd);                       /* the hash; nodes are the owner's */

#endif
