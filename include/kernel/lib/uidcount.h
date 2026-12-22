/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_UIDCOUNT_H
#define KERNEL_LIB_UIDCOUNT_H

/* How much of something each user has, where a limit is per user (epoll's watches). An
 * object that counts holds its user's entry, so counting itself needs no lock. */
#include <uapi/types.h>
#include <kernel/sync.h>

typedef struct uid_count {
	volatile long     n;
	uid_t             uid;
	uint32_t          refs;
	struct uid_count *next;
} uid_count_t;

#define UID_COUNT_HASH 64
typedef struct {
	spinlock_t   lock;
	uid_count_t *head[UID_COUNT_HASH];
} uid_counts_t;
#define UID_COUNTS_INIT { .lock = SPINLOCK_INIT }

uid_count_t *uid_count_get(uid_counts_t *t, uid_t uid);   /* NULL: no memory */
void         uid_count_put(uid_counts_t *t, uid_count_t *c);

/* n more, or less: what the user has then */
static inline long uid_count_add(uid_count_t *c, long n)
{
	return __atomic_add_fetch(&c->n, n, __ATOMIC_RELAXED);
}

#endif
