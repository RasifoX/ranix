/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef POLL_H
#define POLL_H

/* Waiting for an object (kernel/poll.c), and poll, select and epoll on top of it
 * (kernel/select.c, kernel/epoll.c).
 *
 * Every object that can be waited for has one struct poll_src (a wait_queue_t is
 * one): the list of who waits for it. Whoever changes the object says which events
 * may have come true, after the change is visible:
 *
 *	poll_src_wake(&obj->src, POLLIN | POLLRDNORM);
 *
 * With nobody waiting for them that is a barrier and a load. It may be called from
 * any context and with any lock held but sched_lock. An event told is also an edge
 * for EPOLLET, so it is told each time something comes, not only when the object was
 * empty before.
 *
 * An object whose state is guarded by the head's own lock needs no barrier: it changes
 * under s->lock and ends with poll_src_unlock_wake, one locked instruction in all.
 *
 * A blocking call waits on the same head:
 *
 *	long r = poll_src_wait(&obj->src, POLLIN, obj->count != 0, end_ns);
 *
 * A wake tells every watcher and lets every blocked call look again. Where each event
 * is for one call only and used up by it whole (a connection for accept, a datagram),
 * poll_src_wait_one lets just one go, the one that came first.
 *
 * A file names the head through fops->poll_src and says what is true now through
 * fops->poll, which must be cheap, change nothing and use the full sets below. The
 * head has to live as long as the open file. */
#include <kernel/sync.h>
#include <kernel/hal.h>

struct process;
struct vfs_file;

/* What a file can be ready for: Linux's numbers, for POLL* and EPOLL* alike */
#define POLLIN      0x0001
#define POLLPRI     0x0002
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020
#define POLLRDNORM  0x0040
#define POLLRDBAND  0x0080
#define POLLWRNORM  0x0100
#define POLLWRBAND  0x0200
#define POLLRDHUP   0x2000
#define POLLIN_SET  (POLLIN | POLLRDNORM)
#define POLLOUT_SET (POLLOUT | POLLWRNORM)

#define POLL_ANY      0x7FFFFFFFu   /* events: all there are */
#define POLLWAKE_SYNC 0x80000000u   /* with poll_src_wake: the caller sleeps next, so the woken task may have its CPU */
#define POLL_FOREVER  (~0ULL)       /* end_ns: no end */

/* One who waits on a head. wake runs under the head's lock with interrupts off, for
 * an event in want; it returns 1 if that used the event up (only asked of an excl
 * one). An entry that is not wanted any more has want 0, or leaves the list. */
typedef struct poll_ent {
	struct poll_ent *next, *prev;
	int            (*wake)(struct poll_src *s, struct poll_ent *e, uint32_t events);
	uint32_t         want;
	uint8_t          excl;    /* one of these is woken for an event, behind all others */
	volatile uint8_t on;      /* on the list, or its wake is not done with it yet */
} poll_ent_t;

#define poll_src_init(s) wait_queue_init(s)
void poll_src_add(struct poll_src *s, poll_ent_t *e);       /* excl ones last. A full barrier: look at the object after it */
void poll_src_add_first(struct poll_src *s, poll_ent_t *e); /* the next one to be woken */
void poll_src_del(struct poll_src *s, poll_ent_t *e);       /* after it no wake of e runs or comes */
void poll_src_want(struct poll_src *s, poll_ent_t *e, uint32_t want);   /* other events from now on. A full barrier too */
void poll_src_unlink(struct poll_src *s, poll_ent_t *e);    /* for wake: off the list, e->on is the caller's to clear */
void poll_src_wake_slow(struct poll_src *s, uint32_t events, int nexcl);
/* s->lock is held and dropped here (irq_flags: spin_lock_irq's). nexcl: how many calls
 * in poll_src_wait_one may go, for an event that is enough for so many */
void poll_src_unlock_wake(struct poll_src *s, uint32_t events, int nexcl, uint64_t irq_flags);

static inline void poll_src_wake(struct poll_src *s, uint32_t events)
{
	smp_mb();
	if (__atomic_load_n(&s->want, __ATOMIC_RELAXED) & events) poll_src_wake_slow(s, events, 1);
}

/* The object is closed or broken: everyone wakes, every blocked call too */
static inline void poll_src_gone(struct poll_src *s) { wake_up(s); }

/* A head whose events come where no list may be woken: under sched_lock, or in kprintf,
 * which runs anywhere. The wake is left for poll_run_later, which whoever dropped the
 * lock calls, and every timer tick. For heads that are never freed. */
typedef struct poll_later {
	struct poll_src    src;
	uint32_t           events;   /* told of, and not woken for yet */
	struct poll_later *next;
} poll_later_t;
#define POLL_LATER_INIT { .src = WAIT_QUEUE_INIT }
void poll_wake_later(poll_later_t *l, uint32_t events);
void poll_run_later_slow(void);
extern poll_later_t *volatile poll_later_first;
static inline void poll_run_later(void) { if (poll_later_first) poll_run_later_slow(); }

/* A task asleep on a head */
typedef struct poll_sleeper {
	poll_ent_t      ent;      /* first: wake finds the sleeper by it */
	struct process *task;
	volatile int    hit;      /* an event came */
} poll_sleeper_t;

void poll_sleeper_init(poll_sleeper_t *w, uint32_t events, int excl);
void poll_sleeper_arm(struct poll_src *s, poll_sleeper_t *w, int first);
long poll_sleeper_wait(poll_sleeper_t *w, uint64_t end_ns);   /* 0: look again, -EINTR, -ETIMEDOUT */
void poll_sleeper_leave(struct poll_src *s, poll_sleeper_t *w);

/* Sleep until cond holds, on events of s: 0, -EINTR on a signal, -ETIMEDOUT at end_ns
 * (CLOCK_MONOTONIC, POLL_FOREVER: none). cond is looked at without a lock, more than
 * once and never again once it was true, so it may be the try itself (take a byte,
 * and say if there was one). The last look is after leaving the list: a wake that let
 * this task go is never lost with a signal or a timeout. No spinlock may be held.
 * excl: one event lets one such call go. first: of those the last that came, as for
 * epoll_wait, whose memory the caches still have. */
#define poll_src_wait_order(s, events, cond, end_ns, excl, first) ({       \
	struct poll_src *s_ = (s);                                          \
	long r_ = 0;                                                        \
	if (!(cond)) {                                                      \
		poll_sleeper_t w_;                                          \
		poll_sleeper_init(&w_, (events), (excl));                   \
		for (;;) {                                                  \
			poll_sleeper_arm(s_, &w_, (first));                 \
			if (cond) break;                                    \
			r_ = poll_sleeper_wait(&w_, (end_ns));              \
			if (r_) break;                                      \
		}                                                           \
		poll_sleeper_leave(s_, &w_);                                \
		if (r_ && (cond)) r_ = 0;                                   \
	}                                                                   \
	r_; })
#define poll_src_wait(s, events, cond, end_ns)     poll_src_wait_order(s, events, cond, end_ns, 0, 0)
#define poll_src_wait_one(s, events, cond, end_ns) poll_src_wait_order(s, events, cond, end_ns, 1, 0)

/* What f is ready for now, and the head that tells of changes. A file without a poll
 * method is always readable and writable and never changes: it has no head. NULL from
 * fops->poll_src says the same of this one file: what it is ready for never changes. */
uint32_t         file_poll_bits(struct vfs_file *f);
struct poll_src *file_poll_src(struct vfs_file *f);

/* For files whose fops name no head: they share one, every call of poll_notify()
 * wakes all who watch any of them, and a sleep that depends on one ends after
 * POLL_UNNAMED_NS to look again. New code names its head. */
#define POLL_UNNAMED_NS 100000000ULL
extern struct poll_src poll_unnamed;
void poll_notify(void);

#endif
