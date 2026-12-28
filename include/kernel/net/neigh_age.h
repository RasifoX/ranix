/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_NEIGH_AGE_H
#define _KERNEL_NET_NEIGH_AGE_H

#include <kernel/tick.h>
#include <kernel/time.h>

/* How long a neighbour's link address is believed, for ARP and neighbour
 * discovery alike (RFC 1122, 2.3.2.1; RFC 4861, 7.3 and 10: REACHABLE_TIME,
 * RETRANS_TIMER, MAX_UNICAST_SOLICIT). An address in use and not heard of for
 * NEIGH_REACHABLE is asked for at that address, a second apart, while packets
 * still go there. NEIGH_GIVE_UP after the first question without an answer it
 * is forgotten, and the next packet asks everybody: a router that was replaced
 * is found again. Nothing in use, nothing asked. Under the table's lock. */
#define NEIGH_REACHABLE (30ULL * TIMER_HZ)
#define NEIGH_RETRANS   (1ULL * TIMER_HZ)
#define NEIGH_GIVE_UP   (3ULL * TIMER_HZ)

typedef struct {
    uint64_t seen;    /* it said so itself */
    uint64_t first;   /* the first question since, 0: none */
    uint64_t asked;   /* and the last */
} neigh_age_t;

enum { NEIGH_FRESH, NEIGH_ASK, NEIGH_GONE };

static inline void neigh_seen(neigh_age_t *a) { a->seen = kernel_ticks; a->first = 0; }

/* a packet is about to go there */
static inline int neigh_use(neigh_age_t *a)
{
    uint64_t now = kernel_ticks;
    if (now < a->seen + NEIGH_REACHABLE) return NEIGH_FRESH;
    if (!a->first) a->first = now;
    else if (now >= a->first + NEIGH_GIVE_UP) return NEIGH_GONE;
    else if (now < a->asked + NEIGH_RETRANS) return NEIGH_FRESH;
    a->asked = now;
    return NEIGH_ASK;
}

/* a packet waits for an address nobody has told yet: is a question due? */
static inline int neigh_due(neigh_age_t *a)
{
    if (kernel_ticks < a->asked + NEIGH_RETRANS) return 0;
    a->asked = kernel_ticks;
    return 1;
}

#endif
