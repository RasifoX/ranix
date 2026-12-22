/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Waiting for an object: the head every object has (struct poll_src, which a
 * wait_queue_t is too), the entries of those who wait on it, and tasks asleep on
 * one. What it is for and how it is used is said in kernel/poll.h.
 *
 * Nobody misses an event because each side does its half before it looks at the
 * other's: who waits is on the list first and looks at the object then, who changes
 * the object does that first and looks at the list then, each with a full barrier in
 * between. So the usual case, nobody there, costs the waker one barrier and one load.
 *
 * want is what makes that load enough. It is the union of what the entries ask for:
 * a socket that only has readers waiting does not walk its list each time there is
 * room to write. Entries that leave do not take their bits out; a walk that saw them
 * all puts the union right.
 *
 * Lock order: a head's lock is taken inside the object's own locks, sched_lock inside
 * the head's. A wake function may take the head of another object behind this one
 * (an epoll's), never the other way round. */
#include <kernel/poll.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/hal.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/errno.h>

void wait_queue_init(wait_queue_t *q)
{
	*q = (wait_queue_t)WAIT_QUEUE_INIT;
}

/* ── the list, under s->lock ── */

static void link_before(struct poll_src *s, poll_ent_t *e, poll_ent_t *at)   /* at NULL: last */
{
	e->next = at;
	e->prev = at ? at->prev : s->last;
	if (e->prev) e->prev->next = e; else s->first = e;
	if (at) at->prev = e; else s->last = e;
}

static void unlink(struct poll_src *s, poll_ent_t *e)
{
	if (e->prev) e->prev->next = e->next; else s->first = e->next;
	if (e->next) e->next->prev = e->prev; else s->last = e->prev;
}

void poll_src_unlink(struct poll_src *s, poll_ent_t *e)
{
	unlink(s, e);
	if (!s->first) __atomic_store_n(&s->want, 0, __ATOMIC_RELAXED);
}

static void add_before(struct poll_src *s, poll_ent_t *e, int last)
{
	uint64_t f = spin_lock_irq(&s->lock);
	link_before(s, e, last ? NULL : s->first);
	e->on = 1;
	__atomic_store_n(&s->want, s->want | e->want, __ATOMIC_RELAXED);
	spin_unlock_irq(&s->lock, f);
	smp_mb();   /* on the list before the caller looks at the object */
}

void poll_src_add(struct poll_src *s, poll_ent_t *e) { add_before(s, e, e->excl); }
void poll_src_add_first(struct poll_src *s, poll_ent_t *e) { add_before(s, e, 0); }

void poll_src_del(struct poll_src *s, poll_ent_t *e)
{
	uint64_t f = spin_lock_irq(&s->lock);
	if (e->on) poll_src_unlink(s, e);
	e->on = 0;
	spin_unlock_irq(&s->lock, f);
}

void poll_src_want(struct poll_src *s, poll_ent_t *e, uint32_t want)
{
	uint64_t f = spin_lock_irq(&s->lock);
	__atomic_store_n(&e->want, want, __ATOMIC_RELAXED);
	__atomic_store_n(&s->want, s->want | want, __ATOMIC_RELAXED);
	spin_unlock_irq(&s->lock, f);
	smp_mb();
}

/* Interrupts get a chance after this many entries: thousands of tasks may sleep on
 * one eventfd. The place in the list is kept by an entry that wants nothing. */
#define WAKE_RUN 64

/* events may have come true: tell who wants one of them, all that are not excl and
 * the first nexcl of those that are. Drops s->lock. */
void poll_src_unlock_wake(struct poll_src *s, uint32_t events, int nexcl, uint64_t f)
{
	if (!(s->want & events)) {
		spin_unlock_irq(&s->lock, f);
		return;
	}
	uint32_t all = 0;
	int seen = 0, whole = 1;   /* the lock was never let go: nobody came that was not seen */
	poll_ent_t *e = s->first, *next;
	for (; e; e = next) {
		int excl = e->excl;   /* a sleeper's entry may be gone once it is told */
		if (excl && nexcl <= 0) break;
		next = e->next;
		uint32_t want = __atomic_load_n(&e->want, __ATOMIC_RELAXED);   /* the waiter may put 0 there without the lock */
		all |= want;
		if ((want & events) && e->wake(s, e, events) && excl) nexcl--;
		if (++seen < WAKE_RUN || !next) continue;
		seen = whole = 0;
		poll_ent_t mark = { .want = 0 };
		link_before(s, &mark, next);
		spin_unlock_irq(&s->lock, f);
		f = spin_lock_irq(&s->lock);
		next = mark.next;
		unlink(s, &mark);
	}
	if (!s->first) __atomic_store_n(&s->want, 0, __ATOMIC_RELAXED);
	else if (!e && whole) __atomic_store_n(&s->want, all, __ATOMIC_RELAXED);
	spin_unlock_irq(&s->lock, f);
}

void poll_src_wake_slow(struct poll_src *s, uint32_t events, int nexcl)
{
	uint64_t f = spin_lock_irq(&s->lock);
	poll_src_unlock_wake(s, events, nexcl, f);
}

void wake_up(wait_queue_t *q)
{
	smp_mb();
	if (__atomic_load_n(&q->want, __ATOMIC_RELAXED)) poll_src_wake_slow(q, POLL_ANY, 0x7fffffff);
}

poll_later_t *volatile poll_later_first;

void poll_wake_later(poll_later_t *l, uint32_t events)
{
	smp_mb();
	if (!(__atomic_load_n(&l->src.want, __ATOMIC_RELAXED) & events)) return;
	if (__atomic_fetch_or(&l->events, events, __ATOMIC_SEQ_CST)) return;   /* it is on the stack */
	poll_later_t *old = poll_later_first;
	do l->next = old;
	while (!__atomic_compare_exchange_n(&poll_later_first, &old, l, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
}

void poll_run_later_slow(void)
{
	poll_later_t *l = __atomic_exchange_n(&poll_later_first, NULL, __ATOMIC_SEQ_CST), *next;
	for (; l; l = next) {
		next = l->next;   /* read before events: from then on it may be put on the stack again */
		uint32_t events = __atomic_exchange_n(&l->events, 0, __ATOMIC_SEQ_CST);
		poll_src_wake(&l->src, events);
	}
}

/* ── tasks asleep on a head ── */

/* on is cleared last: until then the sleeper, awake already, waits in
 * poll_sleeper_leave, so its task and its stack stay. */
static int sleeper_wake(struct poll_src *s, poll_ent_t *e, uint32_t events)
{
	(void)events;
	poll_sleeper_t *w = (poll_sleeper_t *)e;
	poll_src_unlink(s, e);
	w->hit = 1;
	task_wake(w->task);
	__atomic_store_n(&e->on, 0, __ATOMIC_RELEASE);
	return 1;
}

void poll_sleeper_init(poll_sleeper_t *w, uint32_t events, int excl)
{
	*w = (poll_sleeper_t){ .ent = { .wake = sleeper_wake, .want = events, .excl = (uint8_t)excl },
	                       .task = task_current() };
}

/* On the list and not told of anything yet; one woken by something else than an
 * event of s keeps its place. */
void poll_sleeper_arm(struct poll_src *s, poll_sleeper_t *w, int first)
{
	if (!w->hit && w->ent.on) return;
	poll_sleeper_leave(s, w);
	w->hit = 0;
	if (first) poll_src_add_first(s, &w->ent);
	else       poll_src_add(s, &w->ent);
}

long poll_sleeper_wait(poll_sleeper_t *w, uint64_t end_ns)
{
	if (!end_ns) return -ETIMEDOUT;
	int ends = end_ns != POLL_FOREVER;
	task_sleep_flag_until_ns(&w->hit, ends ? end_ns : 0);
	if (w->hit) return 0;
	if (task_has_actionable_signal()) return -EINTR;
	return ends && mono_ns() >= end_ns ? -ETIMEDOUT : 0;
}

void poll_sleeper_leave(struct poll_src *s, poll_sleeper_t *w)
{
	if (__atomic_load_n(&w->ent.on, __ATOMIC_ACQUIRE)) poll_src_del(s, &w->ent);
}

/* ── the older way to sleep: the condition is under a lock of the caller ── */

void sleep_on_locked_until_ns(wait_queue_t *q, spinlock_t *lock, uint64_t irq_flags, uint64_t end_ns)
{
	process_t *me = task_current();
	if (!me || !me->pid) {
		spin_unlock_irq(lock, irq_flags);
		return;
	}
	poll_sleeper_t w;
	poll_sleeper_init(&w, POLL_ANY, 0);
	poll_sleeper_arm(q, &w, 0);
	spin_unlock_irq(lock, irq_flags);
	/* A caller that does not look for signals comes straight back: the others run */
	if (task_has_actionable_signal()) yield();
	else task_sleep_flag_until_ns(&w.hit, end_ns);
	poll_sleeper_leave(q, &w);
}

void sleep_on_locked(wait_queue_t *q, spinlock_t *lock, uint64_t irq_flags)
{
	sleep_on_locked_until_ns(q, lock, irq_flags, 0);
}

void sleep_on_locked_until(wait_queue_t *q, spinlock_t *lock, uint64_t irq_flags, uint64_t deadline)
{
	uint64_t now = kernel_ticks, end = 0;
	if (deadline) end = mono_ns() + (deadline > now ? deadline - now : 0) * (1000000000ULL / TIMER_HZ);
	sleep_on_locked_until_ns(q, lock, irq_flags, end);
}

/* ── open files ── */

struct poll_src poll_unnamed = WAIT_QUEUE_INIT;

static volatile uint64_t poll_told;

void poll_notify(void)
{
	__atomic_add_fetch(&poll_told, 1, __ATOMIC_SEQ_CST);
	wake_up(&poll_unnamed);
}

void poll_arm(void) { task_current()->poll_seen = __atomic_load_n(&poll_told, __ATOMIC_SEQ_CST); }

void poll_block(uint64_t deadline)
{
	uint64_t seen = task_current()->poll_seen, now = kernel_ticks, end = mono_ns() + POLL_UNNAMED_NS;
	if (deadline < now + TIMER_HZ / 10) end = mono_ns() + (deadline > now ? deadline - now : 0) * (1000000000ULL / TIMER_HZ);
	poll_src_wait(&poll_unnamed, POLL_ANY, __atomic_load_n(&poll_told, __ATOMIC_SEQ_CST) != seen, end);
}

uint32_t file_poll_bits(vfs_file_t *f)
{
	const vfs_fops_t *ops = f->inode ? f->inode->fops : NULL;
	if (!ops || !ops->poll) return POLLIN_SET | POLLOUT_SET;
	return (uint32_t)ops->poll(f);
}

struct poll_src *file_poll_src(vfs_file_t *f)
{
	const vfs_fops_t *ops = f->inode ? f->inode->fops : NULL;
	if (!ops || !ops->poll) return NULL;
	return ops->poll_src ? ops->poll_src(f) : &poll_unnamed;
}
