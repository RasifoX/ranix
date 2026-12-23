/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Priority-inheritance futexes: FUTEX_LOCK_PI, LOCK_PI2, TRYLOCK_PI, UNLOCK_PI,
 * WAIT_REQUEUE_PI, CMP_REQUEUE_PI (PTHREAD_PRIO_INHERIT mutexes). Included by
 * kernel/syscall.c after syscall_proc.c, whose hash table and lock it uses.
 *
 * The word holds the owner's tid; user space takes and drops an uncontended lock
 * with one compare-and-swap. Once someone waits, FUTEX_WAITERS is set and both
 * sides come here. A waiter (futex_q, pi = PI_LOCK) knows the task that owns the
 * lock and hangs on that task's pi_waiters list, so that:
 *  - the owner runs at the highest real-time priority waiting for it, and so does
 *    whoever the owner itself waits for (pi_adjust walks the chain);
 *  - unlock hands the lock to the highest-priority waiter, first come first
 *    served among equals: the word already names it when it wakes;
 *  - an owner that exits leaves its waiters with owner NULL, and the first of
 *    them takes the lock with FUTEX_OWNER_DIED set.
 * All of it is under futex_pi_lock, held with page faults off (pi_lock_take):
 * the chains run from lock to lock and task to task, and only contended PI locks
 * come here. The waiters hang in the same buckets as plain ones (syscall_proc.c),
 * whose lists need the bucket's lock as well, inside futex_pi_lock; a PI waiter
 * leaves its bucket only under futex_pi_lock. The word is changed only by
 * user_cas32; a word not in fails under the lock, is faulted in outside it
 * (pi_touch) and tried again. */

enum { PI_NONE = 0, PI_LOCK, PI_REQUEUE };   /* futex_q.pi; PI_REQUEUE: WAIT_REQUEUE_PI, not moved yet */

#define PI_CHAIN_MAX 1024   /* Linux max_lock_depth */

static spinlock_t futex_pi_lock = SPINLOCK_INIT;
static uint64_t   pi_seq;     /* arrival order */

static uint64_t pi_lock_take(void)
{
	uint64_t f = spin_lock_irq(&futex_pi_lock);
	pagefault_disable();
	return f;
}

static void pi_lock_drop(uint64_t f)
{
	pagefault_enable();
	spin_unlock_irq(&futex_pi_lock, f);
}

static int pi_before(const futex_q_t *a, const futex_q_t *b)
{
	int pa = sched_rt_prio(a->task), pb = sched_rt_prio(b->task);
	return pa != pb ? pa > pb : a->seq < b->seq;
}

/* the first in line on a word, of one kind; *n, if given, how many there are */
static futex_q_t *pi_top(void *mm, uint32_t *key, int kind, int *n)
{
	futex_q_t *top = NULL;
	int c = 0;
	struct futex_bkt *b = futex_bucket(mm, key);
	spin_lock(&b->lock);
	for (futex_q_t *q = b->first; q; q = q->next) {
		if (q->mm != mm || q->uaddr != key || q->pi != kind) continue;
		c++;
		if (!top || pi_before(q, top)) top = q;
	}
	spin_unlock(&b->lock);
	if (n) *n = c;
	return top;
}

static void pi_set_owner(futex_q_t *q, process_t *owner)
{
	if (q->owner == owner) return;
	if (q->owner) {
		futex_q_t **pp = &q->owner->pi_waiters;
		while (*pp != q) pp = &(*pp)->onext;
		*pp = q->onext;
	}
	q->owner = owner;
	q->onext = NULL;
	if (owner) { q->onext = owner->pi_waiters; owner->pi_waiters = q; }
}

/* p's waiters changed, or their priorities did: what it inherits, and what the
 * task it waits for inherits from it, and so on. */
static void pi_adjust(process_t *p)
{
	for (int depth = 0; p && depth < PI_CHAIN_MAX; depth++) {
		int prio = 0;
		for (futex_q_t *q = p->pi_waiters; q; q = q->onext) {
			int w = sched_rt_prio(q->task);
			if (w > prio) prio = w;
		}
		if (prio == p->pi_prio) return;
		sched_set_pi_prio(p, prio);
		p = p->pi_wait ? p->pi_wait->owner : NULL;
	}
}

/* t has just got the lock: the others on the word wait for t now */
static void pi_took(process_t *t, void *mm, uint32_t *key)
{
	struct futex_bkt *b = futex_bucket(mm, key);
	spin_lock(&b->lock);
	for (futex_q_t *q = b->first; q; q = q->next)
		if (q->mm == mm && q->uaddr == key && q->pi == PI_LOCK) pi_set_owner(q, t);
	spin_unlock(&b->lock);
	pi_adjust(t);
}

/* q into the bucket of its key, and out of it */
static void pi_queue(futex_q_t *q)
{
	struct futex_bkt *b = futex_bucket(q->mm, q->uaddr);
	futex_count(b);
	spin_lock(&b->lock);
	futex_queue(b, q);
	spin_unlock(&b->lock);
}

static void pi_unqueue(futex_q_t *q)
{
	struct futex_bkt *b = q->bkt;
	if (!b) return;
	spin_lock(&b->lock);
	futex_unqueue(q);
	q->bkt = NULL;
	spin_unlock(&b->lock);
}

/* q no longer waits (it got the lock, or gave up) */
static void pi_dequeue(futex_q_t *q)
{
	pi_unqueue(q);
	pi_set_owner(q, NULL);
	q->task->pi_wait = NULL;
}

/* The task a tid in the word names. One that has passed futex_exit_pi owns
 * nothing any more; one that has not cannot pass it while futex_pi_lock is held. */
static process_t *pi_owner_lookup(uint32_t tid)
{
	pid_namespace_t *ns = current_pid_ns();
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *p = ns == &init_pid_ns ? proc_find_locked((pid_t)tid) : pidns_find(ns, (int)tid);
	if (p && p->pi_exited) p = NULL;
	spin_unlock_irq(&sched_lock, f);
	return p;
}

/* Take the lock for t, or find out whom to wait for. 1: the word now names t.
 * 0: t must wait for *owner (NULL: it died, and someone is ahead of t), and the
 * word has FUTEX_WAITERS. -EFAULT: touch the word outside the lock, try again. */
static long pi_try(uint32_t *uaddr, void *mm, uint32_t *key, process_t *t, process_t **owner)
{
	uint32_t tid = (uint32_t)task_vpid(t), cur, seen;
	if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;
	for (;;) {
		int n;
		futex_q_t *top = pi_top(mm, key, PI_LOCK, &n);
		uint32_t have = cur & FUTEX_TID_MASK;
		if (have == tid) return -EDEADLK;
		if (top && top->owner) {
			/* the word and the waiters must agree; only an owner half-way
			 * through exit leaves it without a tid, marked OWNER_DIED */
			if (have ? have != (uint32_t)task_vpid(top->owner) : !(cur & FUTEX_OWNER_DIED)) return -EINVAL;
		}
		if (top ? !top->owner : !have) {
			if (top && top->task != t && sched_rt_prio(t) <= sched_rt_prio(top->task)) { *owner = NULL; return 0; }
			uint32_t new = tid | (cur & FUTEX_OWNER_DIED) | (top ? FUTEX_OWNER_DIED : 0);
			if (n > (t->pi_wait && t->pi_wait->pi == PI_LOCK)) new |= FUTEX_WAITERS;
			if (user_cas32(uaddr, cur, new, &seen) != 0) return -EFAULT;
			if (seen == cur) return 1;
			cur = seen;
			continue;
		}
		if (!(cur & FUTEX_WAITERS)) {
			if (user_cas32(uaddr, cur, cur | FUTEX_WAITERS, &seen) != 0) return -EFAULT;
			if (seen != cur) { cur = seen; continue; }
			cur |= FUTEX_WAITERS;
		}
		if (top) { *owner = top->owner; return 0; }
		process_t *p = pi_owner_lookup(have);
		if (p && !p->vm) return -EPERM;
		if (p) { *owner = p; return 0; }
		/* gone: its robust list may have released the word just now */
		if (copy_from_user(&seen, uaddr, sizeof(seen)) != 0) return -EFAULT;
		if (seen == cur) return -ESRCH;
		cur = seen;
	}
}

/* would waiting for owner close a circle? */
static int pi_deadlock(process_t *self, process_t *owner)
{
	for (int depth = 0; owner && depth < PI_CHAIN_MAX; depth++) {
		if (owner == self) return 1;
		owner = owner->pi_wait ? owner->pi_wait->owner : NULL;
	}
	return owner != NULL;
}

/* bring the word in, writable (its own copy after a fork), without changing it */
static int pi_touch(uint32_t *uaddr) { return futex_fault_in(uaddr, 1); }

static void pi_enqueue(futex_q_t *q, void *mm, uint32_t *key, process_t *owner)
{
	q->mm = mm; q->uaddr = key; q->pi = PI_LOCK;
	pi_queue(q);
	q->task->pi_wait = q;
	pi_set_owner(q, owner);
	pi_adjust(owner);
}

/* Sleep until woken, releasing futex_pi_lock (held with flags f); back with it. */
static uint64_t pi_sleep(process_t *self, uint64_t f, int timed, int64_t end_ns)
{
	futex_sleep_mark(self, timed, end_ns);
	pi_lock_drop(f);
	arch_yield();
	f = pi_lock_take();
	futex_sleep_over(self);
	return f;
}

/* q waits for the lock at uaddr (the caller's own address of it). Called and
 * returning with futex_pi_lock held: 0 the lock is ours, else q is off the queue. */
static long pi_wait_lock(futex_q_t *q, uint32_t *uaddr, uint64_t *f, int timed, int64_t end_ns)
{
	long r = 0;
	int faults = 0;
	for (;;) {
		if (q->woken) return 0;   /* unlock handed it over, off every list */
		if (!q->owner && pi_top(q->mm, q->uaddr, PI_LOCK, NULL) == q) {
			process_t *owner;
			void *mm = q->mm;
			uint32_t *key = q->uaddr;
			r = pi_try(uaddr, mm, key, q->task, &owner);
			if (r == 1) { pi_dequeue(q); pi_took(q->task, mm, key); return 0; }
			if (r == -EFAULT && faults++ < 8) {
				pi_lock_drop(*f);
				int bad = pi_touch(uaddr);
				*f = pi_lock_take();
				if (!bad) continue;
			}
			if (r < 0) break;
		}
		if (task_has_actionable_signal()) { r = -EINTR; break; }
		if (futex_timed_out(timed, end_ns)) { r = -ETIMEDOUT; break; }
		*f = pi_sleep(q->task, *f, timed, end_ns);
	}
	process_t *owner = q->owner;
	void *mm = q->mm;
	uint32_t *key = q->uaddr;
	pi_dequeue(q);
	if (owner) pi_adjust(owner);
	else {                        /* the dead owner's lock goes to the next in line */
		futex_q_t *top = pi_top(mm, key, PI_LOCK, NULL);
		if (top) task_wake(top->task);
	}
	return r;
}

static long futex_lock_pi(process_t *self, uint32_t *uaddr, int op, linux_timespec_t *timeout, int try)
{
	int timed = 0;
	int64_t end_ns = 0;
	void *mm;
	uint32_t *key;
	long r = try ? 0 : futex_deadline(op, 9 /* an absolute time */, timeout, &end_ns, &timed);
	if (r) return r;
	for (int faults = 0; ; faults++) {
		if ((r = futex_key(self, op, uaddr, &mm, &key)) != 0) return r;
		if (pi_touch(uaddr) != 0) return -EFAULT;
		process_t *owner = NULL;
		uint64_t f = pi_lock_take();
		r = pi_try(uaddr, mm, key, self, &owner);
		if (r == 1) pi_took(self, mm, key);
		else if (r == 0 && try) r = -EWOULDBLOCK;
		else if (r == 0 && pi_deadlock(self, owner)) r = -EDEADLK;
		else if (r == 0) {
			futex_q_t q = { .task = self, .seq = ++pi_seq };
			pi_enqueue(&q, mm, key, owner);
			r = pi_wait_lock(&q, uaddr, &f, timed, end_ns);
			if (r == 0) r = 1;
		}
		pi_lock_drop(f);
		if (r == -EINTR) self->sys_nointr = 1;   /* no EINTR from here: pthread_mutex_lock has none */
		if (r != -EFAULT || faults >= 8) return r == 1 ? 0 : r;
	}
}

/* does anyone wait on the word, in whatever way? */
static int pi_any_waiter(void *mm, uint32_t *key)
{
	struct futex_bkt *b = futex_bucket(mm, key);
	futex_q_t *q;
	spin_lock(&b->lock);
	for (q = b->first; q && (q->mm != mm || q->uaddr != key); q = q->next) { }
	spin_unlock(&b->lock);
	return q != NULL;
}

static long futex_unlock_pi(process_t *self, uint32_t *uaddr, int op)
{
	void *mm;
	uint32_t *key, tid = (uint32_t)task_vpid(self), cur, seen;
	for (int faults = 0; faults < 8; faults++) {
		long r = futex_key(self, op, uaddr, &mm, &key);
		if (r) return r;
		if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;
		if ((cur & FUTEX_TID_MASK) != tid) return -EPERM;
		if (pi_touch(uaddr) != 0) return -EFAULT;
		uint64_t f = pi_lock_take();
		int n;
		futex_q_t *top = pi_top(mm, key, PI_LOCK, &n);
		/* plain waiters on a PI word: not a PI futex */
		if (top ? top->owner != self : pi_any_waiter(mm, key)) { pi_lock_drop(f); return -EINVAL; }
		uint32_t new = top ? (uint32_t)task_vpid(top->task) | (n > 1 ? FUTEX_WAITERS : 0) : 0;
		int bad;
		while ((bad = user_cas32(uaddr, cur, new, &seen)) == 0 && seen != cur) {
			cur = seen;       /* FUTEX_WAITERS came on; nobody else may take our tid out */
			if ((cur & FUTEX_TID_MASK) != tid) { pi_lock_drop(f); return -EPERM; }
		}
		if (!bad && top) {
			process_t *t = top->task;
			pi_dequeue(top);
			top->woken = 1;
			pi_took(t, mm, key);
			pi_adjust(self);
			task_wake(t);
		}
		pi_lock_drop(f);
		if (!bad) return 0;
	}
	return -EFAULT;
}

/* pthread_cond_wait on a PI mutex: sleep on uaddr, to be moved by CMP_REQUEUE_PI
 * onto the lock uaddr2 and return owning it. */
static long futex_wait_requeue_pi(process_t *self, uint32_t *uaddr, int op, uint32_t val,
                                  linux_timespec_t *timeout, uint32_t *uaddr2)
{
	int timed = 0;
	int64_t end_ns = 0;
	futex_q_t q = { .task = self, .pi = PI_REQUEUE };
	long r = futex_deadline(op, 9, timeout, &end_ns, &timed);
	if (r || (r = futex_key(self, op, uaddr2, &q.mm2, &q.uaddr2)) || (r = futex_key(self, op, uaddr, &q.mm, &q.uaddr))) return r;
	if (q.mm == q.mm2 && q.uaddr == q.uaddr2) return -EINVAL;
	uint32_t cur;
	uint64_t f;
	for (int faults = 0; ; faults++) {
		if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;
		f = pi_lock_take();
		if (copy_from_user(&cur, uaddr, sizeof(cur)) == 0) break;
		pi_lock_drop(f);
		if (faults >= 8) return -EFAULT;
	}
	if (cur != val) { pi_lock_drop(f); return -EAGAIN; }
	q.seq = ++pi_seq;
	pi_queue(&q);
	while (!q.woken && q.pi == PI_REQUEUE) {
		if (task_has_actionable_signal()) r = -EINTR;
		else if (futex_timed_out(timed, end_ns)) r = -ETIMEDOUT;
		if (r) { pi_unqueue(&q); break; }
		f = pi_sleep(self, f, timed, end_ns);
	}
	int moved = q.pi == PI_LOCK;
	if (!r && moved) r = pi_wait_lock(&q, uaddr2, &f, timed, end_ns);
	pi_lock_drop(f);
	if (r == -EINTR && moved) return -EWOULDBLOCK;   /* uaddr changed meanwhile: a restart could not wait again */
	if (r == -EINTR) self->sys_nointr = 1;
	return r;
}

/* Broadcast for the above: the first waiter gets the lock uaddr2 if it is free,
 * the rest, up to nr_req, queue for it. Answers how many left uaddr. */
static long futex_cmp_requeue_pi(process_t *self, uint32_t *uaddr, int op, int nr_wake, int nr_req,
                                 uint32_t *uaddr2, uint32_t val)
{
	void *mm, *mm2;
	uint32_t *key, *key2, cur;
	if (nr_wake != 1 || nr_req < 0) return -EINVAL;
	long done = 0;
	for (int faults = 0; ; faults++) {
		long r = futex_key(self, op, uaddr, &mm, &key);
		if (r || (r = futex_key(self, op, uaddr2, &mm2, &key2)) != 0) return r;
		if (mm == mm2 && key == key2) return -EINVAL;
		if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0 || pi_touch(uaddr2) != 0) return -EFAULT;
		uint64_t f = pi_lock_take();
		if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) r = -EFAULT;
		else if (!done && cur != val) r = -EAGAIN;
		while (!r && done < (long)nr_wake + nr_req) {
			futex_q_t *q = pi_top(mm, key, PI_REQUEUE, NULL);
			if (!q) break;
			if (q->mm2 != mm2 || q->uaddr2 != key2) { r = -EINVAL; break; }
			process_t *owner = NULL;
			r = pi_try(uaddr2, mm2, key2, q->task, &owner);
			if (r == 0 && pi_deadlock(q->task, owner)) r = -EDEADLK;
			if (r < 0) break;
			pi_unqueue(q);
			if (r == 1) { q->woken = 1; pi_took(q->task, mm2, key2); task_wake(q->task); }
			else        { pi_enqueue(q, mm2, key2, owner); }
			r = 0;
			done++;
		}
		pi_lock_drop(f);
		if (r != -EFAULT || faults >= 8) return done ? done : r;
	}
}

static long futex_pi_op(process_t *self, uint32_t *uaddr, int op, int cmd, uint32_t val,
                        linux_timespec_t *timeout, uint32_t *uaddr2, uint32_t val3)
{
	switch (cmd) {
	case FUTEX_LOCK_PI:        return futex_lock_pi(self, uaddr, op | FUTEX_CLOCK_REALTIME, timeout, 0);
	case FUTEX_LOCK_PI2:       return futex_lock_pi(self, uaddr, op, timeout, 0);
	case FUTEX_TRYLOCK_PI:     return futex_lock_pi(self, uaddr, op, NULL, 1);
	case FUTEX_UNLOCK_PI:      return futex_unlock_pi(self, uaddr, op);
	case FUTEX_WAIT_REQUEUE_PI: return futex_wait_requeue_pi(self, uaddr, op, val, timeout, uaddr2);
	default: return futex_cmp_requeue_pi(self, uaddr, op, (int)val, (int)(uintptr_t)timeout, uaddr2, val3);
	}
}

/* p is exiting, its robust list done: the PI locks others wait for go to them */
void futex_exit_pi(process_t *p)
{
	uint64_t f = pi_lock_take();
	p->pi_exited = 1;
	while (p->pi_waiters) {
		futex_q_t *q = p->pi_waiters;
		pi_set_owner(q, NULL);
		task_wake(q->task);   /* the first in line takes it, the others sleep on */
	}
	pi_adjust(p);
	pi_lock_drop(f);
}

void futex_exec(process_t *p)
{
	futex_exit_robust(p);
	p->robust_list = NULL;   /* an address of the image that goes away */
	futex_exit_pi(p);
	p->pi_exited = 0;
}

void futex_pi_reprio(process_t *p)
{
	uint64_t f = pi_lock_take();
	if (p->pi_wait) pi_adjust(p->pi_wait->owner);
	pi_lock_drop(f);
}
