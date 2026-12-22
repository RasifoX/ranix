/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every user address space, in one list, the oldest first.
 *
 * For what goes over memory and not over tasks: swap-out, swapoff, a truncated
 * file's mappings, memory.stat. The way through the process table met a space
 * once per thread, and looked at every pid ever handed out to find a few.
 *
 * A space comes here once it is complete and a process lives in it (fork,
 * exec), and leaves with its last reference. A walk holds a reference to the
 * space it is at, which keeps the place, and no lock in between:
 *	for (vs = vm_space_next(NULL); vs; vs = vm_space_next(vs))
 * One that stops early gives the reference back itself (vm_space_put). */
#include <kernel/mm/vm.h>
#include <kernel/proc.h>
#include <kernel/sync.h>

static spinlock_t  spaces_lock = SPINLOCK_INIT;   /* taken inside sched_lock too */
static vm_space_t *first, *last;
static int         count;
static vm_space_t *hands[VM_HANDS];   /* where each hand goes next; NULL: the first */

void vm_space_add(vm_space_t *vs)
{
	uint64_t f = spin_lock_irq(&spaces_lock);
	vs->all_prev = last;
	vs->all_next = NULL;
	if (last) last->all_next = vs; else first = vs;
	last = vs;
	vs->all_on = 1;
	count++;
	spin_unlock_irq(&spaces_lock, f);
}

/* vs has no reference left: no walk can take one any more, and none is at it */
void vm_space_del(vm_space_t *vs)
{
	if (!vs->all_on) return;   /* its fork or exec failed */
	uint64_t f = spin_lock_irq(&spaces_lock);
	for (int h = 0; h < VM_HANDS; h++)
		if (hands[h] == vs) hands[h] = vs->all_next;
	if (vs->all_prev) vs->all_prev->all_next = vs->all_next; else first = vs->all_next;
	if (vs->all_next) vs->all_next->all_prev = vs->all_prev; else last = vs->all_prev;
	vs->all_on = 0;
	count--;
	spin_unlock_irq(&spaces_lock, f);
}

/* A reference, unless the last one is gone (the space then waits for our lock
 * to leave the list). spaces_lock held. */
static int pin(vm_space_t *vs)
{
	uint32_t n = __atomic_load_n(&vs->refcount, __ATOMIC_RELAXED);
	while (n && !__atomic_compare_exchange_n(&vs->refcount, &n, n + 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { }
	return n != 0;
}

/* Give a walk's reference back. With the last one the space ends, and that end can
 * walk over the spaces too (to count the mappings of a removed segment it had), hold
 * the last reference of another, and end that: one inside the other, on one stack,
 * for as many processes as end together. So a task that is ending one puts the next
 * on a list, and ends them one after another. */
void vm_space_put(vm_space_t *vs)
{
	if (!vs) return;
	uint32_t n = __atomic_load_n(&vs->refcount, __ATOMIC_RELAXED);
	while (n > 1)
		if (__atomic_compare_exchange_n(&vs->refcount, &n, n - 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return;
	/* the only one left: it stays while it is on the list, whoever walks past */
	process_t *me = task_current();
	vs->end_next = me->spaces_ending;
	me->spaces_ending = vs;
	if (me->ends_spaces) return;
	me->ends_spaces = 1;
	while ((vs = me->spaces_ending)) {
		me->spaces_ending = vs->end_next;
		vm_destroy(vs);
	}
	me->ends_spaces = 0;
}

vm_space_t *vm_space_next(vm_space_t *prev)
{
	uint64_t f = spin_lock_irq(&spaces_lock);
	vm_space_t *vs = prev ? prev->all_next : first;
	while (vs && !pin(vs)) vs = vs->all_next;
	spin_unlock_irq(&spaces_lock, f);
	vm_space_put(prev);
	return vs;
}

/* The space hand h is at, with a reference, and the hand on to the next one;
 * past the last it begins again. NULL: there is no space. */
vm_space_t *vm_space_turn(int h)
{
	uint64_t f = spin_lock_irq(&spaces_lock);
	vm_space_t *vs = hands[h] ? hands[h] : first;
	for (int n = count; vs && !pin(vs); ) vs = --n > 0 ? (vs->all_next ? vs->all_next : first) : NULL;
	hands[h] = vs ? vs->all_next : NULL;
	spin_unlock_irq(&spaces_lock, f);
	return vs;
}

int vm_space_count(void) { return __atomic_load_n(&count, __ATOMIC_RELAXED); }
