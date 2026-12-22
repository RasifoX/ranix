/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * POSIX per-process timers (timer_create and friends). Expiry runs in one kernel
 * thread, not the tick: posting a real-time signal allocates. Times are kept on
 * the monotonic clock, so an absolute CLOCK_REALTIME time is converted when set;
 * a later settimeofday does not move an armed timer. The thread sleeps to the
 * earliest expiry on the one-shot timer (a tick where there is none); with
 * nothing armed it sleeps a second, so arming must wake it: the
 * kick flag and the wait queue, both under ptimer_lock, make that wakeup one a
 * thread between its scan and its sleep cannot miss.
 */
#include <kernel/sync.h>

#define PTIMER_MAX    256
#define NS            1000000000ULL
#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_   1
#define SIGEV_THREAD_ 2   /* a signal to the process; the thread is libc's business */
#define SIGEV_THREAD_ID_ 4

typedef struct {
	int      used, id;
	pid_t    tgid, tid;       /* tid: SIGEV_THREAD_ID's target, else 0 */
	int      sig, notify, clock;
	uint64_t value;           /* si_value */
	pid_t    cpu_tid;         /* a CPU-time timer: the thread (clock 3) or process (2) whose time counts */
	uint8_t  cpu_user;        /* CPUCLOCK_VIRT: user time only */
	uint64_t next_ns;         /* on the timer's clock (monotonic, or CPU time); 0 = disarmed */
	uint64_t interval_ns;
	int      overrun;         /* timer_getoverrun: the count its last delivered signal carried */
	int      overrun_acc;     /* expiries missed since its signal was queued */
	uint8_t  queued;          /* its signal is posted and not yet delivered */
	uint32_t gen;             /* its setting: each timer_settime moves it; a signal carries the one it fired in */
} ptimer_t;

typedef struct { int64_t sec, nsec; } kts_t;
typedef struct { kts_t interval, value; } kits_t;

static ptimer_t   ptimers[PTIMER_MAX];
static spinlock_t ptimer_lock = SPINLOCK_INIT;
static wait_queue_t ptimer_wq = WAIT_QUEUE_INIT;
static int        ptimer_kick;    /* a timer was armed since the last scan began */
static int        ptimer_started;
static int        ptimer_next_id = 1;

static ptimer_t *ptimer_find(int id);

static uint64_t ptimer_now(void)
{
	int64_t s, n;
	mono_time(&s, &n);
	return (uint64_t)s * NS + (uint64_t)n;
}

/* CPU-time timers (CLOCK_PROCESS_CPUTIME_ID 2, CLOCK_THREAD_CPUTIME_ID 3), as
 * Linux: they run on the process's or the thread's CPU time. timer_create
 * refused both (LTP timer_settime01-03). CPU time has no instant on the
 * monotonic clock to sleep to, so with one armed the service looks every 10 ms,
 * where Linux looks at each tick. Read without ptimer_lock: sched_lock. */
static int ptimer_is_cpu(int clock) { return clock == 2 || clock == 3; }

static uint64_t ptimer_cpu_now(int clock, pid_t who, int user)
{
	process_t *p = proc_get(who);
	uint64_t ticks = p ? cpu_ticks_of(p, clock == 2, user) : 0;
	proc_put(p);
	return ticks * (NS / TIMER_HZ);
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

/* The timer service: POSIX timers and timerfds expire here, the thread sleeping
 * to the earliest of them on the one-shot timer, so they fire when set rather
 * than on a tick. Started by the first timer_create or armed timerfd. */
static void ptimer_thread(void);

static void ptimer_service_kick(void)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	int start = !ptimer_started;
	ptimer_started = 1;
	ptimer_kick = 1;
	spin_unlock_irq(&ptimer_lock, f);
	if (start) proc_create("ptimer", ptimer_thread);
	else       wake_up(&ptimer_wq);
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
				task_signal(p, SIGKILL);
			} else if (s >= p->rlim_cur[RLIMIT_CPU] && s > p->xcpu_sent) {
				p->xcpu_sent = (uint32_t)s;
				task_signal(p, SIGXCPU);
			}
			proc_put(p);
		}
		watched += n;
	} while (n == 64);
	return watched;
}

static void ptimer_thread(void)
{
	uint64_t rlim_scan_at = 0;
	for (;;) {
		uint64_t mono = ptimer_now();
		ntp_leap_check();   /* a leap second steps the clock even with nobody reading it */
		if (mono >= rlim_scan_at) {
			rlim_scan_at = mono + NS;
			uint32_t g = __atomic_load_n(&ptimer_rlim_gen, __ATOMIC_ACQUIRE);
			ptimer_rlim_idle = rlimit_cpu_scan() ? g - 1 : g;   /* only the service thread writes it */
		}
		uint64_t f = spin_lock_irq(&ptimer_lock);
		ptimer_kick = 0;
		spin_unlock_irq(&ptimer_lock, f);
		uint64_t now = ptimer_now();
		uint64_t soonest = timerfd_run_due(now);
		int cpu_armed = 0;
		for (int i = 0; i < PTIMER_MAX; i++) {
			uint64_t f = spin_lock_irq(&ptimer_lock);
			ptimer_t *t = &ptimers[i];
			ptimer_t c = *t;
			spin_unlock_irq(&ptimer_lock, f);
			if (!c.used || !c.next_ns) continue;
			/* a CPU-time timer's now, read outside ptimer_lock */
			uint64_t tnow = ptimer_is_cpu(c.clock) ? ptimer_cpu_now(c.clock, c.cpu_tid, c.cpu_user) : now;
			f = spin_lock_irq(&ptimer_lock);
			int fire = 0;
			if (!t->used || t->id != c.id) { spin_unlock_irq(&ptimer_lock, f); continue; }
			if (t->used && t->next_ns) {
				if (t->next_ns <= tnow) {
					/* As Linux: while its signal waits to be delivered the timer
					 * queues no other, it counts the expiries it misses; the
					 * delivery takes the count (ptimer_delivered). The count of
					 * each firing replaced the last, so a handler that ran late
					 * read the latest firing's, not its own (c-overrun under
					 * load: 115716 for INT_MAX). */
					uint64_t late = 0;
					if (t->interval_ns) {
						late = (tnow - t->next_ns) / t->interval_ns;
						t->next_ns += (late + 1) * t->interval_ns;
					} else {
						t->next_ns = 0;
					}
					if (t->notify == SIGEV_NONE_) {
						/* no signal: nothing to count against */
					} else if (t->queued) {
						uint64_t acc = (uint64_t)t->overrun_acc + late + 1;
						t->overrun_acc = acc > 0x7fffffff ? 0x7fffffff : (int)acc;
					} else {
						t->overrun_acc = late > 0x7fffffff ? 0x7fffffff : (int)late;
						t->queued = 1;
						fire = 1;
					}
				}
			}
			if (t->used && t->next_ns) {
				if (ptimer_is_cpu(t->clock)) cpu_armed = 1;
				else if (t->next_ns < soonest) soonest = t->next_ns;
			}
			c = *t;
			spin_unlock_irq(&ptimer_lock, f);
			if (!fire) continue;
			process_t *p = proc_get(c.tid ? c.tid : c.tgid);
			if (p && p->tgid == c.tgid)
				/* si_uid carries the setting it fired in; delivery puts the overrun there */
				task_signal_info(p, c.sig, SI_TIMER_ABI, (pid_t)c.id, (uid_t)c.gen,
				                 c.value, c.tid != 0);
			proc_put(p);
		}
		if (cpu_armed && now + 10000000ULL < soonest) soonest = now + 10000000ULL;
		/* RLIMIT_CPU is looked at each second whatever else is due: a timerfd
		 * minutes away set the sleep, and on Casper setrlimit06's child spun
		 * its 20 s without a signal */
		if (__atomic_load_n(&ptimer_rlim_gen, __ATOMIC_ACQUIRE) != ptimer_rlim_idle && rlim_scan_at < soonest)
			soonest = rlim_scan_at;
		if (__atomic_load_n(&g_leap_at, __ATOMIC_ACQUIRE) && now + NS / 10 < soonest)
			soonest = now + NS / 10;   /* a leap second due: look 10 times a second */
		/* A slot armed after it was scanned left ptimer_kick set: scan again.
		 * Otherwise sleep, released atomically with the lock, so a later arm's
		 * wake_up finds this thread on the queue. */
		f = spin_lock_irq(&ptimer_lock);
		if (ptimer_kick) {
			spin_unlock_irq(&ptimer_lock, f);
			continue;
		}
		if (soonest == ~0ULL) sleep_on_locked_until(&ptimer_wq, &ptimer_lock, f, kernel_ticks + TIMER_HZ);
		else                  sleep_on_locked_until_ns(&ptimer_wq, &ptimer_lock, f, soonest);
	}
}

/* exec and the end of a process take their timers with them */
void ptimer_drop(pid_t tgid)
{
	uint64_t f = spin_lock_irq(&ptimer_lock);
	for (int i = 0; i < PTIMER_MAX; i++)
		if (ptimers[i].used && ptimers[i].tgid == tgid) ptimers[i].used = 0;
	spin_unlock_irq(&ptimer_lock, f);
}

static ptimer_t *ptimer_find(int id)
{
	pid_t tgid = task_current()->tgid;
	for (int i = 0; i < PTIMER_MAX; i++)
		if (ptimers[i].used && ptimers[i].id == id && ptimers[i].tgid == tgid) return &ptimers[i];
	return NULL;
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
	ptimer_service_kick();
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = NULL;
	for (int i = 0; i < PTIMER_MAX && !t; i++)
		if (!ptimers[i].used) t = &ptimers[i];
	if (!t) { spin_unlock_irq(&ptimer_lock, f); return -EAGAIN; }
	memset(t, 0, sizeof(*t));
	t->used = 1;
	t->id = ptimer_next_id++;
	if (ptimer_next_id < 0) ptimer_next_id = 1;
	t->tgid = p->tgid;
	t->clock = clk;
	/* the creating thread or its process, unless the clock named another */
	t->cpu_tid = cpu_who ? cpu_who : (clk == 3 ? (pid_t)p->pid : p->tgid);
	t->cpu_user = cpu_user;
	t->notify = usev ? ev.notify : SIGEV_SIGNAL_;
	t->sig = usev ? ev.sig : SIGALRM;
	t->value = usev ? (uint64_t)(uintptr_t)ev.value.p : (uint64_t)t->id;
	t->tid = (usev && ev.notify == SIGEV_THREAD_ID_) ? ev.tid : 0;
	int id = t->id;
	spin_unlock_irq(&ptimer_lock, f);
	if (copy_to_user(uid, &id, sizeof(id)) != 0) { sys_timer_delete(id); return -EFAULT; }
	return 0;
}

static void ptimer_read(ptimer_t *t, uint64_t now, kits_t *o)
{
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
	uint64_t val = (uint64_t)n.value.sec * NS + (uint64_t)n.value.nsec;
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
	t->next_ns = val;
	t->interval_ns = val ? (uint64_t)n.interval.sec * NS + (uint64_t)n.interval.nsec : 0;
	t->overrun = 0;
	t->overrun_acc = 0;
	t->queued = 0;   /* a signal still pending from before latches nothing */
	t->gen++;        /* and is dropped at delivery (ptimer_delivered) */
	int kick = t->next_ns != 0;
	if (kick) ptimer_kick = 1;
	spin_unlock_irq(&ptimer_lock, f);
	if (kick) wake_up(&ptimer_wq);        /* idle, it sleeps for a second */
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

/* The signal of timer id, fired in setting gen, is being delivered (the signal
 * code, under sched_lock): the expiries it missed meanwhile become its count,
 * for its siginfo and for timer_getoverrun, and the timer may queue its next
 * one. -1: the timer was set again or deleted since it fired, and the signal is
 * dropped, as Linux (posixtimer_deliver_signal). A firing decided just before a
 * timer_settime posted its signal after it, and the next round's handler took
 * it with the new setting's count, 0 (c-overrun once under load). */
int ptimer_delivered(int id, uint32_t gen)
{
	int r = -1;
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	if (t && t->gen == gen) {
		t->overrun = t->overrun_acc;
		t->overrun_acc = 0;
		t->queued = 0;
		r = t->overrun;
	}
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
	uint64_t f = spin_lock_irq(&ptimer_lock);
	ptimer_t *t = ptimer_find(id);
	if (t) t->used = 0;
	spin_unlock_irq(&ptimer_lock, f);
	return t ? 0 : -22;
}
