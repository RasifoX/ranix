/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef PROC_H
#define PROC_H

#include <uapi/types.h>
#include <kernel/errno.h>
#include <kernel/rlimit.h>
#include <uapi/limits.h>
#include <asm/context.h>
#include <kernel/mm/vm.h>
#include <kernel/vfs.h>
#include <kernel/config.h>
#include <kernel/pid_namespace.h>
#include <kernel/user_namespace.h>
#include <kernel/fs_struct.h>
#include <kernel/lib/timeq.h>

#define PROC_NAME_MAX  256
#define TASK_COMM_LEN  16           /* a task's name with its NUL, as Linux: process_t.name */
#define PROC_MAGIC     0x52414e58u   /* "RANX" — set at PCB alloc, checked at teardown */

/* The PCB is buddy-allocated as a single power-of-two block of order 1 (2
 * pages). Every PCB alloc/free must pass PCB_ORDER (not a literal 0). */
#define PCB_ORDER      1

/* scheduling policies (sched_setscheduler) */
#define SCHED_NORMAL  0
#define SCHED_BATCH   3
#define SCHED_IDLE    5
#define SCHED_DEADLINE 6
#define SCHED_RESET_ON_FORK 0x40000000
#define SCHED_FIFO    1
#define SCHED_RR      2

#define NSIG           64
#define SIGRTMIN       32    /* libc keeps 32-34: musl sends SIGTIMER as a queued signal */
#define SIGRTMAX       64
#include <asm/signal.h>   /* the ABI's signal numbers */

#define SI_USER        0     /* si_code: kill */
#define SI_QUEUE       (-1)  /* sigqueue */
#define SI_TKILL       (-6)  /* tgkill, tkill */
#ifndef SI_TIMER_ABI
#define SI_TIMER_ABI   (-2)  /* timer_create's signal; asm/signal.h may differ */
#endif

typedef struct {
	void (*sa_handler)(int);
	uint64_t sa_flags;
	void (*sa_restorer)(void);
	uint64_t sa_mask;
} sigaction_t;

/* Signal dispositions are a process-wide property in POSIX: every thread of a
 * thread group shares one table (Linux's sighand_struct, CLONE_SIGHAND). Heap-
 * allocated and refcounted so it outlives whichever thread created or last
 * touched it. fork() gets a private copy; pthread_create() shares. */
typedef struct sighand {
	sigaction_t actions[NSIG];
	int         refcount;
	int         autoreap_zombies;   /* children the process ignored, gone to zombie: it
	                                 * frees them (proc_reap_auto). Here, not on the leader's
	                                 * PCB, so a thread reads it without the pid table. */
} sighand_t;

sighand_t *sighand_alloc(sighand_t *copy_from);   /* refcount 1; NULL src → zeroed */
sighand_t *sighand_get(sighand_t *sh);            /* refcount++ */
void       sighand_put(sighand_t *sh);            /* refcount--; frees at 0 */

/* sig's bit in a 64-signal set (sig_pending, sig_mask). Always this: 1UL is 32
 * bits on a 32-bit kernel, where 1UL << 37 wrapped to bit 5 and kill(38)
 * arrived as SIGABRT (tests/sigbit_audit.sh rejects the bare shift). */
#define SIG_BIT(sig) ((uint64_t)1 << ((sig) - 1))

/* Kernel-side siginfo for a queued RT signal. Mirrors the userspace siginfo_t
 * head (si_signo/errno/code) plus the sender's pid/uid and sigval payload at
 * the offsets musl reads (si_pid@16, si_uid@20, si_value@24). */
typedef struct sigqueue {
	struct sigqueue *next;
	int       si_signo;
	int       si_errno;
	int       si_code;
	pid_t     si_pid;
	uid_t     si_uid;
	int       timer;      /* a POSIX timer's: si_pid is its id, si_uid the setting it fired in, until it is taken */
	uint64_t  si_value;   /* union sigval (sival_int / sival_ptr) */
} sigqueue_t;

#define SIGQUEUE_MAX  256   /* per-process cap by default (RLIMIT_SIGPENDING); overflow → -EAGAIN */
#define SIGQUEUE_HARD 65536 /* what RLIMIT_SIGPENDING may raise it to: the kernel memory it may pin */

/* Who sent a pending standard signal. Standard signals coalesce, so one record
 * per signal is enough: the first sender wins until the signal is taken (Linux
 * drops the siginfo of a second instance). Kernel-posted signals have none. */
typedef struct sig_from {
	int       si_code;
	pid_t     si_pid;
	uid_t     si_uid;
	uint64_t  si_value;
} sig_from_t;

typedef struct {
	void   *ss_sp;
	int     ss_flags;
	size_t  ss_size;
} stack_t;

#define SS_ONSTACK  1
#define SS_DISABLE  2
#define SS_AUTODISARM (1U << 31)

/* the smallest alternate stack taken: the ABI's MINSIGSTKSZ (asm/signal.h) */
#ifndef ARCH_MINSIGSTKSZ
#define ARCH_MINSIGSTKSZ 2048
#endif

typedef enum {
	PROC_RUNNING  = 0,
	PROC_READY    = 1,
	PROC_DEAD     = 2,
	PROC_SLEEPING = 3,
	PROC_ZOMBIE   = 4,   /* exited, waiting for parent wait() */
} proc_state_t;

/*
 * Process Control Block.
 *
 * Field order is FIXED through `vm` — exceptions_asm.S encodes
 * offset 16 for `ctx` directly. Do not reorder the first 8 fields.
 */
/* A task's sched_setaffinity mask, kept inside the PCB (nothing to allocate or
 * free), wide enough for every CPU the kernel can bring up. No bit set means
 * every CPU. Written and copied under sched_lock (task_affinity_swap/read). */
#define TASK_CPU_LONGS ((CONFIG_MAX_CPUS + 63) / 64)
typedef struct { uint64_t bits[TASK_CPU_LONGS]; } task_cpus_t;

static inline int task_cpus_any(const task_cpus_t *m)
{
	for (int i = 0; i < TASK_CPU_LONGS; i++) if (m->bits[i]) return 1;
	return 0;
}

/* cpu may run a task with mask m: an empty mask allows every CPU */
static inline int task_cpus_allows(const task_cpus_t *m, int cpu)
{
	if (!task_cpus_any(m)) return 1;
	return cpu >= 0 && cpu < CONFIG_MAX_CPUS && ((m->bits[cpu / 64] >> (cpu % 64)) & 1);
}

static inline void task_cpus_only(task_cpus_t *m, int cpu)
{
	for (int i = 0; i < TASK_CPU_LONGS; i++) m->bits[i] = 0;
	if (cpu >= 0 && cpu < CONFIG_MAX_CPUS) m->bits[cpu / 64] = 1ull << (cpu % 64);
}

/* what a task's reads and writes come to (/proc/PID/io, as Linux's): bytes and
 * calls of read(2) and write(2) and their kin, then what reached a disk for it */
typedef struct {
	uint64_t rchar, wchar, syscr, syscw;
	uint64_t read_bytes, write_bytes, cancelled;
} task_io_t;

typedef struct process {
	/* ── scheduler / asm-visible ─────────────── */
	uint64_t        pid;          /* offset 0  */
	uint64_t        state;        /* offset 8  */
	arch_context_t *ctx;          /* offset 16 — hardcoded in exceptions_asm.S */
	void          (*entry)(void); /* offset 24 */
	uint8_t        *kstack;       /* offset 32 */
	char            name[PROC_NAME_MAX]; /* offset 40 */
	struct process *next;         /* global process list */
	struct process *sched_next;    /* scheduler runqueue list */
	vm_space_t     *vm;
	vm_space_t     *spaces_ending;   /* address spaces it still has to end (vm_space_put) */
	uint8_t         ends_spaces;     /* 1: it is at that */

	/* ── scheduling ──────────────────────────── */
	int             ticks_remaining;
	uint32_t        run_recent;     /* CPU use lately: +16 a tick it runs, halved every 32 ticks (wakeup preemption) */
	uint64_t        run_recent_at;  /* kernel_ticks run_recent was last halved at */
	uint8_t         preempted;      /* left the CPU still runnable (or is new), not asleep: queues without preempting */
	uint8_t         yielding;       /* in arch_yield, a voluntary switch: gives the CPU up even to a busier task */
	uint8_t         execed;         /* has run exec since its fork (Linux !PF_FORKNOEXEC): its parent's setpgid is EACCES */
	uint8_t         acct_passed;    /* task_exit has asked whether it is its group's last task */
	uint64_t        io_id;          /* its I/O context, for kcmp(KCMP_IO): 0 none yet; CLONE_IO shares one */
	uint64_t        ticks;          /* total CPU ticks (utime + stime) */
	uint64_t        utime_ticks;    /* ticks spent in user mode */
	uint64_t        stime_ticks;    /* ticks spent in kernel (syscalls) */
	uint64_t        cutime_ticks;   /* reaped children's user time (times(2)) */
	uint64_t        cstime_ticks;   /* reaped children's system time */
	/* getrusage counters: this thread's, (c*) the reaped children's, and (dead_*,
	 * the group leader's) those of the group's ended threads, kept apart from the
	 * leader's own: RUSAGE_THREAD and /proc/PID/task/PID do not show them. */
	uint64_t        min_flt, maj_flt, nvcsw, nivcsw;
	uint64_t fresh_va;     /* where its last first touch got a page made outside fault_lock (vm.c fault_resolve) */
	uint64_t        cmin_flt, cmaj_flt, cnvcsw, cnivcsw;
	uint64_t        dead_min_flt, dead_maj_flt, dead_nvcsw, dead_nivcsw;
	uint64_t        maxrss_kb, cmaxrss_kb;   /* peak resident set, kept across exec */
	/* /proc/PID/io: this thread's, the ended threads' (kept by the leader), and
	 * the reaped children's */
	task_io_t       io, dead_io, cio;
	uint64_t        dead_utime_ticks, dead_stime_ticks;   /* the group leader's: its ended threads' time */
	int             nice;          /* -20..19, default 0 */
	int             oom_score_adj; /* -1000 (never) .. 1000, /proc/PID/oom_score_adj; inherited */
	struct sem_undo_list *semundo;   /* SysV semaphore SEM_UNDO adjustments: the thread group's (and a CLONE_SYSVSEM child's), applied when the last holder exits */
	uint16_t        coredump_filter_x; /* /proc/PID/coredump_filter XOR its default (0x33), so 0 is the default; inherited */
	int             uname_linux;   /* uname says "Linux": Linux-only programs (Java checks os.name); inherited, kept on exec */
	task_cpus_t     cpu_affinity;  /* sched_setaffinity mask, empty = all CPUs; under sched_lock */
	int             sched_policy;  /* SCHED_NORMAL/FIFO/RR/BATCH/IDLE (BATCH and IDLE run as NORMAL) */
	uint8_t         sched_reset_on_fork;   /* SCHED_RESET_ON_FORK: children start normal, nice >= 0 */
	int             rt_priority;   /* 1..99 for FIFO/RR, 0 for NORMAL */
	int             pi_prio;       /* real-time priority lent by the tasks waiting for its PI futexes, 0 = none */
	int             seccomp_mode;  /* 0 off, 1 strict, 2 filter */
	struct seccomp_filter *seccomp_filter;  /* newest filter of the chain; holds a reference */

	/* ── signals ─────────────────────────────── */
	uint64_t        sig_pending;
	uint64_t        sig_mask;             /* per-thread blocked mask */
	uint64_t        sig_waits;            /* what a sigtimedwait takes, blocked or not */
	uint64_t        sig_saved_mask;       /* mask to return to, once sig_mask_saved */
	int             sig_mask_saved;       /* sigsuspend/pselect: sig_mask is temporary until the
	                                       * signal it let in is delivered or the syscall ends */
	struct sighand *sighand;              /* signal dispositions, shared across a thread group */
	struct sigqueue *sigq_head;           /* queued RT siginfo, FIFO per signo, lowest signo first */
	struct sigqueue *sigq_tail;
	int             sigq_count;
	uint32_t        sig_from_valid;       /* bit sig-1: sig_from[sig-1] names the sender */
	sig_from_t      sig_from[SIGRTMIN - 1];

	/* ── interval timers ───────────────────────── */
	uint64_t        itimer_deadline_ns;   /* ITIMER_REAL: when it fires, on mono_ns (0 = off) */
	struct timeq_node itimer_q;           /* its place among all armed ones (kernel/sched.c) */
	uint64_t        itimer_interval;  /* reload value (0 = one-shot) */
	uint64_t        vtimer_value;     /* ITIMER_VIRTUAL: user-CPU ticks until SIGVTALRM */
	uint64_t        vtimer_interval;
	uint64_t        ptimer_value;     /* ITIMER_PROF: user+sys-CPU ticks until SIGPROF */
	uint64_t        ptimer_interval;
	int             in_syscall;       /* 1 while executing a syscall */
	struct dom_port *dom;             /* the domain this task is running code of right now (kernel/domain.c), or NULL */
	uint8_t         looking;          /* in a lockless look (look.h): written here, asked by its own CPU's tick */
	uint8_t         fop_kbuf;         /* BUF_KERNEL while a kernel caller runs file I/O on its own memory (hal.h) */
	uint8_t         kthread;          /* a kernel thread, never exec'd: PF_KTHREAD in /proc/PID/stat */
	uint8_t         sys_intr;             /* the syscall just ending returned EINTR: when it restarts (SYSINTR_*) */
	uint8_t         sys_nointr;           /* its EINTR restarts under any handler (Linux ERESTARTNOINTR) */
	uint8_t         pagefault_off;        /* user page faults not taken (pagefault_disable): a copy fails with EFAULT */
	uint8_t         sys_eintr_final;      /* its EINTR is the answer, not a restart (syscall_eintr_final) */
	uint64_t        sys_end;              /* the instant its wait ends (wait_end_resume), 0: it has none */
	uint64_t        resume_end;           /* set for the call about to be entered again: it goes on to this instant */
	uint64_t        sys_arg0;             /* its first argument, which aarch64's return overwrites */
	int             fault_sig;            /* a synchronous fault's signal, until delivered */
	int             fault_code;           /* si_code */
	uint64_t        fault_addr, fault_err, fault_trap;
	uint64_t        fault_value;          /* si_value: SIGSYS's syscall | arch << 32 */
	int             fault_errno;          /* si_errno: SIGSYS's SECCOMP_RET_DATA */
	uint8_t         cg_stopped;       /* stands still, counted in its cgroups' nr_stopped */
	uint8_t         in_wait;          /* asleep in wait: any thread of the group may be woken by a child */
	int             last_syscall;     /* arch syscall number last entered (watchdog/diag) */
	uint64_t        ss_exit_ns;       /* ranix.slowsys: last syscall exit, time in faults since, */
	uint64_t        ss_fault_ns;      /*   and their count: where user time between syscalls went */
	uint32_t        ss_faults;
	int             ss_prevnr;

	/* ── process metadata ────────────────────── */
	uint64_t        brk;
	/* RLIMIT_* soft/hard pairs (RLIM_NLIMITS=16). NOFILE is enforced via
	 * fds->rlim_nofile and AS via the mmap path; the rest are store-and-report. */
	uint64_t        rlim_cur[RLIM_NLIMITS];   /* the group's, see kernel/rlimit.h */
	uint64_t        rlim_max[RLIM_NLIMITS];
	uint8_t         rlim_set;      /* 0 until first getrlimit/setrlimit seeds defaults */
	uint8_t         nproc_exceeded; /* a set*uid made it one past its real uid's RLIMIT_NPROC (Linux PF_NPROC_EXCEEDED) */
	uint32_t        xcpu_sent;     /* RLIMIT_CPU: the CPU second the last SIGXCPU was for */
	int             mlock_future;  /* mlockall(MCL_FUTURE): lock+prefault later mmaps */
	pid_t           ppid;
	int             ppid_nr;       /* ppid as this task's own pid namespace numbers it, 0: not in it (pidns_note_parent) */
	pid_t           tgid;          /* thread group id (== pid for main thread) */
	pid_t           pgrp;
	pid_t           sid;           /* session id */
	uid_t           uid;   /* ruid */
	uid_t           euid;  /* effective uid */
	uid_t           suid;  /* saved set-uid */
	gid_t           gid;   /* rgid */
	gid_t           egid;  /* effective gid */
	gid_t           sgid;  /* saved set-gid */
	gid_t          *groups;     /* supplementary groups: a group_list's gids (groups_set) */
	int             ngroups;
	int             no_new_privs; /* prctl(PR_SET_NO_NEW_PRIVS): sticky, inherited */
	struct ll_layer *landlock;    /* Landlock domain, newest layer first; shared with fork's children */
	struct key      *keys_thread;   /* keyrings (kernel/keys.c), each held: the thread's own, */
	struct key      *keys_process;  /* the process's (shared by its threads), */
	struct key      *keys_session;  /* and the session's (kept across fork and exec) */
	int8_t           keys_reqdefl;  /* KEYCTL_SET_REQKEY_KEYRING's setting */
	uint8_t         mdwe;              /* PR_SET_MDWE: refuse W+X mappings; inherited, irreversible */
	int             pdeathsig;    /* prctl(PR_SET_PDEATHSIG): signal on parent death */
	uint8_t         exit_signal;  /* sent to the parent at exit: 0 SIGCHLD, EXIT_SIG_NONE none, else the clone's choice */
	uint32_t        self_exec_id;   /* execs this task has made (Linux self_exec_id) */
	uint32_t        parent_exec_id; /* its parent's self_exec_id when it was made: an exec */
	                                /* there since turns exit_signal back into SIGCHLD */
	uint64_t        timer_slack;  /* PR_SET_TIMERSLACK, ns; 0 is the default */
	uint64_t        timer_slack_default; /* what PR_SET_TIMERSLACK 0 restores; 0 is 50 us */
	uid_t           fsuid;     /* filesystem uid; fs_uid_set==0 → follows euid */
	gid_t           fsgid;
	uint8_t         fs_uid_set;
	uint8_t         fs_gid_set;
	uint32_t        personality; /* execution-domain word (ADDR_NO_RANDOMIZE etc.) */

	/* POSIX capabilities (lower 40 bits, caps 0-39) */
	uint64_t        cap_permitted;
	uint64_t        cap_effective;
	uint64_t        cap_inheritable;
	uint64_t        cap_ambient;     /* PR_CAP_AMBIENT: kept across a non-setuid exec; always within permitted & inheritable */
	uint64_t        cap_bset_dropped; /* the bounding set, inverted (PR_CAPBSET_DROP): 0 = all, so a zeroed task has the full set */
	uint32_t        loginuid_inv;    /* who logged in (a kuid), inverted: 0 is nobody, so a zeroed task has none. task_loginuid() */
	uint32_t        sessionid_inv;   /* and the number of that login, the same way (kernel/audit.h) */
	uint32_t        securebits;      /* SECBIT_* (PR_SET_SECUREBITS); KEEP_CAPS is PR_SET_KEEPCAPS, cleared by exec */
	uint8_t         child_subreaper; /* PR_SET_CHILD_SUBREAPER (set on the group leader): adopts orphaned descendants; not inherited, kept across exec */
	int             exit_code;
	int             killed_by_sig; /* non-zero if exited due to signal */
	int             group_exiting; /* a sibling ended the group; exit status already set */

	/* ── open files ──────────────────────────── */
	fd_table_t     *fds;
	struct fs_struct *fs;   /* root, cwd, umask: shared under CLONE_FS (fs_struct.h) */

	/* controlling terminal: object + its fops, set on TIOCSCTTY, cleared on
	 * exit/hangup. /dev/tty routes a session leader's I/O here. */
	void           *ctty;
	vfs_fops_t     *ctty_fops;

	/* virtual memory regions live on the shared vm_space (p->vm->vmas), so all
	 * threads of a process see one VMA list — see vma_add/vma_clip. */

	/* ── vfork ───────────────────────────────── */
	int             reaped;        /* 1 if waitpid has already returned this child */
	uint8_t         autoreap;      /* its parent ignores SIGCHLD (SIG_IGN, SA_NOCLDWAIT): no
	                                * wait sees it, the parent frees it (proc_reap_auto) */
	uint8_t         outlived;      /* of a first thread: it has ended and others of its process
	                                * have not, so there is no zombie to wait for yet */

	/* ── arch TLS base (FS_BASE on x86_64, TPIDR_EL0 on AArch64) ── */
	uint64_t        tls_base;
	uint64_t        user_gs_base;   /* x86_64 arch_prctl(ARCH_SET_GS); Wine keeps its TEB here */
	uint16_t        user_ds, user_es, user_fs, user_gs;   /* x86_64: the selectors, while it is off the CPU */
	uint64_t        tls_desc[3];    /* x86_64: its thread-local segments (set_thread_area), in the GDT while it runs */
	uint16_t        seg_cpu;        /* x86_64: 1 + the CPU that loaded them last, 0: load them (segment.c) */

	/* ── the user's FPU/vector state, while it is off the CPU ─────────────
	 * Saved and loaded at a task switch only (arch_fpu_switch): the kernel
	 * never uses these registers, so an interrupt or a call that does not
	 * switch tasks leaves them in place. */
	uint8_t         fpu[ARCH_FPU_BYTES] __attribute__((aligned(16)));
	uint64_t        hwbp[6];        /* hardware breakpoints a tracer set (x86: DR0-3, DR6, DR7), armed at switch */
	void           *io_bitmap;      /* x86_64 ioperm: the task's port bitmap, shared on fork (arch/x86_64/ioperm.c) */
	uint8_t         iopl_emul;      /* x86_64 iopl level; 3 opens every port, as Linux's emulation */

	/* ── wait queue tracking ──────────────────── */
	int             sleeping_on_queue; /* 1 when sleeping via sleep_on/sleep_on_locked */
	uint64_t        wake_deadline;     /* tick to wake at (0 = none); for timed sleeps */
	struct timeq_node sleep_q;         /* its place among the timed sleepers, never later than wake_deadline (kernel/sched.c) */
	uint64_t        wake_ns;           /* fine end (CLOCK_MONOTONIC ns) while armed, 0 = none */
	struct timeq_node fine_q;          /* its place among those of CPU fine_cpu, never later than wake_ns while armed */
	int             fine_cpu;
	pid_t           vfork_waiter;               /* a vfork child: the parent waiting for its exec or exit */
	volatile int    vfork_pending;              /* a vfork parent: the child has not let go yet */
	int             oom_victim;                 /* killed for memory, not gone yet */
	int             on_cpu;            /* 1 when currently executing on a CPU, protects against wake-up race condition */
	int             in_rq;             /* 1 when queued in a CPU runqueue (guards double-enqueue) */
	int             last_cpu;          /* where it runs or ran last */
	unsigned        psi;               /* PSI_MEM/PSI_IO while stalled (kernel/psi.c) */

	/* ── signal alternate stack ───────────────── */
	stack_t         altstack;

	/* ── job control (terminal stop/cont) ─────── */
	int             job_stop_due;         /* 1 from taking a signal to the stop it may end in; a SIGCONT in between calls it off */
	int             job_stopped;          /* 1 while stopped by SIGSTOP/TSTP/TTIN/TTOU */
	int             job_stop_sig;         /* the stop signal (waitpid WIFSTOPPED status) */
	int             job_stop_reported;    /* 1 = waitpid WUNTRACED already reported this stop */
	int             job_continued;        /* 1 = SIGCONT pending report (waitpid WCONTINUED) */

	/* ── ptrace ──────────────────────────────── */
	pid_t           tracer;
	mutex_t         cred_guard;     /* held by exec from deciding its ids to the switch; ptrace attach takes it (Linux cred_guard_mutex) */
	pid_t           plock_wait;     /* F_SETLKW: the process whose POSIX lock this one waits for, 0 none */
	int             ptrace_opts;          /* 0=none, 1=trace syscalls */
	int             ptrace_stop;          /* 0=running, 1=entry stop, 2=exit stop */
	int             ptrace_stop_reported; /* 1 = waitpid already returned this stop */
	int             ptrace_in_syscall;    /* currently sleeping in ptrace_do_stop */
	int             ptrace_options;       /* PTRACE_SETOPTIONS bits */
	int             ptrace_inject;        /* signal to deliver after a signal-delivery-stop */
	int             ptrace_event;         /* PTRACE_EVENT_ to report at the end of this syscall */
	uint64_t        ptrace_msg;           /* PTRACE_GETEVENTMSG */
	sigqueue_t      ptrace_si;            /* PTRACE_GETSIGINFO */
	int             ptrace_stop_sig;      /* WSTOPSIG for the current ptrace-stop (0 → SIGTRAP) */
	int             single_step;          /* PTRACE_SINGLESTEP: a trap after one instruction (STEP_*, kernel/ptrace.h) */
	int             step_tf;              /* the TF in the user frame is the tracer's step, not the program's own (x86) */
	void           *uctx;                 /* last trap frame entered from ring3 (ptrace task_pt_regs) */
	uint32_t       *clear_child_tid;
	struct futex_q *pi_wait;              /* the PI futex it is blocked on (futex_pi_lock) */
	struct futex_q *pi_waiters;           /* the waiters of the PI futexes it owns */
	uint8_t         pi_exited;            /* past futex_exit_pi: owns no futex any more */
	void           *robust_list;          /* set_robust_list head (user ptr); walked on exit for OWNER_DIED handoff */
	void           *rseq;                 /* rseq(2) area of this thread (user ptr), NULL when none */
	uint32_t        rseq_len;             /* its length and abort signature, as registered */
	uint32_t        rseq_sig;
	uint8_t         rseq_resume;          /* the area's cpu ids are to be written before user mode */
	uint8_t         rseq_event;           /* switched out or signalled since: a critical section restarts */
	uint8_t         mem_high_due;         /* charged past a cgroup's memory.high: reclaim, then a pause, before user mode */
	uint32_t        mem_high_pages;       /* pages charged over memory.high since that last ran: the pause grows with them */

	/* full path of the running image, for /proc/<pid>/exe */
	char            exe_path[PROC_NAME_MAX];

	/* NUL-separated argv captured at execve, for /proc/<pid>/cmdline.
	 * Bounded copy (Linux caps cmdline at the arg page); NULL until first exec. */
	char           *cmdline;
	uint32_t        cmdline_len;

	/* kernel_ticks when the PCB was created, for /proc/<pid>/stat starttime */
	uint64_t        start_tick;
	uint64_t        born;            /* ino_serial when its pid became its own: tells it from the pid's last task */
	uint64_t        start_boot_ns;   /* CLOCK_BOOTTIME at creation: /proc/PID/stat starttime, as uptime is measured */

	/* namespaces (shared on fork, copied on unshare) */
	struct uts_namespace  *uts_ns;
	struct ipc_namespace  *ipc_ns;
	struct time_namespace *time_ns;
	struct mnt_namespace  *mnt_ns;
	struct time_namespace *time_ns_new; /* pending time ns for children (unshare CLONE_NEWTIME) */

	/* pid namespace: ns this process lives in, a pending ns for its children
	 * (unshare CLONE_NEWPID), and its nr in each ancestor ns */
	struct pid_namespace *pid_ns;
	struct pid_namespace *pid_ns_new;
	struct pid_namespace *pid_ns_left;  /* pid_ns, once the task has left it: held until proc_reap */
	struct { struct pid_namespace *ns; int nr; } pidnrs[PIDNS_MAX_LEVEL];
	int                   pid_levels;
	struct user_namespace *user_ns;
	vfs_dentry_t    resolved;      /* volatile result of the last path resolve */
	/* Every volatile (uncached, e.g. /proc/PID) inode a walk of this syscall
	 * handed out: freed at syscall exit unless an open took it (vfs.c) */
	struct vfs_inode *vol_pending[32];
	uint8_t         nvol;
	/* the open file the walk behind resolved ended on, by a /proc link to it
	 * (NULL: by name), and every such file of this syscall, held to its end */
	struct vfs_file *resolved_file;
	struct vfs_file *walk_files[4];
	uint8_t         nwalk_files;
	int             exiting;       /* in task_exit: a pending SIGKILL has done its job */
	struct net_namespace  *net_ns;

	/* cgroup membership (NULL = root cgroup) */
	void           *cgroup;
	void           *fork_into_cg;   /* clone3 CLONE_INTO_CGROUP: the cgroup this task's next child is born in (held) */
	vfs_file_t     *fork_pidfd;     /* CLONE_PIDFD: the pidfd this task's next child is named by (held) */
	struct cgroup_namespace *cgroup_ns;

	struct asess   *asess;         /* agent session; set before the task can run, cleared only at exit */
	int             walk_denied;   /* this syscall's path walk stopped at a directory it may not search */
	uint8_t         walk_keep_expire;   /* umount2's walks: entering a mount leaves its MNT_EXPIRE mark */
	int             walk_err;      /* errno of its first walk that failed for another reason than a missing name */
	int             walking;       /* this syscall has walked a path; see the deferred frees in vfs.c */
	/* the directories this syscall's paths start at, held to its end (vfs_path_from) */
	struct { struct vfs_file *dir; struct vfs_dentry *top; uint32_t len; } walk_from[4];
	uint8_t         nwalk_from;
	const void     *walk_end;      /* the dentry its last walk ended at (compared, never followed), */
	struct vfs_mount *walk_mnt;    /* and the mount it is on there (walked_mnt in vfs.c) */
	uint8_t         walk_to_exit;  /* walks paths outside a syscall: a core dump, until it has exited; vfs_kernel_walk */
	uint32_t        walk_gen;

	uint32_t        magic;         /* PROC_MAGIC; corruption/use-after-free tripwire */
	uint32_t        refcount;      /* outstanding proc_get pins; PCB freed once 0 and pcb_dead */
	uint8_t         pcb_dead;      /* proc_reap tore the PCB down; the last proc_put frees it */
	uint8_t         net_lo_inline; /* a send that drains its own loopback frames (net_lo_drain) */
	uint8_t         net_lo_pending;/* it left some on a loopback queue, the RX thread not woken */
	struct skb *net_own, *net_own_tail;   /* segments it sent to this machine, for it to receive (net_own_run) */
	uint8_t         net_own_busy;  /* it is at that */
	uint8_t         net_tx_due;    /* frames it left with a driver that waits to be run (net_tx_flush), 255 for more */

	/* ── hung-task detector (khungtaskd) ──────────────────────── */
	uint8_t         hung_watch;        /* 1 = an uninterruptible block the detector must time out */
	uint64_t        hung_switches;     /* dispatch count: short-lived wakeups progress without being on-CPU at a tick */
	uint64_t        hung_run_ticks;    /* ticks+dispatches at the last progress check (frozen ⇒ no progress) */
	uint64_t        hung_stall_start;  /* kernel_ticks when the current no-progress window opened (0 = none) */
	/* kill-always-wins watch: kernel_ticks when SIGKILL was first posted (0 = never),
	 * and when the last "ignored SIGKILL" report went out */
	uint64_t        kill_posted_at;
	uint64_t        kill_reported_at;

	/* the auxiliary vector exec gave the image, for /proc/<pid>/auxv: gdb finds
	 * a PIE's load address (AT_PHDR, AT_ENTRY) and ld.so (AT_BASE) there */
	uint64_t        saved_auxv[48];
	uint32_t        saved_auxv_len;    /* bytes, AT_NULL pair included */
	/* where exec put the environment strings, for /proc/<pid>/environ */
	uint64_t        env_start, env_end;

	/* the lists that find a thread group, a process's children and a tracer's
	 * tracees without looking at every task (task_index in sched.c); sched_lock */
	struct task_link { struct process *next, **at; } l_group, l_kids, l_traced;
	struct process **at;   /* what points at it in the list of all tasks (next); NULL: not on it */

	int             fault_nowhere;   /* its last fault found no region there (vm.c vm_user_fault) */
	uint64_t        walk_since;    /* kernel_ticks when walking was set */
	uint64_t        walk_limit;    /* vfs_walk_limit's answer for this walk; 0: not asked yet */
	/* a run of first touches, page after page (vm.c fault_resolve): where it goes on,
	 * the end of its region, and how many pages it has so far */
	uint64_t touch_next, touch_end;
	int      touch_run;
} process_t;

/* scheduler */
/* scheduler */
void       sched_init(void);
void       sched_tick(void);
void       schedule(void);
void       sched_free_dying_kstack(void);
void       sched_requeue_prev(void);
void       yield(void);
void       sched_yield_task(void);   /* sched_yield: nothing to do when no other task could run */
void       task_sleep(void);
void       task_sleep_until(uint64_t deadline);
void       task_sleep_until_ns(uint64_t end_ns);   /* to a CLOCK_MONOTONIC instant (or a signal) */
void       sched_note_wake_ns(uint64_t end_ns);    /* about to sleep, IRQs off: also end at end_ns */
void       task_sleep_interruptible(void);
/* Sleep until *flag is set, a signal, or end on the CLOCK_MONOTONIC (0: no end).
 * The flag is tested under sched_lock: a waker that sets it and then
 * task_wake()s this task is never lost between the test and the sleep. */
void       task_sleep_flag_until_ns(volatile int *flag, uint64_t end);
/* sleep to end (0: none) unless one of sigs is pending or a signal is actionable, checked under sched_lock */
void       task_sleep_unless_sigs_until_ns(uint64_t sigs, uint64_t end);
/* Sleep once if cond still holds, tested under sched_lock with interrupts off.
 * Whoever makes it false and then wakes the task cannot fall between the test and
 * the sleep, as with an unlocked check before task_sleep_interruptible(). cond must
 * not take sched_lock. Use it in a loop. */
extern spinlock_t sched_lock;
void task_sleep_locked(uint64_t irq_flags);
void       task_sleep_cancel(void);   /* marked asleep, but need not: go on */
#define task_sleep_if(cond) do { \
	uint64_t f_ = spin_lock_irq(&sched_lock); \
	if (cond) task_sleep_locked(f_); \
	else spin_unlock_irq(&sched_lock, f_); \
} while (0)
/* Whoever sets the current task's wake_deadline calls this right after: it puts
 * the task where the tick finds it by then. */
void       sched_note_wake_deadline(uint64_t deadline);
/* ITIMER_REAL, held as a deadline on the monotonic clock as Linux's hrtimer:
 * counted down by ticks it fell behind real time (ticks get lost) and fired
 * late. Under sched_lock: arm (value 0 disarms) with value and interval in
 * ticks, and what is left in ns (0: off; at least 1 us while armed). */
void       itimer_real_set(process_t *p, uint64_t value, uint64_t interval);
uint64_t   itimer_real_left_ns(const process_t *p);
void       task_sleep_unlock(spinlock_t *lock, uint64_t lock_flags);
void       task_wake(process_t *p);
void       task_wake_locked(process_t *p);   /* the caller holds sched_lock */
void       task_wake_no_resched(process_t *p);
int        task_has_actionable_signal(void);
int        task_has_deadly_signal(void);
int        task_has_actionable_signal_but(uint64_t but);
/* Kill-always-wins (kernel/kwatch.c). fatal_signal_pending:
 * p must die (SIGKILL posted, its group is exiting). kloop_should_stop: for long or
 * data-driven kernel loops; yields when the tick asks and returns 1 when the caller
 * must abandon the loop (return -EINTR). Call it at least once per iteration of any
 * loop whose bound comes from user data. */
int        fatal_signal_pending(process_t *p);
int        kloop_should_stop(void);
void       task_signal(process_t *p, int sig);              /* to exactly thread p */
void       task_signal_group(process_t *leader, int sig);   /* to its process: any thread that takes it */
void       task_group_exit(process_t *p, int code, int by_sig);
int        task_exec_kill_others(process_t *p);   /* exec: end the group's other threads */
void       task_signal_pgrp(pid_t pgrp, int sig);
int        task_pgrp_in_session(pid_t pgrp, pid_t sid);
int        task_pgrp_exists(pid_t pgrp);   /* setsid: is the caller a group leader */
int        signal_may_send(process_t *sender, process_t *t, int sig);
/* Who a signal the kernel sends later goes out for, saved when it was asked
 * for: F_SETOWN's setter (Linux f_owner uid/euid), a claim STOP's stopper.
 * asess is only compared, never followed. kill_any: may signal any uid. */
struct sig_creds { uid_t uid, euid; const void *asess; int kill_any; };
int        sig_creds_may_send(const struct sig_creds *c, process_t *t);
void       task_signal_pgrp_as(const struct sig_creds *c, pid_t pgrp, int sig);
/* A task's supplementary groups (kernel gids, sorted), shared by the tasks and
 * sockets that hold it and never changed: setgroups puts another in its place.
 * No groups is NULL. */
#define NGROUPS_MAX 65536
typedef struct group_list {
	uint32_t refs;
	int      n;
	gid_t    gid[];
} group_list_t;
group_list_t *groups_get(process_t *p);        /* p's, held; p may be another task, pinned */
void       groups_put(group_list_t *l);
void       groups_set(process_t *p, group_list_t *l);   /* takes the caller's hold on l */
int        groups_has(const process_t *p, gid_t g);     /* p the caller, or not running yet */
int        task_in_group(process_t *p, gid_t g);   /* egid or a supplementary group */
int        task_kill_many(process_t *sender, pid_t pgrp, int sig);
int        task_prio_many(process_t *s, int which, uint32_t key, int set, int nice,
                          int may_any, int lower_ok, long *out);   /* PRIO_PGRP / PRIO_USER */
void       task_kill_session(struct asess *s);
/* cgroup.kill: SIGKILL every task whose cgroup within() puts under cg */
void       task_kick_cgroup(void *cg);   /* cgroup.freeze changed: its tasks look now */
int        task_must_freeze(const process_t *p);   /* leave a wait: p's cgroup freezes and p has not stopped */
void       task_kill_cgroup(void *cg, int (*within)(const void *task_cg, const void *cg), int oom);
/* The calling task as a signal to t names it: its thread group id in t's pid
 * namespace (0 if not visible there) and its real uid in t's user namespace. */
void       signal_sender(process_t *t, pid_t *pid, uid_t *uid);
int        task_is_ns_init(process_t *t);   /* nr 1 of its pid namespace */
/* kill, tgkill, sigqueue: post sig with its siginfo. An RT signal queues it, a
 * standard one keeps it unless the signal is already pending.
 * thread_directed != 0 targets the exact thread `p`; otherwise it is process-
 * directed (any eligible thread of p's group). Returns 0 or -EAGAIN on overflow. */
int        ptimer_current(pid_t tgid, int id, uint32_t gen);     /* is POSIX timer id still in the setting its signal fired in? */
int        ptimer_delivered(pid_t tgid, int id, uint32_t gen);   /* a POSIX timer's signal is off the queue: its overrun count, latched; -1 stale (drop it) */
int        task_signal_info(process_t *p, int sig, int si_code, pid_t si_pid,
                            uid_t si_uid, uint64_t si_value, int thread_directed);
int        task_signal_timer(process_t *p, int sig, int id, uint32_t gen, uint64_t si_value, int thread_directed);
void       task_signal_timer_drop(pid_t tgid, int id, uint32_t gen);
void       sigqueue_drop(process_t *p);   /* free all queued siginfo (exec/exit) */
/* A standard signal's pending bit was cleared without taking it: drop its sender
 * too, or the next kernel-posted instance would report it. Under sched_lock. */
void sig_post_chld_locked(process_t *t, process_t *c);           /* SIGCHLD with CLD_*, pid, uid, status */
void sig_post_exit_locked(process_t *t, process_t *c);           /* c's exit signal (exit_signal), same siginfo */
/* clone(2)/clone3(2): the low byte of the flags is the child's exit signal.
 * Kernel-internal forks (fork(2), spawns) do not set this bit and get SIGCHLD. */
/* SEM_UNDO (kernel/sys/syscall_ipc.c): a new thread or CLONE_SYSVSEM child
 * shares its creator's list; a task's exit drops its hold, and the last one
 * applies the adjustments; unshare(CLONE_SYSVSEM) does the same and starts over */
struct sem_undo_list *sem_undo_share(process_t *parent, int make);
int  proc_group_set_semundo(process_t *p, struct sem_undo_list *l);   /* l on p's group's tasks without one: how many */
void sem_undo_put(process_t *p);
#define CORE_FILTER_DEFAULT 0x33   /* Linux's: anonymous private and shared, ELF headers, hugetlb private */
static inline unsigned proc_coredump_filter(const struct process *p) { return (unsigned)(p->coredump_filter_x ^ CORE_FILTER_DEFAULT); }
#define CLONE_KEXITSIG (1ULL << 63)
#define CLONE_VM       0x00000100   /* these as Linux numbers them */
#define CLONE_SIGHAND  0x00000800
#define CLONE_PIDFD    0x00001000
#define CLONE_VFORK    0x00004000
#define EXIT_SIG_NONE  0xff
/* CLONE_PIDFD: an fd made before the child exists, bound to it before that can run */
int  pidfd_reserve(vfs_file_t **held); /* its file too, held for the caller: the number may name another by then */
int  pidfd_open_since(pid_t global, uint64_t since, unsigned int flags);   /* fd, or -ESRCH if it was born after since (ino_serial_last) */
int  pidfd_fdinfo(vfs_file_t *f, char *buf, size_t sz);   /* fdinfo Pid:/NSpid: lines; 0 if not a pidfd */
void pidfd_bind(vfs_file_t *f, const process_t *t);   /* t has its pid and serial */
void pidfd_unreserve(int fd, const vfs_file_t *f);   /* closes fd if it still names f */
int  sig_take_locked(process_t *t, int sig, sigqueue_t *si);   /* one instance off t, its bit with the last: signal.c */
void sig_cancel_locked(process_t *t, uint64_t bits);           /* what is pending of bits is dropped */
/* Post the signals in bits to t: sched_lock held. Whoever let the lock go calls
 * poll_run_later (kernel/poll.h) next: it wakes who waits for them in a signalfd */
void sig_add_locked(process_t *t, uint64_t bits);
struct poll_src;
struct poll_src *signal_src(const process_t *p);       /* told of signals posted to p's process */
struct poll_src *proc_exit_src(pid_t tgid);            /* told when that process has ended */
/* Job-control background-I/O check for a controlling tty. `tty`/`tty_fops`
 * identify the terminal; `pgrp` is its foreground group. Returns 0 to proceed,
 * 1 to retry (the caller stopped and was continued), or -EIO. `sig` is SIGTTIN
 * (read) or SIGTTOU (write). */
int        tty_jobctl_check(void *tty, vfs_fops_t *tty_fops, pid_t fg_pgrp, int sig);
/* SIGHUP+SIGCONT a foreground group and detach the ctty of any process whose
 * controlling terminal is `tty`. */
void       tty_hangup(void *tty, pid_t fg_pgrp);
int        tty_acquire(void *tty, vfs_fops_t *fops, int steal);  /* 0 taken, 1 already held, -1 EPERM */
long       tty_check_fg(void *tty, int need_ctty, pid_t nr, pid_t *out);
void       signal_dispatch(arch_context_t *tf);
void       task_force_fault(arch_context_t *tf, int sig, int code, uint64_t addr, uint64_t err, uint64_t trap);
void       task_force_seccomp(uint64_t call_addr, int nr, uint32_t arch, int data);
/* Linux force_sig (to_default 0) and force_sigsegv (1): post sig to the current
 * task with si_code SI_KERNEL; blocked or ignored it takes the default action,
 * and to_default drops a handler too. Delivered on this return to user mode. */
void       task_force_sig(int sig, int to_default);
int        task_fault_fatal(int sig);
const char *sig_fault_label(int sig);   /* "segfault", "bus error"...: the fault log's word for sig */
int        task_dequeue_signal(process_t *p, uint64_t set, sigqueue_t *si, int *have);
int        task_signal_waiting(process_t *p, uint64_t set);   /* would that find one? */
void       task_exit(void);
/* getrusage counters of p (thread_only) or of its thread group (live threads,
 * and the leader's record of ended ones): minflt, majflt, nvcsw, nivcsw,
 * maxrss KB, utime ticks, stime ticks; and the I/O. Either may be NULL. */
void       proc_rusage_counts(process_t *p, int thread_only, uint64_t out[7], task_io_t *io);

process_t *task_current(void);
#if defined(__KERNEL__) && defined(ARCH_CURRENT)
extern inline __attribute__((gnu_inline)) process_t *task_current(void) { return ARCH_CURRENT(); }
#endif

static inline void task_io_add(task_io_t *to, const task_io_t *of)
{
	to->rchar += of->rchar; to->wchar += of->wchar; to->syscr += of->syscr; to->syscw += of->syscw;
	to->read_bytes += of->read_bytes; to->write_bytes += of->write_bytes; to->cancelled += of->cancelled;
}
/* r bytes moved by a read or write call (an error moves none) */
static inline void task_io_moved(long r, int write)
{
	process_t *p = task_current();
	if (p && r > 0) *(write ? &p->io.wchar : &p->io.rchar) += (uint64_t)r;
}
/* one read or write call that got as far as a file; its result passes through */
static inline long task_io_called(long r, int write)
{
	process_t *p = task_current();
	if (p && r != -EBADF) (*(write ? &p->io.syscw : &p->io.syscr))++;
	return r;
}
/* bytes the task has dirtied that a disk will take: counted here, not when the
 * flusher writes them (Linux task_io_account_write). Taken back while still
 * dirty (truncate, unlink) they are cancelled, by whoever did that. */
static inline void task_io_dirtied(uint64_t n)   { process_t *p = task_current(); if (p) p->io.write_bytes += n; }
static inline void task_io_cancelled(uint64_t n) { process_t *p = task_current(); if (p) p->io.cancelled += n; }
/* set p's affinity mask to *m (empty: every CPU), the old one into *old when
 * given; and copy it out. Both under sched_lock, so a mask is never seen half
 * written. */
void task_affinity_swap(process_t *p, const task_cpus_t *m, task_cpus_t *old);
void task_affinity_read(process_t *p, task_cpus_t *out);

int        task_next(int i);        /* the first pid in use at or after i, or -1: the way over all tasks */
int        task_nr_threads(void);   /* tasks that exist (Linux nr_threads) */
int        task_last_pid(void);     /* the global pid handed out last */
void       copy_creds(process_t *child, const process_t *parent);   /* ids, groups, caps, limits */
int        task_backtrace(process_t *p, uint64_t *pcs, int max);   /* a stopped task's return addresses, bounded to its stack */
int        proc_count_uid(uid_t uid);      /* live processes owned by ruid (RLIMIT_NPROC) */
/* The next task at or after table place *i, held, and *i moved past it; NULL when none
 * follows. prev, the one before it, is let go. To go over all tasks:
 *     int i = 0;
 *     for (process_t *p = NULL; (p = task_each(p, &i)); ) ...
 * and proc_put(p) where the loop is left early. */
process_t *task_each(process_t *prev, int *i);

/* process lifecycle */
pid_t      proc_create(const char *name, void (*fn)(void));
/* a task's FPU/vector state (process_t.fpu), kept at task switches only */
void       arch_fpu_save(process_t *p);     /* the registers into p->fpu (p is current) */
void       arch_fpu_load(process_t *p);     /* p->fpu into the registers */
void       arch_fpu_init(process_t *p);     /* the reset state */
void       arch_fpu_switch(process_t *prev, process_t *next);
/* the initial stack of a program the kernel starts: 0 and *sp, or -errno */
struct elf_info;
typedef long (*proc_stack_fn)(process_t *p, const char *execfn, const char *const *argv,
                              const struct elf_info *ei, uint64_t at_base, uint64_t *sp);
pid_t      proc_exec_argv(const char *name, const void *elf_data, size_t elf_len,
                          const char *const *argv, proc_stack_fn stack);   /* argv NULL-ended */
uint32_t   proc_get_cmdline(process_t *p, char *buf, size_t sz);   /* a copy of it: bytes, 0 when none */
void       proc_set_cmdline(process_t *p, const char *block, uint32_t len); /* replace /proc/<pid>/cmdline argv (NUL-separated) */
void       vma_add(process_t *p, uint64_t vaddr, uint64_t size, uint32_t flags);
void       vm_unmap_region(process_t *p, uint64_t va, uint64_t len);   /* map_lock held */
void       vma_add_gaps(process_t *p, uint64_t lo, uint64_t hi, uint32_t flags);
void       vma_add_gaps_space(vm_space_t *vs, uint64_t lo, uint64_t hi, uint32_t flags);
/* vma_add in a space no task runs yet (exec builds the new image's); pgoff: what
 * a VMA_VDSO region starts with, else 0. 0 or -ENOMEM. */
int        vma_add_space(vm_space_t *vs, uint64_t vaddr, uint64_t size, uint32_t flags, uint64_t pgoff);
struct vfs_file;
int        vma_add_file_space(vm_space_t *vs, uint64_t va, uint64_t len, uint32_t flags,
                              struct vfs_file *file, uint64_t pgoff);
pid_t      proc_fork(uint64_t clone_flags, uint64_t newsp);
pid_t      proc_fork_settid(uint64_t clone_flags, uint64_t newsp, uint32_t *ctid);   /* CLONE_CHILD_SETTID */
pid_t      proc_fork_asess(struct asess *s);   /* fork with the child inside s; see asess_spawn */
int        fs_shared_outside_group(process_t *p);   /* setuid exec must not raise ids */
pid_t      proc_clone_thread(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid);
/* a clone(CLONE_VM) process (as_process set) with CLONE_NEW* namespaces of its own */
pid_t      proc_clone_vm_ns(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                            int as_process, int share_fs, uint64_t ns_flags);
pid_t      proc_clone_thread_ex(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                                int as_process, int share_fs);
int        proc_move_cgroup(process_t *t, void *cg);  /* 0, -1 at pids.max, -3 no live thread */
process_t *proc_find_locked(pid_t pid);    /* no pin: good only while the caller holds sched_lock */
void       task_set_tracer(process_t *p, pid_t tracer);          /* the only way to change p->tracer; 0: nobody */
void       task_set_tracer_locked(process_t *p, pid_t tracer);   /* sched_lock held */
process_t *proc_find_child(pid_t ppid, struct pid_namespace *ns, int nr);
int        proc_group_exited(pid_t tgid);   /* no task of the group left alive */
process_t *proc_get(pid_t pid);            /* lookup + pin (get_task_struct); release with proc_put */
void       proc_hold(process_t *p);        /* pin a process you already hold a live reference to */
void       proc_put(process_t *p);         /* drop a proc_get/proc_hold pin (NULL-safe) */
process_t *proc_get_user(pid_t nr);        /* proc_get for a pid as the caller's pid namespace numbers it */
pid_t      pid_from_user(pid_t nr);        /* global pid of a caller-visible number; 0 if it has none */
pid_t      pid_to_user(pid_t global);      /* the caller's number for a global pid; 0 if it has none */
void       seccomp_fork(process_t *child, process_t *parent);
void       seccomp_put(struct seccomp_filter *f);
vm_space_t *proc_get_vm(pid_t pid);        /* pin a target's address space (/proc/<pid>/mem); release with vm_destroy */
fd_table_t *task_get_fds(process_t *p);    /* the same of a task the caller holds; NULL once it has exited */
fd_table_t *proc_get_fds(pid_t pid);       /* pin a target's fd table (/proc/<pid>/fd); release with fd_table_put */
int        ptrace_may_access(process_t *t);/* Linux ptrace_may_access: euid==all-target-ids+dumpable, or CAP_SYS_PTRACE */
int        proc_may_access(pid_t pid);     /* ptrace_may_access by pid (pins the target) — cross-process /proc gate */
vm_space_t *task_access_vm(process_t *t, int *err);   /* a held task's address space, if the caller may trace it */
vm_space_t *proc_access_vm(pid_t pid, int *err);   /* pinned address space of a target the caller may trace */
void       cred_setxuid_fixup(process_t *p, int was_priv, uid_t old_euid); /* drop caps when last uid 0 leaves the {r,e,s}uid set */
uint32_t   cred_root_kuid(const process_t *p);   /* the kuid that is root in p's user namespace, -1 if none */
int        cred_has_root(const process_t *p);    /* is it one of p's real, effective, saved uids? */
void       cred_nproc_charge(process_t *p, uid_t old_ruid);   /* set*uid moved the real uid: note RLIMIT_NPROC */
int        cred_nproc_exec_refused(process_t *p);             /* execve after that: EAGAIN while still past it */

/* namespace kinds for proc_get_ns (matches procfs ns-link ordering) */
enum { PROC_NS_UTS = 0, PROC_NS_IPC, PROC_NS_TIME, PROC_NS_MNT, PROC_NS_PID,
       PROC_NS_USER, PROC_NS_NET, PROC_NS_CGROUP,
       PROC_NS_TIME_CHILDREN };   /* the time ns its children get: unshare(CLONE_NEWTIME)'s, else its own */
/* pin a target's namespace of the given kind for an ns-link open; NULL if the
 * target is gone or the ns is. Release with the matching xxx_ns_put. */
void      *proc_get_ns(pid_t pid, int kind);
void      *proc_swap_ns(process_t *p, int kind, void *ns);
int        proc_thread_count(pid_t tgid);
/* fn on each other live thread of p's group, sched_lock held by the caller;
 * stops at and returns the first thread fn answers nonzero for, else NULL */
process_t *proc_other_threads_locked(process_t *p, int (*fn)(process_t *t, void *arg), void *arg);

void       proc_reap(process_t *child);
void       proc_reap_auto(process_t *p);   /* its process's ignored children, gone to zombie */
void       proc_wake_waiters(pid_t tgid);
void       proc_wake_tracer(process_t *p);
void       proc_find_zombie(pid_t ppid, process_t **out_child, int *out_any_alive);

/* set by sys_vfork so the asm syscall path reschedules after handler */
extern volatile int need_resched;

typedef process_t task_t;
#define task_create(name, fn)  proc_create(name, fn)
#define TASK_RUNNING  PROC_RUNNING
#define TASK_READY    PROC_READY
#define TASK_DEAD     PROC_DEAD
#define TASK_SLEEPING PROC_SLEEPING

/* scheduler internals other subsystems use (sched.c) */
/* proctab[i] with no internal lock: the caller already holds sched_lock
 * (task_each() locks internally and would self-deadlock under a sweep). */
process_t *task_peek_locked(int index);
int  sched_running_now(void);
extern uint64_t load_avg[3];
void kstack_check(void);
void kstack_free(uint8_t *ks);               /* a stack from kstack_alloc */
uint8_t *kstack_top(const process_t *p);     /* its highest address, where it begins */
extern int64_t kstack_bytes;                 /* task kernel stacks given out: /proc/meminfo KernelStack */
/* the arch's stack memory: x86_64 a guarded window (arch/x86_64/kstack.c),
 * elsewhere 2^order pages of the direct map (kernel/optional.c) */
uint8_t *arch_kstack_alloc(int order);
void     arch_kstack_free(uint8_t *ks, int order);
void cond_resched(void);
int  sched_cpu_wanted(void);         /* does another task wait for this CPU? A look without a lock, for whoever spins */
void sched_cpu_online(void);                     /* from each secondary's start: it takes work from now on */
int  sched_any_queued(void);                     /* is a task queued on any CPU? A hint, without a lock */
int  sched_next_busy(int cpu);                   /* the next CPU after cpu that runs a task, -1: none; a hint as well */
void sched_bsp_wake(void);                       /* from the BSP's idle loop */

/* proc.c */
int  oom_victim_pending(void *cg);   /* cg NULL: any task; else one in that subtree */
long oom_badness(process_t *p);   /* the OOM killer's weight of a task (Linux oom_badness) */
void vfork_release(process_t *p);
void vfork_abandon(process_t *p);
/* wait4/waitid options (Linux values; WSTOPPED is WUNTRACED) */
#define WNOHANG    1
#define WUNTRACED  2
#define WEXITED    4
#define WCONTINUED 8
#define WNOWAIT    0x01000000   /* report, but leave the child waitable */
/* what a wait reports about one child, copied under the scheduler lock so a
 * WNOWAIT waiter never reads a child another waiter has reaped */
typedef struct {
	int   status;   /* the wait4 status word */
	int   nr;       /* its pid as the waiter's pid namespace numbers it */
	uid_t uid;      /* its real uid (waitid si_uid) */
	int   trapped;  /* a ptrace stop (waitid CLD_TRAPPED), not a job-control one */
} wait_snap_t;
void proc_find_zombie_or_sleep(pid_t ppid, process_t *parent, pid_t pgrp, int will_sleep, int flags,
                               process_t **out_child, int *out_any_alive, int *out_event,
                               wait_snap_t *snap);
#define WAIT_ENDING 6
#define WAIT_HANDED 7   /* an end that a tracer hears of first: the child stays its parent's, and is pinned (proc_put) */
int  proc_check_or_sleep(process_t *child, process_t *parent, int will_sleep, int flags,
                         wait_snap_t *snap);

/* futexes (sys/syscall_proc.c) and POSIX timers (sys/syscall_timer.c) */
void futex_init(int ncpus);
void futex_wake_addr(uint32_t *uaddr);
void futex_exit_robust(process_t *p);
void futex_exit_pi(process_t *p);      /* after it: the PI futexes it still owns go to their waiters */
void futex_exec(process_t *p);         /* both, for the memory an exec leaves */
void futex_pi_reprio(process_t *p);    /* its policy or priority changed: what it lends changes too */
int  sched_rt_prio(const process_t *p);   /* 0, or 1..99 with what it inherited */
void sched_set_pi_prio(process_t *p, int prio);
void ptimer_drop(pid_t tgid);

/* coredump.c */
extern char core_pattern[128];
/* fs.suid_dumpable: what dumpable becomes when a task changes its ids or execs
 * with euid != ruid (0, 1, or 2 = dump as root, to an absolute core_pattern) */
extern int  suid_dumpable;
/* Dumpable (1 default, 0 not, 2 "as root") belongs to the address space, as
 * Linux's mm->flags: every thread sharing it reads and changes the same value.
 * task_dumpable: t's, read under sched_lock (1 for a task with no space left,
 * as Linux); task_set_dumpable: of the space p runs in. */
int  task_dumpable(process_t *t);
void task_set_dumpable(process_t *p, int d);
int  coredump(process_t *p, int sig, arch_context_t *ctx);   /* 1: a core was written */

/* kernel.pid_max: new pids stay below it; root sets it from 301 to
 * PID_MAX_LIMIT, as Linux (pid_max_min, pid_max_max) */
extern int pid_max;
#define PID_MAX_MIN   301
#define PID_MAX_LIMIT (sizeof(long) == 8 ? 4194304 : 32768)

/* p's name (comm): name cut at TASK_COMM_LEN - 1 bytes */
void proc_set_comm(process_t *p, const char *name);

#endif
