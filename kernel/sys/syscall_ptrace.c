/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#define PTRACE_TRACEME    0
#define PTRACE_PEEKDATA   2
#define PTRACE_POKEDATA   5
#define PTRACE_CONT       7
#define PTRACE_KILL       8
#define PTRACE_SINGLESTEP 9
#define PTRACE_GETREGS   12
#define PTRACE_SETREGS   13
#define PTRACE_ATTACH    16
#define PTRACE_DETACH    17
#define PTRACE_SYSCALL   24
#define PTRACE_PEEKTEXT   1
#define PTRACE_PEEKUSER   3
#define PTRACE_POKETEXT   4
#define PTRACE_POKEUSER   6
#define PTRACE_GETFPREGS 14
#define PTRACE_SETFPREGS 15
#define PTRACE_SETOPTIONS  0x4200
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETSIGINFO  0x4202
#define PTRACE_SETSIGINFO  0x4203
#define PTRACE_GETREGSET   0x4204
#define PTRACE_SETREGSET   0x4205
#define PTRACE_O_TRACESYSGOOD 1
#define PTRACE_O_TRACEFORK    2
#define PTRACE_O_TRACEVFORK   4
#define PTRACE_O_TRACECLONE   8
#define PTRACE_O_TRACEEXEC    0x10
#define PTRACE_O_TRACEVFORKDONE 0x20
#define PTRACE_O_TRACEEXIT    0x40
#define PTRACE_O_TRACESECCOMP 0x80
#define PTRACE_O_MASK         (0xff | PTRACE_O_EXITKILL | PTRACE_O_SUSPEND_SECCOMP)
#define PTRACE_EVENT_FORK  1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC  4
#define PTRACE_EVENT_VFORK_DONE 5
#define PTRACE_EVENT_EXIT  6
#define PTRACE_EVENT_SECCOMP 7
#define NT_PRSTATUS 1
#define NT_FPREGSET 2
#define FPREGS_MAX  528   /* the largest set of an architecture: aarch64's */

/* user_regs_struct as this ABI lays it out (asm/ptrace.h) */
#include <asm/ptrace.h>
#ifndef ARCH_PTRACE_STEPS                 /* 0: the CPU has no single step */
#define ARCH_PTRACE_STEPS 1
#endif
#ifndef ARCH_NT_FPREGS                    /* the regset the FP image is, and its size */
#define ARCH_NT_FPREGS NT_FPREGSET
#endif
#ifndef ARCH_PTRACE_FP_BYTES
#define ARCH_PTRACE_FP_BYTES 512
#endif

static void ptrace_do_stop(process_t *p)
{
	process_t *tracer = proc_get(p->tracer);
	proc_wake_tracer(p);
	if (tracer) {
		task_wake(tracer);
		task_signal_group(tracer, SIGCHLD);   /* gdb sleeps in sigsuspend, not wait */
		proc_put(tracer);
	}
	/* resumed by the tracer's task_wake (PTRACE_CONT) or a signal */
	cgroup_stop_begin(p);
	while (p->ptrace_in_syscall && p->tracer && !(p->sig_pending & SIG_BIT(SIGKILL)))
		task_sleep_if(p->ptrace_in_syscall && p->tracer &&
		              !(p->sig_pending & SIG_BIT(SIGKILL)));
	cgroup_stop_end(p, 1);
	p->ptrace_in_syscall = 0;
}

/* A stopping signal (SIGSTOP/TSTP/TTIN/TTOU, including the one PTRACE_ATTACH
 * injects) hit a traced task: enter a ptrace group-stop. Reported to the tracer
 * regardless of waitpid WUNTRACED, and resumed by PTRACE_CONT/DETACH (which clear
 * ptrace_stop + wake) or a fatal signal. Called from signal_dispatch on the
 * user-return path. */
void ptrace_group_stop(int sig)
{
	process_t *p = task_current();
	p->job_stop_sig         = sig;
	p->ptrace_stop_sig      = sig;
	p->ptrace_in_syscall    = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	p->ptrace_stop          = 1;
	p->ptrace_stop_reported = 0;
	arch_get_cpu_ctx()->wd_where = "ptrace:groupstop";

	process_t *tracer = proc_get(p->tracer);
	if (tracer) { task_wake(tracer); task_signal_group(tracer, SIGCHLD); proc_put(tracer); }
	/* Stay stopped until the tracer continues us (clears ptrace_stop) or detaches
	 * (clears tracer); a fatal SIGKILL also breaks out to terminate. A spurious
	 * wake (another posted signal) must not un-stop us — re-check and re-sleep. */
	cgroup_stop_begin(p);
	while (p->ptrace_stop && p->tracer &&
	       !(p->sig_pending & SIG_BIT(SIGKILL)))
		task_sleep_if(p->ptrace_stop && p->tracer &&
		              !(p->sig_pending & SIG_BIT(SIGKILL)));
	cgroup_stop_end(p, 1);
	p->ptrace_in_syscall    = 0;
	p->ptrace_stop          = 0;
	p->ptrace_stop_reported = 0;
	p->ptrace_stop_sig      = 0;
}

/* A debug trap (single-step #DB / breakpoint #BP) hit the current traced
 * process: report a SIGTRAP stop to the tracer, sleep until continued. Returns 1
 * if traced (handled — don't kill). Called from the arch exception path. */
int ptrace_trap(int si_code)
{
	process_t *p = task_current();
	if (!p->tracer) return 0;
	p->ptrace_si.si_signo   = SIGTRAP;
	p->ptrace_si.si_code    = si_code;     /* how gdb tells a breakpoint from a step */
	p->ptrace_si.si_pid     = 0;
	p->ptrace_si.si_uid     = 0;
	p->ptrace_si.si_value   = 0;
	p->ptrace_in_syscall    = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	p->ptrace_stop          = 1;
	p->ptrace_stop_reported = 0;
	ptrace_do_stop(p);
	p->ptrace_stop          = 0;
	p->ptrace_stop_reported = 0;
	return 1;
}

/* Applied at every return to user mode (from signal_dispatch and exc_dispatch):
 * the single-step state is the process's, not a saved frame's, so it survives
 * the switches of a ptrace stop. The arch puts it into whatever frame is about
 * to go to user mode, and is told a step just asked for from one under way. */
void ptrace_apply_singlestep(arch_context_t *c)
{
	process_t *p = task_current();
	if (!p || !CTX_FROM_USER(c)) return;   /* only on user returns */
	int on = p->tracer && p->single_step;
	arch_ptrace_single_step(c, on);
	if (on) p->single_step = STEP_BEGUN;
}

static void ptrace_report(process_t *p, int status, int kind)
{
	/* in_syscall first: a tracer that sees the stop and resumes at once clears
	 * it, and the stop below then does not wait for a resume already given */
	p->ptrace_in_syscall    = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	p->ptrace_stop_sig      = status;
	p->ptrace_stop          = kind;
	p->ptrace_stop_reported = 0;
	p->ptrace_si.si_signo   = status & 0x7f;
	p->ptrace_si.si_code    = status;      /* which stop it is, as Linux's ptrace_notify */
	p->ptrace_si.si_pid     = pid_to_user((pid_t)p->pid);
	p->ptrace_si.si_uid     = p->uid;
	p->ptrace_si.si_value   = 0;
	ptrace_do_stop(p);
	p->ptrace_stop          = 0;
	p->ptrace_stop_reported = 0;
	p->ptrace_stop_sig      = 0;
}

/* The event a fork, clone or exec left for its tracer */
void ptrace_event_stop(process_t *p)
{
	int ev = p->ptrace_event;
	p->ptrace_event = 0;
	if (ev && p->tracer) ptrace_report(p, SIGTRAP | (ev << 8), 1);
}

static void ptrace_stop_check(arch_context_t *ctx, int is_exit)
{
	process_t *p = task_current();
	if (!p->tracer) return;
	/* what the tracer reads is the program's flags, not the step it asked for */
	int stepped = p->single_step;
	if (stepped) arch_ptrace_single_step(ctx, 0);
	if (is_exit) ptrace_event_stop(p);
	if (p->ptrace_opts != 1) {
		/* the call was the instruction stepped over: no trap comes from the CPU,
		 * which left user mode by it, before the next one is done as well */
		if (is_exit && stepped && p->single_step) ptrace_trap(2 /* TRAP_TRACE */);
		return;
	}
	ptrace_report(p, SIGTRAP | ((p->ptrace_options & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0), is_exit ? 2 : 1);
}

/* New task of a traced one: the tracer follows it if asked, and it starts stopped */
void ptrace_follow(process_t *parent, process_t *child, int kind, int event)
{
	if (!parent->tracer) return;
	parent->ptrace_msg    = (uint64_t)child->pid;   /* VFORK_DONE's too, which can be asked for alone */
	if (parent->vfork_pending) {                    /* a vfork is neither of the others, as on Linux */
		kind  = PTRACE_O_TRACEVFORK;
		event = PTRACE_EVENT_VFORK;
	}
	if (!(parent->ptrace_options & kind)) return;
	task_set_tracer_locked(child, parent->tracer);
	child->ptrace_options = parent->ptrace_options;
	child->ptrace_opts    = parent->ptrace_opts;
	child->sig_pending   |= SIG_BIT(SIGSTOP);
	parent->ptrace_event  = event;
}

void ptrace_follow_fork(process_t *parent, process_t *child)
{
	ptrace_follow(parent, child, PTRACE_O_TRACEFORK, PTRACE_EVENT_FORK);
}

void ptrace_follow_clone(process_t *parent, process_t *child)
{
	ptrace_follow(parent, child, PTRACE_O_TRACECLONE, PTRACE_EVENT_CLONE);
}

void ptrace_exec_done(process_t *p)
{
	if (!p->tracer) return;
	if (p->ptrace_options & PTRACE_O_TRACEEXEC) p->ptrace_event = PTRACE_EVENT_EXEC;
	else task_signal(p, SIGTRAP);
}

/* A traced task on its way out stops once more, with the status its wait will
 * give as the message and its memory and registers still there. The SIGKILL that
 * brought it here (a fatal one, a sibling's exit_group) has done its work and
 * would end the stop at once; a new one still does. */
void ptrace_exit_stop(process_t *p)
{
	if (!p->tracer || !(p->ptrace_options & PTRACE_O_TRACEEXIT)) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	p->sig_pending &= ~SIG_BIT(SIGKILL);
	spin_unlock_irq(&sched_lock, f);
	p->ptrace_msg = (uint64_t)(p->killed_by_sig ? p->exit_code & 0xFF : (p->exit_code & 0xFF) << 8);
	ptrace_report(p, SIGTRAP | (PTRACE_EVENT_EXIT << 8), 1);
}

/* The parent of a vfork, its child gone on: the child is the message still */
void ptrace_vfork_done(process_t *p)
{
	if (p->tracer && (p->ptrace_options & PTRACE_O_TRACEVFORKDONE))
		ptrace_report(p, SIGTRAP | (PTRACE_EVENT_VFORK_DONE << 8), 1);
}

/* A filter said SECCOMP_RET_TRACE, with data: the tracer sees the call before it
 * runs and may change it. 0: nobody asked for that. */
static int ptrace_seccomp_stop(process_t *p, uint32_t data)
{
	if (!p->tracer || !(p->ptrace_options & PTRACE_O_TRACESECCOMP)) return 0;
	p->ptrace_msg = data;
	ptrace_report(p, SIGTRAP | (PTRACE_EVENT_SECCOMP << 8), 1);
	return 1;
}

/* The siginfo to deliver after a signal-delivery-stop (Linux ptrace_signal):
 * whatever the tracer left with PTRACE_SETSIGINFO; for a signal the tracer
 * replaced with another, one from the tracer (SI_USER, its pid and uid). */
static void ptrace_signal_info(process_t *p, int sig, sigqueue_t *si)
{
	if (!sig) return;
	sigqueue_t *next = si->next;
	*si = p->ptrace_si;
	si->next = next;
	if (sig == si->si_signo) return;
	process_t *t = proc_get(p->tracer);
	si->si_signo = sig;
	si->si_errno = 0;
	si->si_code  = 0;            /* SI_USER */
	si->si_pid   = pid_to_user(p->tracer);
	si->si_uid   = t ? t->uid : 0;
	si->si_value = 0;
	proc_put(t);
}

/* Every signal but SIGKILL stops a traced task before it takes effect. The tracer
 * sees it, then lets it through, replaces it or drops it. Returns what to deliver. */
int ptrace_signal_stop(arch_context_t *tf, int sig, sigqueue_t *si)
{
	process_t *p = task_current();
	if (!p->tracer || sig == SIGKILL) return sig;
	p->uctx = tf;
	p->ptrace_inject = sig;
	p->ptrace_stop_sig      = sig;
	p->ptrace_in_syscall    = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	p->ptrace_stop          = 1;
	p->ptrace_stop_reported = 0;
	p->ptrace_si            = *si;
	ptrace_do_stop(p);
	p->ptrace_stop          = 0;
	p->ptrace_stop_reported = 0;
	p->ptrace_stop_sig      = 0;
	p->ctx = tf;                 /* sleeping saved a deeper frame there */
	/* a kill that ended the stop (PTRACE_KILL, SIGKILL) is taken now, as Linux's
	 * get_signal goes on to it; returning to user mode first let the tracee run
	 * on and exit by itself */
	if (p->sig_pending & SIG_BIT(SIGKILL)) return SIGKILL;
	ptrace_signal_info(p, p->ptrace_inject, si);
	return p->ptrace_inject;
}

/* May p, by its capabilities, trace t (Linux cap_ptrace_access_check and
 * cap_ptrace_traceme)? In one user namespace t's permitted set must be among
 * p's; otherwise p must hold CAP_SYS_PTRACE over t's namespace, as whoever made
 * it does. sched_lock keeps both namespaces: a task lets go of its own under it. */
static int ptrace_caps_within(process_t *p, process_t *t)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	user_namespace_t *mine = p->user_ns ? p->user_ns : &init_user_ns;
	user_namespace_t *its  = t->user_ns ? t->user_ns : &init_user_ns;
	int ok = (mine == its && !(t->cap_permitted & ~p->cap_permitted)) ||
	         ns_capable_task(p, its, CAP_SYS_PTRACE);
	spin_unlock_irq(&sched_lock, f);
	return ok;
}

/* Linux ptrace_may_access (ATTACH/REALCREDS mode). The caller may access the
 * target only if its euid matches the target's real, effective and saved uid
 * and its egid matches all three gids, and the target is dumpable — or it holds
 * CAP_SYS_PTRACE. Same ids are not enough where the target has been given
 * capabilities: they must be among the caller's own. Accessing oneself, or another thread of one's own process, is
 * always allowed (Linux same_thread_group): a thread of a task that is not
 * dumpable still reads its own /proc/self/{mem,maps,auxv}. PTRACE_ATTACH
 * refuses its own thread group before it gets here. */
int ptrace_may_access(process_t *t)
{
	process_t *p = task_current();
	if (p == t || p->tgid == t->tgid) return 1;
	if (p->asess && p->asess != t->asess) return 0;
	if (capable_task(p, CAP_SYS_PTRACE)) return 1;
	if (p->euid != t->uid || p->euid != t->euid || p->euid != t->suid ||
	    p->egid != t->gid || p->egid != t->egid || p->egid != t->sgid)
		return 0;
	if (task_dumpable(t) != 1) return 0;   /* SUID_DUMP_USER: 2 ("as root") is no more open than 0 */
	return ptrace_caps_within(p, t);
}

/* A stopped tracee's registers are all in its task once it has left its CPU.
 * It says that it stopped a moment before that, and a signal brings it back
 * for an instant: a register request waits until it is away, and holds
 * sched_lock while it copies, under which no task comes or goes. -ESRCH, and
 * the lock not held, when the tracee is not stopped, as Linux. */
static int ptrace_hold(process_t *tracee, uint64_t *flags)
{
	for (;;) {
		*flags = spin_lock_irq(&sched_lock);
		int stopped = tracee->ptrace_in_syscall;
		if (stopped && !tracee->on_cpu) return 0;
		spin_unlock_irq(&sched_lock, *flags);
		if (!stopped) return -ESRCH;
		yield();
	}
}

static arch_context_t *ptrace_frame(process_t *tracee) { return tracee->uctx ? tracee->uctx : tracee->ctx; }

static int ptrace_get_regs(process_t *tracee, ptrace_regs_t *ur)
{
	uint64_t f;
	int r = ptrace_hold(tracee, &f);
	if (r) return r;
	arch_context_t *c = ptrace_frame(tracee);
	__builtin_memset(ur, 0, sizeof(*ur));
	if (c) arch_ptrace_get_regs(tracee, c, ur);
	spin_unlock_irq(&sched_lock, f);
	return c ? 0 : -EIO;
}

static int ptrace_set_regs(process_t *tracee, const ptrace_regs_t *ur)
{
	uint64_t f;
	int r = ptrace_hold(tracee, &f);
	if (r) return r;
	arch_context_t *c = ptrace_frame(tracee);
	r = c ? arch_ptrace_set_regs(tracee, c, ur) : -EIO;   /* sanitized as rt_sigreturn: never kernel mode */
	spin_unlock_irq(&sched_lock, f);
	return r;
}

/* At most *n bytes of the FP registers, to or from user memory by way of buf,
 * as nothing may fault under sched_lock. -EINVAL: no image a tracer can see. */
static int ptrace_fpregs(process_t *tracee, void *user, size_t *n, int write)
{
	uint8_t buf[FPREGS_MAX];
	uint64_t f;
	size_t len = 0;
	if (*n > sizeof buf) *n = sizeof buf;
	if (write && copy_from_user(buf, user, *n) != 0) return -EFAULT;
	int r = ptrace_hold(tracee, &f);
	if (r) return r;
	arch_context_t *c = ptrace_frame(tracee);
	void *fp = c ? arch_ptrace_fpregs(tracee, c, &len) : NULL;
	KASSERT(len <= sizeof buf);
	if (*n > len) *n = len;
	if (fp && write) {
		memcpy(fp, buf, *n);
		arch_ptrace_fpregs_written(tracee, c);
	} else if (fp) {
		memcpy(buf, fp, *n);
	}
	spin_unlock_irq(&sched_lock, f);
	if (!fp) return -EINVAL;
	return write || copy_to_user(user, buf, *n) == 0 ? 0 : -EFAULT;
}

static long ptrace_regset(process_t *tracee, uint64_t type, uint64_t uiov, int write)
{
	struct { void *base; size_t len; } iov;   /* the user's struct iovec */
	if (copy_from_user(&iov, (void *)uiov, sizeof(iov)) != 0) return -EFAULT;
	if (type == NT_PRSTATUS) {
		ptrace_regs_t ur;
		uint64_t n = iov.len < sizeof(ur) ? iov.len : sizeof(ur);
		int r = ptrace_get_regs(tracee, &ur);
		if (r) return r;
		if (write) {
			if (copy_from_user(&ur, iov.base, n) != 0) return -EFAULT;
			return ptrace_set_regs(tracee, &ur);
		}
		if (copy_to_user(iov.base, &ur, n) != 0) return -EFAULT;
		iov.len = n;
		return copy_to_user((void *)uiov, &iov, sizeof(iov)) ? -14 : 0;
	}
	if (type == ARCH_NT_FPREGS) {
		int r = ptrace_fpregs(tracee, iov.base, &iov.len, write);
		if (r || write) return r;
		return copy_to_user((void *)uiov, &iov, sizeof(iov)) ? -14 : 0;
	}
	return -EINVAL;
}

/* Options, event message and signal info of a stopped tracee. */
static long ptrace_info_req(process_t *p, process_t *tracee, long request, uint64_t addr, uint64_t data)
{
	switch (request) {
	case PTRACE_SETOPTIONS:
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		if (data & ~(uint64_t)PTRACE_O_MASK) return -EINVAL;
		/* checkpointing's: only for one who may, and is under no filter itself */
		if ((data & PTRACE_O_SUSPEND_SECCOMP) &&
		    (!capable_task(p, CAP_SYS_ADMIN) || p->seccomp_mode || (p->ptrace_options & PTRACE_O_SUSPEND_SECCOMP)))
			return -EPERM;
		tracee->ptrace_options = (int)data;
		return 0;

	case PTRACE_GETEVENTMSG: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		unsigned long msg = (unsigned long)tracee->ptrace_msg;   /* the ABI's long */
		return copy_to_user((void *)data, &msg, sizeof(msg)) ? -14 : 0;
	}

	case PTRACE_GETSIGINFO: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		uint8_t info[128];
		sig_put_siginfo(info, &tracee->ptrace_si);   /* the ABI's layout */
		return copy_to_user((void *)data, info, sizeof(info)) ? -14 : 0;
	}

	case PTRACE_SETSIGINFO: {
		/* what the tracee gets if continued with this signal (ptrace_signal_stop);
		 * a sigqueue_t holds the first 32 bytes, the rest are zero on delivery */
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		uint8_t info[128];
		if (copy_from_user(info, (const void *)data, sizeof(info)) != 0) return -EFAULT;
		sig_get_siginfo(&tracee->ptrace_si, info);
		return 0;
	}

	default:
		return -ENOSYS;
	}
}

/* Read or write the tracee's registers (general, FP, by offset, by regset). */
static long ptrace_regs_req(process_t *p, process_t *tracee, long request, uint64_t addr, uint64_t data)
{
	switch (request) {
	case PTRACE_GETREGSET:
	case PTRACE_SETREGSET:
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		return ptrace_regset(tracee, addr, data, request == PTRACE_SETREGSET);

	/* the user-area requests, where the ABI has them (x86_64; arm64 has only
	 * the regsets): FP registers whole, one register by its offset */
	case PTRACE_GETFPREGS:
	case PTRACE_SETFPREGS: {
		if (!ARCH_PTRACE_USER_AREA) return -ENOSYS;
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		size_t n = ~(size_t)0;   /* all of them */
		int r = ptrace_fpregs(tracee, (void *)data, &n, request == PTRACE_SETFPREGS);
		return r == -EINVAL ? -EIO : r;
	}

	case PTRACE_PEEKUSER: {
#ifdef ARCH_PTRACE_REGNO_USER
		{   /* by register number (mips): one word, as the ABI's long */
			if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
			uint64_t f;
			uint32_t w = 0;
			long r = ptrace_hold(tracee, &f);
			if (r) return r;
			arch_context_t *c = ptrace_frame(tracee);
			r = c ? arch_ptrace_peekusr(tracee, c, addr, &w) : -EIO;
			spin_unlock_irq(&sched_lock, f);
			if (r) return r;
			return copy_to_user((void *)data, &w, sizeof(w)) ? -14 : 0;
		}
#endif
		if (!ARCH_PTRACE_USER_AREA) return -ENOSYS;
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		ptrace_regs_t ur;
		uint64_t val = 0;
		if (addr & 7) return -EIO;
		if (addr < sizeof(ur)) {
			int r = ptrace_get_regs(tracee, &ur);
			if (r) return r;
			val = ((uint64_t *)&ur)[addr / 8];
		}
#ifdef ARCH_PTRACE_DEBUGREG_OFF
		else if (addr >= ARCH_PTRACE_DEBUGREG_OFF && addr < ARCH_PTRACE_DEBUGREG_OFF + 64) {
			long r = arch_ptrace_debugreg(tracee, (unsigned)((addr - ARCH_PTRACE_DEBUGREG_OFF) / 8), &val, 0);
			if (r) return r;
		}
#endif
		return copy_to_user((void *)data, &val, sizeof(val)) ? -14 : 0;
	}

	case PTRACE_POKEUSER: {
#ifdef ARCH_PTRACE_REGNO_USER
		{
			if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
			uint64_t f;
			long r = ptrace_hold(tracee, &f);
			if (r) return r;
			arch_context_t *c = ptrace_frame(tracee);
			r = c ? arch_ptrace_pokeusr(tracee, c, addr, (uint32_t)data) : -EIO;
			spin_unlock_irq(&sched_lock, f);
			return r;
		}
#endif
		if (!ARCH_PTRACE_USER_AREA) return -ENOSYS;
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		ptrace_regs_t ur;
		if (addr & 7) return -EIO;
#ifdef ARCH_PTRACE_DEBUGREG_OFF
		if (addr >= ARCH_PTRACE_DEBUGREG_OFF && addr < ARCH_PTRACE_DEBUGREG_OFF + 64) {
			uint64_t v = data;
			return arch_ptrace_debugreg(tracee, (unsigned)((addr - ARCH_PTRACE_DEBUGREG_OFF) / 8), &v, 1);
		}
#endif
		if (addr >= sizeof(ur)) return 0;
		int r = ptrace_get_regs(tracee, &ur);
		if (r) return r;
		((uint64_t *)&ur)[addr / 8] = data;
		return ptrace_set_regs(tracee, &ur);
	}

	case PTRACE_GETREGS: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;   /* only the tracer may peek */
		ptrace_regs_t ur;
		int r = ptrace_get_regs(tracee, &ur);
		if (r) return r;
#ifdef ARCH_PTRACE_PT_REGS64
		uint64_t pt[38];   /* struct user_pt_regs, not the gregset */
		arch_ptrace_pt_regs_out(&ur, pt);
		return copy_to_user((void *)data, pt, sizeof(pt)) ? -14 : 0;
#else
		return copy_to_user((void *)data, &ur, sizeof(ur)) ? -14 : 0;
#endif
	}

	case PTRACE_SETREGS: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		ptrace_regs_t ur;
#ifdef ARCH_PTRACE_PT_REGS64
		uint64_t pt[38];
		if (copy_from_user(pt, (const void *)data, sizeof(pt)) != 0) return -EFAULT;
		int g = ptrace_get_regs(tracee, &ur);   /* what pt does not carry stays */
		if (g) return g;
		arch_ptrace_pt_regs_in(&ur, pt);
#else
		if (copy_from_user(&ur, (const void *)data, sizeof(ur)) != 0)
			return -EFAULT;
#endif
		return ptrace_set_regs(tracee, &ur);
	}

	default:
		return -ENOSYS;
	}
}

/* Attach, detach, and resume (continue, syscall stop, single step). */
static long ptrace_run_req(process_t *p, process_t *tracee, long request, uint64_t addr, uint64_t data)
{
	switch (request) {
	case PTRACE_ATTACH:
		if (tracee->tgid == p->tgid) return -EPERM;   /* no thread can trace its own group */
		/* the check and the attach under the tracee's cred_guard, as Linux
		 * ptrace_attach: an exec in progress decides its ids and installs them
		 * either before or after, never around it; and two attachers take
		 * turns, so only one becomes the tracer */
		if (mutex_lock_killable(&tracee->cred_guard)) return -EINTR;
		if (!ptrace_may_access(tracee) || tracee->tracer != 0) {
			mutex_unlock(&tracee->cred_guard);
			return -EPERM;
		}
		task_set_tracer(tracee, p->pid);
		tracee->ptrace_opts = 0;
		tracee->ptrace_options = 0;
		mutex_unlock(&tracee->cred_guard);
		task_signal(tracee, SIGSTOP);
		return 0;

	case PTRACE_DETACH:
		if (tracee->tracer != (pid_t)p->pid)
			return -ESRCH;
		if (data > NSIG) return -EIO;   /* it indexes the signal actions on delivery */
		tracee->ptrace_inject       = (int)data;   /* first: with no tracer it goes on, and takes this */
		task_set_tracer(tracee, 0);
		tracee->ptrace_opts         = 0;
		tracee->ptrace_options      = 0;
		tracee->ptrace_stop         = 0;
		tracee->ptrace_stop_reported = 0;
		if (tracee->ptrace_in_syscall) {
			tracee->ptrace_in_syscall = 0;
			task_wake(tracee);
		}
		return 0;

	case PTRACE_KILL:   /* as Linux: SIGKILL to the tracee, stopped or not (LTP ptrace01: ENOSYS) */
		if (tracee->tracer != (pid_t)p->pid)
			return -ESRCH;
		task_signal(tracee, SIGKILL);
		data = 0;
		/* fall through: out of its stop, it dies of the kill */
	case PTRACE_CONT:
	case PTRACE_SYSCALL:
	case PTRACE_SINGLESTEP:
		if (tracee->tracer != (pid_t)p->pid)
			return -ESRCH;
		if (data > NSIG) return -EIO;   /* it indexes the signal actions on delivery */
		if (request == PTRACE_SINGLESTEP && !ARCH_PTRACE_STEPS) return -EIO;
		tracee->ptrace_opts          = (request == PTRACE_SYSCALL) ? 1 : 0;
		tracee->single_step          = (request == PTRACE_SINGLESTEP) ? STEP_NEW : STEP_NONE;
		tracee->ptrace_inject        = (int)data;
		tracee->ptrace_stop          = 0;
		tracee->ptrace_stop_reported = 0;
		if (tracee->ptrace_in_syscall) {
			tracee->ptrace_in_syscall = 0;
			task_wake(tracee);
		}
		return 0;

	default:
		return -ENOSYS;
	}
}

/* Read or write one word of the tracee's memory, a long of the ABI: a 32-bit
 * debugger's breakpoint leaves the instruction after it alone. EIO where there
 * is none, or none a debugger may reach (Linux generic_ptrace_peekdata). */
static long ptrace_mem_req(process_t *p, process_t *tracee, long request, uint64_t addr, uint64_t data)
{
	switch (request) {
	case PTRACE_PEEKTEXT:
	case PTRACE_PEEKDATA: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		vm_space_t *vm = proc_get_vm((pid_t)tracee->pid);   /* pinned */
		if (!vm) return -ESRCH;
		unsigned long val = 0;
		size_t got = vm_access_remote(vm, addr, &val, sizeof(val), 0);
		vm_destroy(vm);
		if (got != sizeof(val)) return -EIO;
		/* the raw syscall stores through data; libc wrappers pass a local and
		 * return it, so a value left in the return register reads as garbage */
		if (!data) return (long)val;
		return copy_to_user((void *)data, &val, sizeof(val)) ? -14 : 0;
	}

	case PTRACE_POKETEXT:
	case PTRACE_POKEDATA: {
		if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
		vm_space_t *vm = proc_get_vm((pid_t)tracee->pid);   /* pinned */
		if (!vm) return -ESRCH;
		unsigned long val = (unsigned long)data;
		size_t put = vm_access_remote(vm, addr, &val, sizeof(val), VM_REMOTE_WRITE);
		vm_destroy(vm);
		return put == sizeof(val) ? 0 : -EIO;
	}

	default:
		return -ENOSYS;
	}
}

/* What only this ABI asks for (asm/ptrace.h: 32-bit ARM): the FP registers whole
 * by numbers of its own, and the thread pointer. */
static long ptrace_abi_req(process_t *p, process_t *tracee, long request, uint64_t data)
{
#ifdef ARCH_PTRACE_GETFP
	if (tracee->tracer != (pid_t)p->pid) return -ESRCH;
	if (request == ARCH_PTRACE_GETFP || request == ARCH_PTRACE_SETFP) {
		size_t n = ~(size_t)0;   /* all of them */
		return ptrace_fpregs(tracee, (void *)data, &n, request == ARCH_PTRACE_SETFP);
	}
	if (request == ARCH_PTRACE_GETTLS) {
		uint64_t f;
		if (ptrace_hold(tracee, &f)) return -ESRCH;
		unsigned long tp = (unsigned long)tracee->tls_base;
		spin_unlock_irq(&sched_lock, f);
		return copy_to_user((void *)data, &tp, sizeof(tp)) ? -EFAULT : 0;
	}
#else
	(void)p; (void)tracee; (void)request; (void)data;
#endif
	return -ENOSYS;
}

static long ptrace_req(process_t *p, process_t *tracee, long request, uint64_t addr, uint64_t data)
{
	switch (request) {
	case PTRACE_SETOPTIONS:
	case PTRACE_GETEVENTMSG:
	case PTRACE_GETSIGINFO:
	case PTRACE_SETSIGINFO:
		return ptrace_info_req(p, tracee, request, addr, data);

	case PTRACE_GETREGSET:
	case PTRACE_SETREGSET:
	case PTRACE_GETFPREGS:
	case PTRACE_SETFPREGS:
	case PTRACE_PEEKUSER:
	case PTRACE_POKEUSER:
	case PTRACE_GETREGS:
	case PTRACE_SETREGS:
		return ptrace_regs_req(p, tracee, request, addr, data);

	case PTRACE_ATTACH:
	case PTRACE_DETACH:
	case PTRACE_CONT:
	case PTRACE_SYSCALL:
	case PTRACE_SINGLESTEP:
	case PTRACE_KILL:
		return ptrace_run_req(p, tracee, request, addr, data);

	case PTRACE_PEEKTEXT:
	case PTRACE_PEEKDATA:
	case PTRACE_POKETEXT:
	case PTRACE_POKEDATA:
		return ptrace_mem_req(p, tracee, request, addr, data);

	default:
		return ptrace_abi_req(p, tracee, request, data);
	}
}

/* tracee is looked up by user-supplied pid; pin it (proc_get_user) across the whole
 * request so a concurrent exit+reap can't free it mid-operation. */
static long sys_ptrace(long request, pid_t pid, uint64_t addr, uint64_t data)
{
	process_t *p = task_current();

	if (request == PTRACE_TRACEME) {
		if (p->tracer) return -EPERM;   /* traced already, as Linux's ptrace_traceme (LTP ptrace03) */
		/* asking to be traced gives the parent no more than attaching would */
		process_t *parent = proc_get(p->ppid);
		int may = !parent || ptrace_caps_within(parent, p);
		proc_put(parent);
		if (!may) return -EPERM;
		task_set_tracer(p, p->ppid);
		p->ptrace_opts = 0;
		p->ptrace_options = 0;
		return 0;
	}

	process_t *tracee = proc_get_user(pid);
	if (!tracee)
		return -ESRCH;

	long ret = ptrace_req(p, tracee, request, addr, data);
	proc_put(tracee);
	return ret;
}
