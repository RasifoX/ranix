/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Counts per user: see kernel/lib/uidcount.h */
#include <kernel/lib/uidcount.h>
#include <kernel/mm/heap.h>

uid_count_t *uid_count_get(uid_counts_t *t, uid_t uid)
{
	uid_count_t *c, *fresh = NULL, **head = &t->head[(uint32_t)uid % UID_COUNT_HASH];
	for (;;) {
		uint64_t f = spin_lock_irq(&t->lock);
		for (c = *head; c && c->uid != uid; c = c->next) {}
		if (!c && fresh) {
			c = fresh;
			fresh = NULL;
			c->uid  = uid;
			c->next = *head;
			*head   = c;
		}
		if (c) c->refs++;
		spin_unlock_irq(&t->lock, f);
		if (c) break;
		if (!(fresh = kmalloc(sizeof(*fresh)))) return NULL;
	}
	kfree(fresh);
	return c;
}

void uid_count_put(uid_counts_t *t, uid_count_t *c)
{
	uint64_t f = spin_lock_irq(&t->lock);
	int last = --c->refs == 0;
	if (last) {
		uid_count_t **pp = &t->head[(uint32_t)c->uid % UID_COUNT_HASH];
		while (*pp != c) pp = &(*pp)->next;
		*pp = c->next;
	}
	spin_unlock_irq(&t->lock, f);
	if (last) kfree(c);
}
