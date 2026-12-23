/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/tty/tty_core.h>
#include <kernel/sigframe.h>
#include <asm/signal.h>
#include <kernel/errno.h>
#include <kernel/rseq.h>
#include <kernel/cgroup.h>
#include <kernel/irq.h>
#include <kernel/syscall.h>

/* ── signal delivery ─────────────────────────────────────────────────────────
 * The kernel side of POSIX signals: posting a signal to a task (task_signal /
 * task_signal_pgrp), deciding whether a pending signal is actionable, and
 * delivering it on the way back to user space (signal_dispatch) — either by
 * redirecting the trap frame to the handler (saving the full register + FP
 * state so the interrupted code resumes intact) or by applying the default
 * action. Handler installation/masking is in sys/syscall_sig.c; the return
 * trampoline is sys_rt_sigreturn there.
 *
 * Compiled as part of sched.c (textual include): the scheduler statics
 * (sched_lock, proctab, runqueue_add) and task_exit are already in scope.
 * ───────────────────────────────────────────────────────────────────────── */

static int sig_default_stop(int sig);
static int sig_default_kill(int sig);

/* Wake a target that may be blocked so a freshly-posted signal is delivered.
 * Caller holds sched_lock. */
static void sig_wake_locked(process_t *t)
{
	if (t->state == PROC_SLEEPING) {
		t->state = PROC_READY;
		if (!t->on_cpu) runqueue_add(t);
		arch_get_cpu_ctx()->need_resched = 1;
		return;
	}
	/* Running on another CPU: make that CPU look now, as Linux's kick_process,
	 * not at its next tick a millisecond on. A VMM's vcpu thread in KVM_RUN
	 * leaves the guest for it (QEMU kicks a vcpu with a signal to inject). */
	if (!t->on_cpu) return;
	cpu_context_t *self = arch_get_cpu_ctx();
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (c && c != self && c->current == t) { smp_ipi_resched_locked((int)c->cpu_id); break; }
	}
}

/* Append a queued siginfo to t, keeping FIFO within a signo and the list sorted
 * by signo so the dispatcher pops lowest-first. Caller holds sched_lock. */
static void sigq_append_locked(process_t *t, sigqueue_t *q)
{
	sigqueue_t **pp = &t->sigq_head;
	while (*pp && (*pp)->si_signo <= q->si_signo) pp = &(*pp)->next;
	q->next = *pp;
	*pp = q;
	if (!q->next) t->sigq_tail = q;
	t->sigq_count++;
}

/* Pop the oldest queued siginfo for `sig` (head is lowest-signo, FIFO within).
 * Caller holds sched_lock. Returns 1 and fills *out if found, -1 for a timer's
 * that the timer's new setting made stale: it is off the queue, and nothing. */
static int sigq_pop_locked(process_t *p, int sig, sigqueue_t *out)
{
	sigqueue_t **pp = &p->sigq_head, *prev = NULL;
	for (sigqueue_t *q = p->sigq_head; q; prev = q, q = q->next) {
		if (q->si_signo == sig) {
			*pp = q->next;
			if (p->sigq_tail == q) p->sigq_tail = prev;
			p->sigq_count--;
			*out = *q;
			kfree(q);
			if (out->timer) {   /* its overrun count is taken now, at delivery */
				int o = ptimer_delivered(p->tgid, (int)out->si_pid, (uint32_t)out->si_uid);
				if (o < 0) return -1;
				out->si_uid = (uid_t)o;
			}
			return 1;
		}
		pp = &q->next;
	}
	return 0;
}

/* Any more queued instances of `sig` after a pop? Caller holds sched_lock. */
static int sigq_has_locked(process_t *p, int sig)
{
	for (sigqueue_t *q = p->sigq_head; q; q = q->next)
		if (q->si_signo == sig) return 1;
	return 0;
}

/* An entry of p goes undelivered: its timer, if it is one's, goes on. Caller holds
 * sched_lock. */
static void sigq_undelivered(process_t *p, const sigqueue_t *q)
{
	if (q->timer) (void)ptimer_delivered(p->tgid, (int)q->si_pid, (uint32_t)q->si_uid);
}

/* Who waits for a process's signals (signalfd) is on one of these heads, by the
 * process's number: they are never freed, and one shared with another process only
 * means a look too many. Signals are posted under sched_lock, where nobody can be
 * woken: poll_run_later does it, which each poster calls once the lock is let go. */
#define SIG_SRCS 32
static poll_later_t sig_src[SIG_SRCS] = { [0 ... SIG_SRCS - 1] = POLL_LATER_INIT };

static poll_later_t *sig_later(const process_t *p) { return &sig_src[(uint32_t)p->tgid % SIG_SRCS]; }

struct poll_src *signal_src(const process_t *p) { return &sig_later(p)->src; }

void sig_add_locked(process_t *t, uint64_t bits)
{
	t->sig_pending |= bits;
	poll_wake_later(sig_later(t), POLLIN_SET);
}

void sigqueue_drop(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	sigqueue_t *q = p->sigq_head;
	p->sigq_head = p->sigq_tail = NULL;
	p->sigq_count = 0;
	p->sig_from_valid = 0;
	for (sigqueue_t *t = q; t; t = t->next) sigq_undelivered(p, t);
	spin_unlock_irq(&sched_lock, f);
	while (q) { sigqueue_t *n = q->next; kfree(q); q = n; }
}

/* What is pending of `bits` on t is cancelled. Caller holds sched_lock. */
void sig_cancel_locked(process_t *t, uint64_t bits)
{
	t->sig_pending &= ~bits;
	t->sig_from_valid &= ~(uint32_t)bits;
	sigqueue_t **pp = &t->sigq_head, *last = NULL;
	for (sigqueue_t *q; (q = *pp); ) {
		if (!(SIG_BIT(q->si_signo) & bits)) { last = q; pp = &q->next; continue; }
		*pp = q->next;
		t->sigq_count--;
		sigq_undelivered(t, q);
		kfree(q);
	}
	t->sigq_tail = last;
}

#define STOP_SIG_MASK (SIG_BIT(SIGSTOP) | SIG_BIT(SIGTSTP) | \
                       SIG_BIT(SIGTTIN) | SIG_BIT(SIGTTOU))

/* POSIX: SIGCONT and the stop signals cancel each other when posted. SIGCONT
 * also resumes a job-stopped task immediately so it can run to deliver. Caller
 * holds sched_lock. */
static void sig_cont_stop_locked(process_t *t, int sig)
{
	if (sig == SIGCONT) {
		sig_cancel_locked(t, STOP_SIG_MASK);
		t->job_stop_due = 0;
		if (t->job_stopped) {
			t->job_stopped = 0;
			t->job_continued = 1;
		}
	} else if (sig_default_stop(sig)) {
		sig_cancel_locked(t, SIG_BIT(SIGCONT));
	}
}

/* A signal t would do nothing with is not posted, as on Linux: 1, and a stop
 * that SIGCONT ends has ended. Posted, it took t out of what it was doing, and
 * enough of them left it no time. Blocked it is kept, for its action may change
 * before it is let in, and a tracer is shown it. Caller holds sched_lock, under
 * which an exiting task gives its sighand up. */
static int sig_dropped_locked(process_t *t, int sig)
{
	if (!t->sighand || t->tracer || (t->sig_mask & SIG_BIT(sig))) return 0;
	void (*handler)(int) = t->sighand->actions[sig - 1].sa_handler;
	if (handler ? (uintptr_t)handler != 1 : sig_default_kill(sig) || sig_default_stop(sig)) return 0;
	int stopped = t->job_stopped;
	sig_cont_stop_locked(t, sig);
	if (stopped) sig_wake_locked(t);
	return 1;
}

/* Note the sender of a standard signal about to be posted to t. A signal that
 * is already pending keeps its first sender. Caller holds sched_lock. */
static void sig_from_note_locked(process_t *t, int sig, int code, pid_t pid, uid_t uid, uint64_t value)
{
	uint64_t bit = SIG_BIT(sig);
	if (sig >= SIGRTMIN || (t->sig_pending & bit)) return;
	t->sig_from[sig - 1] = (sig_from_t){ code, pid, uid, value };
	t->sig_from_valid |= (uint32_t)bit;
}

/* Take the sender of standard signal sig off t into *si. 1 if there was one.
 * Caller holds sched_lock and is clearing sig's pending bit. */
static int sig_from_take_locked(process_t *t, int sig, sigqueue_t *si)
{
	if (sig >= SIGRTMIN) return 0;
	uint32_t bit = (uint32_t)SIG_BIT(sig);   /* standard signals: below 32 */
	if (!(t->sig_from_valid & bit)) return 0;
	t->sig_from_valid &= ~bit;
	const sig_from_t *f = &t->sig_from[sig - 1];
	si->si_signo = sig;
	si->si_errno = 0;
	si->si_code  = f->si_code;
	si->si_pid   = f->si_pid;
	si->si_uid   = f->si_uid;
	si->si_value = f->si_value;
	return 1;
}

/* One instance of sig is off t: its pending bit goes if it was the last. */
static void sig_bit_settle_locked(process_t *t, int sig)
{
	if (!sigq_has_locked(t, sig) && !(sig < SIGRTMIN && (t->sig_from_valid & (uint32_t)SIG_BIT(sig))))
		t->sig_pending &= ~SIG_BIT(sig);
}

/* Take one instance of pending signal sig off t: the oldest in the queue, else
 * the record of who sent a standard one. The pending bit goes with the last. 1:
 * *si is filled in, 0: nothing is known about it, -1: none after all (a stale
 * timer's). Whoever takes a signal does it here: signalfd took only the bit, so
 * a real-time signal's entry stayed queued, and at 256 no more could be sent.
 * Caller holds sched_lock. */
int sig_take_locked(process_t *t, int sig, sigqueue_t *si)
{
	int have = sigq_pop_locked(t, sig, si);
	if (!have) have = sig_from_take_locked(t, sig, si);
	sig_bit_settle_locked(t, sig);
	return have;
}

/* The signal that process tgid's timer id posted in setting gen is no more to be
 * delivered (id -1: none of its timers'): the timer was set again or is gone. */
void task_signal_timer_drop(pid_t tgid, int id, uint32_t gen)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *s = proctab[0];
	for (process_t *t = s->next; t && t != s; t = t->next) {
		if (t->tgid != tgid || !t->sigq_head) continue;
		sigqueue_t **pp = &t->sigq_head, *last = NULL;
		for (sigqueue_t *q; (q = *pp); ) {
			if (!q->timer || (id >= 0 && ((int)q->si_pid != id || (uint32_t)q->si_uid != gen))) {
				last = q;
				pp = &q->next;
				continue;
			}
			*pp = q->next;
			t->sigq_count--;
			sig_bit_settle_locked(t, q->si_signo);
			kfree(q);
		}
		t->sigq_tail = last;
	}
	spin_unlock_irq(&sched_lock, f);
}

/* SIGCHLD to t for child c's end, filled as Linux does: si_code CLD_EXITED,
 * CLD_KILLED or CLD_DUMPED, the child's pid as t's namespace numbers it, its
 * real uid, and si_status, which the siginfo union keeps where si_value is (so
 * an SA_SIGINFO handler and signalfd both find it). It was posted as a bare
 * bit: signalfd readers got si_code 0 and status 0, and util-linux script(1),
 * which reaps on CLD_* only, waited forever. Caller holds sched_lock. */
void sig_post_chld_locked(process_t *t, process_t *c)
{
	int code, status;
	if (c->killed_by_sig) {
		status = c->exit_code & 0x7f;
		code = (c->exit_code & 0x80) ? 3 /* CLD_DUMPED */ : 2 /* CLD_KILLED */;
	} else {
		status = c->exit_code & 0xff;
		code = 1;   /* CLD_EXITED */
	}
	sig_from_note_locked(t, SIGCHLD, code, (pid_t)task_pid_nr_ns(c, t->pid_ns), c->uid,
	                     (uint64_t)(uint32_t)status);
	sig_add_locked(t, SIG_BIT(SIGCHLD));
}

/* c's end, told to its parent t with c's exit signal (clone's choice, else
 * SIGCHLD) and the same CLD_* siginfo; none for EXIT_SIG_NONE. Under sched_lock. */
void sig_post_exit_locked(process_t *t, process_t *c)
{
	if (c->exit_signal == EXIT_SIG_NONE) return;
	int sig = c->exit_signal ? c->exit_signal : SIGCHLD;
	/* the parent ran a new program since c was made: that program never
	 * chose c's signal and gets the standard one (Linux do_notify_parent) */
	if (sig != SIGCHLD && c->parent_exec_id != t->self_exec_id) sig = SIGCHLD;
	if (sig == SIGCHLD) { sig_post_chld_locked(t, c); return; }
	int code, status;
	if (c->killed_by_sig) {
		status = c->exit_code & 0x7f;
		code = (c->exit_code & 0x80) ? 3 : 2;
	} else {
		status = c->exit_code & 0xff;
		code = 1;
	}
	if (sig < SIGRTMIN)   /* a real-time one goes without its siginfo */
		sig_from_note_locked(t, sig, code, (pid_t)task_pid_nr_ns(c, t->pid_ns), c->uid,
		                     (uint64_t)(uint32_t)status);
	sig_add_locked(t, SIG_BIT(sig));
}

/* The group leader of the caller, pinned; NULL when the caller leads. */
static process_t *sig_sender_leader(process_t *cur)
{
	pid_t tgid = cur->tgid ? cur->tgid : (pid_t)cur->pid;
	return tgid == (pid_t)cur->pid ? NULL : proc_get(tgid);
}

/* who (a group leader) as t's pid namespace numbers it, 0 if it cannot see it */
static pid_t sig_sender_pid(process_t *who, process_t *t)
{
	pid_namespace_t *ns = t->pid_ns ? t->pid_ns : &init_pid_ns;
	if (ns == &init_pid_ns || !who->pid_levels) return (pid_t)who->pid;
	return (pid_t)task_pid_nr_ns(who, ns);
}

void signal_sender(process_t *t, pid_t *pid, uid_t *uid)
{
	process_t *cur = task_current();
	process_t *leader = sig_sender_leader(cur);
	*pid = sig_sender_pid(leader ? leader : cur, t);
	uint64_t f = spin_lock_irq(&sched_lock);   /* t may be changing it (proc_swap_ns), or ending */
	*uid = (uid_t)from_kuid(t->user_ns, cur->uid);
	spin_unlock_irq(&sched_lock, f);
	proc_put(leader);
}

static process_t *group_pick_locked(process_t *p, uint64_t bit);

/* From the kernel, with no siginfo: to p, or (group) to a thread of p's process */
static void post_signal(process_t *p, int sig, int group)
{
	if (!p || sig <= 0 || sig > NSIG || p->kthread) return;   /* see target_refuses_locked */
	uint64_t f = spin_lock_irq(&sched_lock);
	if (group) p = group_pick_locked(p, SIG_BIT(sig));
	if (!sig_dropped_locked(p, sig)) {
		sig_add_locked(p, SIG_BIT(sig));
		if (sig == SIGKILL && !p->kill_posted_at) p->kill_posted_at = kernel_ticks ? kernel_ticks : 1;
		sig_cont_stop_locked(p, sig);
		sig_wake_locked(p);
	}
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
}

/* To exactly this thread: what it did itself, or what a tracer asks of it. A
 * process whose first thread has ended does not hear what is posted to that one:
 * for a process there is task_signal_group. */
void task_signal(process_t *p, int sig)
{
	post_signal(p, sig, 0);
}

int fatal_signal_pending(process_t *p)
{
	if (!p) return 0;
	if (p->sig_pending & SIG_BIT(SIGKILL)) return 1;
	return p->group_exiting || p->exiting;
}

int kloop_should_stop(void)
{
	process_t *p = task_current();
	if (!p || !p->pid) return 0;          /* idle / early boot: nothing to kill */
	cond_resched();
	return fatal_signal_pending(p);
}

/* Any thread of its pid namespace's nr 1 (the global init, or a container's).
 * t is the caller, or sched_lock is held. */
int task_is_ns_init(process_t *t)
{
	if (!t || !t->pid_ns || t->pid_ns == &init_pid_ns) return t && t->tgid == 1;
	return __atomic_load_n(&t->pid_ns->init_tgid, __ATOMIC_RELAXED) == t->tgid;
}

/* Linux's SIGNAL_UNKILLABLE, the half that needs the sender: SIGKILL and
 * SIGSTOP reach a namespace's init only from outside it (an ancestor
 * namespace) or from the kernel. Every other signal its handler leaves at
 * SIG_DFL is dropped on delivery (init_ignores). Ctrl-C on the modem's
 * console killed init=/bin/sh and panicked.
 * A kernel thread takes no signal at all, whoever sends it (Linux has them
 * ignore every one): it never returns to user space to have one delivered. */
static int target_refuses_locked(process_t *s, process_t *t, int sig)
{
	if (t->kthread) return 1;
	if ((sig != SIGKILL && sig != SIGSTOP) || !s || !task_is_ns_init(t)) return 0;
	return task_pid_nr_ns(s, t->pid_ns) != 0;   /* the sender is inside */
}

/* The thread of p's group to take a process-directed signal (bit): p when it
 * does not block it, or waits for it in sigtimedwait, else the first live thread
 * that would take it, else p, where it stays pending. Caller holds sched_lock. */
static process_t *group_pick_locked(process_t *p, uint64_t bit)
{
	if (p->state != PROC_DEAD && p->state != PROC_ZOMBIE && (~p->sig_mask | p->sig_waits) & bit)
		return p;
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next)
		if (t->tgid == p->tgid && t->state != PROC_DEAD && t->state != PROC_ZOMBIE
		    && (~t->sig_mask | t->sig_waits) & bit) return t;
	return p;
}

static int signal_info(process_t *p, int sig, int si_code, pid_t si_pid,
                       uid_t si_uid, uint64_t si_value, int thread_directed, int timer)
{
	if (!p || sig <= 0 || sig > NSIG) return -EINVAL;

	/* Standard signals coalesce: the bit and one record of the sender do. A
	 * real-time signal queues, and so does every timer's, as Linux: a timer posts
	 * its next only after the last was delivered, so two timers with one signal
	 * may not share an instance (the second never fired again). */
	int queues = timer || (sig >= SIGRTMIN && sig <= SIGRTMAX);

	sigqueue_t *q = NULL;
	if (queues) {
		q = kmalloc(sizeof(*q));
		if (!q && si_code != SI_USER) return -EAGAIN;
	}
	if (q) {
		q->next = NULL;
		q->si_signo = sig;
		q->si_errno = 0;
		q->si_code  = si_code;
		q->si_pid   = si_pid;
		q->si_uid   = si_uid;
		q->si_value = si_value;
		q->timer    = timer;
	}

	uint64_t f = spin_lock_irq(&sched_lock);
	if (target_refuses_locked(task_current(), p, sig) ||   /* as Linux: no error */
	    (timer && !ptimer_current(p->tgid, (int)si_pid, (uint32_t)si_uid))) {
		spin_unlock_irq(&sched_lock, f);
		kfree(q);
		return 0;
	}

	process_t *target = thread_directed ? p : group_pick_locked(p, SIG_BIT(sig));
	if (sig_dropped_locked(target, sig)) {
		spin_unlock_irq(&sched_lock, f);
		kfree(q);
		return timer;
	}

	/* RLIMIT_SIGPENDING, the target's own (Linux counts per user; Ranix per
	 * process), within what kernel memory allows: tgkill02 lowers it and wants
	 * EAGAIN past it, where Ranix's fixed 256 let the signals through */
	uint64_t qcap = target->rlim_set ? target->rlim_cur[RLIMIT_SIGPENDING] : SIGQUEUE_MAX;
	if (qcap > SIGQUEUE_HARD) qcap = SIGQUEUE_HARD;
	if (q && !timer && target->sigq_count >= qcap) {   /* a timer's place was counted when it was made */
		if (si_code != SI_USER) {
			spin_unlock_irq(&sched_lock, f);
			kfree(q);
			return -EAGAIN;
		}
		kfree(q);   /* kill() still posts it, without its siginfo (Linux) */
		q = NULL;
	}
	if (q) sigq_append_locked(target, q);
	else   sig_from_note_locked(target, sig, si_code, si_pid, si_uid, si_value);
	sig_add_locked(target, SIG_BIT(sig));
	if (sig == SIGKILL && !target->kill_posted_at) target->kill_posted_at = kernel_ticks ? kernel_ticks : 1;
	sig_cont_stop_locked(target, sig);
	sig_wake_locked(target);
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
	return 0;
}

int task_signal_info(process_t *p, int sig, int si_code, pid_t si_pid,
                     uid_t si_uid, uint64_t si_value, int thread_directed)
{
	return signal_info(p, sig, si_code, si_pid, si_uid, si_value, thread_directed, 0);
}

/* The signal of p's POSIX timer id, fired in its setting gen. -EAGAIN: no memory,
 * 1: ignored, so nothing will be delivered. */
int task_signal_timer(process_t *p, int sig, int id, uint32_t gen, uint64_t si_value, int thread_directed)
{
	return signal_info(p, sig, SI_TIMER_ABI, (pid_t)id, (uid_t)gen, si_value, thread_directed, 1);
}

/* Process-directed signal (kill(2)): POSIX delivers it to *any one* thread of
 * the group that doesn't have the signal blocked — not necessarily the leader.
 * Prefer the leader when it isn't blocking (the common single-threaded case, so
 * behaviour is unchanged there); otherwise hand it to the first eligible thread.
 * If every thread blocks it, leave it pending on the leader. */
void task_signal_group(process_t *leader, int sig)
{
	post_signal(leader, sig, 1);
}

/* A thread other than its group's leader speaks for the group only when the
 * leader has exited (pthread_exit leaves it a zombie): then the first live
 * thread does. Caller holds sched_lock. */
static int stands_for_group_locked(process_t *t)
{
	process_t *sentinel = proctab[0];
	for (process_t *o = sentinel->next; o && o != sentinel; o = o->next) {
		if (o->tgid != t->tgid || o->state == PROC_DEAD) continue;
		if ((pid_t)o->pid == t->tgid && o->state != PROC_ZOMBIE) return 0;
	}
	for (process_t *o = sentinel->next; o && o != sentinel; o = o->next)
		if (o->tgid == t->tgid && o->state != PROC_DEAD && o->state != PROC_ZOMBIE)
			return o == t;
	return 0;
}

/* Who in a process group gets sig (kill to a group, a terminal's Ctrl-C):
 * as Linux, each process once, through one of its threads, so a SIGINT
 * handler runs once and not once per thread. Killing, stopping and
 * continuing act on every thread here (a job stop is per thread), so those
 * still go to each. Returns the task to post to for member t, or NULL when
 * t is not the one that stands for its process. Caller holds sched_lock. */
static process_t *pgrp_member_target_locked(process_t *t, int sig)
{
	if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE) return NULL;
	if (sig == SIGKILL || sig == SIGCONT || sig == SIGSTOP || sig_default_stop(sig)) return t;
	if (t->tgid && t->tgid != (pid_t)t->pid && !stands_for_group_locked(t)) return NULL;
	return group_pick_locked(t, SIG_BIT(sig));
}

/* exit_group and fatal signals end every thread, not just the caller. A survivor
 * would pin the shared fd table, and with it the write end of any stdout pipe, so
 * a reader never sees EOF. Each thread gets the group's status now; SIGKILL only
 * gets it out of whatever it is blocked in. */
void task_group_exit(process_t *p, int code, int by_sig)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *head = proctab[0];
	for (process_t *t = head->next; t && t != head; t = t->next) {
		if (t == p || t->tgid != p->tgid) continue;
		t->exit_code     = code;      /* also a zombie leader awaiting wait() */
		t->killed_by_sig = by_sig;
		if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE) continue;
		t->group_exiting = 1;
		t->sig_pending  |= SIG_BIT(SIGKILL);
		sig_wake_locked(t);
	}
	spin_unlock_irq(&sched_lock, f);
}

/* exec's half of Linux de_thread: SIGKILL every other thread of p's group and
 * report how many are still alive (0: p is alone), or -1 when p itself must die
 * (another thread's exec or exit_group got there first). The victims leave no
 * status of their own: a leader among them waits as a zombie for the new image's. */
int task_exec_kill_others(process_t *p)
{
	int live = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	if (p->group_exiting || (p->sig_pending & SIG_BIT(SIGKILL))) {
		spin_unlock_irq(&sched_lock, f);
		return -1;
	}
	process_t *head = proctab[0];
	for (process_t *t = head->next; t && t != head; t = t->next) {
		if (t == p || t->tgid != p->tgid || t->state == PROC_DEAD || t->state == PROC_ZOMBIE)
			continue;
		live++;
		if (t->group_exiting) continue;
		t->exit_code     = 0;
		t->killed_by_sig = 0;
		t->group_exiting = 1;
		t->sig_pending  |= SIG_BIT(SIGKILL);
		sig_wake_locked(t);
	}
	spin_unlock_irq(&sched_lock, f);
	return live;
}

void task_signal_pgrp(pid_t pgrp, int sig)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->pgrp != pgrp || target_refuses_locked(task_current(), t, sig)) continue;
		process_t *x = pgrp_member_target_locked(t, sig);
		if (!x || sig_dropped_locked(x, sig)) continue;
		sig_add_locked(x, SIG_BIT(sig));
		sig_cont_stop_locked(x, sig);
		/* wake a blocked member so the signal is actually delivered — Ctrl-C/
		 * Ctrl-Z to a foreground job stuck in a blocking syscall must fire.
		 * (Linux: signal_wake_up.) */
		sig_wake_locked(x);
	}
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
}

/* Does t no longer count in its process group and session? A thread does not once
 * it has ended, a process once it has been waited for, or has ended and nobody will
 * wait: a group is there until then (POSIX, process group lifetime). A shell puts
 * the second program of a pipeline in the group of the first when that one may be
 * done already. */
static int task_gone(const process_t *t)
{
	return (t->state == PROC_DEAD || t->state == PROC_ZOMBIE) && (t->pid != t->tgid || t->reaped || t->autoreap);
}

/* Has group pgrp a member, in session sid (< 0: any)? */
static int pgrp_has_member(pid_t pgrp, pid_t sid)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	int found = 0;
	for (process_t *t = sentinel->next; t && t != sentinel && !found; t = t->next)
		found = t->pgrp == pgrp && (sid < 0 || t->sid == sid) && !task_gone(t);
	spin_unlock_irq(&sched_lock, f);
	return found;
}

int task_pgrp_in_session(pid_t pgrp, pid_t sid) { return pgrp_has_member(pgrp, sid); }
int task_pgrp_exists(pid_t pgrp)                { return pgrp_has_member(pgrp, -1); }

int task_in_group(process_t *p, gid_t g)
{
	return p->egid == g || groups_has(p, g);
}

/* POSIX kill permission. CAP_KILL counts only from the initial user namespace,
 * and SIGCONT also passes within a session so a shell can resume a setuid job. */
int signal_may_send(process_t *s, process_t *t, int sig)
{
	if (s->asess && s->asess != t->asess) return 0;
	if (s->tgid == t->tgid) return 1;
	if (s->euid == t->uid || s->euid == t->suid || s->uid == t->uid || s->uid == t->suid)
		return 1;
	if (capable_task(s, CAP_KILL)) return 1;
	return sig == SIGCONT && s->sid == t->sid;
}

/* kill(2)'s uid rule from saved credentials (see struct sig_creds): the saver's
 * uid or euid is t's uid or saved uid, or it could signal anyone, and an asess
 * reaches only its own members. Linux sigio_perm for F_SETOWN. */
int sig_creds_may_send(const struct sig_creds *c, process_t *t)
{
	if (c->asess && c->asess != (const void *)t->asess) return 0;
	if (c->kill_any) return 1;
	return c->euid == t->uid || c->euid == t->suid || c->uid == t->uid || c->uid == t->suid;
}

/* task_signal_pgrp, each member only as c may signal it */
void task_signal_pgrp_as(const struct sig_creds *c, pid_t pgrp, int sig)
{
	if (sig <= 0 || sig > NSIG) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->pgrp != pgrp) continue;
		if (!sig_creds_may_send(c, t) || target_refuses_locked(task_current(), t, sig)) continue;
		process_t *x = pgrp_member_target_locked(t, sig);
		if (!x || sig_dropped_locked(x, sig)) continue;
		sig_add_locked(x, SIG_BIT(sig));
		sig_cont_stop_locked(x, sig);
		sig_wake_locked(x);
	}
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
}

/* SysRq e and i (Linux send_sig_all): every user process but the global init,
 * from the kernel, so no permission applies; kernel threads are left. */
void task_signal_all_users(int sig)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE || t->kthread || t->tgid == 1) continue;
		if (sig_dropped_locked(t, sig)) continue;
		sig_add_locked(t, SIG_BIT(sig));
		sig_cont_stop_locked(t, sig);
		sig_wake_locked(t);
	}
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
}

/* kill(2) to process group pgrp, or with pgrp == 0 to every process except the
 * sender's own and its pid namespace's init. Only tasks the sender's namespace
 * can see count, even for a group that spans namespaces; one that has ended and is
 * not waited for counts too, and gets nothing. sig 0 only probes.
 * Returns 0, -ESRCH (no target) or -EPERM (no target it may signal). */
int task_kill_many(process_t *s, pid_t pgrp, int sig)
{
	pid_namespace_t *ns = current_pid_ns();
	int seen = 0, sent = 0;
	process_t *leader = sig_sender_leader(s);
	process_t *who = leader ? leader : s;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (task_gone(t)) continue;
		int ended = t->state == PROC_DEAD || t->state == PROC_ZOMBIE;
		int nr = task_pid_nr_ns(t, ns);
		if (!nr) continue;
		if (pgrp ? t->pgrp != pgrp : (nr == 1 || t->tgid == s->tgid)) continue;
		seen++;
		if (!signal_may_send(s, t, sig)) continue;
		sent++;
		process_t *x = sig && !ended && !target_refuses_locked(s, t, sig) ? pgrp_member_target_locked(t, sig) : NULL;
		if (x && !sig_dropped_locked(x, sig)) {
			sig_from_note_locked(x, sig, SI_USER, sig_sender_pid(who, t),
			                     (uid_t)from_kuid(t->user_ns, s->uid), 0);
			sig_add_locked(x, SIG_BIT(sig));
			sig_cont_stop_locked(x, sig);
			sig_wake_locked(x);
		}
	}
	spin_unlock_irq(&sched_lock, f);
	poll_run_later();
	proc_put(leader);
	return sent ? 0 : seen ? -1 : -3;
}

/* getpriority/setpriority for PRIO_PGRP (which 1: group key) and PRIO_USER
 * (which 2: real uid key), as Linux's: every task the caller's pid namespace
 * sees in the group or of the user. get (set == 0): the highest priority
 * among them, 20 - the lowest nice, in *out. set: each one's nice becomes nice
 * where the caller may (its euid is the task's uid or euid, or may_any: it has
 * CAP_SYS_NICE), lowering only with lower_ok; the result is 0 once a task was
 * set and no refusal came before it, else the refusal, else -ESRCH. */
int task_prio_many(process_t *s, int which, uint32_t key, int set, int nice,
                   int may_any, int lower_ok, long *out)
{
	pid_namespace_t *ns = current_pid_ns();
	int err = -3, best = -1;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (task_gone(t)) continue;
		if (!task_pid_nr_ns(t, ns)) continue;
		if (which == 1 ? (uint32_t)t->pgrp != key : (uint32_t)t->uid != key) continue;
		if (!set) {
			if (20 - t->nice > best) best = 20 - t->nice;
			err = 0;
			continue;
		}
		if (!may_any && s->euid != t->uid && s->euid != t->euid) { err = -1; continue; }   /* EPERM */
		if (nice < t->nice && !lower_ok && !rlimit_nice_ok(t, nice)) { err = -13; continue; }   /* EACCES, unless its RLIMIT_NICE allows */
		t->nice = nice;
		if (err == -3) err = 0;   /* as Linux: a refusal met before stays the answer */
	}
	spin_unlock_irq(&sched_lock, f);
	if (!set && !err) *out = best;
	return err;
}

/* SIGKILL every task in cg or below it (cgroup.kill), each thread, under
 * sched_lock: fork_publish refuses a parent with SIGKILL pending under the same
 * lock, so no child slips out between the walk and its own birth. oom: an OOM
 * kill of the whole cgroup (memory.oom.group), which spares a task whose
 * oom_score_adj is -1000, as Linux's. */
void task_kill_cgroup(void *cg, int (*within)(const void *task_cg, const void *cg), int oom)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE || !t->cgroup) continue;
		if (!within(t->cgroup, cg)) continue;
		if (oom && t->oom_score_adj == -1000) continue;
		t->sig_pending |= SIG_BIT(SIGKILL);
		if (oom) t->oom_victim = 1;
		sig_wake_locked(t);
	}
	spin_unlock_irq(&sched_lock, f);
}

int task_must_freeze(const process_t *p)
{
	return cgroup_freezing(p->cgroup) && !p->cg_stopped && !p->exiting;
}

/* cgroup.freeze changed for cg and below it: every task there leaves its sleep
 * and looks (task_must_freeze, freeze_wait), a running one at once */
void task_kick_cgroup(void *cg)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next)
		if (t->state != PROC_DEAD && t->state != PROC_ZOMBIE && t->cgroup && cgroup_within(t->cgroup, cg))
			sig_wake_locked(t);
	spin_unlock_irq(&sched_lock, f);
}

/* SIGKILL every member of an agent session. */
void task_kill_session(struct asess *s)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->asess != s) continue;
		t->sig_pending |= SIG_BIT(SIGKILL);
		sig_wake_locked(t);
	}
	spin_unlock_irq(&sched_lock, f);
}

/* Signals whose default action stops the process (job control) */
static int sig_default_stop(int sig)
{
	return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

/* p stopped, or went on: its parent may be in waitpid(WUNTRACED, WCONTINUED) */
static void job_tell_parent(process_t *p)
{
	process_t *par = proc_get(p->ppid);
	if (par) task_wake(par);
	proc_put(par);
	proc_wake_waiters(p->ppid);
}

/* Stop the current task on signal `sig` (SIGSTOP/TSTP/TTIN/TTOU): publish the
 * job-control stop, wake the parent's waitpid(WUNTRACED) poll, and sleep until
 * SIGCONT clears job_stopped (SIGKILL also breaks out, to terminate). The caller
 * set job_stop_due as it took the signal: a SIGCONT that came since called the
 * stop off, and stopping all the same would be for good (Linux's
 * JOBCTL_STOP_DEQUEUED). */
static void job_stop_self(int sig)
{
	process_t *p = task_current();
	uint64_t sf = spin_lock_irq(&sched_lock);
	if (!p->job_stop_due) { spin_unlock_irq(&sched_lock, sf); return; }
	p->job_stop_due      = 0;
	p->job_stopped       = 1;
	p->job_stop_sig      = sig;
	p->job_stop_reported = 0;
	spin_unlock_irq(&sched_lock, sf);
	job_tell_parent(p);
	arch_get_cpu_ctx()->wd_where = "sig:stop";
	/* A tracer attaching to the stopped task ends the job-control stop: the
	 * SIGSTOP the attach queues is then taken as a ptrace stop and reported,
	 * as Linux's ptrace_attach re-traps a stopped task (JOBCTL_TRAP_STOP).
	 * Asleep here, an attached task never reported a stop and the tracer's
	 * waitpid waited for ever (attach racing a SIGCONT after a detach). */
	cgroup_stop_begin(p);
	while (p->job_stopped && !p->tracer && !(p->sig_pending & SIG_BIT(SIGKILL)))
		task_sleep_if(p->job_stopped && !p->tracer && !(p->sig_pending & SIG_BIT(SIGKILL)));
	cgroup_stop_end(p, 0);
	p->job_stopped = 0;
	if (p->job_continued) job_tell_parent(p);
}

/* A pgrp is orphaned if no member has a parent in a different pgrp of the same
 * session. Background I/O from an orphaned pgrp returns EIO instead of stopping
 * (there is no job-control shell that could ever continue it). Caller holds
 * sched_lock. */
static int pgrp_is_orphaned_locked(pid_t pgrp, pid_t sid)
{
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->pgrp != pgrp || t->state == PROC_DEAD || t->state == PROC_ZOMBIE)
			continue;
		process_t *par = (t->ppid > 0 && t->ppid < proc_cnt) ? proctab[t->ppid] : NULL;
		if (par && par->pgrp != pgrp && par->sid == sid)
			return 0;
	}
	return 1;
}

/* Background-pgrp tty I/O (SIG-3): the caller's pgrp differs from the tty's
 * foreground group. Returns -EIO when stopping is impossible (signal blocked/
 * ignored or an orphaned pgrp), 1 when the caller stopped and was continued
 * (retry the I/O), else 0 to proceed. `sig` is SIGTTIN or SIGTTOU. */
int tty_jobctl_check(void *tty, vfs_fops_t *tty_fops, pid_t fg_pgrp, int sig)
{
	process_t *p = task_current();
	if (!p || p->ctty != tty || p->ctty_fops != tty_fops) return 0;
	if (fg_pgrp <= 0 || p->pgrp == fg_pgrp) return 0;

	uint64_t bit = SIG_BIT(sig);
	void (*h)(int) = p->sighand->actions[sig - 1].sa_handler;
	int ignored = ((uintptr_t)h == 1);
	int blocked = (p->sig_mask & bit) != 0;
	if (ignored || blocked) return -EIO;

	uint64_t f = spin_lock_irq(&sched_lock);
	int orphan = pgrp_is_orphaned_locked(p->pgrp, p->sid);
	p->job_stop_due = !orphan;
	spin_unlock_irq(&sched_lock, f);
	if (orphan) return -EIO;

	/* Stop the whole pgrp; the others stop on their own user-return dispatch.
	 * The current task stops here, inside the syscall, then retries the I/O when
	 * SIGCONT resumes it (Linux's tty_check_change). */
	task_signal_pgrp(p->pgrp, sig);
	job_stop_self(sig);
	cgroup_stop_end(p, 1);   /* on with the I/O, not to user mode */
	return 1;
}

/* The session holding tty, read from its members' ctty pointers: unlike a field
 * on the tty, this cannot outlive the session. */
static int tty_held_elsewhere_locked(void *tty, pid_t sid)
{
	process_t *head = proctab[0];
	for (process_t *t = head->next; t && t != head; t = t->next)
		if (t->ctty == tty && t->sid != sid &&
		    t->state != PROC_ZOMBIE && t->state != PROC_DEAD) return 1;
	return 0;
}

/* TIOCSCTTY: a session leader without a terminal takes one nobody holds. With
 * steal set and CAP_SYS_ADMIN it may take one from another session. Returns 1
 * when the caller already holds tty, 0 when it just took it. */
int tty_acquire(void *tty, vfs_fops_t *fops, int steal)
{
	process_t *p = task_current();
	if (p->ctty == tty) return 1;
	if (p->ctty || p->sid != (pid_t)p->pid) return -EPERM;
	uint64_t f = spin_lock_irq(&sched_lock);
	if (tty_held_elsewhere_locked(tty, p->sid)) {
		if (!steal || !capable_task(p, CAP_SYS_ADMIN)) {
			spin_unlock_irq(&sched_lock, f);
			return -1;
		}
		process_t *head = proctab[0];
		for (process_t *t = head->next; t && t != head; t = t->next)
			if (t->ctty == tty) { t->ctty = NULL; t->ctty_fops = NULL; }
	}
	p->ctty = tty;
	p->ctty_fops = fops;
	spin_unlock_irq(&sched_lock, f);
	return 0;
}

/* TIOCSPGRP: the new foreground group must be a group of the caller's session.
 * The terminal must be the caller's own, except on the console (need_ctty 0):
 * init starts its shell there with no controlling terminal. */
long tty_check_fg(void *tty, int need_ctty, pid_t nr, pid_t *out)
{
	process_t *p = task_current();
	if (nr < 0) return -EINVAL;
	if (need_ctty ? p->ctty != tty : p->ctty && p->ctty != tty) return -ENOTTY;
	pid_t pgrp = pid_from_user(nr);
	if (!pgrp) return -ESRCH;
	long r = -3;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *head = proctab[0];
	for (process_t *t = head->next; t && t != head; t = t->next) {
		if (t->pgrp != pgrp || task_gone(t)) continue;
		r = t->sid == p->sid ? 0 : -1; /* EPERM */
		break;
	}
	spin_unlock_irq(&sched_lock, f);
	if (r == 0) *out = pgrp;
	return r;
}

void tty_hangup(void *tty, pid_t fg_pgrp)
{
	if (fg_pgrp > 0) {
		task_signal_pgrp(fg_pgrp, SIGHUP);
		task_signal_pgrp(fg_pgrp, SIGCONT);
	}
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *sentinel = proctab[0];
	for (process_t *t = sentinel->next; t && t != sentinel; t = t->next) {
		if (t->ctty == tty) { t->ctty = NULL; t->ctty_fops = NULL; }
	}
	spin_unlock_irq(&sched_lock, f);
	tty_redirect_gone(tty);
}

/* Signals that kill the process by default */
static int sig_default_kill(int sig)
{
	switch (sig) {
	case SIGHUP:
	case SIGINT:
	case SIGQUIT:
	case SIGILL:
	case SIGTRAP:
	case SIGABRT:
	case SIGBUS:
	case SIGFPE:
	case SIGKILL:
	case SIGSEGV:
	case SIGPIPE:
	case SIGALRM:
	case SIGUSR1:
	case SIGUSR2:
	case SIGTERM:
	case SIGSTKFLT:
	case SIGXCPU:
	case SIGXFSZ:
	case SIGVTALRM:
	case SIGPROF:
	case SIGIO:
	case SIGPWR:
	case SIGSYS:
		return 1;
	default:
		return sig >= SIGRTMIN;
	}
}

#define SA_NODEFER   0x40000000UL
#define SA_RESTART   0x10000000UL

/* The length of the instruction that made the call: one for the whole ABI, unless
 * it goes by the frame's state (ARM and Thumb code: asm/context.h). */
#ifndef CTX_SYSCALL_INSN_LEN
#define CTX_SYSCALL_INSN_LEN(tf) ARCH_SYSCALL_INSN_LEN
#endif

/* Back up over the syscall instruction, so the task enters the call again on its
 * way out of the handler. The argument registers are still as the call found them. */
static void syscall_rewind(arch_context_t *tf, process_t *p)
{
	CTX_SYSCALL_IP(tf) -= CTX_SYSCALL_INSN_LEN(tf);
	CTX_SYSCALL_RET(tf, CTX_SYSCALL_ROLLBACK(p->last_syscall, p->sys_arg0));
}
#define SA_ONSTACK   0x08000000UL

/* Where this delivery's frame goes: below sp, or at the top of the alternate stack
 * for an SA_ONSTACK handler unless already running on it. QEMU's coroutines and any
 * handler for a stack overflow depend on the frame not landing on the old stack. */
uint64_t sig_frame_sp(process_t *p, unsigned long sa_flags, uint64_t sp)
{
	uint64_t lo = (uint64_t)p->altstack.ss_sp, size = p->altstack.ss_size;
	if (!(sa_flags & SA_ONSTACK) || size == 0 || (p->altstack.ss_flags & SS_DISABLE)) return sp;
	if (sp >= lo && sp - lo < size) return sp;
	return lo + size;
}

/* The task's alternate stack becomes *ss: sigaltstack(2), and rt_sigreturn on
 * the ABIs whose frame carries it. 0, or -errno with the old one kept; EPERM
 * while usp runs on the old one. */
long sig_altstack_set(process_t *p, const stack_t *ss, uint64_t usp)
{
	uint64_t lo = (uint64_t)p->altstack.ss_sp;
	if (p->altstack.ss_size && usp >= lo && usp - lo < p->altstack.ss_size) return -EPERM;
	int mode = (int)((unsigned)ss->ss_flags & ~SS_AUTODISARM);
	if (mode != 0 && mode != SS_ONSTACK && mode != SS_DISABLE) return -EINVAL;
	if (mode == SS_DISABLE) {
		p->altstack = (stack_t){ .ss_flags = SS_DISABLE };
		return 0;
	}
	if (ss->ss_size < ARCH_MINSIGSTKSZ) return -ENOMEM;
	p->altstack = *ss;
	return 0;
}
#define SA_RESETHAND 0x80000000UL

int task_has_actionable_signal(void) { return task_has_actionable_signal_but(0); }

/* Will a signal end the current task: SIGKILL, the end of its group, or one it
 * neither blocks nor handles and whose default is to kill? Linux turns those
 * into a SIGKILL when they are sent, so they end the waits that others do not. A
 * tracer sees a signal before it has any effect. */
int task_has_deadly_signal(void)
{
	process_t *p = task_current();
	if (fatal_signal_pending(p) || !p->sighand) return 1;
	uint64_t mask = p->tracer ? 0 : p->sig_pending & ~p->sig_mask;
	while (mask) {
		int sig = __builtin_ctzll(mask) + 1;
		mask &= mask - 1;
		if (!p->sighand->actions[sig - 1].sa_handler && sig_default_kill(sig)) return 1;
	}
	return 0;
}

/* the same as task_has_actionable_signal, leaving the signals of `but` out: ones
 * the caller takes itself */
int task_has_actionable_signal_but(uint64_t but)
{
	process_t *p = task_current();
	if (!p->sighand) return 1;           /* exiting: a driver's close must not wait on */
	if (task_must_freeze(p)) return 1;   /* a stop, as SIGSTOP's: the call goes on after the thaw */
	uint64_t mask = p->sig_pending & ~p->sig_mask & ~but;
	while (mask) {
		int sig = __builtin_ctzll(mask) + 1;
		mask &= mask - 1;
		void (*handler)(int) = p->sighand->actions[sig - 1].sa_handler;
		/* SIGCONT resumed a stopped task when it was sent (sig_cont_stop_locked).
		 * Left at SIG_DFL or SIG_IGN it has nothing more to do, and Linux drops
		 * it unless a tracer wants to see it: a blocked write or read goes on
		 * waiting. systemd sends SIGTERM then SIGCONT, and a daemon's write to a
		 * busy terminal came back short. Only a handler makes it count. */
		if (sig == SIGCONT && !p->tracer && (!handler || (uintptr_t)handler == 1)) continue;
		if ((uintptr_t)handler == 1) continue;   /* SIG_IGN */
		if (!handler && sig_default_stop(sig)) return 1;
		if (!handler && !sig_default_kill(sig)) continue; /* SIG_DFL non-fatal */
		return 1;
	}
	return 0;
}

static int signal_dispatch_one(arch_context_t *tf);
static void freeze_wait(arch_context_t *tf, process_t *p);

#define SYNC_SIG_MASK (SIG_BIT(SIGSEGV) | SIG_BIT(SIGBUS) | SIG_BIT(SIGILL) | \
                       SIG_BIT(SIGTRAP) | SIG_BIT(SIGFPE) | SIG_BIT(SIGSYS))

/* Which of the signals `ready` p takes next, 0 for none. As on Linux: a kill;
 * then the fault at hand, for its frame has to hold the instruction that
 * faulted; the others a fault raises; the rest by number. */
static int sig_next(const process_t *p, uint64_t ready)
{
	const uint64_t first[] = { SIG_BIT(SIGKILL), p->fault_sig ? SIG_BIT(p->fault_sig) : 0, SYNC_SIG_MASK, ~0ULL };
	for (int i = 0; i < 4; i++)
		if (ready & first[i]) return __builtin_ctzll(ready & first[i]) + 1;   /* ll: a long is 32 bits on mips; ctzl gave 33 for 37 */
	return 0;
}

/* Take the next signal of `set` pending on p, or left on its thread group when
 * every thread blocked it. Returns it, 0 if none; *have says si was filled in. */
int task_dequeue_signal(process_t *p, uint64_t set, sigqueue_t *si, int *have)
{
	int sig = 0;
	*have = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (;;) {
		process_t *t = p;
		if (!(p->sig_pending & set))
			for (process_t *c = proctab[0]->next; c && c != proctab[0]; c = c->next)
				if (c->tgid == p->tgid && (c->sig_pending & set)) { t = c; break; }
		uint64_t ready = t->sig_pending & set;
		if (!ready) break;
		sig = sig_next(t, ready);
		*have = sig_take_locked(t, sig, si);
		if (*have >= 0) break;
		*have = sig = 0;   /* a stale timer's is none, and off the queue: the next one */
	}
	spin_unlock_irq(&sched_lock, f);
	return sig;
}

/* Has task_dequeue_signal something of set for p? */
int task_signal_waiting(process_t *p, uint64_t set)
{
	if (p->sig_pending & set) return 1;
	if (p->tgid == (pid_t)p->pid) return 0;
	uint64_t f = spin_lock_irq(&sched_lock);   /* what every thread blocks waits on the leader */
	process_t *l = p->tgid > 0 && p->tgid < proc_cnt ? proctab[p->tgid] : NULL;
	int r = l && (l->sig_pending & set);
	spin_unlock_irq(&sched_lock, f);
	return r;
}

/* The task's own instruction faulted. It cannot go on past the fault, so unlike a
 * posted signal this one is not optional: blocked or ignored, it takes the default
 * action. A handler runs as usual, and may fix the cause or longjmp away. */
/* A synchronous fault's siginfo: si_addr lies where si_pid is, over si_uid too when
 * a pointer is 8 bytes; SIGSYS's _syscall and _arch follow it at once. */
static void fault_siginfo(process_t *p, sigqueue_t *si)
{
	int wide = sizeof(void *) == 8;
	si->si_code = p->fault_code;
	si->si_errno = p->fault_errno;
	si->si_pid  = (pid_t)(uint32_t)p->fault_addr;
	si->si_uid  = (uid_t)(wide ? p->fault_addr >> 32 : p->fault_value);
	si->si_value = wide ? p->fault_value : p->fault_value >> 32;
}

/* Blocked or ignored, a forced signal takes its default action. Caller holds
 * sched_lock. */
static void force_unblock(process_t *p, int sig)
{
	uint64_t bit = SIG_BIT(sig);
	sigaction_t *sa = &p->sighand->actions[sig - 1];
	if ((p->sig_mask & bit) || (uintptr_t)sa->sa_handler == 1) {
		sa->sa_handler = 0;
		p->sig_mask &= ~bit;
	}
}

/* SECCOMP_RET_TRAP (Linux force_sig_seccomp): SIGSYS on the way out of the
 * syscall the filter did not let run. si_code SYS_SECCOMP, si_call_addr just
 * past the syscall instruction, si_syscall and si_arch, si_errno the filter's
 * data. Forced: blocked or ignored, it kills. */
void task_force_seccomp(uint64_t call_addr, int nr, uint32_t arch, int data)
{
	process_t *p = task_current();
	int sig = SIGSYS;
	uint64_t f = spin_lock_irq(&sched_lock);
	force_unblock(p, sig);
	p->fault_sig   = sig;
	p->fault_code  = 1;   /* SYS_SECCOMP */
	p->fault_addr  = call_addr;
	p->fault_err   = 0;
	p->fault_trap  = 0;
	p->fault_value = (uint32_t)nr | ((uint64_t)arch << 32);
	p->fault_errno = data;
	p->sig_pending |= SIG_BIT(sig);
	spin_unlock_irq(&sched_lock, f);
}

void task_force_sig(int sig, int to_default)
{
	process_t *p = task_current();
	uint64_t f = spin_lock_irq(&sched_lock);
	if (to_default) p->sighand->actions[sig - 1].sa_handler = 0;
	force_unblock(p, sig);
	p->fault_sig   = sig;
	p->fault_code  = 0x80;   /* SI_KERNEL */
	p->fault_addr  = 0;
	p->fault_err   = 0;
	p->fault_trap  = 0;
	p->fault_value = 0;
	p->fault_errno = 0;
	p->sig_pending |= SIG_BIT(sig);
	spin_unlock_irq(&sched_lock, f);
}

void task_force_fault(arch_context_t *tf, int sig, int code, uint64_t addr, uint64_t err, uint64_t trap)
{
	process_t *p = task_current();
	uint64_t bit = SIG_BIT(sig);
	uint64_t f = spin_lock_irq(&sched_lock);
	force_unblock(p, sig);
	p->fault_value = 0;
	p->fault_errno = 0;
	p->fault_sig  = sig;
	p->fault_code = code;
	p->fault_addr = addr;
	p->fault_err  = err;
	p->fault_trap = trap;
	p->sig_pending |= bit;
	spin_unlock_irq(&sched_lock, f);
	signal_dispatch(tf);
}

/* The fault log names what the process gets: a SIGBUS (a store past a file's
 * end, a full disk under a shared mapping) logged as "segfault" sent a reader
 * after the wrong cause. */
const char *sig_fault_label(int sig)
{
	switch (sig) {
	case SIGBUS:  return "bus error";
	case SIGFPE:  return "arithmetic fault";
	case SIGILL:  return "illegal instruction";
	case SIGTRAP: return "trap";
	default:      return "segfault";
	}
}

/* Would this fault end the process? Then its diagnostics are worth logging. */
int task_fault_fatal(int sig)
{
	process_t *p = task_current();
	void (*h)(int) = p->sighand->actions[sig - 1].sa_handler;
	return (uintptr_t)h <= 1 || (p->sig_mask & SIG_BIT(sig));
}

/* Every signal the task can take, as on Linux: the program does not run on
 * between two. Each handler's frame goes on top of the one before, so the last
 * one's runs first. Its cgroup may have been frozen before any of them, which
 * holds the rest back. No more than can wait at a time: interrupts are off
 * here, and other CPUs may go on sending. */
static void take_signals(arch_context_t *tf)
{
	process_t *p = task_current();
	for (int n = NSIG + SIGQUEUE_MAX; n; n--) {
		if (p && CTX_FROM_USER(tf)) freeze_wait(tf, p);
		if (!signal_dispatch_one(tf)) break;
	}
}

void signal_dispatch(arch_context_t *tf)
{
	process_t *p = task_current();
	/* back into a domain: the frame is its, not the task's. A signal waits
	 * until the task is out and on its own way to user mode. */
	if (task_in_domain(p) && CTX_FROM_USER(tf)) { domain_user_return(tf); return; }
	/* past a cgroup's memory.high in this syscall: give back and wait first,
	 * as Linux's resume_user_mode_work runs mem_cgroup_handle_over_high */
	if (p && p->mem_high_due && CTX_FROM_USER(tf) && spin_held_count() == 0) {
		uint64_t irqf = irq_save();
		irq_enable();
		cgroup_handle_high();
		irq_restore(irqf);
	}
	/* a task that slept in a stop has had signals meanwhile, the SIGKILL that ended
	 * the stop among them */
	take_signals(tf);
	p = task_current();
	/* rseq: after a switch away (here too, if a stop slept above). A bad area
	 * leaves a forced SIGSEGV, which goes out now, before user mode, as on Linux */
	if (p && CTX_FROM_USER(tf) && rseq_user_return(tf, p)) take_signals(tf);
	/* Interrupted by a signal that ran no handler: nobody should see the EINTR.
	 * Only on the user frame: a job stop sleeps inside this function, and the
	 * way back from that sleep passes here with a kernel frame. */
	if (p && p->sys_intr && CTX_FROM_USER(tf)) {
		p->resume_end = p->sys_end;
		p->sys_intr = SYSINTR_FINAL;
		syscall_rewind(tf, p);
	}
	/* a pc or sp the CPU cannot return to and the arch cannot recover from
	 * there, chosen through sigaction, sigreturn, ptrace or clone */
	if (p && CTX_FROM_USER(tf) && !arch_user_frame_ok(tf)) {
		p->exit_code = SIGSEGV; p->killed_by_sig = 1;
		arch_get_cpu_ctx()->wd_where = "sig:badframe";
		task_exit();
	}
	/* nothing was delivered under a wait's own mask. Only on the user frame: kernel
	 * frames pass here while a pselect sleeps, and while a tracer looks at the end
	 * of a call that the signal still pending under that mask ended */
	if (p && p->sig_mask_saved && CTX_FROM_USER(tf)) {
		p->sig_mask = p->sig_saved_mask;
		p->sig_mask_saved = 0;
	}
	/* last: any stop above may be where the tracer asked for a step */
	ptrace_apply_singlestep(tf);
}

/* siginfo_t as the ABI lays it out (asm/signal.h may move these): signo at 0,
 * errno and code after it, the union past them. Generic and 64-bit: errno 4,
 * code 8, union 16 (a long aligns it). mips o32: code 4, errno 8, union 12;
 * written as the generic one, a handler read si_pid from padding and the pid
 * as si_uid. */
#ifndef ARCH_SI_ERRNO_OFF
#define ARCH_SI_ERRNO_OFF 4
#define ARCH_SI_CODE_OFF  8
#define ARCH_SI_UNION_OFF 16
#endif

/* All 128 bytes, the rest zero. The union holds pid then uid (or, for a fault,
 * the address's two halves: si_addr on either word size), then sigval as wide
 * as a pointer (on 32 bits its low word: big-endian put the high one there). */
void sig_put_siginfo(uint8_t *info, const sigqueue_t *si)
{
	memset(info, 0, 128);
	uint8_t *u = info + ARCH_SI_UNION_OFF;
	*(int32_t  *)(info + 0) = si->si_signo;
	*(int32_t  *)(info + ARCH_SI_ERRNO_OFF) = arch_errno_value(si->si_errno);
	*(int32_t  *)(info + ARCH_SI_CODE_OFF) = si->si_code;
	*(int32_t  *)(u + 0) = (int32_t)si->si_pid;
	*(uint32_t *)(u + 4) = (uint32_t)si->si_uid;
	if (sizeof(void *) == 8) memcpy(u + 8, &si->si_value, 8);
	else { uint32_t v = (uint32_t)si->si_value; memcpy(u + 8, &v, 4); }
}

/* The other way, for a siginfo the user hands in (PTRACE_SETSIGINFO) */
void sig_get_siginfo(sigqueue_t *si, const uint8_t *info)
{
	const uint8_t *u = info + ARCH_SI_UNION_OFF;
	si->si_signo = *(const int32_t *)(info + 0);
	si->si_errno = *(const int32_t *)(info + ARCH_SI_ERRNO_OFF);
	si->si_code  = *(const int32_t *)(info + ARCH_SI_CODE_OFF);
	si->si_pid   = (pid_t)*(const int32_t *)(u + 0);
	si->si_uid   = (uid_t)*(const uint32_t *)(u + 4);
	if (sizeof(void *) == 8) memcpy(&si->si_value, u + 8, 8);
	else { uint32_t v; memcpy(&v, u + 8, 4); si->si_value = v; }
}

/* Take the next unblocked pending signal (sig_next) off p and fill *si for it.
 * Returns it, or 0 when nothing is deliverable. */
static int sig_take_next(process_t *p, sigqueue_t *si)
{
	int sig, have_si;
	do {
		sig = sig_next(p, p->sig_pending & ~p->sig_mask);
		if (!sig) return 0;

		/* Serialize with the lock-holding signal posters (task_signal*, and
		 * sched_tick's SIGALRM/SIGVTALRM/SIGPROF). On aarch64 a timer tick can nest
		 * into this IRQ-on syscall-return path; without the lock this read-modify-
		 * write could erase a bit a poster OR'd in concurrently — a silently dropped
		 * signal. (Cross-CPU on both arches.) */
		uint64_t sigf = spin_lock_irq(&sched_lock);
		/* a SIGCONT takes a stop signal back, and it may since it was chosen */
		have_si = p->sig_pending & SIG_BIT(sig) ? sig_take_locked(p, sig, si) : -1;
		if (have_si >= 0) p->job_stop_due = 1;   /* of any signal: a tracer may put a stop in its place */
		spin_unlock_irq(&sched_lock, sigf);
	} while (have_si < 0);   /* a stale timer signal, dropped, or one taken back: the next */

	if (!have_si) {
		si->si_signo = sig;
		si->si_errno = 0;
		si->si_code  = 0;   /* sent by the kernel */
		si->si_pid   = 0;
		si->si_uid   = 0;
		si->si_value = 0;
	}
	if (p->fault_sig == sig) fault_siginfo(p, si);
	return sig;
}

/* Everything but running a user handler: stop, continue, ignore or the default
 * action. 1: the signal was dealt with here. */
/* The other half of SIGNAL_UNKILLABLE: a namespace's init does not die, stop
 * or dump of a signal it left at SIG_DFL, unless the kernel forced it (a
 * fault: init's SIGSEGV still ends it, and the system with it). SIGKILL and
 * SIGSTOP got here only from outside (target_refuses_locked). */
static int init_ignores(process_t *p, int sig, void (*handler)(int))
{
	return !handler && sig != SIGKILL && sig != SIGSTOP && p->fault_sig != sig && task_is_ns_init(p);
}

/* The default action that ends the process */
static void sig_die(arch_context_t *tf, process_t *p, int sig)
{
	/* nothing returns to tf: interrupts on, as task_exit has them, for the core file too */
	irq_enable();
	p->killed_by_sig  = 1;
	/* 0x80 in a signal death's status is WCOREDUMP */
	p->exit_code      = sig | (coredump(p, sig, tf) ? 0x80 : 0);
	arch_get_cpu_ctx()->wd_where = "sig:kill";
	task_exit();
}

static int sig_default_core(int sig)
{
	return sig == SIGQUIT || sig == SIGILL || sig == SIGTRAP || sig == SIGABRT || sig == SIGBUS ||
	       sig == SIGFPE || sig == SIGSEGV || sig == SIGXCPU || sig == SIGXFSZ || sig == SIGSYS;
}

/* The pending signal that ends p even while its cgroup is frozen, 0 if none:
 * SIGKILL, or one left at its default that kills without a core file, which
 * Linux turns into SIGKILL as it is sent. Every other signal waits for the thaw. */
static int sig_ends_frozen(process_t *p)
{
	if (fatal_signal_pending(p)) return SIGKILL;
	if (p->tracer) return 0;
	for (uint64_t m = p->sig_pending & ~p->sig_mask; m; m &= m - 1) {
		int sig = __builtin_ctzll(m) + 1;
		void (*h)(int) = p->sighand->actions[sig - 1].sa_handler;
		if (!h && sig_default_kill(sig) && !sig_default_core(sig) && !init_ignores(p, sig, h)) return sig;
	}
	return 0;
}

/* The freezer's stop (kernel/cgroup.c), on the way to user mode and before any
 * signal is taken */
static void freeze_wait(arch_context_t *tf, process_t *p)
{
	int sig = 0;
	if (!p->cg_stopped && !cgroup_freezing(p->cgroup)) return;
	cgroup_stop_begin(p);
	arch_get_cpu_ctx()->wd_where = "cgroup:frozen";
	while (p->cg_stopped) {
		while (cgroup_freezing(p->cgroup) && !(sig = sig_ends_frozen(p)))
			task_sleep_if(cgroup_freezing(p->cgroup) && !sig_ends_frozen(p));
		cgroup_stop_end(p, sig != 0);
	}
	p->ctx = tf;   /* sleeping saved a deeper frame there */
	if (sig && !fatal_signal_pending(p)) sig_die(tf, p, sig);
}

static int sig_no_handler(arch_context_t *tf, process_t *p, int sig, void (*handler)(int))
{
	if (init_ignores(p, sig, handler)) return 1;

	/* Job-control stop: SIG_DFL for SIGSTOP/TSTP/TTIN/TTOU stops the process.
	 * SIGSTOP is uncatchable. We sleep here on the user-return path; SIGCONT (or
	 * a fatal signal) resumes us via sig_cont_stop_locked clearing job_stopped.
	 *
	 * If the task is traced, a stopping signal is a ptrace group-stop: report it
	 * to the tracer (unconditionally, not gated on waitpid WUNTRACED) and sleep
	 * until PTRACE_CONT/DETACH or a fatal signal. Without this an ATTACH-induced
	 * SIGSTOP on a sleeping tracee stops the task but the tracer's plain waitpid
	 * never sees it — a permanent wedge. */
	if (sig == SIGSTOP || (sig_default_stop(sig) && !handler)) {
		if (p->tracer) {
			ptrace_group_stop(sig);
		} else {
			job_stop_self(sig);
		}
		/* Sleeping here saved a deeper frame in p->ctx, and the return path
		 * restores from p->ctx: point it back, or it resumes from a dead frame. */
		p->ctx = tf;
		return 1;
	}

	/* SIG_IGN = 1 */
	if ((uintptr_t)handler == 1) return 1;

	/* SIG_DFL = 0 or NULL */
	if (!handler) {
		if (sig_default_kill(sig)) sig_die(tf, p, sig);
		return 1;
	}
	return 0;
}


/* Take one signal and do what it asks: its default action, or its handler's
 * frame. 0: there was none to take. */
static int signal_dispatch_one(arch_context_t *tf)
{
	arch_get_cpu_ctx()->wd_where = "signal_dispatch";
	/* Only deliver signals when returning to user space */
	if (!CTX_FROM_USER(tf)) return 0;
	process_t *p = task_current();
	if (!p) return 0;

	/* Catch a kernel-stack overflow in the same trap that caused it. */
	kstack_check();

	if (p->group_exiting) task_exit();
	/* children the process ignored, gone. The count is on its sighand: read
	 * proctab without sched_lock here and a pid table being grown was read
	 * after its free (c1331: a general protection fault in the suite). */
	if (p->sighand && p->sighand->autoreap_zombies) proc_reap_auto(p);

	sigqueue_t si;
	int sig = sig_take_next(p, &si);
	if (!sig) return 0;

	/* A traced task shows the tracer each signal first; stops have their own path */
	if (p->tracer && sig != SIGKILL && !(sig == SIGSTOP || sig_default_stop(sig))) {
		int s2 = ptrace_signal_stop(tf, sig, &si);   /* fills si for s2 */
		if (!s2) return 1;            /* the tracer dropped it */
		sig = s2;
	}

	sigaction_t *sa = &p->sighand->actions[sig - 1];
	void (*handler)(int) = sa->sa_handler;

	if (sig_no_handler(tf, p, sig, handler)) return 1;
	arch_get_cpu_ctx()->wd_where = "sig:frame";
	p->resume_end = 0;   /* the handler's own calls start afresh */

	if (p->sys_intr) {
		int kind = p->sys_intr;
		p->sys_intr = SYSINTR_FINAL;
		if (kind == SYSINTR_ALWAYS || (kind == SYSINTR_SA && (sa->sa_flags & SA_RESTART))) syscall_rewind(tf, p);
	}

	/* an interrupted rseq critical section restarts: the frame saves abort_ip.
	 * A bad area is Linux's force_sigsegv, before the handler's mask applies: a
	 * SIGSEGV pending (its handler back to default when it is the one being
	 * delivered), taken next unless the handler's mask holds it back,
	 * so the handler still runs and the SIGSEGV ends the task after it. */
	if (rseq_signal_deliver(tf, p)) task_force_sig(SIGSEGV, sig == SIGSEGV);

	/* Deliver to user handler: redirect the trap frame */
	/* Block this signal during handler execution; save old mask for restore */
	uint64_t mask = p->sig_mask, old_mask = p->sig_mask_saved ? p->sig_saved_mask : mask;
	int saved = p->sig_mask_saved;
	p->sig_mask_saved = 0;
	if (!(sa->sa_flags & SA_NODEFER)) p->sig_mask |= SIG_BIT(sig);
	p->sig_mask |= sa->sa_mask;

	/* Node's SIGTERM handler resets stdio and re-raises: without the reset it runs
	 * again for ever, and no SIGTERM ends the process */
	if (sa->sa_flags & SA_RESETHAND) sa->sa_handler = NULL;

	arch_ptrace_single_step(tf, 0);   /* the tracer's step is no part of the context saved */
	if (arch_sig_setup_frame(tf, p, sig, handler, sa, &si, old_mask)) {
		/* No room for the frame (a bad or read-only stack): the handler does not
		 * run and its mask is not taken, the task gets a SIGSEGV (Linux's
		 * force_sigsegv). Its handler may run, on a stack of its own or once the
		 * first one can be written again (LTP signal06); one that has no frame
		 * either is back to default, which ends the task. */
		p->sig_mask = mask;
		p->sig_mask_saved = saved;
		task_force_sig(SIGSEGV, sig == SIGSEGV);
	} else {
		if (p->fault_sig == sig) p->fault_sig = 0;   /* told: one that is sent later is no fault */
		/* stepped into the handler: a stop at its first instruction, as on Linux */
		if (p->single_step && ptrace_trap(SIGTRAP)) p->ctx = tf;
	}
	return 1;
}
