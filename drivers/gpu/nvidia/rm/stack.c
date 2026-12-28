/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Stacks for the core. Starting an RTX 4060 and drawing took 7.5 KB of one, an
 * interrupt 2.2 KB more; what a fault on the card or another card needs is not known,
 * and a task has 16 KB for all of it. A larger stack for every task would cost memory
 * on every machine, so each way into the core takes one of these for as long as the
 * call lasts. An empty page lies below each: too deep a call stops the machine
 * instead of writing over something. */
#include "glue.h"
#include <kernel/kprintf.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmap.h>
#include <kernel/proc.h>
#include <kernel/smp.h>

#define STACK_BYTES (64UL << 10)

typedef struct stack { struct stack *next; } nvstack_t;   /* at its lowest address */
static nvstack_t *task_stacks, *irq_stacks;               /* not in use */
static spinlock_t lock = SPINLOCK_INIT;

long nvk_on_stack(void *top, nvk_call_t fn, long a, long b, long c);

static nvstack_t *take(nvstack_t **from)
{
	uint64_t f = spin_lock_irq(&lock);
	nvstack_t *s = *from;
	if (s) *from = s->next;
	spin_unlock_irq(&lock, f);
	return s;
}
static void put(nvstack_t **to, nvstack_t *s)
{
	uint64_t f = spin_lock_irq(&lock);
	s->next = *to;
	*to = s;
	spin_unlock_irq(&lock, f);
}

/* An interrupt cannot make a stack: two for each CPU, a device's and a timer's, are
 * made before the first can come. */
int nvk_stacks_init(void)
{
	for (int i = 0; i < 2 * smp_ncpus; i++) {
		nvstack_t *s = vmap_alloc(STACK_BYTES);
		if (!s) return -1;
		put(&irq_stacks, s);
	}
	return 0;
}

long nvk_deep(nvk_call_t fn, long a, long b, long c)
{
	if (vmap_is(__builtin_frame_address(0))) return fn(a, b, c);   /* on one already */
	int task = may_sleep();
	nvstack_t **home = task ? &task_stacks : &irq_stacks, *s;
	while (!(s = take(home))) {
		if (!task) return fn(a, b, c);
		if ((s = vmap_alloc(STACK_BYTES))) break;
		ksleep_ms(1);                   /* another call ends and leaves its own */
	}
	long r = nvk_on_stack((char *)s + STACK_BYTES, fn, a, b, c);
	put(home, s);
	return r;
}
