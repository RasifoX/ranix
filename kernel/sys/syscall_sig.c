/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── signal-management syscalls ──────────────────────────────────────────────
 * Installing handlers (rt_sigaction), blocking/unblocking signals
 * (rt_sigprocmask), and sending them (kill/tgkill). The actual delivery — where
 * a pending unmasked signal redirects a returning trap frame to its handler or
 * applies the default action — lives in signal_dispatch (kernel/sched.c); the
 * frame restore after a handler returns is sys_rt_sigreturn (kernel/syscall.c).
 *
 * Compiled as part of syscall.c (textual include): NSIG, SIGKILL and
 * sigaction_t are already in scope.
 * ───────────────────────────────────────────────────────────────────────── */

/* The action for sig: *old is what it was, then it is *new; either may be NULL.
 * SIGKILL's and SIGSTOP's can be asked for, not changed, and no handler blocks
 * the two. */
static long do_sigaction(int sig, sigaction_t *new, sigaction_t *old)
{
	if (sig <= 0 || sig > NSIG || (new && (sig == SIGKILL || sig == SIGSTOP))) return -EINVAL;
	sigaction_t *k = &task_current()->sighand->actions[sig - 1];
	if (old) *old = *k;
	if (new) {
		new->sa_mask &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
		*k = *new;
	}
	return 0;
}

static long sys_rt_sigaction(int sig, const sigaction_t *act, sigaction_t *oldact, size_t sigsetsize)
{
	/* exactly the kernel's sigset_t, as Linux: any other size was taken, a
	 * size of -1 too (LTP rt_sigaction03: 150 failures) */
	if (!sigset_size_ok(sigsetsize)) return -EINVAL;

	/* struct sigaction as the ABI lays it out (asm/signal.h), into and out of
	 * the kernel's own form; the first 64 signals of a larger sa_mask. The new
	 * one is read first: both may be the same buffer. */
	uint8_t ubuf[ARCH_SIGACTION_USIZE];
	sigaction_t new = { 0 }, old;
	if (act) {
		if (copy_from_user(ubuf, act, sizeof ubuf) != 0) return -EFAULT;
		arch_sigaction_in(&new, ubuf);
	}
	long r = do_sigaction(sig, act ? &new : NULL, oldact ? &old : NULL);
	if (r || !oldact) return r;
	arch_sigaction_out(ubuf, &old);
	return copy_to_user(oldact, ubuf, sizeof ubuf) ? -EFAULT : 0;
}

static long sys_rt_sigprocmask(int how, const uint64_t *set, uint64_t *oldset, size_t sigsetsize)
{
	if (!sigset_size_ok(sigsetsize)) return -EINVAL;   /* Linux: exactly sizeof(sigset_t) */
	process_t *p = task_current();
	if (oldset) {
		if (sigset_to_user_n(oldset, p->sig_mask, sigsetsize) != 0)
			return -EFAULT;
	}
	if (set) {
		uint64_t new_set;
		if (sigset_from_user(&new_set, set) != 0)
			return -EFAULT;

		if (how == SIG_BLOCK_ABI) p->sig_mask |= new_set;
		else if (how == SIG_UNBLOCK_ABI) p->sig_mask &= ~new_set;
		else if (how == SIG_SETMASK_ABI) p->sig_mask = new_set;
		else return -EINVAL;

		p->sig_mask &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));  /* unblockable */
	}
	return 0;
}

/* Process-directed signal to a pinned task, from the caller (SI_USER). */
static long kill_task(process_t *t, int sig)
{
	if (sig < 0 || sig > NSIG) return -EINVAL;
	if (!signal_may_send(task_current(), t, sig)) return -EPERM;
	if (!sig) return 0;
	pid_t pid;
	uid_t uid;
	signal_sender(t, &pid, &uid);
	return task_signal_info(t, sig, SI_USER, pid, uid, 0, 0);   /* any eligible thread */
}

/* tgkill, tkill: to exactly thread t, from the caller (SI_TKILL). */
static long tkill_task(process_t *t, int sig)
{
	if (!signal_may_send(task_current(), t, sig)) return -EPERM;
	if (!sig) return 0;   /* 0 only probes */
	pid_t pid;
	uid_t uid;
	signal_sender(t, &pid, &uid);
	return task_signal_info(t, sig, SI_TKILL, pid, uid, 0, 1);
}

/* O_ASYNC on or off, by fcntl(F_SETFL) or ioctl(FIOASYNC) */
int vfs_file_set_async(vfs_file_t *f, int on)
{
	if (!on == !(f->flags & O_ASYNC)) return 0;
	if (!f->inode || !f->inode->fops || !f->inode->fops->takes_async) return -ENOTTY;
	if (on) __atomic_fetch_or(&f->flags, O_ASYNC, __ATOMIC_ACQ_REL);
	else    __atomic_fetch_and(&f->flags, ~O_ASYNC, __ATOMIC_ACQ_REL);
	pipe_fcntl_async(f);
	return 0;
}

/* O_ASYNC: the open file is ready, and its owner (F_SETOWN) hears so by the
 * signal F_SETSIG chose, SIGIO by default. */
void vfs_file_sigio(vfs_file_t *f)
{
	if (!f || !(f->flags & O_ASYNC)) return;
	vfs_file_signal_owner(f);
}

/* The open file's owner hears F_SETSIG's signal, SIGIO by default: O_ASYNC
 * readiness, a lease being broken. */
void vfs_file_signal_owner(vfs_file_t *f)
{
	if (!f || !f->owner) return;
	int sig = f->owner_sig ? f->owner_sig : SIGIO;
	/* as Linux sigio_perm: each target only if whoever set the owner may
	 * signal it (uid rule of kill, euid 0 any), not whoever caused the event */
	struct sig_creds c = { f->owner_uid, f->owner_euid, f->owner_asess, f->owner_euid == 0 };
	if (f->owner > 0) {
		process_t *p = proc_get(f->owner);
		if (p && sig_creds_may_send(&c, p)) {
			if (f->owner_type == F_OWNER_TID) task_signal(p, sig);
			else                              task_signal_group(p, sig);
		}
		proc_put(p);
	} else {
		task_signal_pgrp_as(&c, -f->owner, sig);
	}
}

/* F_SETOWN and the kernel's own __f_setown: the owner, and the caller's uids
 * that later decide what it may be sent (Linux f_modown) */
void vfs_file_set_owner(vfs_file_t *f, int owner, int type)
{
	process_t *me = task_current();
	f->owner_type = type;
	f->owner = owner;
	if (owner && me) {
		f->owner_uid = me->uid;
		f->owner_euid = me->euid;
		f->owner_asess = me->asess;
	}
}

static long sys_kill(pid_t pid, int sig)
{
	if (sig < 0 || sig > NSIG) return -EINVAL;
	process_t *cur = task_current();

	if (pid > 0) {
		process_t *p = proc_get_user(pid);
		if (!p) return -ESRCH;
		long r = kill_task(p, sig);
		proc_put(p);
		return r;
	}

	if (pid == -1) return task_kill_many(cur, 0, sig);

	/* pid==0 → caller's group; pid<-1 → group -pid. The stored pgrp is a global
	 * pid, so map the supplied ns-local number to it. */
	pid_t pgrp = pid ? pid_from_user(-pid) : cur->pgrp;
	if (!pgrp) return -ESRCH;
	return task_kill_many(cur, pgrp, sig);
}

/* tgkill: signal a specific thread (tid), but only if it still belongs to the
 * named thread group (tgid). Threads are individual process_t sharing a tgid,
 * so the tid resolves directly; the tgid check guards against a stale tid that
 * has exited and been reused by an unrelated process. */
/* A thread that has exited is no target for tkill/tgkill, though its slot may
 * wait to be reaped (Linux: its pid is detached at exit; LTP tgkill03 sends to
 * a defunct tid and wants ESRCH). A group leader stays: its pid names the group. */
static int thread_gone(process_t *t)
{
	return t->pid != t->tgid && (t->state == PROC_ZOMBIE || t->state == PROC_DEAD);
}

static long sys_tgkill(pid_t tgid, pid_t tid, int sig)
{
	if (tgid <= 0 || tid <= 0 || sig < 0 || sig > NSIG) return -EINVAL;
	process_t *t = proc_get_user(tid);
	process_t *leader = proc_get_user(tgid);
	long r = 0;
	if (!t || !leader || t->tgid != leader->pid) r = -ESRCH; /* tid not in tgid */
	else if (thread_gone(t)) r = -ESRCH;
	else r = tkill_task(t, sig);
	proc_put(leader);
	proc_put(t);
	return r;
}

/* tkill: this thread and no other. pthread_kill and raise rely on it: QEMU blocks a
 * signal, sends it to itself and waits for it, and a sibling that took it instead
 * leaves the sender asleep. */
static long sys_tkill(pid_t tid, int sig)
{
	if (tid <= 0 || sig < 0 || sig > NSIG) return -EINVAL;
	process_t *t = proc_get_user(tid);
	if (!t) return -ESRCH;
	long r = thread_gone(t) ? -ESRCH : tkill_task(t, sig);
	proc_put(t);
	return r;
}

/* sigwait, sigwaitinfo, sigtimedwait: take a signal out of the pending set instead
 * of delivering it. A sender picks this thread for one of the set, blocked or not
 * (sig_waits); the loop dequeues before user mode is reached, so no handler runs. */
static long sys_rt_sigtimedwait(const uint64_t *uset, void *uinfo, const linux_timespec_t *uto, size_t sz)
{
	if (!sigset_size_ok(sz)) return -EINVAL;   /* 16 on mips: it waited for nothing */
	uint64_t set;
	if (sigset_from_user(&set, uset) != 0) return -EFAULT;
	set &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	uint64_t end = 0;
	if (uto) {
		linux_timespec_t k;
		if (copy_from_user(&k, uto, sizeof(k)) != 0) return -EFAULT;
		if (k.tv_sec < 0 || k.tv_nsec < 0 || k.tv_nsec >= 1000000000L) return -EINVAL;
		/* an instant on CLOCK_MONOTONIC, decided on the clock, ended by the one-shot timer */
		uint64_t span = (uint64_t)k.tv_sec >= (uint64_t)-1 / 4 / 1000000000ULL ? (uint64_t)-1 / 4
		              : (uint64_t)k.tv_sec * 1000000000ULL + (uint64_t)k.tv_nsec;
		end = mono_ns() + span;
	}
	process_t *p = task_current();
	long ret;
	/* before the first look: a signal sent from here on is one the sleep below
	 * sees pending. The mask stays as it is, for a blocked signal is kept
	 * whatever its action (sig_dropped_locked) */
	p->sig_waits = set;
	for (;;) {
		sigqueue_t si;
		int have = 0, sig = 0;
		int late = uto && mono_ns() >= end;   /* read before the last look */
		sig = task_dequeue_signal(p, set, &si, &have);
		if (sig) {
			ret = sig;
			if (uinfo) {   /* in the ABI's siginfo_t (sig_put_siginfo) */
				uint8_t info[128];
				sigqueue_t q = { 0 };
				q.si_signo = sig;
				if (have) { q.si_code = si.si_code; q.si_pid = si.si_pid; q.si_uid = si.si_uid; q.si_value = si.si_value; }
				sig_put_siginfo(info, &q);
				if (copy_to_user(uinfo, info, sizeof(info)) != 0) ret = -14;
			}
			break;
		}
		/* the time is up: that is the answer, also with another signal pending.
		 * A zero timeout does not wait, so nothing can interrupt it. */
		if (late) { ret = -EAGAIN; break; }
		/* one of set that came after the look is no interruption: counted as
		 * one, the call gave EINTR with its signal pending */
		if (task_has_actionable_signal_but(set)) { ret = -EINTR; break; }
		/* one of set posted between the look above and here is seen there */
		task_sleep_unless_sigs_until_ns(set, uto ? end : 0);
	}
	p->sig_waits = 0;
	return ret;
}

/* sigqueue(2): post a signal to a process carrying si_value. The siginfo the
 * sender supplies is read from user memory; we only trust its si_code and
 * si_value and stamp the real sender pid/uid (Linux keeps the caller's, which
 * glibc and musl fill with the same getpid/getuid). */
/* Linux do_rt_sigqueueinfo: nobody, root included, may make a signal look like
 * the kernel's (si_code >= 0, e.g. a fake CLD_EXITED) or like a tgkill
 * (SI_TKILL) when sending to another task; to itself it may. tid is the
 * caller's argument, as the caller numbers tasks. */
static int siginfo_forged(int32_t si_code, pid_t tid)
{
	return (si_code >= 0 || si_code == SI_TKILL) && tid != task_vpid(task_current());
}

/* si_code and sigval from a siginfo_t the caller built, in the ABI's layout */
static int siginfo_from_user(const void *uinfo, int32_t *code, uint64_t *value)
{
	uint8_t info[128];
	if (copy_from_user(info, uinfo, sizeof info) != 0) return -1;
	sigqueue_t q;
	sig_get_siginfo(&q, info);
	*code = q.si_code;
	*value = q.si_value;
	return 0;
}

/* pidfd_send_signal to t: with no siginfo as kill(2) (SI_USER); with one, as
 * Linux's: its si_signo must be sig (EINVAL), and to another process it may not
 * look like the kernel's or a tgkill's (EPERM); its si_code and value are
 * delivered. Ranix ignored the siginfo and sent whatever sig was (LTP
 * pidfd_send_signal02 was killed by the signal it expected refused). */
static long pidfd_signal_task(process_t *t, int sig, const void *uinfo)
{
	if (sig < 0 || sig > NSIG) return -EINVAL;
	if (!uinfo) return kill_task(t, sig);
	uint8_t info[128];
	if (copy_from_user(info, uinfo, sizeof info) != 0) return -EFAULT;
	sigqueue_t q;
	sig_get_siginfo(&q, info);
	if (q.si_signo != sig) return -EINVAL;
	if ((q.si_code >= 0 || q.si_code == SI_TKILL) && t->tgid != task_current()->tgid) return -EPERM;
	if (!signal_may_send(task_current(), t, sig)) return -EPERM;
	if (!sig) return 0;
	pid_t spid;
	uid_t suid;
	signal_sender(t, &spid, &suid);
	return task_signal_info(t, sig, q.si_code, spid, suid, q.si_value, 0);
}

static long sys_rt_sigqueueinfo(pid_t pid, int sig, const void *uinfo)
{
	if (sig <= 0 || sig > NSIG) return -EINVAL;
	int32_t  si_code = 0;
	uint64_t si_value = 0;
	if (siginfo_from_user(uinfo, &si_code, &si_value)) return -EFAULT;
	if (siginfo_forged(si_code, pid)) return -EPERM;
	process_t *p = proc_get_user(pid);
	if (!p) return -ESRCH;
	long r = -EPERM;
	if (signal_may_send(task_current(), p, sig)) {
		pid_t spid;
		uid_t suid;
		signal_sender(p, &spid, &suid);
		r = task_signal_info(p, sig, si_code, spid, suid, si_value, 0);
	}
	proc_put(p);
	return r;
}

static long sys_rt_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig, const void *uinfo)
{
	if (tgid <= 0 || tid <= 0 || sig <= 0 || sig > NSIG) return -EINVAL;
	int32_t  si_code = 0;
	uint64_t si_value = 0;
	if (siginfo_from_user(uinfo, &si_code, &si_value)) return -EFAULT;
	if (siginfo_forged(si_code, tid)) return -EPERM;
	process_t *t = proc_get_user(tid);
	process_t *leader = proc_get_user(tgid);
	long r = -EPERM;
	if (!t || !leader || t->tgid != leader->pid) r = -ESRCH;
	else if (signal_may_send(task_current(), t, sig)) {
		pid_t spid;
		uid_t suid;
		signal_sender(t, &spid, &suid);
		r = task_signal_info(t, sig, si_code, spid, suid, si_value, 1);
	}
	proc_put(leader);
	proc_put(t);
	return r;
}

/* Return from a signal handler: restore the trap frame that signal_dispatch
 * saved on the user stack (full register set + the pre-signal mask), so the
 * interrupted code resumes exactly. Frame layout mirrors signal_dispatch. The
 * frame sits wherever the user's sp points, so it is staged through the checked
 * copy; a bad one is a SIGSEGV. */
static void sys_rt_sigreturn(arch_context_t *ctx)
{
	arch_rt_sigreturn(ctx, task_current());   /* the frame arch_sig_setup_frame built */
}
