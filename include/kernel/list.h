/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIST_H
#define KERNEL_LIST_H

#include <uapi/types.h>

/* A doubly linked list threaded through its members. The head is a node too, so
 * an empty list points at itself and removing needs no head. The caller locks. */
typedef struct list_node { struct list_node *next, *prev; } list_node_t;

#ifndef holder_of
#define holder_of(ptr, type, member) ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))
#endif

#define LIST_INIT(name) { &(name), &(name) }

static inline void list_init(list_node_t *l) { l->next = l->prev = l; }
static inline int  list_empty(const list_node_t *l) { return l->next == l; }

static inline void list_add_tail(list_node_t *head, list_node_t *n)
{
	n->prev = head->prev;
	n->next = head;
	head->prev->next = n;
	head->prev = n;
}

static inline void list_add_head(list_node_t *head, list_node_t *n)
{
	n->next = head->next;
	n->prev = head;
	head->next->prev = n;
	head->next = n;
}

/* the node points at itself afterwards: deleting it twice does nothing */
static inline void list_del(list_node_t *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	list_init(n);
}

/* the first member, taken off; NULL when there is none */
static inline list_node_t *list_pop(list_node_t *head)
{
	list_node_t *n = head->next;
	if (n == head) return NULL;
	list_del(n);
	return n;
}

#define list_first(head, type, member) \
	(list_empty(head) ? (type *)NULL : holder_of((head)->next, type, member))

/* p over the members; the _safe form lets the body take p off the list */
#define list_for_each(p, head, type, member) \
	for (type *p = holder_of((head)->next, type, member); &p->member != (head); \
	     p = holder_of(p->member.next, type, member))
#define list_for_each_safe(p, tmp, head, type, member) \
	for (type *p = holder_of((head)->next, type, member), \
	          *tmp = holder_of(p->member.next, type, member); &p->member != (head); \
	     p = tmp, tmp = holder_of(tmp->member.next, type, member))

#endif
