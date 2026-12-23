/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * POSIX per-process timers (timer_create and friends), and the service thread that
 * ends them and the timerfds (syscall_event.c). Expiry is not in the tick: posting
 * a signal allocates. Times are kept on the monotonic clock, so an absolute
 * CLOCK_REALTIME time is converted when set; a later settimeofday does not move an
 * armed timer.
 *
 * A process that makes timers has a ptimer_proc: its timers by id, how many there
 * are and the next id. Whatever is armed, anybody's, is in one queue by when to look
 * at it, so the service touches what is due and nothing else, however many there
 * are. It sleeps to the first of them on the one-shot timer (a tick where there is
 * none) and is woken only for something sooner than it sleeps to.
 *
 * A periodic timer that is due again while its signal still waits, or its timerfd is
 * unread, is parked: out of the queue until the signal is delivered or the timerfd
 * read, when what it missed is counted from the clock, as on Linux. One of a
 * nanosecond that nobody attends to kept the service busy for good.
 */
#include <kernel/sync.h>
#include <kernel/ktimer.h>
#include <kernel/lib/timeq.h>

#define NS            1000000000ULL
#define PTIMER_LOOK   10000000ULL   /* ns: how often what nothing tells of is looked at */
#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_   1
#define SIGEV_THREAD_ 2   /* a signal to the process; the thread is libc's business */
#define SIGEV_THREAD_ID_ 4

/* an object in a tree of them by number */
struct by_id { struct avl_node n; int id; };

typedef struct {
	struct by_id node;        /* among its process's, by timer_t */
	struct timeq_node look;   /* in ptimer_q while armed and not parked */
	pid_t    tgid, tid;       /* tid: SIGEV_THREAD_ID's target, else 0 */
	int      sig, notify, clock;
	uint64_t value;           /* si_value */
	pid_t    cpu_tid;         /* a CPU-time timer: the thread (clock 3) or process (2) whose time counts */
	uint8_t  cpu_user;        /* CPUCLOCK_VIRT: user time only */
	uint8_t  posted;          /* its signal is, and not yet delivered */
	uint8_t  parked;          /* came due while its signal waited: goes on when that is delivered */
	uint8_t  again;           /* its signal is still to be posted: there was no memory */
	uint64_t cpu_seen;        /* a CPU-time timer's clock when last looked at */
	uint64_t next_ns;         /* on the timer's clock (monotonic, or CPU time); 0 = disarmed */
	uint64_t interval_ns;
	int      overrun;         /* timer_getoverrun: the count its last delivered signal carried */
	int      overrun_acc;     /* expiries missed since its signal was queued */
	uint32_t gen;             /* its setting: each timer_settime moves it; a signal carries the one it fired in */
} ptimer_t;

struct ptimer_proc {
	struct by_id node;        /* in ptimer_procs, by tgid */
	struct avl_root timers;
	int count, next_id;
};

typedef struct { int64_t sec, nsec; } kts_t;
typedef struct { kts_t interval, value; } kits_t;

static struct avl_root ptimer_procs;       /* all of these under ptimer_lock, which nests inside sched_lock */
static struct timeq    ptimer_q;
static spinlock_t      ptimer_lock = SPINLOCK_INIT;
static process_t      *ptimer_task;        /* the service */
static uint64_t        ptimer_until;       /* it sleeps to this; 0: it is awake */
static int             ptimer_kick;        /* something was armed since it last began to look */
static int             ptimer_told;        /* it is to wake: asked under sched_lock as it goes to sleep, so set before task_wake */

static struct by_id *by_id_find(const struct avl_root *r, int id)
{
	struct avl_node *c = r->node;
	while (c && avl_entry(c, struct by_id, n)->id != id)
		c = id > avl_entry(c, struct by_id, n)->id ? c->right : c->left;
	return c ? avl_entry(c, struct by_id, n) : NULL;
}

/* 0: the number is taken */
static int by_id_add(struct avl_root *r, struct by_id *b)
{
	struct avl_node *parent = NULL, *c = r->node;
	int right = 0;
	while (c) {
		int id = avl_entry(c, struct by_id, n)->id;
		if (id == b->id) return 0;
		parent = c;
		right = b->id > id;
		c = right ? c->right : c->left;
	}
	avl_link(r, &b->n, parent, right, NULL);
	return 1;
}

/* Process tgid's timers, and its timer id; NULL if there are none. ptimer_lock held. */
static struct ptimer_proc *ptimer_proc_of(pid_t tgid)
{
	struct by_id *b = by_id_find(&ptimer_procs, (int)tgid);
	return b ? avl_entry(b, struct ptimer_proc, node) : NULL;
}

static ptimer_t *ptimer_of(pid_t tgid, int id)
{
	struct ptimer_proc *pp = ptimer_proc_of(tgid);
	struct by_id *b = pp ? by_id_find(&pp->timers, id) : NULL;
	return b ? avl_entry(b, ptimer_t, node) : NULL;
}

static ptimer_t *ptimer_find(int id) { return ptimer_of(task_current()->tgid, id); }

/* t leaves its process and the queue; the caller frees it. ptimer_lock held. */
static void ptimer_unlink(struct ptimer_proc *pp, ptimer_t *t)
{
	timeq_del(&ptimer_q, &t->look);
	avl_erase(&pp->timers, &t->node.n, NULL);
	pp->count--;
}

/* s seconds and n nanoseconds, neither negative, in nanoseconds: at most 2^63 - 1, as
 * Linux. "Never" given as the largest time_t wrapped, and was over at once. */
static uint64_t ns_capped(int64_t s, int64_t n)
{
	const uint64_t max = ~0ULL >> 1;
	return (uint64_t)s >= max / NS ? max : (uint64_t)s * NS + (uint64_t)n;
}

static uint64_t ptimer_now(void)
{
	int64_t s, n;
	mono_time(&s, &n);
	return (uint64_t)s * NS + (uint64_t)n;
}

/* CPU-time timers (CLOCK_PROCESS_CPUTIME_ID 2, CLOCK_THREAD_CPUTIME_ID 3), as
 * Linux: they run on the process's or the thread's CPU time. timer_create
 * refused both (LTP timer_settime01-03). CPU time has no instant on the
 * monotonic clock to sleep to: such a timer is looked at again when its end can
 * come at the soonest (ptimer_queue). Read without ptimer_lock: sched_lock. */
static int ptimer_is_cpu(int clock) { return clock == 2 || clock == 3; }

static uint64_t ptimer_cpu_now(int clock, pid_t who, int user)
{
	process_t *p = proc_get(who);
	uint64_t ticks = p ? cpu_ticks_of(p, clock == 2, user) : 0;
	proc_put(p);
	return ticks * (NS / TIMER_HZ);
}

/* The same for a caller that holds sched_lock. */
static uint64_t ptimer_cpu_now_locked(const ptimer_t *t)
{
	process_t *p = task_peek_locked(t->cpu_tid);
	return p && p->magic == PROC_MAGIC ? cpu_ticks_locked(p, t->clock == 2, t->cpu_user) * (NS / TIMER_HZ) : 0;
}

/* now on timer id's clock: CPU time for a CPU-time timer, else monotonic */
static uint64_t ptimer_clock_now(int id)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	int clock = t ? t->clock : 1;
	pid_t who = t ? t->cpu_tid : 0;
	int user = t ? t->cpu_user : 0;
	spin_unlock_irq(&ptimer_lock, f);
	return ptimer_is_cpu(clock) ? ptimer_cpu_now(clock, who, user) : ptimer_now();
}

static void ptimer_thread(void);

/* The service runs from the first timer_create, timerfd_create or limit on CPU time
 * on. -ENOMEM: it cannot, and a timer would never end. */
static int ptimer_service_start(void)
{
	static mutex_t starting = MUTEX_INIT;
	static int started;
	if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return 0;
	mutex_lock(&starting);
	if (!started && proc_create("ptimer", ptimer_thread) > 0) __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
	mutex_unlock(&starting);
	return started ? 0 : -ENOMEM;
}

/* Something comes due at `at` that did not before: must the service be woken, not to
 * sleep past it? ptimer_lock held. */
static int ptimer_sooner(uint64_t at)
{
	int wake = at < ptimer_until;
	if (wake) {
		ptimer_until = 0;
		ptimer_told = 1;
	}
	ptimer_kick = 1;
	return wake;
}

static void ptimer_service_by(uint64_t at)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	int wake = ptimer_sooner(at);
	spin_unlock_irq(&ptimer_lock, f);
	if (wake) task_wake(ptimer_task);
}

/* The service looks at once: at a leap second that is due, or a limit. */
static void ptimer_service_kick(void)
{
	if (!ptimer_service_start()) ptimer_service_by(0);
}

/* RLIMIT_CPU, as Linux: past the soft limit a process gets SIGXCPU, once a CPU
 * second, and at the hard limit SIGKILL. The limits were stored and never
 * acted on (LTP setrlimit06: no signal). Checked here once a second for the
 * group leaders with a finite limit; the scan reads CPU time outside the
 * scheduler lock it collects them under. */
/* A finite RLIMIT_CPU was set: the service wakes each second until a scan,
 * begun after the last setrlimit, finds nothing to watch. */
static uint32_t ptimer_rlim_gen, ptimer_rlim_idle;

void ptimer_rlimit_kick(void)
{
	__atomic_add_fetch(&ptimer_rlim_gen, 1, __ATOMIC_ACQ_REL);
	ptimer_service_kick();
}

/* how many processes it watched: none, and the second-by-second wakeup stops */
static int rlimit_cpu_scan(void)
{
	pid_t pids[64];
	int watched = 0, from = 0, n;
	do {
		n = 0;
		uint64_t f = spin_lock_irq(&sched_lock);
		for (int i; n < 64 && (i = task_next(from)) >= 0; from = i + 1) {
			process_t *q = task_peek_locked(i);
			if (q && q->magic == PROC_MAGIC && q->state != PROC_DEAD && q->pid == q->tgid &&
			    q->rlim_set && q->rlim_cur[RLIMIT_CPU] != RLIM_INFINITY)
				pids[n++] = (pid_t)q->pid;
		}
		spin_unlock_irq(&sched_lock, f);
		for (int i = 0; i < n; i++) {
			process_t *p = proc_get(pids[i]);
			if (!p) continue;
			uint64_t s = cpu_ticks_of(p, 1, 0) / TIMER_HZ;
			if (p->rlim_max[RLIMIT_CPU] != RLIM_INFINITY && s >= p->rlim_max[RLIMIT_CPU]) {
				task_signal_group(p, SIGKILL);
			} else if (s >= p->rlim_cur[RLIMIT_CPU] && s > p->xcpu_sent) {
				p->xcpu_sent = (uint32_t)s;
				task_signal_group(p, SIGXCPU);
			}
			proc_put(p);
		}
		watched += n;
	} while (n == 64);
	return watched;
}

/* Queue t by when to look at it next, or take it out when it is not armed; one without
 * a signal is in no queue, who asks for it brings it up to date. Its own clock is at
 * `own`. The end of a CPU-time timer cannot come sooner than with every CPU on its
 * process, or its thread on one: it is looked at then, and one whose process stands
 * still every PTIMER_LOOK, as nothing tells when that goes on. Returns the time, ~0
 * for none. ptimer_lock held. */
static uint64_t ptimer_queue(ptimer_t *t, uint64_t now, uint64_t own)
{
	uint64_t at = t->next_ns;
	if (!at || t->notify == SIGEV_NONE_) {
		timeq_del(&ptimer_q, &t->look);
		return ~0ULL;
	}
	if (ptimer_is_cpu(t->clock)) {
		uint64_t left = at > own ? at - own : 0, least = own == t->cpu_seen ? PTIMER_LOOK : NS / TIMER_HZ;
		if (t->clock == 2) left /= (unsigned)smp_ncpus;
		t->cpu_seen = own;
		at = now + (left > least ? left : least);
	}
	timeq_set(&ptimer_q, &t->look, at);
	return at;
}

/* t's clock is at `own`: on to its first expiry after that. How many went by. */
static uint64_t ptimer_forward(ptimer_t *t, uint64_t own)
{
	if (!t->next_ns || t->next_ns > own) return 0;
	uint64_t n = 1;
	if (t->interval_ns) n += (own - t->next_ns) / t->interval_ns;
	t->next_ns = t->interval_ns ? t->next_ns + n * t->interval_ns : 0;
	return n;
}

static void ptimer_missed(ptimer_t *t, uint64_t n)
{
	n += (uint64_t)t->overrun_acc;
	t->overrun_acc = n > 0x7fffffff ? 0x7fffffff : (int)n;
}

/* Post the signal of t, a copy of a timer that fired. One that was not posted has no
 * delivery for the timer to wait for. Without memory for it the timer is looked at
 * again soon; ignored, it goes on, a tick from now at the soonest, as on Linux: one of
 * a few ns would keep this thread running for nobody. */
static void ptimer_post(const ptimer_t *t)
{
	process_t *p = proc_get(t->tid ? t->tid : t->tgid);
	int r = p && p->tgid == t->tgid ? task_signal_timer(p, t->sig, t->node.id, t->gen, t->value, t->tid != 0) : 0;
	proc_put(p);
	if (r != -EAGAIN && r != 1) return;
	uint64_t at = ptimer_now() + (r == 1 ? NS / TIMER_HZ : PTIMER_LOOK);
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *o = ptimer_of(t->tgid, t->node.id);
	if (o && o->gen == t->gen) {
		o->posted = 0;
		o->again = r != 1;
		if (o->again || (o->look.queued && o->look.at < at)) timeq_set(&ptimer_q, &o->look, at);
	}
	spin_unlock_irq(&ptimer_lock, f);
}

/* Every timer that is due by now, one after another. There may be thousands. */
static void ptimer_run_due(uint64_t now, struct timer_turn *turn)
{
	for (;; timer_turn_more(turn)) {
		ptimer_t c;
		int post = 0;
		uint64_t own = now;
		uint64_t f = spin_lock_irq(&ptimer_lock);
		struct timeq_node *n = timeq_due(&ptimer_q, now);
		ptimer_t *t = n ? avl_entry(n, ptimer_t, look) : NULL;
		if (t && ptimer_is_cpu(t->clock)) {   /* its clock is read without the lock */
			c = *t;
			spin_unlock_irq(&ptimer_lock, f);
			own = ptimer_cpu_now(c.clock, c.cpu_tid, c.cpu_user);
			f = spin_lock_irq(&ptimer_lock);
			t = ptimer_of(c.tgid, c.node.id);
			if (!t || t->gen != c.gen) { spin_unlock_irq(&ptimer_lock, f); continue; }
		}
		if (t && t->posted) {
			t->parked = 1;
			timeq_del(&ptimer_q, &t->look);
		} else if (t) {
			uint64_t times = ptimer_forward(t, own);
			post = times || t->again;
			if (times && !t->again) {   /* the first is the signal's own */
				t->overrun_acc = 0;
				times--;
			}
			ptimer_missed(t, times);
			t->again = 0;
			t->posted = post;
			ptimer_queue(t, now, own);
			c = *t;
		}
		spin_unlock_irq(&ptimer_lock, f);
		if (!t) return;
		if (post) ptimer_post(&c);
	}
}

static void ptimer_thread(void)
{
	uint64_t limits_at = 0;
	struct timer_turn turn = { 0 };
	timer_turn_new(&turn);
	ptimer_task = task_current();   /* nobody wakes it before it sleeps */
	for (;; timer_turn_more(&turn)) {   /* a timer of a few ns, its signals taken at once, never lets it sleep */
		uint64_t f = spin_lock_irq(&ptimer_lock);
		ptimer_kick = 0;
		ptimer_until = 0;
		spin_unlock_irq(&ptimer_lock, f);
		ntp_leap_check();   /* a leap second steps the clock even with nobody reading it */
		uint64_t now = ptimer_now();
		if (now >= limits_at) {
			limits_at = now + NS;
			uint32_t g = __atomic_load_n(&ptimer_rlim_gen, __ATOMIC_ACQUIRE);
			ptimer_rlim_idle = rlimit_cpu_scan() ? g - 1 : g;   /* only this thread writes it */
		}
		uint64_t until = timerfd_run_due(now, &turn);
		ptimer_run_due(now, &turn);
		/* RLIMIT_CPU is looked at each second whatever else is due: a timerfd
		 * minutes away set the sleep, and on Casper setrlimit06's child spun
		 * its 20 s without a signal */
		if (__atomic_load_n(&ptimer_rlim_gen, __ATOMIC_ACQUIRE) != ptimer_rlim_idle && limits_at < until)
			until = limits_at;
		if (__atomic_load_n(&g_leap_at, __ATOMIC_ACQUIRE) && now + NS / 10 < until)
			until = now + NS / 10;   /* a leap second due: look 10 times a second */
		now = ptimer_now();
		f = spin_lock_irq(&ptimer_lock);
		if (timeq_next(&ptimer_q) < until) until = timeq_next(&ptimer_q);
		/* Armed since the look began, or due meanwhile: once more. Else sleep, unless
		 * whoever arms something sooner has said so by then. */
		if (ptimer_kick || until <= now) {
			spin_unlock_irq(&ptimer_lock, f);
			continue;
		}
		ptimer_until = until;
		ptimer_told = 0;
		spin_unlock_irq(&ptimer_lock, f);
		task_sleep_flag_until_ns(&ptimer_told, until == ~0ULL ? 0 : until);
		timer_turn_new(&turn);
	}
}

/* exec and the end of a process take their timers with them. Its last thread calls
 * this, so a process sees without the lock that it has none when nobody has. */
void ptimer_drop(pid_t tgid)
{
	if (!__atomic_load_n(&ptimer_procs.node, __ATOMIC_RELAXED)) return;
	uint64_t f = spin_lock_irq(&ptimer_lock);
	struct ptimer_proc *pp = ptimer_proc_of(tgid);
	if (pp) avl_erase(&ptimer_procs, &pp->node.n, NULL);
	for (struct avl_node *n; pp && (n = pp->timers.node); ) {
		ptimer_t *t = avl_entry(avl_entry(n, struct by_id, n), ptimer_t, node);
		ptimer_unlink(pp, t);
		kfree(t);
	}
	spin_unlock_irq(&ptimer_lock, f);
	if (pp) kfree(pp);
}

static long sys_timer_delete(int id);

/* Linux's encoded CPU clock (clock_getcpuclockid, pthread_getcpuclockid; glibc's
 * timer_create also passes CLOCK_PROCESS_CPUTIME_ID as -6 and the thread one as
 * -2): ~pid << 3, 4 for a thread, then PROF 0, VIRT 1 or SCHED 2. Pid 0 is the
 * caller. Becomes clock 2 or 3 and the global pid whose time counts. */
static int ptimer_cpu_clock(int clk, process_t *me, pid_t *who, uint8_t *user)
{
	if ((clk & 3) == 3) return -EINVAL;
	int thread = (clk & 4) != 0;
	pid_t nr = (pid_t)~(clk >> 3);
	*user = (clk & 3) == 1;
	if (!nr) { *who = thread ? (pid_t)me->pid : me->tgid; return thread ? 3 : 2; }
	process_t *t = proc_get_user(nr);
	if (!t) return -EINVAL;
	int ok = thread ? t->tgid == me->tgid : (pid_t)t->pid == t->tgid;
	*who = (pid_t)t->pid;
	proc_put(t);
	return ok ? (thread ? 3 : 2) : -EINVAL;
}

static long sys_timer_create(int clk, const void *usev, int *uid)
{
	pid_t cpu_who = 0;
	uint8_t cpu_user = 0;
	if (clk < 0) {
		clk = ptimer_cpu_clock(clk, task_current(), &cpu_who, &cpu_user);
		if (clk < 0) return clk;
	}
	if (clk != CLOCK_REALTIME && clk != CLOCK_MONOTONIC && clk != CLOCK_BOOTTIME && clk != CLOCK_TAI &&
	    !ptimer_is_cpu(clk))
		return -EINVAL;
	/* struct sigevent: union sigval is a pointer wide, so signo sits at 4 on a
	 * 32-bit ABI (mips o32) and at 8 on a 64-bit one. Read as the 64-bit
	 * layout, the modem's timers took sigev_notify for the signal number and
	 * never fired. */
	struct { union { int i; void *p; } value; int sig, notify, tid; } ev;
	process_t *p = task_current();
	if (usev) {
		if (copy_from_user(&ev, usev, sizeof(ev)) != 0) return -EFAULT;
		if (ev.notify != SIGEV_SIGNAL_ && ev.notify != SIGEV_NONE_ && ev.notify != SIGEV_THREAD_ &&
		    ev.notify != SIGEV_THREAD_ID_)
			return -EINVAL;
		if (ev.notify != SIGEV_NONE_ && (ev.sig <= 0 || ev.sig > NSIG)) return -EINVAL;
		if (ev.notify == SIGEV_THREAD_ID_) {
			process_t *t = proc_get_user(ev.tid);
			int ok = t && t->tgid == p->tgid;
			pid_t global = t ? (pid_t)t->pid : 0;
			proc_put(t);
			if (!ok) return -EINVAL;
			ev.tid = global;
		}
	}
	/* its place counts against RLIMIT_SIGPENDING, as Linux: its signal can then
	 * always be queued */
	uint64_t max = p->rlim_set ? p->rlim_cur[RLIMIT_SIGPENDING] : SIGQUEUE_MAX;
	if (max > SIGQUEUE_HARD) max = SIGQUEUE_HARD;
	if (ptimer_service_start()) return -EAGAIN;
	ptimer_t *t = kmalloc(sizeof(*t));
	struct ptimer_proc *pp, *made = kmalloc(sizeof(*made));
	if (!t || !made) {
		if (t) kfree(t);
		if (made) kfree(made);
		return -EAGAIN;
	}
	memset(t, 0, sizeof(*t));
	memset(made, 0, sizeof(*made));
	t->tgid = p->tgid;
	t->clock = clk;
	/* the creating thread or its process, unless the clock named another */
	t->cpu_tid = cpu_who ? cpu_who : (clk == 3 ? (pid_t)p->pid : p->tgid);
	t->cpu_user = cpu_user;
	t->notify = usev ? ev.notify : SIGEV_SIGNAL_;
	t->sig = usev ? ev.sig : SIGALRM;
	t->tid = (usev && ev.notify == SIGEV_THREAD_ID_) ? ev.tid : 0;
	int id = -1;
	uint64_t f = spin_lock_irq(&ptimer_lock);
	pp = ptimer_proc_of(p->tgid);
	if (!pp) {
		pp = made;
		made = NULL;
		pp->node.id = (int)p->tgid;
		by_id_add(&ptimer_procs, &pp->node);
	}
	if ((uint64_t)pp->count < max) {
		do {   /* the next that is free: they go round after 2^31 */
			id = t->node.id = pp->next_id;
			pp->next_id = id == 0x7fffffff ? 0 : id + 1;
		} while (!by_id_add(&pp->timers, &t->node));
		pp->count++;
		t->value = usev ? (uint64_t)(uintptr_t)ev.value.p : (uint64_t)id;
	}
	spin_unlock_irq(&ptimer_lock, f);
	if (made) kfree(made);
	if (id < 0) { kfree(t); return -EAGAIN; }
	if (copy_to_user(uid, &id, sizeof(id)) != 0) { sys_timer_delete(id); return -EFAULT; }
	return 0;
}

/* t's setting, its clock at now. One that the service does not look at is brought up
 * to date, as Linux. A nanosecond is left to one that is due: 0 means disarmed. */
static void ptimer_read(ptimer_t *t, uint64_t now, kits_t *o)
{
	if (t->notify == SIGEV_NONE_ || t->parked) ptimer_missed(t, ptimer_forward(t, now));
	uint64_t left = t->next_ns > now ? t->next_ns - now : (t->next_ns ? 1 : 0);
	o->interval.sec = (int64_t)(t->interval_ns / NS);
	o->interval.nsec = (int64_t)(t->interval_ns % NS);
	o->value.sec = (int64_t)(left / NS);
	o->value.nsec = (int64_t)(left % NS);
}

static long sys_timer_settime(int id, int flags, const kits_t *unew, kits_t *uold)
{
	kits_t n, o;
	if (!unew) return -EINVAL;   /* no new setting is EINVAL, as Linux, not EFAULT (LTP timer_settime02) */
	if (copy_from_user(&n, unew, sizeof(n)) != 0) return -EFAULT;
	if (n.value.sec < 0 || n.value.nsec < 0 || n.value.nsec >= (int64_t)NS ||
	    n.interval.sec < 0 || n.interval.nsec < 0 || n.interval.nsec >= (int64_t)NS) return -EINVAL;
	uint64_t now = ptimer_clock_now(id);   /* the timer's own clock */
	uint64_t val = ns_capped(n.value.sec, n.value.nsec);
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	if (!t) { spin_unlock_irq(&ptimer_lock, f); return -EINVAL; }
	ptimer_read(t, now, &o);
	if (val && (flags & 1 /* TIMER_ABSTIME */)) {
		uint64_t base = now;
		if (t->clock == CLOCK_REALTIME || t->clock == CLOCK_TAI) {
			int64_t s, ns;
			real_time(&s, &ns);
			if (t->clock == CLOCK_TAI) s += clock_tai_offset();
			base = (uint64_t)s * NS + (uint64_t)ns;
		} else if (t->clock == CLOCK_BOOTTIME) {   /* + the time spent in suspend */
			int64_t bs, bn;
			clock_boot_offset(&bs, &bn);
			base += (uint64_t)bs * NS + (uint64_t)bn;
		}
		base += (uint64_t)timens_offset_ns(t->clock);   /* now on the namespace's clock, as val is */
		/* in the past, it expired then, and a periodic timer has missed every
		 * interval since, as Linux counts them (LTP timer_settime03: a start
		 * 3 s back at 1 ns wants the overrun capped at INT_MAX; taken as now,
		 * Ranix counted a few thousand) */
		if (val > base) val = now + (val - base);
		else            val = base - val < now ? now - (base - val) : 1;
	} else if (val) {
		val += now;
	}
	int was = t->posted;
	uint32_t old = t->gen++;
	t->next_ns = val;
	t->interval_ns = val ? ns_capped(n.interval.sec, n.interval.nsec) : 0;
	t->overrun = 0;
	t->overrun_acc = 0;
	t->posted = 0;
	t->parked = 0;
	t->again = 0;
	uint64_t at = ptimer_queue(t, ptimer_now(), now);
	spin_unlock_irq(&ptimer_lock, f);
	if (was) task_signal_timer_drop(task_current()->tgid, id, old);   /* the old setting's, not yet delivered */
	if (at != ~0ULL) ptimer_service_by(at);
	if (uold && copy_to_user(uold, &o, sizeof(o)) != 0) return -EFAULT;
	return 0;
}

static long sys_timer_gettime(int id, kits_t *ucur)
{
	kits_t o;
	uint64_t now = ptimer_clock_now(id);
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	if (!t) { spin_unlock_irq(&ptimer_lock, f); return -EINVAL; }
	ptimer_read(t, now, &o);
	spin_unlock_irq(&ptimer_lock, f);
	return copy_to_user(ucur, &o, sizeof(o)) == 0 ? 0 : -14;
}

/* The signal of process tgid's timer id, fired in setting gen, is off the queue (the
 * signal code, under sched_lock): the expiries it missed meanwhile become its count,
 * for its siginfo and for timer_getoverrun, and the timer goes on. -1: the timer was
 * set again or deleted since it fired, and the signal is dropped, as Linux. */
int ptimer_delivered(pid_t tgid, int id, uint32_t gen)
{
	int r = -1, wake = 0;
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_of(tgid, id);
	if (t && t->gen == gen) {
		t->posted = 0;
		if (t->parked) {
			t->parked = 0;
			uint64_t now = ptimer_now(), own = ptimer_is_cpu(t->clock) ? ptimer_cpu_now_locked(t) : now;
			ptimer_missed(t, ptimer_forward(t, own));
			wake = ptimer_sooner(ptimer_queue(t, now, own));
		}
		r = t->overrun = t->overrun_acc;
		t->overrun_acc = 0;
	}
	spin_unlock_irq(&ptimer_lock, f);
	if (wake) task_wake_locked(ptimer_task);
	return r;
}

/* May it still be queued (the signal code, under sched_lock)? Not when the timer was
 * set again or deleted since it fired: whoever did that looked for its signal to drop,
 * and it was not there yet. A firing decided just before a timer_settime posted its
 * signal after it, and the next round's handler took it (c-overrun once under load). */
int ptimer_current(pid_t tgid, int id, uint32_t gen)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_of(tgid, id);
	int r = t && t->gen == gen;
	spin_unlock_irq(&ptimer_lock, f);
	return r;
}

static long sys_timer_getoverrun(int id)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	long r = t ? t->overrun : -22;
	spin_unlock_irq(&ptimer_lock, f);
	return r;
}

static long sys_timer_delete(int id)
{
	pid_t tgid = task_current()->tgid;
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_of(tgid, id);
	if (t) ptimer_unlink(ptimer_proc_of(tgid), t);
	spin_unlock_irq(&ptimer_lock, f);
	if (!t) return -EINVAL;
	if (t->posted) task_signal_timer_drop(tgid, id, t->gen);
	kfree(t);
	return 0;
}
