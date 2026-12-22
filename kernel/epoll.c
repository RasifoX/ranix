/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* epoll: a set of open files, and which of them have something to report.
 *
 * Each watch sits on its file's own head (kernel/poll.h) and stays there. When the
 * file tells of an event, the watch puts itself on a stack in its epoll (incoming,
 * pushed by any CPU without a lock) and wakes one thread in epoll_wait. epoll_wait
 * takes the stack over, asks only those files what is true now, and hands that out.
 * So a call costs what the files with news cost, not what the watched ones do.
 *
 * queued says that a watch is on the stack or on the ready list. Whoever turns it from
 * 0 to 1 puts the watch on one of them, so it is never on both.
 *  - EPOLLET and EPOLLONESHOT: cleared before the file is asked. An event that comes
 *    while it is asked queues the watch again, which is one report too many at times
 *    and never one too few.
 *  - otherwise (level): the watch stays on the ready list while the file is ready. When
 *    it is not, queued is cleared and the file asked once more, for the event that came
 *    in between and found the watch queued.
 *
 * mtx guards the watches, the ready list and the handing out; no wake takes it. A watch
 * holds no reference on its file: a pipe's reader has to see the end when the writer's
 * last descriptor goes, watched or not. The file knows its watches instead, and its last
 * fput takes them out (epoll_file_release) before anything of the file goes away.
 *
 * Lock order: nest_mtx, an epoll's mtx, that of one it watches, a file's list lock or
 * head. */
#include <kernel/syscall_poll.h>
#include <kernel/syscall.h>
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/lib/uidcount.h>

#define EPOLLET      0x80000000u
#define EPOLLONESHOT 0x40000000u
#define EP_POLL_BITS 0x0000FFFFu     /* the events in epoll_event.events; the rest says how to watch */

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

struct epoll;
struct ep_nest;

/* One watch: a (file, number) pair. The open file is what is watched, the number only
 * names it: one file may be watched under two numbers, and a number that was closed and
 * given to another file names two watches. What a wake touches comes first. */
typedef struct ep_item {
	poll_ent_t       ent;           /* on the file's head; want: what is reported, 0 once EPOLLONESHOT has fired */
	struct epoll    *ep;
	volatile int     queued;
	int              fd;
	struct ep_item  *rnext, *rprev; /* the stack (rnext) or the ready list */
	vfs_file_t      *file;
	struct poll_src *src;           /* the file's head; NULL: it is always ready */
	uint64_t         data;
	uint32_t         events;        /* as the caller gave them */
	struct ep_item  *same_fd;       /* another file watched under this number */
	struct ep_item  *fnext, **fpprev;   /* the file's watches */
	struct ep_nest  *nest;          /* the file is an epoll */
} ep_item_t;

struct ep_list { ep_item_t *volatile first, *last; };

#define EP_ROW_MAX 5   /* epolls in a row, each watched by the next: as on Linux */

/* The watches of an epoll by descriptor number, EP_LEAF to a piece */
#define EP_LEAF 64
struct ep_leaf { ep_item_t *slot[EP_LEAF]; };

struct epoll {
	ep_item_t       *incoming;      /* told of an event since the last look, the newest first */
	uint32_t         hands;         /* odd: someone has incoming and ready in hand (lists_take) */
	struct poll_src  wq;            /* threads in epoll_wait */
	struct poll_src  src;           /* who polls the epoll itself */
	mutex_t          mtx;
	struct ep_list   ready;
	struct ep_leaf **leaf;
	unsigned         nleaf;
	uint32_t         unnamed;       /* watches of files that name no head (poll_unnamed) */
	uint32_t         refs;          /* its open file, and each file release at work on it */
	uid_count_t     *user;          /* whose watches these are */
	struct ep_nest  *inner, *outer; /* epolls it watches, epolls that watch it: nest_mtx */
	/* what the last walk that came by here found (nest_walk): */
	uint32_t         walk_down, walk_up;
	int              below;         /* the longest row of epolls from here down */
	uint16_t         rows[EP_ROW_MAX];   /* how many rows of 1, 2, ... epolls go up from here */
};

/* ── the ready list, under mtx ── */

static void list_append(struct ep_list *l, ep_item_t *it)
{
	it->rnext = NULL;
	it->rprev = l->last;
	if (l->last) l->last->rnext = it; else l->first = it;
	l->last = it;
}

static void list_prepend(struct ep_list *l, ep_item_t *it)
{
	it->rprev = NULL;
	it->rnext = l->first;
	if (l->first) l->first->rprev = it; else l->last = it;
	l->first = it;
}

static void list_unlink(struct ep_list *l, ep_item_t *it)
{
	if (it->rprev) it->rprev->rnext = it->rnext; else l->first = it->rnext;
	if (it->rnext) it->rnext->rprev = it->rprev; else l->last = it->rprev;
}

static ep_item_t *list_pop(struct ep_list *l)
{
	ep_item_t *it = l->first;
	if (it) list_unlink(l, it);
	return it;
}

/* b's behind a's; b is empty then */
static void list_join(struct ep_list *a, struct ep_list *b)
{
	ep_item_t *it = b->first;
	if (!it) return;
	it->rprev = a->last;
	if (a->last) a->last->rnext = it; else a->first = it;
	a->last  = b->last;
	b->first = b->last = NULL;
}

/* What came since the last look goes behind l, in the order it came */
static void take_incoming(struct epoll *ep, struct ep_list *l)
{
	if (!__atomic_load_n(&ep->incoming, __ATOMIC_RELAXED)) return;
	ep_item_t *it = __atomic_exchange_n(&ep->incoming, NULL, __ATOMIC_ACQUIRE), *next, *prev = NULL;
	for (; it; it = next) {   /* the newest is first: turn it round */
		next = it->rnext;
		it->rnext = prev;
		prev = it;
	}
	for (it = prev; it; it = next) {
		next = it->rnext;
		list_append(l, it);
	}
}

/* mtx held: from lists_take to lists_back the stack and the ready list are not where
 * has_events looks. */
static void lists_take(struct epoll *ep)
{
	__atomic_store_n(&ep->hands, ep->hands + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

static void lists_back(struct epoll *ep) { __atomic_store_n(&ep->hands, ep->hands + 1, __ATOMIC_RELEASE); }

/* Without mtx. 0: there was nothing, for certain. 1: ask under mtx, there is something or
 * someone had the lists in hand. */
static int has_events(struct epoll *ep)
{
	uint32_t hands = __atomic_load_n(&ep->hands, __ATOMIC_ACQUIRE);
	return hands & 1 || __atomic_load_n(&ep->incoming, __ATOMIC_ACQUIRE) || __atomic_load_n(&ep->ready.first, __ATOMIC_ACQUIRE) ||
	       __atomic_load_n(&ep->hands, __ATOMIC_RELAXED) != hands;
}

/* ── an event ── */

/* it may have something to report: 1 if it was not queued for that yet. Any context. */
static int item_queue(ep_item_t *it, uint32_t how)
{
	if (__atomic_load_n(&it->queued, __ATOMIC_RELAXED) || __atomic_exchange_n(&it->queued, 1, __ATOMIC_SEQ_CST)) return 0;
	struct epoll *ep = it->ep;
	ep_item_t *old = __atomic_load_n(&ep->incoming, __ATOMIC_RELAXED);
	do it->rnext = old;
	while (!__atomic_compare_exchange_n(&ep->incoming, &old, it, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
	poll_src_wake(&ep->wq, POLLIN | how);
	return 1;
}

/* From the file's poll_src_wake, its head's lock held. Who watches the epoll is told
 * even if the watch was queued already: for an EPOLLET watch on it that is an edge. */
static int item_wake(struct poll_src *s, poll_ent_t *e, uint32_t events)
{
	(void)s;
	ep_item_t *it = (ep_item_t *)e;
	item_queue(it, events & POLLWAKE_SYNC);
	poll_src_wake(&it->ep->src, POLLIN_SET);
	return 1;
}

/* ── handing out ── */

static int item_level(const ep_item_t *it) { return !(it->events & (EPOLLET | EPOLLONESHOT)); }

/* What a watch just taken off the ready list reports now. If something, a level one is
 * still queued and has to go back to the list. */
static uint32_t item_look(ep_item_t *it)
{
	uint32_t bits;
	if (item_level(it)) {
		bits = file_poll_bits(it->file) & it->ent.want;
		if (bits) return bits;
	}
	__atomic_store_n(&it->queued, 0, __ATOMIC_SEQ_CST);
	smp_mb();   /* an event from here on queues it; one before is seen by the look */
	bits = file_poll_bits(it->file) & it->ent.want;
	if (bits && item_level(it) && __atomic_exchange_n(&it->queued, 1, __ATOMIC_SEQ_CST)) return 0;   /* queued anew: its turn comes */
	return bits;
}

/* Looked at but not reported after all: first in l again */
static void item_unlook(struct ep_list *l, ep_item_t *it)
{
	if (item_level(it) || !__atomic_exchange_n(&it->queued, 1, __ATOMIC_SEQ_CST)) list_prepend(l, it);
}

#define EP_BATCH 16
struct ep_batch {
	int                 n;
	linux_epoll_event_t ev[EP_BATCH];
	ep_item_t          *it[EP_BATCH];
};

/* The batch goes to the caller. An event its memory does not take is not lost: its watch
 * is first in todo again. Returns how many arrived. */
static int batch_out(struct epoll *ep, struct ep_batch *b, linux_epoll_event_t *uev, struct ep_list *todo)
{
	int n = b->n, ok = n;
	b->n = 0;
	if (n && copy_to_user(uev, b->ev, (size_t)n * sizeof(*uev)))
		for (ok = 0; ok < n && !copy_to_user(&uev[ok], &b->ev[ok], sizeof(*uev));) ok++;
	for (int i = 0; i < ok; i++) {
		if (b->it[i]->events & EPOLLONESHOT) __atomic_store_n(&b->it[i]->ent.want, 0, __ATOMIC_RELAXED);
		else if (item_level(b->it[i])) list_append(&ep->ready, b->it[i]);
	}
	for (int i = n; i-- > ok;) item_unlook(todo, b->it[i]);
	return ok;
}

/* Up to max events to uev, each ready watch asked once. Their number, or -EFAULT if the
 * first one could not be written. mtx held. */
static long hand_out(struct epoll *ep, linux_epoll_event_t *uev, int max)
{
	struct ep_batch b;
	struct ep_list todo = { 0 };
	ep_item_t *it;
	int got = 0, full = 0;
	b.n = 0;
	lists_take(ep);
	list_join(&todo, &ep->ready);
	take_incoming(ep, &todo);
	while (!full && got + b.n < max && (it = list_pop(&todo))) {
		uint32_t bits = item_look(it);
		if (!bits) continue;
		b.ev[b.n]   = (linux_epoll_event_t){ .events = bits, .data = it->data };   /* what lies between them: 0 */
		b.it[b.n++] = it;
		if (b.n < EP_BATCH) continue;
		int ok = batch_out(ep, &b, uev + got, &todo);
		full = ok < EP_BATCH;
		got += ok;
	}
	int left = b.n, ok = batch_out(ep, &b, uev + got, &todo);
	full |= ok < left;
	got += ok;
	/* those not asked, then what came meanwhile, then those that stay ready: every one
	 * gets its turn, as on Linux */
	take_incoming(ep, &todo);
	list_join(&todo, &ep->ready);
	list_join(&ep->ready, &todo);
	lists_back(ep);
	return got || !full ? got : -EFAULT;
}

static long epoll_wait_until(struct epoll *ep, linux_epoll_event_t *uev, int max, uint64_t end)
{
	for (;;) {
		if (has_events(ep)) {
			mutex_lock(&ep->mtx);
			long n = hand_out(ep, uev, max);
			mutex_unlock(&ep->mtx);
			if (n) {
				if (has_events(ep)) poll_src_wake(&ep->wq, POLLIN);   /* another thread's turn */
				return n;
			}
		}
		if (!end) return 0;
		int unnamed = __atomic_load_n(&ep->unnamed, __ATOMIC_RELAXED) != 0;
		uint64_t stop = end, again = unnamed ? mono_ns() + POLL_UNNAMED_NS : 0;
		if (unnamed && again < end) stop = again;
		long r = poll_src_wait_order(&ep->wq, POLLIN, has_events(ep), stop, 1, 1);
		if (r == -EINTR) return r;
		if (!r) continue;
		if (stop == end) end = 0;       /* it is over */
		if (unnamed) poll_notify();     /* files without a head: look at them again */
	}
}

/* ── the watches ── */

/* A file's list of watches: a lock for each few of them */
#define FILE_LOCKS 64
static spinlock_t file_locks[FILE_LOCKS] = { [0 ... FILE_LOCKS - 1] = SPINLOCK_INIT };

static spinlock_t *file_lock(const vfs_file_t *f)
{
	return &file_locks[((uintptr_t)f >> 9 ^ (uintptr_t)f >> 15) % FILE_LOCKS];
}

static int epoll_close(vfs_file_t *f);
static int epoll_poll(vfs_file_t *f);
static struct poll_src *epoll_src(vfs_file_t *f) { return &((struct epoll *)f->inode->priv)->src; }
static vfs_fops_t epoll_fops = {
	.close = epoll_close, .poll = epoll_poll, .poll_src = epoll_src, .anon_name = "[eventpoll]",
};

static struct epoll *file_epoll(const vfs_file_t *f)
{
	return f->inode && f->inode->fops == &epoll_fops ? f->inode->priv : NULL;
}

/* fs.epoll.max_user_watches: what one user may watch in all its epolls */
static long max_user_watches = -1;   /* nobody has set it or asked for it yet */
static uid_counts_t epoll_users = UID_COUNTS_INIT;

void epoll_set_max_watches(long n) { max_user_watches = n; }

long epoll_max_watches(void)
{
	if (max_user_watches < 0)   /* as Linux: 4% of the memory */
		max_user_watches = (long)(buddy_total_pages() * PAGE_SIZE / 25 / sizeof(ep_item_t));
	return max_user_watches;
}

/* Where the watches of number fd hang; NULL: no memory. mtx held. */
static ep_item_t **item_slot(struct epoll *ep, int fd)
{
	unsigned l = (unsigned)fd / EP_LEAF;
	if (l >= ep->nleaf) {
		unsigned n = ep->nleaf ? ep->nleaf : 4;
		while (n <= l) n *= 2;
		struct ep_leaf **t = kmalloc(n * sizeof(*t));
		if (!t) return NULL;
		if (ep->nleaf) memcpy(t, ep->leaf, ep->nleaf * sizeof(*t));
		kfree(ep->leaf);
		ep->leaf  = t;
		ep->nleaf = n;
	}
	if (!ep->leaf[l] && !(ep->leaf[l] = kmalloc(sizeof(struct ep_leaf)))) return NULL;
	return &ep->leaf[l]->slot[(unsigned)fd % EP_LEAF];
}

static ep_item_t *item_find(struct epoll *ep, const vfs_file_t *f, int fd)
{
	unsigned l = (unsigned)fd / EP_LEAF;
	if (l >= ep->nleaf || !ep->leaf[l]) return NULL;
	ep_item_t *it = ep->leaf[l]->slot[(unsigned)fd % EP_LEAF];
	while (it && it->file != f) it = it->same_fd;
	return it;
}

/* The poll bits a watch with these events reports. ERR and HUP always. */
static uint32_t want_of(uint32_t events) { return (events & EP_POLL_BITS) | POLLERR | POLLHUP; }

static void nest_link(ep_item_t *it, struct ep_nest *n);
static void nest_unlink(ep_item_t *it);

/* f, not watched under fd yet, is from now on. nest: for f an epoll. mtx held. */
static long item_add(struct epoll *ep, vfs_file_t *f, int fd, const linux_epoll_event_t *ev, struct ep_nest *nest)
{
	if (uid_count_add(ep->user, 1) > epoll_max_watches()) {
		uid_count_add(ep->user, -1);
		return -ENOSPC;
	}
	ep_item_t **slot = item_slot(ep, fd);
	ep_item_t *it = slot ? kmalloc(sizeof(*it)) : NULL;
	if (!it) {
		uid_count_add(ep->user, -1);
		return -ENOMEM;
	}
	*it = (ep_item_t){ .ent = { .wake = item_wake, .want = want_of(ev->events) }, .ep = ep, .fd = fd,
	                   .file = f, .src = file_poll_src(f), .data = ev->data, .events = ev->events, .same_fd = *slot };
	*slot = it;
	uint64_t fl = spin_lock_irq(file_lock(f));
	it->fnext = f->watches;
	it->fpprev = &f->watches;
	if (it->fnext) it->fnext->fpprev = &it->fnext;
	__atomic_store_n(&f->watches, it, __ATOMIC_RELEASE);
	spin_unlock_irq(file_lock(f), fl);
	if (nest) nest_link(it, nest);
	if (it->src == &poll_unnamed) __atomic_add_fetch(&ep->unnamed, 1, __ATOMIC_RELAXED);
	if (it->src) poll_src_add(it->src, &it->ent);
	/* asked after it is on the head: what was there before is seen here, the rest is told */
	if ((file_poll_bits(f) & it->ent.want) && item_queue(it, 0)) poll_src_wake(&ep->src, POLLIN_SET);
	return 0;
}

static long item_mod(ep_item_t *it, const linux_epoll_event_t *ev)
{
	it->events = ev->events;
	it->data   = ev->data;
	if (it->src) poll_src_want(it->src, &it->ent, want_of(ev->events));
	else it->ent.want = want_of(ev->events);
	if ((file_poll_bits(it->file) & it->ent.want) && item_queue(it, 0)) poll_src_wake(&it->ep->src, POLLIN_SET);
	return 0;
}

/* it is over. Off the head first, so that nothing queues it again; off the file's list
 * last, for a file on its way out waits only for that. mtx held. */
static void item_remove(ep_item_t *it)
{
	struct epoll *ep = it->ep;
	if (it->src) poll_src_del(it->src, &it->ent);
	if (it->src == &poll_unnamed) __atomic_sub_fetch(&ep->unnamed, 1, __ATOMIC_RELAXED);
	if (it->queued) {
		lists_take(ep);
		take_incoming(ep, &ep->ready);
		list_unlink(&ep->ready, it);
		lists_back(ep);
	}
	ep_item_t **pp = &ep->leaf[(unsigned)it->fd / EP_LEAF]->slot[(unsigned)it->fd % EP_LEAF];
	while (*pp != it) pp = &(*pp)->same_fd;
	*pp = it->same_fd;
	if (it->nest) nest_unlink(it);
	spinlock_t *l = file_lock(it->file);
	uint64_t fl = spin_lock_irq(l);
	if (it->fnext) it->fnext->fpprev = it->fpprev;
	__atomic_store_n(it->fpprev, it->fnext, __ATOMIC_RELEASE);
	spin_unlock_irq(l, fl);
	uid_count_add(ep->user, -1);
	kfree(it);
}

/* ── epolls that watch epolls ── */

/* A watch of an epoll, linked from both. Both lists change under nest_mtx only, so that
 * two epoll_ctl at once cannot close a circle that neither of them sees. */
struct ep_nest {
	struct epoll    *outer, *inner;
	struct ep_nest  *in_next,  **in_pprev;    /* outer->inner */
	struct ep_nest  *out_next, **out_pprev;   /* inner->outer */
};
static mutex_t nest_mtx = MUTEX_INIT;
static uint32_t nest_walk;   /* one number for each walk, so that it asks an epoll once */

static void nest_link(ep_item_t *it, struct ep_nest *n)
{
	struct epoll *in = file_epoll(it->file);
	*n = (struct ep_nest){ .outer = it->ep, .inner = in, .in_next = it->ep->inner, .in_pprev = &it->ep->inner,
	                       .out_next = in->outer, .out_pprev = &in->outer };
	if (n->in_next)  n->in_next->in_pprev   = &n->in_next;
	if (n->out_next) n->out_next->out_pprev = &n->out_next;
	*n->in_pprev = *n->out_pprev = it->nest = n;
}

static void nest_unlink(ep_item_t *it)
{
	struct ep_nest *n = it->nest;
	if (n->in_next)  n->in_next->in_pprev   = n->in_pprev;
	if (n->out_next) n->out_next->out_pprev = n->out_pprev;
	*n->in_pprev  = n->in_next;
	*n->out_pprev = n->out_next;
	kfree(n);
}

/* An event of a file goes up every row of epolls above it, and the rows multiply with each
 * level. So there is a limit for one file: rows of 2, 3, 4 and 5 epolls (Linux's numbers;
 * how many watch the file itself is limited by their owners' watches only). */
static const uint16_t rows_max[EP_ROW_MAX] = { 0xffff, 500, 100, 50, 10 };

/* n gets the rows of more too, each longer by so many; 0: too many */
static int rows_add(uint16_t *n, const uint16_t *more, int longer)
{
	int ok = 1;
	for (int i = EP_ROW_MAX; i-- > longer;) {
		unsigned sum = n[i] + more[i - longer];
		n[i] = (uint16_t)(sum > 1000 ? 1000 : sum);
		if (n[i] > rows_max[i]) ok = 0;
	}
	return ok;
}

/* The rows from ep up to an epoll that nobody watches. This and all below: nest_mtx held. */
static const uint16_t *rows_up(struct epoll *ep, uint32_t walk)
{
	if (ep->walk_up == walk) return ep->rows;
	uint16_t n[EP_ROW_MAX] = { !ep->outer };
	for (struct ep_nest *w = ep->outer; w; w = w->out_next) rows_add(n, rows_up(w->outer, walk), 1);
	memcpy(ep->rows, n, sizeof(n));
	ep->walk_up = walk;
	return ep->rows;
}

/* Are the rows above f few enough, with those of one more watch (NULL: none)? */
static int file_rows_ok(vfs_file_t *f, const uint16_t *more, uint32_t walk)
{
	uint16_t n[EP_ROW_MAX] = { 0 };
	int ok = !more || rows_add(n, more, 0);
	uint64_t fl = spin_lock_irq(file_lock(f));
	for (ep_item_t *it = f->watches; it && ok; it = it->fnext) ok = rows_add(n, rows_up(it->ep, walk), 0);
	spin_unlock_irq(file_lock(f), fl);
	return ok;
}

/* ... above every file that ep and the epolls below it watch? */
static int rows_below_ok(struct epoll *ep, uint32_t walk)
{
	uint16_t n[EP_ROW_MAX] = { 0 };
	if (ep->walk_down == walk) return 1;
	ep->walk_down = walk;
	int ok = rows_add(n, rows_up(ep, walk), 0);   /* a file only ep watches has these */
	mutex_lock(&ep->mtx);
	for (unsigned i = 0; ok && i < ep->nleaf; i++) {
		for (int k = 0; ok && ep->leaf[i] && k < EP_LEAF; k++)
			for (ep_item_t *it = ep->leaf[i]->slot[k]; ok && it; it = it->same_fd)
				if (!it->nest && (it->fnext || it->fpprev != &it->file->watches)) ok = file_rows_ok(it->file, NULL, walk);
		cond_resched();
	}
	mutex_unlock(&ep->mtx);
	for (struct ep_nest *w = ep->inner; ok && w; w = w->in_next) ok = rows_below_ok(w->inner, walk);
	return ok;
}

/* ep is to watch f: not if that makes too many rows. ep's mtx held. */
static long rows_check(struct epoll *ep, vfs_file_t *f)
{
	struct epoll *in = file_epoll(f);
	uint32_t walk = ++nest_walk;
	const uint16_t *up = rows_up(ep, walk);
	if (!in) return file_rows_ok(f, up, walk) ? 0 : -EINVAL;
	/* in's rows, as if ep watched it already */
	uint16_t n[EP_ROW_MAX] = { 0 };
	rows_add(n, up, 1);
	for (struct ep_nest *w = in->outer; w; w = w->out_next) rows_add(n, rows_up(w->outer, walk), 1);
	memcpy(in->rows, n, sizeof(n));
	in->walk_up = walk;
	return rows_below_ok(in, walk) ? 0 : -EINVAL;
}

/* The longest row from ep down to what it watches; more than EP_ROW_MAX if it comes by stop */
static int row_down(struct epoll *ep, const struct epoll *stop, uint32_t walk)
{
	if (ep == stop) return EP_ROW_MAX + 1;
	if (ep->walk_down == walk) return ep->below;
	int most = 0;
	for (struct ep_nest *n = ep->inner; n; n = n->in_next) {
		int len = row_down(n->inner, stop, walk);
		if (len > most) most = len;
	}
	ep->walk_down = walk;
	return ep->below = most + 1;
}

/* ep is to watch in: not in a circle, and not too many in a row */
static long nest_check(struct epoll *ep, struct epoll *in)
{
	uint32_t walk = ++nest_walk;
	const uint16_t *up = rows_up(ep, walk);
	int above = EP_ROW_MAX;
	while (!up[above - 1]) above--;
	return above + row_down(in, ep, walk) > EP_ROW_MAX ? -ELOOP : 0;
}

/* ── the calls ── */

static void epoll_put(struct epoll *ep)
{
	if (__atomic_sub_fetch(&ep->refs, 1, __ATOMIC_ACQ_REL)) return;
	for (unsigned i = 0; i < ep->nleaf; i++) kfree(ep->leaf[i]);
	kfree(ep->leaf);
	uid_count_put(&epoll_users, ep->user);
	kfree(ep);
}

/* A file's last reference went: nothing watches it any more. Called first of all in
 * fput, for a file that has watches; whoever holds the mtx of one of their epolls may
 * still be asking the file. */
void epoll_file_release(vfs_file_t *f)
{
	spinlock_t *l = file_lock(f);
	int nested = file_epoll(f) != NULL;
	if (nested) mutex_lock(&nest_mtx);
	for (;;) {
		uint64_t fl = spin_lock_irq(l);
		struct epoll *ep = f->watches ? f->watches->ep : NULL;
		if (ep) __atomic_add_fetch(&ep->refs, 1, __ATOMIC_RELAXED);   /* it cannot go while its watch is on this list */
		spin_unlock_irq(l, fl);
		if (!ep) break;
		mutex_lock(&ep->mtx);
		fl = spin_lock_irq(l);
		ep_item_t *it = f->watches;
		while (it && it->ep != ep) it = it->fnext;
		spin_unlock_irq(l, fl);
		if (it) item_remove(it);
		mutex_unlock(&ep->mtx);
		epoll_put(ep);
	}
	if (nested) mutex_unlock(&nest_mtx);
}

static int epoll_close(vfs_file_t *f)
{
	struct epoll *ep = f->inode->priv;
	/* no epoll_ctl can come any more: what it watches only gets less */
	int nested = __atomic_load_n(&ep->inner, __ATOMIC_ACQUIRE) != NULL;
	if (nested) mutex_lock(&nest_mtx);
	mutex_lock(&ep->mtx);
	for (unsigned i = 0; i < ep->nleaf; i++) {
		for (int k = 0; ep->leaf[i] && k < EP_LEAF; k++)
			while (ep->leaf[i]->slot[k]) item_remove(ep->leaf[i]->slot[k]);
		cond_resched();
	}
	mutex_unlock(&ep->mtx);
	if (nested) mutex_unlock(&nest_mtx);
	f->inode->priv = NULL;   /* the inode is the vfs's to free */
	epoll_put(ep);
	return 0;
}

/* An epoll is readable when one of its watches has something to report; nothing is taken
 * from it. A watch found with nothing leaves the ready list on the way. */
static int epoll_poll(vfs_file_t *f)
{
	struct epoll *ep = f->inode->priv;
	ep_item_t *it;
	int r = 0;
	if (!has_events(ep)) return 0;
	mutex_lock(&ep->mtx);
	struct ep_list todo = { 0 };
	lists_take(ep);
	list_join(&todo, &ep->ready);
	take_incoming(ep, &todo);
	while (!r && (it = list_pop(&todo)))
		if (item_look(it)) {
			item_unlook(&todo, it);
			r = POLLIN_SET;
		}
	list_join(&ep->ready, &todo);
	lists_back(ep);
	mutex_unlock(&ep->mtx);
	return r;
}

/* Can epoll watch it? Not what is always ready: a file or directory by its path, a
 * memfd, /dev/null and its like. */
static int file_can_poll(const vfs_file_t *f)
{
	const vfs_inode_t *in = f->inode;
	if (!in || in->memfd) return 0;
	if (in->fops && in->fops->poll) return 1;
	if (in->fops && in->fops->no_poll) return 0;
	return !((S_ISREG(in->mode) || S_ISDIR(in->mode)) && f->path[0] == '/');
}

long sys_epoll_create1(int flags)
{
	if (flags & ~O_CLOEXEC) return -EINVAL;
	process_t *p = task_current();
	int fd = -ENOMEM;
	struct epoll *ep = kmalloc(sizeof(*ep));
	vfs_inode_t  *in = kmalloc(sizeof(*in));
	vfs_file_t   *f  = kmalloc(sizeof(*f));
	uid_count_t  *u  = uid_count_get(&epoll_users, p->uid);
	if (!ep || !in || !f || !u) goto fail;
	*ep = (struct epoll){ .wq = WAIT_QUEUE_INIT, .src = WAIT_QUEUE_INIT, .mtx = MUTEX_INIT, .refs = 1, .user = u };
	in->fops     = &epoll_fops;
	in->priv     = ep;
	in->refcount = 1;
	f->inode = in;
	f->flags = anon_file_flags(0);
	fd = fd_alloc(p->fds, f);   /* takes the reference that close drops */
	if (fd < 0) goto fail;
	if (flags & O_CLOEXEC) fd_set_cloexec(p->fds, fd, 1);
	return fd;
fail:
	if (u) uid_count_put(&epoll_users, u);
	kfree(f);
	kfree(in);
	kfree(ep);
	return fd;
}

static long ctl_locked(struct epoll *ep, int op, int fd, vfs_file_t *f, const linux_epoll_event_t *ev, struct ep_nest *nest)
{
	ep_item_t *it = item_find(ep, f, fd);
	switch (op) {
	case EPOLL_CTL_ADD: return it ? -EEXIST : item_add(ep, f, fd, ev, nest);
	case EPOLL_CTL_MOD: return it ? item_mod(it, ev) : -ENOENT;
	case EPOLL_CTL_DEL:
		if (!it) return -ENOENT;
		item_remove(it);
		return 0;
	default:            return -EINVAL;
	}
}

/* f is an epoll itself, or ep is watched and gets a new file: links between epolls change
 * one at a time */
static long ctl_nested(struct epoll *ep, int op, int fd, vfs_file_t *f, const linux_epoll_event_t *ev)
{
	struct epoll *in = file_epoll(f);
	struct ep_nest *nest = NULL;
	if (in && op == EPOLL_CTL_ADD && !(nest = kmalloc(sizeof(*nest)))) return -ENOMEM;
	mutex_lock(&nest_mtx);
	long r = nest ? nest_check(ep, in) : 0;
	if (!r) {
		mutex_lock(&ep->mtx);
		if (op == EPOLL_CTL_ADD && !item_find(ep, f, fd)) r = rows_check(ep, f);
		if (!r) r = ctl_locked(ep, op, fd, f, ev, nest);
		mutex_unlock(&ep->mtx);
	}
	mutex_unlock(&nest_mtx);
	if (r) kfree(nest);
	return r;
}

long sys_epoll_ctl(int epfd, int op, int fd, linux_epoll_event_t *uev)
{
	linux_epoll_event_t ev = { 0 };
	if (op != EPOLL_CTL_DEL && copy_from_user(&ev, uev, sizeof(ev))) return -EFAULT;
	fd_table_t *fds = task_current()->fds;
	vfs_file_t *ef = fget(fds, epfd), *f = ef ? fget(fds, fd) : NULL;
	long r;
	if (!f) r = -EBADF;
	else if (!file_can_poll(f)) r = -EPERM;
	else if (f == ef || !file_epoll(ef)) r = -EINVAL;
	else {
		struct epoll *ep = file_epoll(ef);
		if (file_epoll(f) || (op == EPOLL_CTL_ADD && __atomic_load_n(&ep->outer, __ATOMIC_RELAXED)))
			r = ctl_nested(ep, op, fd, f, &ev);
		else {
			mutex_lock(&ep->mtx);
			r = ctl_locked(ep, op, fd, f, &ev, NULL);
			mutex_unlock(&ep->mtx);
		}
	}
	if (f) fput(f);
	if (ef) fput(ef);
	return r;
}

/* Linux's EP_MAX_EVENTS: more than fit in an int's worth of bytes is EINVAL */
#define EP_MAX_EVENTS ((int)(0x7fffffff / sizeof(linux_epoll_event_t)))

static long epoll_wait_fd(int epfd, linux_epoll_event_t *uev, int max, uint64_t end)
{
	if (max <= 0 || max > EP_MAX_EVENTS) return -EINVAL;
	if (uev && !access_ok(uev, (size_t)max * sizeof(*uev))) return -EFAULT;
	vfs_file_t *f = fget(task_current()->fds, epfd);
	if (!f) return -EBADF;
	struct epoll *ep = file_epoll(f);
	long r = ep ? epoll_wait_until(ep, uev, max, end) : -EINVAL;
	fput(f);
	return r;
}

long sys_epoll_pwait(int epfd, linux_epoll_event_t *uev, int max, int timeout_ms, void *sigmask, size_t sigsetsize)
{
	long r = wait_mask_enter(sigmask, sigsetsize);
	return r ? r : wait_mask_leave(epoll_wait_fd(epfd, uev, max, wait_end_ms(timeout_ms)));
}

/* epoll_pwait2: a timespec instead of milliseconds (NULL waits forever), kept in
 * nanoseconds, so a short wait is neither a poll nor rounded to a tick */
long sys_epoll_pwait2(int epfd, linux_epoll_event_t *uev, int max, const linux_timespec_t *uts, void *sigmask, size_t sigsetsize)
{
	uint64_t end;
	long r = wait_end_user(&end, uts);
	if (!r) r = wait_mask_enter(sigmask, sigsetsize);
	return r ? r : wait_mask_leave(epoll_wait_fd(epfd, uev, max, end));
}
