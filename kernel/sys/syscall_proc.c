/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/ksyms.h>
#include <kernel/keys.h>
#include <kernel/rlimit.h>
#include <kernel/board.h>
#include <kernel/capabilities.h>
#include <kernel/proc.h>
#include <asm/cpu.h>
#include <kernel/vdso.h>
#include <kernel/time.h>
#include <kernel/sleep.h>
#include <kernel/csprng.h>
#include <kernel/ptrace.h>
#include <kernel/sigframe.h>
#include <kernel/errno.h>
/* ── uname ───────────────────────────────────────────────── */

typedef struct {
	char sysname[65];
	char nodename[65];
	char release[65];
	char version[65];
	char machine[65];
	char domainname[65];
} linux_utsname_t;

/* uname's version: Linux's "#1 SMP" start (tools read it), then what this
 * kernel is, "Ranix 0.9.1 (commit) date": the release field stays the Linux
 * ABI it keeps to (ranix_uts_release), this one names Ranix itself */
void ranix_uts_version(char *out, size_t sz)
{
	const char *parts[] = { "#1 SMP Ranix ", ranix_version, " (", ranix_gitrev, ") ", ranix_builddate };
	size_t n = 0;
	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
		for (const char *c = parts[i]; *c && n + 1 < sz; c++) out[n++] = *c;
	out[n] = 0;
}

static long sys_uname(linux_utsname_t *uts)
{
	if (!uts) return -EFAULT;
	uts_namespace_t *ns = current_uts();
	linux_utsname_t k;
	memset(&k, 0, sizeof(k));
	/* Ranix by name; a process tree that runs software written for Linux
	 * (prctl PR_RANIX_UNAME_LINUX, set by the Linux userland launcher) sees "Linux" */
	if (task_current()->uname_linux) memcpy(k.sysname, "Linux", 6);
	else                              memcpy(k.sysname, "Ranix", 6);
	memcpy(k.nodename,   ns->nodename,   sizeof(k.nodename));
	{
		const char *rel = ranix_uts_release();
		for (size_t i = 0; rel[i] && i + 1 < sizeof(k.release); i++) k.release[i] = rel[i];
	}
	ranix_uts_version(k.version, sizeof(k.version));
	memcpy(k.machine, ARCH_UTS_MACHINE, sizeof(ARCH_UTS_MACHINE));
	memcpy(k.domainname, ns->domainname, sizeof(k.domainname));
	return copy_to_user(uts, &k, sizeof(k)) ? -14 : 0;
}

static void ns_put_kind(int kind, void *ns)
{
	switch (kind) {
	case PROC_NS_UTS:    uts_ns_put(ns);    break;
	case PROC_NS_IPC:    ipc_ns_put(ns);    break;
	case PROC_NS_TIME:
	case PROC_NS_TIME_CHILDREN: time_ns_put(ns); break;
	case PROC_NS_MNT:    mnt_ns_put(ns);    break;
	case PROC_NS_PID:    pid_ns_put(ns);    break;
	case PROC_NS_USER:   user_ns_put(ns);   break;
	case PROC_NS_NET:    net_ns_put(ns);    break;
	case PROC_NS_CGROUP: cgroup_ns_put(ns); break;
	}
}

/* p, the caller, goes on in ns (whose reference it takes) */
static void ns_switch(process_t *p, int kind, void *ns)
{
	void *old = proc_swap_ns(p, kind, ns);
	if (old) ns_put_kind(kind, old);
}

/*
 * unshare(2) — detach the caller from namespaces shared with its parent.
 * Only CLONE_NEWUTS is supported: it gives the caller a private copy of the
 * UTS namespace, so later sethostname/uname changes stay local.
 */
#define UNSHARE_VM      0x00000100UL   /* Linux values */
#define UNSHARE_SIGHAND 0x00000800UL
#define UNSHARE_THREAD  0x00010000UL
#define UNSHARE_SYSVSEM 0x00040000UL

static long sys_unshare(unsigned long flags)
{
	process_t *p = task_current();
	/* as Linux check_unshare_flags, before any permission check: an unknown
	 * flag is EINVAL (unshare(-1) succeeded), and unsharing the thread, the
	 * signal table or the address space is only possible for a task that
	 * already has them alone, which leaves nothing to do. SYSVSEM: below. */
	const unsigned long known = UNSHARE_VM | CLONE_FS | CLONE_FILES | UNSHARE_SIGHAND |
	                            UNSHARE_THREAD | UNSHARE_SYSVSEM | CLONE_NEW_ANY | CLONE_NEWTIME;
	if (flags & ~known) return -EINVAL;
	/* the flags each one implies, as Linux ksys_unshare: a new mount namespace
	 * needs a private root and cwd (unshare(CLONE_NEWNS) left them shared, LTP
	 * unshare04), a new user namespace a private thread and fs, a private
	 * address space a private signal table, and that a private thread */
	if (flags & CLONE_NEWUSER) flags |= UNSHARE_THREAD | CLONE_FS;
	if (flags & UNSHARE_VM) flags |= UNSHARE_SIGHAND;
	if (flags & UNSHARE_SIGHAND) flags |= UNSHARE_THREAD;
	if (flags & CLONE_NEWNS) flags |= CLONE_FS;
	if ((flags & (UNSHARE_THREAD | UNSHARE_SIGHAND | UNSHARE_VM)) && proc_thread_count(p->tgid) > 1)
		return -EINVAL;
	if ((flags & (UNSHARE_SIGHAND | UNSHARE_VM)) && p->sighand && p->sighand->refcount > 1)
		return -EINVAL;
	if (!may_create_ns(p, flags)) return -EPERM;
	if (flags & CLONE_NEWUSER) {
		int e = user_ns_may_create(p);
		if (e) return e;
	}
	/* SYSVSEM, as Linux exit_sem: the SEM_UNDO list is let go (applied if this
	 * was its last holder) and the task starts with none */
	if (flags & UNSHARE_SYSVSEM) sem_undo_put(p);
	if (flags & CLONE_FILES) {   /* a private copy: closes here stop reaching the others */
		int e = fd_table_unshare(&p->fds);
		if (e) return e;
	}
	if (flags & CLONE_FS) {   /* a private copy: chdir and chroot no longer reach the others */
		int e = fs_unshare(p);
		if (e) return e;
	}
	user_namespace_t *user = NULL;
	mnt_namespace_t *mnt = NULL;
	if ((flags & CLONE_NEWUSER) && !(user = user_ns_create_child(p))) {
		int e = user_ns_may_create(p);
		return e ? e : -ENOMEM;
	}
	/* the root and cwd go over with the table: made and entered before anything else changes */
	if (flags & CLONE_NEWNS) {
		mnt = mnt_ns_clone(p->mnt_ns, user ? user : p->user_ns);
		if (!mnt || fs_enter_mnt_ns(p->fs, mnt)) {
			mnt_ns_put(mnt);
			if (user) user_ns_put(user);
			return -ENOMEM;
		}
	}
	if (user) {
		/* moves the caller into a new user namespace and makes it all-powerful
		 * there (rootless-container basis); uid_map is written afterwards. It comes
		 * first, as Linux create_new_namespaces: the other namespaces made
		 * with it belong to it. */
		ns_switch(p, PROC_NS_USER, user);
		p->cap_effective = p->cap_permitted = CAP_FULL;
	}
	if (mnt) ns_switch(p, PROC_NS_MNT, mnt);
	if (flags & CLONE_NEWUTS) {
		uts_namespace_t *ns = uts_ns_clone(p->uts_ns, p->user_ns);
		if (!ns) return -ENOMEM;
		ns_switch(p, PROC_NS_UTS, ns);
	}
	if (flags & CLONE_NEWIPC) {
		ipc_namespace_t *ns = ipc_ns_clone(p->ipc_ns);
		if (!ns) return -ENOMEM;
		ns_switch(p, PROC_NS_IPC, ns);
	}
	if (flags & CLONE_NEWTIME) {
		/* the new time ns applies to future children, not the caller, so its
		 * offsets can still be set via /proc/self/timens_offsets */
		if (!p->time_ns_new) {
			time_namespace_t *ns = time_ns_clone(p->time_ns);
			if (!ns) return -ENOMEM;
			ns_switch(p, PROC_NS_TIME_CHILDREN, ns);
		}
	}
	if (flags & CLONE_NEWNET) {
		/* moves the caller into a new network namespace (only loopback) */
		net_namespace_t *ns = net_ns_create(p->user_ns);
		if (!ns) return -ENOMEM;
		ns_switch(p, PROC_NS_NET, ns);
	}
	if (flags & CLONE_NEWCGROUP) {
		/* the caller's current cgroup becomes the root of the new ns's view */
		struct cgroup_namespace *ns = cgroup_ns_create();
		if (!ns) return -ENOMEM;
		ns_switch(p, PROC_NS_CGROUP, ns);
	}
	if (flags & CLONE_NEWPID) {
		/* applies to future children, not the caller (the caller's pid does
		 * not change); the first child becomes nr 1 of the new ns */
		if (!p->pid_ns_new) {
			pid_namespace_t *ns = pid_ns_create_child(p->pid_ns ? p->pid_ns : &init_pid_ns);
			if (!ns) return -ENOMEM;
			ns_switch(p, PROC_NS_PID, ns);
		}
	}
	return 0;
}

/* setns(2): join the namespace an open /proc/PID/ns file names, or, given a
 * pidfd, those of the process it names that nstype lists (Linux 5.8; util-linux
 * nsenter -t PID uses that form). nstype, for a namespace file, is 0 or its
 * kind. The pidfd form joins all of them or none. */
static const struct { int flag, kind; } setns_kinds[] = {
	{ CLONE_NEWUSER, PROC_NS_USER }, { CLONE_NEWNS, PROC_NS_MNT }, { CLONE_NEWUTS, PROC_NS_UTS },
	{ CLONE_NEWIPC, PROC_NS_IPC }, { CLONE_NEWPID, PROC_NS_PID }, { CLONE_NEWCGROUP, PROC_NS_CGROUP },
	{ CLONE_NEWNET, PROC_NS_NET }, { CLONE_NEWTIME, PROC_NS_TIME },
};
#define SETNS_KINDS ((int)(sizeof setns_kinds / sizeof setns_kinds[0]))

static vfs_fops_t pidfd_fops;
static int is_pidfd(const vfs_file_t *f);
static process_t *pidfd_proc(const vfs_file_t *f);
static int pidfd_ended(const vfs_file_t *f);

/* The namespace an open namespace file names, held, and its kind; NULL for any
 * other file */
static void *nsfile_get(vfs_file_t *f, int *kind)
{
	void *ns;
	if ((ns = nsfile_to_uts(f)))    { *kind = PROC_NS_UTS;    return uts_ns_get(ns); }
	if ((ns = nsfile_to_ipc(f)))    { *kind = PROC_NS_IPC;    return ipc_ns_get(ns); }
	if ((ns = nsfile_to_time(f)))   { *kind = PROC_NS_TIME;   return time_ns_get(ns); }
	if ((ns = nsfile_to_mnt(f)))    { *kind = PROC_NS_MNT;    return mnt_ns_get(ns); }
	if ((ns = nsfile_to_pid(f)))    { *kind = PROC_NS_PID;    return pid_ns_get(ns); }
	if ((ns = nsfile_to_user(f)))   { *kind = PROC_NS_USER;   return user_ns_get(ns); }
	if ((ns = nsfile_to_net(f)))    { *kind = PROC_NS_NET;    return net_ns_get(ns); }
	if ((ns = nsfile_to_cgroup(f))) { *kind = PROC_NS_CGROUP; return cgroup_ns_get(ns); }
	return NULL;
}

/* CAP_SYS_ADMIN over ns: the machine's, or (network, UTS) that of the user namespace it
 * was made in, and p's own set has it too, as Linux's netns_install and utsns_install. */
static int setns_capable(process_t *p, int kind, void *ns)
{
	if (capable_task(p, CAP_SYS_ADMIN)) return 1;
	if (kind != PROC_NS_NET && kind != PROC_NS_UTS) return 0;
	struct user_namespace *of = kind == PROC_NS_NET ? ((net_namespace_t *)ns)->owner : ((uts_namespace_t *)ns)->user_ns;
	return capable_own_ns(p, CAP_SYS_ADMIN) && ns_capable_task(p, of, CAP_SYS_ADMIN);
}

/* May p join ns: CAP_SYS_ADMIN over it. A mount namespace moves
 * the caller's root and cwd to its root, as Linux's mntns_install: that takes
 * CAP_SYS_CHROOT too, and a task whose root and cwd another shares (CLONE_FS,
 * a thread) cannot move them for both, EINVAL. */
static int setns_may(process_t *p, int kind, void *ns)
{
	if (!setns_capable(p, kind, ns)) return -EPERM;
	if (kind != PROC_NS_MNT) return 0;
	if (!capable_task(p, CAP_SYS_CHROOT)) return -EPERM;
	return p->fs && p->fs->users > 1 ? -EINVAL : 0;
}

/* All that joining ns takes memory for, before anything changes: for a mount namespace
 * its root in *top, held */
static int setns_open(int kind, void *ns, vfs_file_t **top)
{
	return kind == PROC_NS_MNT ? mnt_ns_root_open(ns, top) : 0;
}

/* p joins ns (whose reference it takes, and top's) */
static void setns_commit(process_t *p, int kind, void *ns, vfs_file_t *top)
{
	/* like unshare(CLONE_NEWPID): the caller's own pid ns is unchanged; the
	 * joined ns becomes the ns for its future children */
	void *old = proc_swap_ns(p, kind, ns);
	if (kind == PROC_NS_MNT) {
		fs_set_root(p->fs, vfs_dir_dentry(top), top, NULL, "/");   /* takes no memory: 0 */
		fs_settle(p->fs);
	}
	if (old) ns_put_kind(kind, old);
}

static long setns_one(process_t *p, int kind, void *ns)
{
	vfs_file_t *top = NULL;
	int r = setns_may(p, kind, ns);
	if (!r) r = setns_open(kind, ns, &top);
	if (r) { ns_put_kind(kind, ns); return r; }
	setns_commit(p, kind, ns, top);
	return 0;
}

/* The pidfd form: every namespace nstype names, of the process f names */
static long setns_pidfd(process_t *p, vfs_file_t *f, int nstype)
{
	int all = 0;
	for (int i = 0; i < SETNS_KINDS; i++) all |= setns_kinds[i].flag;
	if (!nstype || (nstype & ~all)) return -EINVAL;
	pid_t pid = (pid_t)(uint64_t)f->inode->priv;
	if (pidfd_ended(f)) return -ESRCH;
	void *ns[SETNS_KINDS] = { 0 };
	vfs_file_t *top = NULL;
	long r = 0;
	for (int i = 0; i < SETNS_KINDS && !r; i++) {
		if (!(nstype & setns_kinds[i].flag)) continue;
		ns[i] = proc_get_ns(pid, setns_kinds[i].kind);
		r = !ns[i] ? -ESRCH : setns_may(p, setns_kinds[i].kind, ns[i]);
	}
	if (!r && pidfd_ended(f)) r = -ESRCH;   /* these may be the next owner's of the pid */
	for (int i = 0; i < SETNS_KINDS && !r; i++)   /* last: from here on nothing fails */
		if (ns[i]) r = setns_open(setns_kinds[i].kind, ns[i], &top);
	for (int i = 0; i < SETNS_KINDS; i++) {
		if (!ns[i]) continue;
		if (r) ns_put_kind(setns_kinds[i].kind, ns[i]);
		else setns_commit(p, setns_kinds[i].kind, ns[i], top);
	}
	return r;
}

static long sys_setns(int fd, int nstype)
{
	process_t *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);
	if (!f) return -EBADF;
	long r = -EINVAL;   /* not a namespace file nor a pidfd */
	int kind = -1;
	void *ns = nsfile_get(f, &kind);
	if (ns) {
		int flag = 0;
		for (int i = 0; i < SETNS_KINDS; i++) if (setns_kinds[i].kind == kind) flag = setns_kinds[i].flag;
		if (nstype != 0 && nstype != flag) ns_put_kind(kind, ns);
		else r = setns_one(p, kind, ns);
	} else if (is_pidfd(f)) {
		r = setns_pidfd(p, f, nstype);
	}
	fput(f);
	return r;
}

/* ── time syscalls ───────────────────────────────────────── */

/* ── futex ───────────────────────────────────────────────────── */

#define FUTEX_WAIT         0
#define FUTEX_WAKE         1
#define FUTEX_WAKE_OP      5
#define FUTEX_REQUEUE      3
#define FUTEX_LOCK_PI      6
#define FUTEX_UNLOCK_PI    7
#define FUTEX_TRYLOCK_PI   8
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_LOCK_PI2     13
#define FUTEX_WAIT_BITSET   9
#define FUTEX_WAKE_BITSET  10
#define FUTEX_WAITERS      0x80000000u   /* in the word of a robust or PI futex */
#define FUTEX_OWNER_DIED   0x40000000u
#define FUTEX_TID_MASK     0x3fffffffu
#define FUTEX_PRIVATE_FLAG    128
#define FUTEX_CLOCK_REALTIME  256
#define FUTEX_CMD_MASK        (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))


/* ── futex: event-driven, per-address hash buckets (futex_q model) ──────
 * Waiters are stack-allocated nodes linked into a bucket keyed by
 * (address space, uaddr), or by the page for a MAP_SHARED one (futex_key).
 * FUTEX_WAIT does an atomic value-check + enqueue under the bucket's lock,
 * then sleeps; FUTEX_WAKE dequeues and wakes — no fixed slot table, no
 * slot-reuse races. The wait loop re-reads the user word each iteration, so a
 * release whose wake was never delivered is still noticed. */
struct futex_bkt;
typedef struct futex_q {
	struct process *task;
	uint32_t       *uaddr;
	void           *mm;
	/* the bucket it is queued in, NULL in none. Set and cleared under that
	 * bucket's lock; a requeue changes it, under both. */
	struct futex_bkt *volatile bkt;
	int             woken;     /* a wake took it; a PI waiter's: the lock was handed to it (futex_pi_lock) */
	struct futex_q *next, *prev;
	/* a PI futex's waiter (syscall_futex_pi.c); 0 for a plain one */
	int             pi;
	uint64_t        seq;       /* arrival order */
	struct process *owner;     /* who holds the lock; NULL: died holding it */
	struct futex_q *onext;     /* in owner->pi_waiters */
	uint32_t       *uaddr2;    /* WAIT_REQUEUE_PI: the key of the lock it will move to */
	void           *mm2;
	uint32_t        bitset;    /* FUTEX_WAIT_BITSET, futex_wait(2): the wakes it answers; 0 any */
} futex_q_t;

/* One lock per bucket, so that waits and wakes on different words meet only when
 * their keys share a bucket; a single lock over the whole table let one CPU at a
 * time into any futex call of any process.
 *
 * waiters counts those in the bucket and those about to be. A waiter counts
 * itself before it reads the word, a waker has changed the word before it looks
 * here, both with a full barrier: at least one of them sees the other. So a wake
 * that finds 0 is done without the lock, and most wakes find 0: a lock whose
 * last user had to queue is released with a wake whether or not it still has. */
struct futex_bkt {
	spinlock_t        lock;
	volatile uint32_t waiters;
	futex_q_t        *first, *last;   /* in the order they came */
} __attribute__((aligned(64)));

static struct futex_bkt  futex_boot = { .lock = SPINLOCK_INIT };   /* until futex_init */
static struct futex_bkt *futex_tab = &futex_boot;
static unsigned          futex_mask;

/* Before the first process: 256 buckets for each CPU, at most 1/2048 of memory. */
void futex_init(int ncpus)
{
	int order = 0;
	while ((PAGE_SIZE << order) < 256 * sizeof(struct futex_bkt) * (size_t)ncpus) order++;
	while (order > 0 && ((uint64_t)1 << order) > pmm_free_pages() / 2048) order--;
	void *p;
	while (!(p = buddy_alloc(order)) && order > 0) order--;
	if (!p) return;   /* one bucket: slow, and right */
	struct futex_bkt *t = (struct futex_bkt *)PHYS_TO_VIRT((uint64_t)(uintptr_t)p);
	unsigned n = (unsigned)((PAGE_SIZE << order) / sizeof *t);
	for (unsigned i = 0; i < n; i++) t[i] = (struct futex_bkt){ .lock = SPINLOCK_INIT };
	futex_tab = t;
	futex_mask = n - 1;
}

static struct futex_bkt *futex_bucket(void *mm, uint32_t *uaddr)
{
	uint64_t h = (((uint64_t)(uintptr_t)uaddr >> 2) + ((uint64_t)(uintptr_t)mm >> 6) * 31) * 0x9E3779B97F4A7C15ULL;
	return &futex_tab[(unsigned)(h >> 40) & futex_mask];
}

/* The lock is a spinlock, IRQs off: nothing under it may sleep or allocate, so
 * no user page fault may be taken there. It is held with faults off
 * (pagefault_disable), as Linux reads a futex word under its bucket lock
 * (get_futex_value_locked): a word whose page is not in fails with EFAULT, and
 * the caller drops the lock, faults the page in with the lock dropped
 * (futex_fault_in) and tries again. Order: futex_pi_lock, buckets by address,
 * sched_lock. */
static uint64_t futex_lock(struct futex_bkt *b)
{
	uint64_t f = spin_lock_irq(&b->lock);
	pagefault_disable();
	return f;
}

static void futex_unlock(struct futex_bkt *b, uint64_t f)
{
	pagefault_enable();
	spin_unlock_irq(&b->lock, f);
}

/* two buckets, which may be the same one */
static uint64_t futex_lock2(struct futex_bkt *a, struct futex_bkt *b)
{
	if (a > b) { struct futex_bkt *t = a; a = b; b = t; }
	uint64_t f = futex_lock(a);
	if (a != b) spin_lock(&b->lock);
	return f;
}

static void futex_unlock2(struct futex_bkt *a, struct futex_bkt *b, uint64_t f)
{
	if (a != b) spin_unlock(&b->lock);
	futex_unlock(a, f);
}

/* the caller is about to read the word and queue itself; futex_uncount if not */
static void futex_count(struct futex_bkt *b)   { atomic_fetch_add32(&b->waiters, 1); }
static void futex_uncount(struct futex_bkt *b) { atomic_fetch_add32(&b->waiters, (uint32_t)-1); }

/* q into b, locked and already counted: behind the others, so that they are
 * woken in the order they came, but a real-time task before every task of lower
 * priority, as Linux. */
static void futex_queue(struct futex_bkt *b, futex_q_t *q)
{
	futex_q_t *after = b->last;
	int prio = sched_rt_prio(q->task);
	if (prio)
		while (after && sched_rt_prio(after->task) < prio) after = after->prev;
	q->prev = after;
	q->next = after ? after->next : b->first;
	if (q->next) q->next->prev = q; else b->last = q;
	if (after) after->next = q; else b->first = q;
	q->bkt = b;
}

/* q out of the locked bucket it is in; the caller clears or changes q->bkt */
static void futex_unqueue(futex_q_t *q)
{
	struct futex_bkt *b = q->bkt;
	if (q->next) q->next->prev = q->prev; else b->last = q->prev;
	if (q->prev) q->prev->next = q->next; else b->first = q->next;
	q->next = q->prev = NULL;
	futex_uncount(b);
}

/* Lock the bucket q is in, which a requeue may change meanwhile. NULL: it is in
 * none any more, it was woken, and no waker touches it again. */
static struct futex_bkt *futex_lock_q(futex_q_t *q, uint64_t *f)
{
	for (;;) {
		struct futex_bkt *b = __atomic_load_n(&q->bkt, __ATOMIC_ACQUIRE);
		if (!b) return NULL;
		*f = futex_lock(b);
		if (q->bkt == b) return b;
		futex_unlock(b, *f);
	}
}

/* q, if it is still queued, off its queue: 1. 0: it was woken. */
static int futex_cancel(futex_q_t *q)
{
	uint64_t f;
	struct futex_bkt *b = futex_lock_q(q, &f);
	if (!b) return 0;
	futex_unqueue(q);
	q->bkt = NULL;
	futex_unlock(b, f);
	return 1;
}

/* The futex word at uaddr is read (and, for write, written in place) with
 * faults allowed, so it is in for the next try under the lock. 0, or -EFAULT:
 * not user memory a fault can supply. */
static int futex_fault_in(uint32_t *uaddr, int write)
{
	uint32_t cur;
	if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;
	return write && user_cas32(uaddr, cur, cur, &cur) != 0 ? -EFAULT : 0;
}

/* In the locked bucket b, wake up to max waiters on (mm,uaddr) whose bitset
 * shares a bit with mask, and move up to max_req of the rest to (mm2,uaddr2) in
 * bucket b2, locked as well (NULL: move none). The number woken; *nreq, the
 * number moved. -EINVAL at a PI futex's waiter, as Linux: only an unlock ends
 * its wait. */
static int futex_wake_locked(struct futex_bkt *b, void *mm, uint32_t *uaddr, int max, uint32_t mask,
                             struct futex_bkt *b2, void *mm2, uint32_t *uaddr2, int max_req, int *nreq)
{
	int woken = 0, moved = 0;
	for (futex_q_t *q = b->first, *next; q && (woken < max || (b2 && moved < max_req)); q = next) {
		next = q->next;
		if (q->mm != mm || q->uaddr != uaddr || (q->bitset && !(q->bitset & mask))) continue;
		if (q->pi) return -EINVAL;
		futex_unqueue(q);
		if (woken < max) {
			woken++;
			__atomic_store_n(&q->woken, 1, __ATOMIC_RELAXED);   /* before the look at the task: sys_futex_waitv */
			task_wake(q->task);
			/* last: seeing it, the waiter returns, and q, on its stack, is gone */
			__atomic_store_n(&q->bkt, NULL, __ATOMIC_RELEASE);
			continue;
		}
		moved++;
		q->mm = mm2;
		q->uaddr = uaddr2;
		futex_count(b2);
		futex_queue(b2, q);
	}
	if (nreq) *nreq = moved;
	return woken;
}

/* Wake up to max waiters on (mm,uaddr) whose bitset meets mask. The caller, or
 * user space before it called, has changed the word. */
static int futex_wake(void *mm, uint32_t *uaddr, int max, uint32_t mask)
{
	struct futex_bkt *b = futex_bucket(mm, uaddr);
	smp_mb();   /* the word, then the count: see struct futex_bkt */
	if (!__atomic_load_n(&b->waiters, __ATOMIC_RELAXED)) return 0;
	uint64_t f = futex_lock(b);
	int woken = futex_wake_locked(b, mm, uaddr, max, mask, NULL, NULL, NULL, 0, NULL);
	futex_unlock(b, f);
	return woken;
}

static void mono_time(int64_t *sec, int64_t *nsec);
static void real_time(int64_t *sec, int64_t *nsec);

/* Which word a futex is. In a MAP_SHARED mapping it is the same word for every
 * process that maps the page, so it is keyed by the page (mm NULL, physical
 * address), as Linux keys it by inode and offset. Anything else, and every
 * FUTEX_PRIVATE_FLAG futex, belongs to this address space alone. */
/* 0, or as Linux's get_futex_key: -EINVAL for a word not 4-aligned, -EFAULT
 * for one outside user space, and for a shared futex (no FUTEX_PRIVATE_FLAG)
 * a word that cannot be read: unmapped, PROT_NONE, past a truncated file.
 * The key fell back to the bare address there and the call went on (LTP
 * futex_wake05: FUTEX_WAKE on such words succeeded). A private futex is its
 * address and is not read. */
static int futex_key(process_t *self, int op, uint32_t *uaddr, void **mm, uint32_t **key)
{
	*mm = self->vm;
	*key = uaddr;
	if ((uintptr_t)uaddr & 3) return -EINVAL;
	if (!access_ok(uaddr, sizeof(uint32_t))) return -EFAULT;
	if ((op & FUTEX_PRIVATE_FLAG) || !self->vm) return 0;
	uint32_t cur;
	if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;   /* faults the page in */
	uint64_t va = (uint64_t)uaddr;
	/* the mapping looked up under fault_lock: a sibling's munmap frees it */
	uint64_t lf = spin_lock_irq(&self->vm->fault_lock);
	vma_t *v = vma_find_locked(self->vm, va);
	uint64_t pa = (v && (v->flags & VMA_SHARED))
	            ? arch_vm_get_paddr(self->vm->root, va) : 0;   /* a huge page's comes with the offset */
	spin_unlock_irq(&self->vm->fault_lock, lf);
	if (!pa) return 0;
	*mm = NULL;
	*key = (uint32_t *)((pa & ~(uint64_t)(PAGE_SIZE - 1)) | (va & (PAGE_SIZE - 1)));
	return 0;
}

/* Tick value for the deadline sweep to wake a timed futex waiter at the ns
 * deadline. Recomputed each time the waiter sleeps so a fast kernel_ticks under
 * TCG cannot leave it spinning — the loop re-checks the real deadline anyway. */
static uint64_t futex_deadline_ticks(int64_t end_ns)
{
	int64_t s, n; mono_time(&s, &n);
	int64_t rem = end_ns - (s * 1000000000LL + n);
	if (rem < 0) rem = 0;
	return kernel_ticks + (uint64_t)rem / (1000000000 / TIMER_HZ) + 1;
}

/* The wait's deadline from the user's timeout, as an absolute mono_time in
 * *end_ns; *timed stays 0 for no timeout (or one too far off to matter). */
static long futex_deadline(int op, int cmd, linux_timespec_t *timeout, int64_t *end_ns_out, int *timed_out)
{
	int timed = 0;
	int64_t end_ns = 0;   /* absolute mono_time deadline (ns) */
	if (timeout) {
		linux_timespec_t kts;
		if (copy_from_user(&kts, timeout, sizeof(kts)) != 0) return -EFAULT;
		if (kts.tv_sec < 0 || kts.tv_nsec < 0 || kts.tv_nsec >= 1000000000L) return -EINVAL;
		if (kts.tv_sec > 0x7fffffffffffffffLL / 1000000000LL - 2) timeout = NULL;
		else {
			/* FUTEX_WAIT's timeout is a relative span, FUTEX_WAIT_BITSET's an
			 * absolute deadline on the same boot-relative clock mono_time
			 * reports. Track the deadline in ns and decide the timeout against
			 * mono_time — kernel_ticks does not track wall time under TCG, so
			 * it serves only as the deadline-sweep wake-up hint below. */
			int64_t ns, nn; mono_time(&ns, &nn);
			int64_t now_ns = ns * 1000000000LL + nn;
			int64_t want   = kts.tv_sec * 1000000000LL + kts.tv_nsec;
			end_ns = (cmd == 9) ? want : (int64_t)wait_end_resume((uint64_t)(now_ns + want));
			/* FUTEX_CLOCK_REALTIME: that instant is wall-clock time (glibc's
			 * pthread_cond_timedwait), decades past the boot clock: move it onto
			 * mono_time, or the wait never times out. */
			if (cmd == 9 && (op & FUTEX_CLOCK_REALTIME)) {
				int64_t rs, rn; real_time(&rs, &rn);
				end_ns = want - ((rs * 1000000000LL + rn) - now_ns);
			}
			timed  = 1;
		}
	}
	*end_ns_out = end_ns; *timed_out = timed;
	return 0;
}

/* Mark self asleep, until end_ns if timed. Its caller has published it to the
 * wakers, checks for their wake, and calls arch_yield; the wakers do it in the
 * other order. */
static void futex_sleep_mark(process_t *self, int timed, int64_t end_ns)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	self->state = PROC_SLEEPING;
	/* event-driven: woken by a futex wake or task_signal. A timed wait also
	 * arms wake_deadline so the sched_tick deadline sweep fires a wake-up — no
	 * per-tick blanket poll either way. */
	self->sleeping_on_queue = 1;
	if (timed) {
		self->wake_deadline = futex_deadline_ticks(end_ns);
		sched_note_wake_deadline(self->wake_deadline);
		if (end_ns > 0) sched_note_wake_ns((uint64_t)end_ns);   /* the one-shot timer ends it */
	}
	spin_unlock_irq(&sched_lock, f);
}

static void futex_sleep_over(process_t *self)
{
	self->wake_deadline = 0;
	self->wake_ns = 0;
}

static int futex_timed_out(int timed, int64_t end_ns)
{
	int64_t s, n;
	if (!timed) return 0;
	mono_time(&s, &n);
	return s * 1000000000LL + n >= end_ns;
}

/* Count and lock b and read the word at uaddr there. 0; or -EFAULT, nothing held.
 * The word is read under the lock with faults off; one that is not in (never
 * touched, unmapped and mapped again by a sibling, out on swap) is faulted in
 * with the lock dropped, and read again, as Linux futex_wait_setup. */
static int futex_lock_read(struct futex_bkt *b, uint32_t *uaddr, uint32_t *cur, uint64_t *f)
{
	for (;;) {
		futex_count(b);
		*f = futex_lock(b);
		if (copy_from_user(cur, uaddr, sizeof(*cur)) == 0) return 0;
		futex_unlock(b, *f);
		futex_uncount(b);
		if (futex_fault_in(uaddr, 0)) return -EFAULT;
	}
}

/* FUTEX_WAIT and FUTEX_WAIT_BITSET: sleep while *uaddr == val, until woken by a
 * wake whose mask meets bitset, a delivered signal, a changed word or the
 * deadline. */
static long futex_wait(process_t *self, void *mm, uint32_t *key, uint32_t *uaddr, int op, int cmd,
                       uint32_t val, linux_timespec_t *timeout, uint32_t bitset)
{
	int timed = 0;
	int64_t end_ns = 0;   /* absolute mono_time deadline (ns) */
	long err = futex_deadline(op, cmd, timeout, &end_ns, &timed);
	if (err) return err;
	if (task_has_actionable_signal()) return -EINTR;   /* the first sleep would not see it */
	futex_q_t q = { .task = self, .uaddr = key, .mm = mm, .bitset = bitset };
	uint32_t cur;
	if ((uintptr_t)uaddr & 3) return -EINVAL;
	uint64_t f;
	struct futex_bkt *b = futex_bucket(mm, key);
	if (futex_lock_read(b, uaddr, &cur, &f)) return -EFAULT;
	if (cur != val) { futex_unlock(b, f); futex_uncount(b); return -EAGAIN; }
	futex_queue(b, &q);
	futex_sleep_mark(self, timed, end_ns);
	futex_unlock(b, f);

	for (;;) {
		arch_yield();
		b = futex_lock_q(&q, &f);
		if (!b) { futex_sleep_over(self); return 0; }
		/* Only a signal that will actually be delivered interrupts the wait.
		 * An ignored (SIG_IGN) or non-fatal-default pending signal must not —
		 * a process that ignores SIGPIPE would otherwise get a spurious EINTR
		 * on a condvar wait. Mirrors pipe/event's task_has_actionable_signal. */
		int sig = task_has_actionable_signal();
		uint32_t c2;
		int vchg = (copy_from_user(&c2, uaddr, sizeof(c2)) == 0 && c2 != val);
		int tmo  = futex_timed_out(timed, end_ns);
		if (sig || vchg || tmo) {
			futex_sleep_over(self);
			futex_unqueue(&q);
			futex_unlock(b, f);
			return sig ? -4 : (tmo ? -110 : -11);
		}
		futex_sleep_mark(self, timed, end_ns);
		futex_unlock(b, f);
	}
}

/* futex_waitv(2), as Linux (5.16): wait on up to 128 32-bit words at once,
 * each with its value and FUTEX2_PRIVATE or not; the answer is the index of a
 * word that was woken, EAGAIN when a word does not hold its value when the
 * wait begins, ETIMEDOUT at an absolute time on CLOCK_MONOTONIC or
 * CLOCK_REALTIME, EINTR for a signal. Ranix had none (ENOSYS: LTP
 * futex_waitv01-03; Wine and Proton wait this way). The task is queued on
 * every word; whichever FUTEX_WAKE finds it wakes it, and the others are taken
 * off again. */
#define FUTEX2_SIZE_U32  0x02
#define FUTEX2_SIZE_MASK 0x03
#define FUTEX2_PRIVATE_  0x80
#define FUTEX_WAITV_MAX  128
struct futex_waitv_u { uint64_t val, uaddr; uint32_t flags, reserved; };

/* the waiters, read and checked: 0 or -errno; keys filled */
static long futex_waitv_in(process_t *self, const struct futex_waitv_u *uw, unsigned nr,
                           struct futex_waitv_u *w, futex_q_t *q)
{
	if (copy_from_user(w, uw, nr * sizeof *w) != 0) return -EFAULT;
	for (unsigned i = 0; i < nr; i++) {
		if (w[i].reserved || (w[i].flags & ~(FUTEX2_SIZE_MASK | FUTEX2_PRIVATE_)) ||
		    (w[i].flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32 || w[i].val > 0xffffffffULL)
			return -EINVAL;
		uint32_t *ua = (uint32_t *)(uintptr_t)w[i].uaddr;
		void *mm; uint32_t *key;
		long r = futex_key(self, (w[i].flags & FUTEX2_PRIVATE_) ? FUTEX_PRIVATE_FLAG : 0, ua, &mm, &key);
		if (r) return r;
		q[i] = (futex_q_t){ .task = self, .uaddr = key, .mm = mm };
	}
	return 0;
}

/* Take every one of the first nr waiters that is still queued off; the index of
 * the first one woken, or -1. */
static int futex_waitv_done(futex_q_t *q, unsigned nr)
{
	int first = -1;
	for (unsigned i = 0; i < nr; i++)
		if (!futex_cancel(&q[i]) && first < 0) first = (int)i;
	return first;
}

/* Queue on each word that holds its value, one after the other. 0: on all of
 * them. 1: a word was woken meanwhile, *idx; or -EAGAIN, -EFAULT; then on none. */
static long futex_waitv_queue(struct futex_waitv_u *w, futex_q_t *q, unsigned nr, int *idx)
{
	for (unsigned i = 0; i < nr; i++) {
		uint32_t cur = 0, *ua = (uint32_t *)(uintptr_t)w[i].uaddr;
		struct futex_bkt *b = futex_bucket(q[i].mm, q[i].uaddr);
		uint64_t f;
		long r = futex_lock_read(b, ua, &cur, &f);
		if (!r) {
			if (cur == (uint32_t)w[i].val) { futex_queue(b, &q[i]); futex_unlock(b, f); continue; }
			futex_unlock(b, f);
			futex_uncount(b);
			r = -EAGAIN;
		}
		*idx = futex_waitv_done(q, i);
		return *idx >= 0 ? 1 : r;   /* a wake taken is answered: its waker counted on us */
	}
	return 0;
}

static long sys_futex_waitv(const struct futex_waitv_u *uw, unsigned nr, unsigned flags,
                            const linux_timespec_t *uts, int clockid)
{
	if (flags || !uw || nr == 0 || nr > FUTEX_WAITV_MAX) return -EINVAL;
	int64_t end_ns = 0;
	if (uts) {
		linux_timespec_t ts;
		if (clockid != 1 /* CLOCK_MONOTONIC */ && clockid != 0 /* CLOCK_REALTIME */) return -EINVAL;
		if (copy_from_user(&ts, uts, sizeof ts) != 0) return -EFAULT;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) return -EINVAL;
		int64_t ms, mn; mono_time(&ms, &mn);
		end_ns = ts.tv_sec * 1000000000LL + ts.tv_nsec;
		if (clockid == 0) {   /* CLOCK_REALTIME: onto the monotonic clock */
			int64_t rs, rn; real_time(&rs, &rn);
			end_ns -= (rs * 1000000000LL + rn) - (ms * 1000000000LL + mn);
		}
	}
	process_t *self = task_current();
	struct futex_waitv_u *w = kmalloc(nr * (sizeof *w + sizeof(futex_q_t)));
	if (!w) return -ENOMEM;
	futex_q_t *q = (futex_q_t *)(w + nr);
	long r = futex_waitv_in(self, uw, nr, w, q);
	if (!r && task_has_actionable_signal()) r = -EINTR;
	int idx = -1;
	if (!r) r = futex_waitv_queue(w, q, nr, &idx);
	while (!r) {
		/* asleep first, then the look for a wake: one that came before the
		 * mark found this task awake, and is seen here. By its flag, for the
		 * waker leaves the queue only after it has looked at the task. */
		futex_sleep_mark(self, uts != NULL, end_ns);
		int any = 0;
		for (unsigned i = 0; i < nr && !any; i++) any = __atomic_load_n(&q[i].woken, __ATOMIC_ACQUIRE);
		int tmo = futex_timed_out(uts != NULL, end_ns), sig = !any && task_has_actionable_signal();
		if (!any && !tmo && !sig) { arch_yield(); continue; }
		task_sleep_cancel();
		futex_sleep_over(self);
		idx = futex_waitv_done(q, nr);
		r = idx >= 0 ? 1 : (sig ? -EINTR : -ETIMEDOUT);
	}
	kfree(w);
	return r == 1 ? idx : r;
}

/* FUTEX_WAKE_OP: change *uaddr2 by the op in val3, wake val waiters on uaddr and,
 * when the old value passes val3's comparison, up to val2 (in timeout) on uaddr2. */
static long futex_wake_op(void *mm, uint32_t *key, uint32_t val, void *mm2, uint32_t *key2,
                          uint32_t *uaddr2, linux_timespec_t *timeout, uint32_t val3)
{
	if (!uaddr2) return -EINVAL;
	uint32_t op3 = (val3 >> 28) & 0xf, cmp3 = (val3 >> 24) & 0xf;
	uint32_t oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
	if (op3 & 8) { oparg = 1u << (oparg & 31); op3 &= ~8u; }
	uint32_t oldval = 0;
	if (copy_from_user(&oldval, uaddr2, sizeof(oldval)) != 0) return -EFAULT;
	for (uint32_t seen; ; oldval = seen) {   /* user space changes the word too: one atomic step */
		uint32_t newval = oldval;
		switch (op3) {
		case 0: newval  = oparg; break; case 1: newval += oparg; break;
		case 2: newval |= oparg; break; case 3: newval &= ~oparg; break;
		case 4: newval ^= oparg; break;
		}
		if (user_cas32(uaddr2, oldval, newval, &seen) != 0) return -EFAULT;
		if (seen == oldval) break;
	}
	int woken = futex_wake(mm, key, (int)val, 0xffffffffu);
	int do2 = 0;
	switch (cmp3) {
	case 0: do2 = (oldval == cmparg); break; case 1: do2 = (oldval != cmparg); break;
	case 2: do2 = ((int32_t)oldval <  (int32_t)cmparg); break;
	case 3: do2 = ((int32_t)oldval <= (int32_t)cmparg); break;
	case 4: do2 = ((int32_t)oldval >  (int32_t)cmparg); break;
	case 5: do2 = ((int32_t)oldval >= (int32_t)cmparg); break;
	}
	if (do2 && woken >= 0) {
		int w2 = futex_wake(mm2, key2, (int)(uintptr_t)timeout, 0xffffffffu);
		woken = w2 < 0 ? w2 : woken + w2;
	}
	return woken;
}

/* FUTEX_REQUEUE, FUTEX_CMP_REQUEUE and futex_requeue(2), keys already made.
 * As Linux's futex_requeue: negative counts are EINVAL, both words must be
 * readable (EFAULT), cmp compares the first word with val3 (EAGAIN), and the
 * answer is the waiters woken plus those requeued. Ranix answered only the
 * woken, took negative counts, and never looked at uaddr2 (LTP
 * futex_cmp_requeue01-03). */
static long futex_requeue(int op, uint32_t *uaddr, void *mm, uint32_t *key, uint32_t *uaddr2,
                          void *mm2, uint32_t *key2, int nr_wake, int nr_req, int cmp, uint32_t val3)
{
	if (nr_wake < 0 || nr_req < 0) return -EINVAL;
	uint32_t cur, cur2;
	if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return -EFAULT;
	/* a shared futex's key needs the page (get_futex_key), a private one
	 * only a user address */
	if (!access_ok(uaddr2, sizeof(cur2))) return -EFAULT;
	if (!(op & FUTEX_PRIVATE_FLAG) && copy_from_user(&cur2, uaddr2, sizeof(cur2)) != 0) return -EFAULT;
	/* the comparison holds with the requeue, under the locks, as Linux's */
	struct futex_bkt *b = futex_bucket(mm, key), *b2 = futex_bucket(mm2, key2);
	uint64_t f;
	for (;;) {
		f = futex_lock2(b, b2);
		if (!cmp || copy_from_user(&cur, uaddr, sizeof(cur)) == 0) break;
		futex_unlock2(b, b2, f);
		if (futex_fault_in(uaddr, 0)) return -EFAULT;
	}
	if (cmp && cur != val3) { futex_unlock2(b, b2, f); return -EAGAIN; }
	int same = mm == mm2 && key == key2;
	int requeued = 0;
	int woken = futex_wake_locked(b, mm, key, nr_wake, 0xffffffffu, same ? NULL : b2, mm2, key2, nr_req, &requeued);
	if (same && woken >= 0)   /* requeued onto the word they wait on: they stay, and count, as Linux */
		for (futex_q_t *q = b->first; q && requeued < nr_req; q = q->next)
			if (q->mm == mm && q->uaddr == key) requeued++;
	futex_unlock2(b, b2, f);
	return woken < 0 ? woken : woken + requeued;
}

static long futex_pi_op(process_t *self, uint32_t *uaddr, int op, int cmd, uint32_t val,
                        linux_timespec_t *timeout, uint32_t *uaddr2, uint32_t val3);

static long sys_futex(uint32_t *uaddr, int op, uint32_t val,
                      linux_timespec_t *timeout, uint32_t *uaddr2, uint32_t val3)
{
	int cmd = op & FUTEX_CMD_MASK;
	process_t *self = task_current();
	if ((cmd >= FUTEX_LOCK_PI && cmd <= FUTEX_TRYLOCK_PI) || (cmd >= FUTEX_WAIT_REQUEUE_PI && cmd <= FUTEX_LOCK_PI2)) {
		/* as Linux: the clock is a choice only where the timeout has one */
		if ((op & FUTEX_CLOCK_REALTIME) && cmd != FUTEX_WAIT_REQUEUE_PI && cmd != FUTEX_LOCK_PI2) return -ENOSYS;
		return futex_pi_op(self, uaddr, op, cmd, val, timeout, uaddr2, val3);
	}
	/* a bitset with no bit can never be woken, or wake nothing: EINVAL, as Linux */
	if ((cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_WAKE_BITSET) && !val3) return -EINVAL;
	void *mm, *mm2 = NULL;
	uint32_t *key, *key2 = NULL;
	int kr = futex_key(self, op, uaddr, &mm, &key);
	if (kr) return kr;
	if (cmd == FUTEX_WAKE_OP || cmd == FUTEX_REQUEUE || cmd == 4 /* FUTEX_CMP_REQUEUE */) {
		kr = futex_key(self, op, uaddr2, &mm2, &key2);
		if (kr) return kr;
	}

	if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET)
		return futex_wait(self, mm, key, uaddr, op, cmd, val, timeout,
		                  cmd == FUTEX_WAIT ? 0xffffffffu : val3);

	if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET)
		return futex_wake(mm, key, (int)val, cmd == FUTEX_WAKE ? 0xffffffffu : val3);

	if (cmd == FUTEX_WAKE_OP)
		return futex_wake_op(mm, key, val, mm2, key2, uaddr2, timeout, val3);

	if (cmd == FUTEX_REQUEUE || cmd == 4 /* FUTEX_CMP_REQUEUE */)
		return futex_requeue(op, uaddr, mm, key, uaddr2, mm2, key2, (int)val,
		                     (int)(uintptr_t)timeout, cmd == 4, val3);

	return -ENOSYS;
}

/* Called from sched.c task_exit to wake futex waiters on clear_child_tid. */
void futex_wake_addr(uint32_t *uaddr)
{
	if (!uaddr) return;
	process_t *self = task_current();
	void *mm = self ? self->vm : NULL;
	uint32_t *key = uaddr;
	if (self) (void)futex_key(self, 0, uaddr, &mm, &key);   /* best effort at exit */
	futex_wake(mm, key, 0x7fffffff, 0xffffffffu);
}

/* ── robust futexes (NPTL robust-mutex support) ──────────────────────────
 * A thread registers a singly-linked user-space list of the futexes it owns
 * via set_robust_list. On exit the kernel walks it and, for every futex word
 * still tagged with this tid, sets FUTEX_OWNER_DIED and wakes one waiter so a
 * surviving thread can recover the lock. The list is in the dying thread's own
 * memory, so every access goes through copy_{from,to}_user: a garbage or
 * malicious list must not fault the kernel — the walk is length-bounded and
 * tolerates faults. */
#define ROBUST_LIST_LIMIT 2048   /* bounds a cyclic/garbage list */

struct robust_list_head {
	void   *list;             /* first robust_list node, or &head->list if empty */
	long    futex_offset;     /* signed byte offset from a node to its futex word */
	void   *list_op_pending;  /* node mid lock/unlock; not yet on the list */
};

/* Set OWNER_DIED on a futex this dying thread still owns and wake one waiter so
 * a survivor can take over. uaddr is a user pointer derived from the list. */
static void robust_handle_futex(process_t *self, void *mm, void *node, long offset, uint32_t tid)
{
	/* bit 0 of a list entry marks a PI futex: its waiters are futex_exit_pi's */
	int pi = (int)((uintptr_t)node & 1);
	uint32_t *uaddr = (uint32_t *)(((uintptr_t)node & ~(uintptr_t)1) + (uintptr_t)offset);
	uint32_t cur, seen;
	if (copy_from_user(&cur, uaddr, sizeof(cur)) != 0) return;
	for (;; cur = seen) {
		if ((cur & FUTEX_TID_MASK) != tid) return;   /* not ours (or already handed off) */
		if (user_cas32(uaddr, cur, (cur & FUTEX_WAITERS) | FUTEX_OWNER_DIED, &seen) != 0) return;
		if (seen == cur) break;
	}
	if (pi) return;
	uint32_t *key = uaddr;
	(void)futex_key(self, 0, uaddr, &mm, &key);   /* the word was just read: it is there */
	futex_wake(mm, key, 1, 0xffffffffu);
}

/* Walk this thread's robust list on exit. Called from task_exit while p->vm is
 * still live and outside sched_lock (futex→sched lock order). */
void futex_exit_robust(process_t *p)
{
	if (!p->robust_list) return;
	void *mm = p->vm;
	uint32_t tid = (uint32_t)task_vpid(p) & FUTEX_TID_MASK;

	struct robust_list_head head;
	if (copy_from_user(&head, p->robust_list, sizeof(head)) != 0) return;

	/* list_op_pending names a futex whose lock/unlock the thread was mid-way
	 * through (so it may own it but it is not yet linked); handle it first. */
	if (head.list_op_pending)
		robust_handle_futex(p, mm, head.list_op_pending, head.futex_offset, tid);

	void *node = head.list;
	for (int i = 0; node && node != p->robust_list && i < ROBUST_LIST_LIMIT; i++) {
		if (node != head.list_op_pending)
			robust_handle_futex(p, mm, node, head.futex_offset, tid);
		void *next;
		if (copy_from_user(&next, (void *)((uintptr_t)node & ~(uintptr_t)1), sizeof(next)) != 0) return;
		node = next;
	}
}

static long sys_set_robust_list(void *head, size_t len)
{
	if (len != sizeof(struct robust_list_head)) return -EINVAL;
	task_current()->robust_list = head;
	return 0;
}

static long sys_get_robust_list(pid_t tid, void **head_ptr, size_t *len_ptr)
{
	process_t *t = tid ? proc_get_user(tid) : task_current();
	if (!t) return -ESRCH;
	/* the head is a user address of the target: an ASLR leak without this */
	if (tid && !ptrace_may_access(t)) { proc_put(t); return -1; }
	void  *head = t->robust_list;
	size_t len  = sizeof(struct robust_list_head);
	if (tid) proc_put(t);
	if (copy_to_user(head_ptr, &head, sizeof(head)) != 0) return -EFAULT;
	if (copy_to_user(len_ptr, &len, sizeof(len)) != 0)    return -EFAULT;
	return 0;
}

/* Monotonic time from the arch's clock source (ns resolution where it has
 * one; the 100 Hz tick is only 10 ms), else from the tick. */
static void mono_time(int64_t *sec, int64_t *nsec)
{
	uint64_t hns = arch_mono_ns();
	if (hns) {
		*sec  = (int64_t)(hns / 1000000000ULL);
		*nsec = (int64_t)(hns % 1000000000ULL);
		return;
	}
	*sec  = (int64_t)(kernel_ticks / TIMER_HZ);
	*nsec = (int64_t)((kernel_ticks % TIMER_HZ) * (1000000000 / TIMER_HZ));
}

/* Monotonic nanoseconds from the hardware counter — advances regardless of IRQ
 * state, unlike kernel_ticks (only cpu0's timer tick bumps it). A busy-wait in a
 * syscall runs with IRQs masked on aarch64, so a kernel_ticks deadline there can
 * never arrive if it lands on cpu0; mono_ns() lets such loops time out. */
uint64_t mono_ns(void)
{
	int64_t s, n;
	mono_time(&s, &n);
	return (uint64_t)s * 1000000000ULL + (uint64_t)n;
}
EXPORT(mono_ns);

#define CLOCK_REALTIME   0
#define CLOCK_MONOTONIC  1
#define CLOCK_BOOTTIME   7

/* realtime = mono_time + g_rt_off (set from the RTC at boot, or settimeofday/
 * clock_settime / NTP later). 0 offset until rtc_init → falls back to uptime. */
static int64_t g_rt_off_sec  = 0;
static int64_t g_rt_off_nsec = 0;
static int vdso_advertise = 1;         /* AT_SYSINFO_EHDR on/off (see execve) */

/* NTP leap seconds, as Linux: with STA_INS the last second of the UTC day
 * comes twice (TIME_OOP while it repeats, TIME_WAIT after); with STA_DEL it is
 * skipped. g_leap_at is the realtime second the step happens at, armed by
 * adjtimex and by every clock set. Checked by the realtime readers and once a
 * second by the timer service (ntp_leap_check). */
#define TIME_OK_   0
#define TIME_INS_  1
#define TIME_DEL_  2
#define TIME_OOP_  3
#define TIME_WAIT_ 4
static int     g_leap_state = TIME_OK_;
static int64_t g_leap_at;          /* 0: none due */
static spinlock_t g_leap_lock = SPINLOCK_INIT;

/* struct timezone, kept and reported by gettimeofday, as Linux (sys_tz) */
static struct { int minuteswest, dsttime; } g_sys_tz;

static void ntp_leap_check(void)
{
	if (!__atomic_load_n(&g_leap_at, __ATOMIC_ACQUIRE)) return;
	int64_t ms, mn; mono_time(&ms, &mn);
	int changed = 0;
	uint64_t f = spin_lock_irq(&g_leap_lock);
	int64_t now = ms + g_rt_off_sec + ((mn + g_rt_off_nsec) >= 1000000000LL ? 1 : (mn + g_rt_off_nsec) < 0 ? -1 : 0);
	if (g_leap_at && g_leap_state == TIME_INS_ && now >= g_leap_at) {
		g_rt_off_sec -= 1;           /* 23:59:59 again */
		g_leap_state = TIME_OOP_;    /* until the clock is back at the leap */
		changed = 1;
	} else if (g_leap_at && g_leap_state == TIME_OOP_ && now >= g_leap_at) {
		g_leap_state = TIME_WAIT_;
		g_leap_at = 0;
	} else if (g_leap_at && g_leap_state == TIME_DEL_ && now >= g_leap_at - 1) {
		g_rt_off_sec += 1;           /* 23:59:59 never comes */
		g_leap_state = TIME_WAIT_;
		g_leap_at = 0;
		changed = 1;
	}
	spin_unlock_irq(&g_leap_lock, f);
	if (changed) vdso_time_changed();
}

static void real_time(int64_t *sec, int64_t *nsec)
{
	ntp_leap_check();
	int64_t ms, mn; mono_time(&ms, &mn);
	int64_t s = ms + g_rt_off_sec, n = mn + g_rt_off_nsec;
	if (n >= 1000000000LL) { s++; n -= 1000000000LL; }
	if (n < 0)             { s--; n += 1000000000LL; }
	*sec = s; *nsec = n;
}

void clock_real_now(int64_t *sec, int64_t *nsec) { real_time(sec, nsec); }

/* BOOTTIME - MONOTONIC: the time spent asleep (kernel/suspend.c). MONOTONIC stands
 * still while the machine sleeps, as on Linux; BOOTTIME and REALTIME move on. */
static int64_t g_boot_off_sec  = 0;
static int64_t g_boot_off_nsec = 0;

void clock_boot_offset(int64_t *sec, int64_t *nsec) { *sec = g_boot_off_sec; *nsec = g_boot_off_nsec; }

/* The caller's time namespace offset for a clock, in ns: CLOCK_MONOTONIC and
 * its RAW and COARSE forms take the monotonic one, CLOCK_BOOTTIME the boottime
 * one (time_namespaces(7)); every other clock 0. clock_gettime adds it; an
 * absolute time given on such a clock is the namespace's, so the timers and
 * clock_nanosleep take it off before comparing with the host's clock (Linux's
 * timens_ktime_to_host): they waited the offset too long or not at all
 * (LTP timerfd04, clock_nanosleep03). */
int64_t timens_offset_ns(int clkid)
{
	time_namespace_t *ns = current_time_ns();
	if (!ns) return 0;
	if (clkid == CLOCK_MONOTONIC || clkid == 4 || clkid == 6)
		return (int64_t)ns->mono_sec * 1000000000LL + ns->mono_nsec;
	if (clkid == CLOCK_BOOTTIME)
		return (int64_t)ns->boot_sec * 1000000000LL + ns->boot_nsec;
	return 0;
}

/* CLOCK_BOOTTIME as the caller sees it: monotonic, plus the time spent in
 * suspend, plus its time namespace's offset; /proc/uptime and sysinfo's uptime
 * are this (they were the tick count, with neither) */
void clock_boottime_caller(int64_t *sec, int64_t *nsec)
{
	int64_t s, n;
	mono_time(&s, &n);
	int64_t t = s * 1000000000LL + n + g_boot_off_sec * 1000000000LL + g_boot_off_nsec + timens_offset_ns(CLOCK_BOOTTIME);
	*sec = t / 1000000000LL;
	*nsec = t % 1000000000LL;
}

/* CLOCK_BOOTTIME without a namespace's offset: what a task's start and the boot
 * epoch are measured on (Linux start_boottime, getboottime64). */
uint64_t clock_boottime_ns(void)
{
	int64_t s, n;
	mono_time(&s, &n);
	return (uint64_t)(s * 1000000000LL + n + g_boot_off_sec * 1000000000LL + g_boot_off_nsec);
}

/* After a sleep: the raw clock was re-anchored at mono_at_entry_ns (arch_clock_rebase),
 * so MONOTONIC continues from where it stopped; the offsets take the sleep. */
void clock_sleep_resume(uint64_t mono_at_entry_ns, uint64_t slept_ns)
{
	static sleep_clock_t sc;
	sc.rt_off_sec = g_rt_off_sec;
	sc.rt_off_nsec = g_rt_off_nsec;
	sc.boot_off_sec = g_boot_off_sec;
	sc.boot_off_nsec = g_boot_off_nsec;
	sleep_clock_resume(&sc, mono_at_entry_ns, slept_ns);
	g_rt_off_sec = sc.rt_off_sec;
	g_rt_off_nsec = sc.rt_off_nsec;
	g_boot_off_sec = sc.boot_off_sec;
	g_boot_off_nsec = sc.boot_off_nsec;
	vdso_time_changed();
}

/* read the hardware clock (CMOS / PL031) once at boot → real wall-clock epoch */
void rtc_init(void)
{
	int64_t e = arch_rtc_read();
	if (e > 1000000000LL) {           /* sane epoch (after 2001) */
		int64_t ms, mn; mono_time(&ms, &mn);
		g_rt_off_sec  = e - ms;
		g_rt_off_nsec = -mn;
	}
}

/* filesystem timestamps: real wall-clock once the RTC set it, else uptime. */
void ranix_walltime(int64_t *sec, int64_t *nsec) { real_time(sec, nsec); }
EXPORT(ranix_walltime);
void ranix_monotime(int64_t *sec, int64_t *nsec) { mono_time(sec, nsec); }
void ranix_times_at(uint64_t ns, int64_t *msec, int64_t *mnsec, int64_t *rsec, int64_t *rnsec)
{
	int64_t ms = (int64_t)(ns / 1000000000ULL), mn = (int64_t)(ns % 1000000000ULL);
	int64_t s = ms + g_rt_off_sec, n = mn + g_rt_off_nsec;
	if (n >= 1000000000LL) { s++; n -= 1000000000LL; }
	if (n < 0)             { s--; n += 1000000000LL; }
	*msec = ms; *mnsec = mn; *rsec = s; *rnsec = n;
}

#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_TAI                11

/* CPU time consumed by the current task: process_t.ticks counts timer ticks
 * the task was running on-CPU (sched.c). */
/* CPU ticks of one thread, or of its whole thread group: the live threads
 * plus what exited threads left on the leader (proc.c folds them there).
 * Caller holds sched_lock. */
static uint64_t cpu_ticks_locked(process_t *t, int whole_group, int user_only)
{
	/* one thread: its own counter. The process: its live threads, and the
	 * leader's record of the ended ones (dead_utime/dead_stime) */
	if (!whole_group) return user_only ? t->utime_ticks : t->ticks;
	uint64_t sum = 0;
	int tg = t->tgid;
	for (int i = task_next(0); i >= 0; i = task_next(i + 1)) {
		process_t *q = task_peek_locked(i);
		if (!q || q->magic != PROC_MAGIC || q->tgid != tg || q->state == PROC_DEAD) continue;
		sum += q->utime_ticks + (user_only ? 0 : q->stime_ticks);
		if (q->pid == q->tgid) sum += q->dead_utime_ticks + (user_only ? 0 : q->dead_stime_ticks);
	}
	return sum;
}

static uint64_t cpu_ticks_of(process_t *t, int whole_group, int user_only)
{
	if (!whole_group) return cpu_ticks_locked(t, 0, user_only);   /* one word: no lock */
	uint64_t f = spin_lock_irq(&sched_lock);
	uint64_t sum = cpu_ticks_locked(t, 1, user_only);
	spin_unlock_irq(&sched_lock, f);
	return sum;
}

/* The CPU-time clocks: CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID and
 * the ones clock_getcpuclockid/pthread_getcpuclockid make for another process
 * or thread, Linux's encoding: ~pid << 3 | per-thread (4) | kind (0 PROF,
 * 1 VIRT = user time, 2 SCHED). A thread clock names a thread of the caller's
 * own process, a process clock a process (its leader). 0 or -EINVAL. */
static int cpu_clock_ticks(int clkid, uint64_t *out)
{
	process_t *me = task_current();
	if (!me) return -EINVAL;
	if (clkid == CLOCK_PROCESS_CPUTIME_ID) { *out = cpu_ticks_of(me, 1, 0); return 0; }
	if (clkid == CLOCK_THREAD_CPUTIME_ID)  { *out = cpu_ticks_of(me, 0, 0); return 0; }
	if (clkid >= 0 || (clkid & 3) == 3) return -EINVAL;
	int thread = (clkid & 4) != 0, user_only = (clkid & 3) == 1;
	pid_t pid = (pid_t)~(clkid >> 3);
	if (pid == 0) { *out = cpu_ticks_of(me, !thread, user_only); return 0; }
	process_t *t = proc_get_user(pid);
	if (!t) return -EINVAL;
	int ok = thread ? t->tgid == me->tgid : (int)t->pid == t->tgid;
	if (ok) *out = cpu_ticks_of(t, !thread, user_only);
	proc_put(t);
	return ok ? 0 : -EINVAL;
}

static int cpu_time(int clkid, int64_t *sec, int64_t *nsec)
{
	uint64_t t = 0;
	int r = cpu_clock_ticks(clkid, &t);
	if (r) return r;
	*sec  = (int64_t)(t / TIMER_HZ);
	*nsec = (int64_t)((t % TIMER_HZ) * (1000000000ULL / TIMER_HZ));
	return 0;
}

static long sys_clock_gettime(int clkid, linux_timespec_t *tp)
{
	if (!tp) return -EFAULT;
	linux_timespec_t k;
	switch (clkid) {
	case CLOCK_REALTIME:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_TAI:
		real_time(&k.tv_sec, &k.tv_nsec);
		if (clkid == CLOCK_TAI) k.tv_sec += clock_tai_offset();
		break;
	case CLOCK_MONOTONIC:
	case CLOCK_BOOTTIME:
	case CLOCK_MONOTONIC_RAW:      /* raw: no NTP adjust; the namespace offset all the same */
	case CLOCK_MONOTONIC_COARSE: {
		mono_time(&k.tv_sec, &k.tv_nsec);
		int64_t off = timens_offset_ns(clkid);
		if (clkid == CLOCK_BOOTTIME) off += g_boot_off_sec * 1000000000LL + g_boot_off_nsec;
		k.tv_sec  += off / 1000000000LL;
		k.tv_nsec += off % 1000000000LL;
		while (k.tv_nsec >= 1000000000L) { k.tv_sec++; k.tv_nsec -= 1000000000L; }
		while (k.tv_nsec < 0)            { k.tv_sec--; k.tv_nsec += 1000000000L; }
		break;
	}
	default: {
		int r = cpu_time(clkid, &k.tv_sec, &k.tv_nsec);   /* the CPU-time clocks, else EINVAL */
		if (r) return r;
		break;
	}
	}
	return copy_to_user(tp, &k, sizeof(k)) ? -14 : 0;
}

static long sys_clock_getres(int clkid, linux_timespec_t *res)
{
	switch (clkid) {
	case CLOCK_REALTIME: case CLOCK_MONOTONIC: case CLOCK_BOOTTIME:
	case CLOCK_MONOTONIC_RAW: case CLOCK_TAI:
	case CLOCK_PROCESS_CPUTIME_ID: case CLOCK_THREAD_CPUTIME_ID:
	case CLOCK_REALTIME_COARSE: case CLOCK_MONOTONIC_COARSE:
		break;
	default: {
		uint64_t t;
		if (cpu_clock_ticks(clkid, &t)) return -EINVAL;   /* a CPU clock of a real thread */
		break;
	}
	}
	if (res) {
		linux_timespec_t r;
		/* The resolution of a clock is what its timers can do, as Linux reports
		 * it (hrtimer_resolution): 1 ns with a one-shot timer (hrtimer_on), else
		 * a tick, like a Linux kernel without high resolution timers. Reading
		 * the clock is nanosecond-fine either way. CPU-time clocks: 1 ns. */
		r.tv_sec = 0;
		r.tv_nsec = (clkid == CLOCK_PROCESS_CPUTIME_ID || clkid == CLOCK_THREAD_CPUTIME_ID || clkid < 0 || hrtimer_on)
		          ? 1 : 1000000000L / TIMER_HZ;
		return copy_to_user(res, &r, sizeof(r)) ? -14 : 0;
	}
	return 0;
}


static long sys_gettimeofday(linux_timeval_t *tv, void *tz)
{
	if (tz && copy_to_user(tz, &g_sys_tz, sizeof(g_sys_tz)) != 0) return -EFAULT;
	if (!tv) return 0;
	linux_timeval_t k;
	int64_t s, ns;
	real_time(&s, &ns);
	k.tv_sec  = s;
	k.tv_usec = ns / 1000;
	return copy_to_user(tv, &k, sizeof(k)) ? -14 : 0;
}

static void ntp_leap_arm(void);
static void ptimer_service_kick(void);   /* sys/syscall_timer.c: it also steps leap seconds */

/* the clock set to sec.nsec: the leap second due moves with it */
static void clock_set_real(int64_t sec, int64_t nsec)
{
	int64_t ms, mn; mono_time(&ms, &mn);
	uint64_t f = spin_lock_irq(&g_leap_lock);
	g_rt_off_sec  = sec - ms;
	g_rt_off_nsec = nsec - mn;
	spin_unlock_irq(&g_leap_lock, f);
	ntp_leap_arm();
	vdso_time_changed();
}

/* As Linux, the value is checked before the privilege: a bad time is EINVAL
 * for anyone (LTP settimeofday02 wanted EINVAL, Ranix said EPERM). */
static long sys_clock_settime(int clkid, const linux_timespec_t *tp)
{
	if (clkid != CLOCK_REALTIME) return -EINVAL;   /* the others cannot be set */
	linux_timespec_t k;
	if (!tp || copy_from_user(&k, tp, sizeof(k)) != 0) return -EFAULT;
	if (k.tv_sec < 0 || k.tv_nsec < 0 || k.tv_nsec >= 1000000000L) return -EINVAL;
	if (!capable_task(task_current(), CAP_SYS_TIME)) return -EPERM;
	clock_set_real(k.tv_sec, k.tv_nsec);
	return 0;
}


/* settimeofday(tv, tz), as Linux: either may be NULL. hwclock -s calls it with
 * only a timezone first, and Ranix said EFAULT ('settimeofday() failed: Bad
 * address'); now the timezone is kept. Values are checked before the privilege.
 * The first call since the start that has a timezone, when it has no time, also moves
 * the clock by it: the hardware clock was read as UTC, and who calls (systemd, hwclock)
 * knows that it keeps local time, as beside a Windows. Only that once (Linux
 * warp_clock); a first timezone of 0 says that there is nothing to move. */
static long sys_settimeofday(const linux_timeval_t *tv, const void *tz)
{
	linux_timeval_t k;
	typeof(g_sys_tz) z;
	if (tv && copy_from_user(&k, tv, sizeof(k)) != 0) return -EFAULT;
	if (tv && (k.tv_sec < 0 || k.tv_usec < 0 || k.tv_usec >= 1000000L)) return -EINVAL;
	if (tz && copy_from_user(&z, tz, sizeof(z)) != 0) return -EFAULT;
	if (tz && (z.minuteswest < -15 * 60 || z.minuteswest > 15 * 60)) return -EINVAL;
	if (!capable_task(task_current(), CAP_SYS_TIME)) return -EPERM;
	static int seen;
	if (tz) {
		g_sys_tz = z;
		if (!__atomic_exchange_n(&seen, 1, __ATOMIC_SEQ_CST) && !tv && z.minuteswest) {
			int64_t s, ns;
			clock_real_now(&s, &ns);
			s += (int64_t)z.minuteswest * 60;
			if (s >= 0) clock_set_real(s, ns);      /* no clock to speak of: 1970 */
		}
	}
	if (!tv) return 0;
	clock_set_real(k.tv_sec, (int64_t)k.tv_usec * 1000);
	/* the hardware clock stays as it is, as on Linux: hwclock --systohc writes it
	 * (RTC_SET_TIME on /dev/rtc0). A Windows beside us keeps local time there. */
	return 0;
}

/* struct timex in its 64-bit form (Linux __kernel_timex): clock_adjtime64 on a
 * 32-bit arch, and every timex call on a 64-bit one. adjtimex is the NTP
 * discipline interface: ntpd uses it to step (ADJ_SETOFFSET) and steer
 * (ADJ_FREQUENCY) the clock. */
typedef struct {
	int32_t modes; int32_t _p0;
	int64_t offset, freq, maxerror, esterror;
	int32_t status; int32_t _p1;
	int64_t constant, precision, tolerance;
	int64_t time_sec, time_usec;       /* struct timeval */
	int64_t tick, ppsfreq, jitter;
	int32_t shift; int32_t _p2;
	int64_t stabil, jitcnt, calcnt, errcnt, stbcnt;
	int32_t tai; int32_t _p3[11];
} k_timex_t;
_Static_assert(sizeof(k_timex_t) == 208, "__kernel_timex is 208 bytes");

/* The caller's own struct timex (adjtimex, clock_adjtime): its fields are
 * longs, so on a 32-bit arch it is 128 bytes (Linux old_timex32). Copying the
 * 64-bit form there wrote 80 bytes past the caller's struct. */
typedef struct {
	int32_t modes;
	long offset, freq, maxerror, esterror;
	int32_t status;
	long constant, precision, tolerance;
	long time_sec, time_usec;
	long tick, ppsfreq, jitter;
	int32_t shift;
	long stabil, jitcnt, calcnt, errcnt, stbcnt;
	int32_t tai; int32_t _p[11];
} long_timex_t;
_Static_assert(sizeof(long_timex_t) == (sizeof(long) == 8 ? 208 : 128), "struct timex in longs");

/* The NTP state adjtimex keeps and reports, as Linux's ntp.c: the fields a
 * caller sets read back (LTP clock_adjtime01: ADJ_TIMECONST did not), the
 * status bits, the clock state as the return value. The clock is stepped
 * (ADJ_SETOFFSET) and leap seconds happen; the PLL and adjtime's slew do not
 * steer the rate here, an offset given is kept and reported. */
#define ADJ_OFFSET_     0x0001
#define ADJ_FREQUENCY_  0x0002
#define ADJ_MAXERROR_   0x0004
#define ADJ_ESTERROR_   0x0008
#define ADJ_STATUS_     0x0010
#define ADJ_TIMECONST_  0x0020
#define ADJ_TAI_        0x0080
#define ADJ_SETOFFSET_  0x0100
#define ADJ_MICRO_      0x1000
#define ADJ_NANO_       0x2000
#define ADJ_TICK_       0x4000
#define ADJ_ADJTIME_    0x8000          /* with ADJ_OFFSET: adjtime(3)'s single shot */
#define STA_PLL_        0x0001
#define STA_INS_        0x0010
#define STA_DEL_        0x0020
#define STA_UNSYNC_     0x0040
#define STA_CLOCKERR_   0x1000
#define STA_NANO_       0x2000
#define STA_RONLY_      0xff00          /* PPS*, CLOCKERR, NANO, MODE, CLK: not settable */
#define MAXFREQ_SCALED_ (500LL << 16)   /* 500 ppm */
#define USER_HZ_        100

static struct {
	int64_t freq, maxerror, esterror, constant, offset, adjtime_us, tick;
	int32_t status, tai;
} g_ntp = { .maxerror = 16000000, .esterror = 16000000, .constant = 2, .tick = 1000000 / USER_HZ_,
            .status = STA_UNSYNC_ };

int32_t clock_tai_offset(void) { return g_ntp.tai; }   /* 0 until a time daemon sets it, as Linux */

/* the next leap second, for the state and status now: the end of the UTC day */
static void ntp_leap_arm(void)
{
	int64_t s, n;
	uint64_t f = spin_lock_irq(&g_leap_lock);
	int st = g_ntp.status;
	if (g_leap_state == TIME_OK_ || g_leap_state == TIME_INS_ || g_leap_state == TIME_DEL_)
		g_leap_state = (st & STA_INS_) ? TIME_INS_ : (st & STA_DEL_) ? TIME_DEL_ : TIME_OK_;
	else if (g_leap_state == TIME_WAIT_ && !(st & (STA_INS_ | STA_DEL_)))
		g_leap_state = TIME_OK_;
	spin_unlock_irq(&g_leap_lock, f);
	real_time(&s, &n);
	f = spin_lock_irq(&g_leap_lock);
	if (g_leap_state == TIME_INS_ || g_leap_state == TIME_DEL_) g_leap_at = s - s % 86400 + 86400;
	else if (g_leap_state != TIME_OOP_) g_leap_at = 0;
	spin_unlock_irq(&g_leap_lock, f);
}

/* Linux's timekeeping_validate_timex: 0 or -errno, before anything changes */
static long timex_validate(const k_timex_t *tx)
{
	int cap = capable_task(task_current(), CAP_SYS_TIME);
	if (tx->modes & ADJ_ADJTIME_) {
		if ((tx->modes & 0x8001) != 0x8001) return -EINVAL;   /* only with ADJ_OFFSET */
		if (!(tx->modes & ADJ_NANO_) && !cap) return -EPERM;  /* 0xa001 reads */
	} else {
		if (tx->modes && !cap) return -EPERM;
		if ((tx->modes & ADJ_TICK_) && (tx->tick < 900000 / USER_HZ_ || tx->tick > 1100000 / USER_HZ_))
			return -EINVAL;
	}
	if (tx->modes & ADJ_SETOFFSET_) {
		if (!cap) return -EPERM;
		if (tx->time_usec < 0 || tx->time_usec >= ((tx->modes & ADJ_NANO_) ? 1000000000LL : 1000000LL))
			return -EINVAL;
	}
	return 0;
}

/* The discipline itself, on a kernel copy: the clock state, or -errno. */
static long timex_apply(k_timex_t *tx)
{
	long r = timex_validate(tx);
	if (r) return r;
	int m = tx->modes;
	if (m & ADJ_SETOFFSET_) {          /* step the clock by .time */
		int64_t add_n = (m & ADJ_NANO_) ? tx->time_usec : tx->time_usec * 1000;
		int64_t cs, cn; real_time(&cs, &cn);
		int64_t ns = cs + tx->time_sec, nn = cn + add_n;
		if (nn >= 1000000000LL) { nn -= 1000000000LL; ns++; }
		clock_set_real(ns, nn);
	}
	int64_t old_adjtime = g_ntp.adjtime_us;
	if (m & ADJ_ADJTIME_) {
		if (!(m & ADJ_NANO_)) g_ntp.adjtime_us = tx->offset;   /* 0xa001 only reads */
	} else {
		if (m & ADJ_NANO_)  g_ntp.status |= STA_NANO_;
		if (m & ADJ_MICRO_) g_ntp.status &= ~STA_NANO_;
		if (m & ADJ_STATUS_) {
			g_ntp.status = (g_ntp.status & STA_RONLY_) | (tx->status & ~STA_RONLY_);
			ntp_leap_arm();
			if (__atomic_load_n(&g_leap_at, __ATOMIC_ACQUIRE)) ptimer_service_kick();
		}
		if (m & ADJ_FREQUENCY_)
			g_ntp.freq = tx->freq > MAXFREQ_SCALED_ ? MAXFREQ_SCALED_ : tx->freq < -MAXFREQ_SCALED_ ? -MAXFREQ_SCALED_ : tx->freq;
		if (m & ADJ_MAXERROR_)  g_ntp.maxerror = tx->maxerror;
		if (m & ADJ_ESTERROR_)  g_ntp.esterror = tx->esterror;
		if (m & ADJ_TIMECONST_) g_ntp.constant = tx->constant < 0 ? 0 : tx->constant > 10 ? 10 : tx->constant;
		if ((m & ADJ_TAI_) && tx->constant >= 0) g_ntp.tai = (int32_t)tx->constant;
		if ((m & ADJ_OFFSET_) && (g_ntp.status & STA_PLL_)) g_ntp.offset = tx->offset;
		if (m & ADJ_TICK_) g_ntp.tick = tx->tick;
	}
	/* what it is now */
	tx->offset = (m & ADJ_ADJTIME_) ? old_adjtime : g_ntp.offset;
	tx->freq = g_ntp.freq; tx->maxerror = g_ntp.maxerror; tx->esterror = g_ntp.esterror;
	tx->status = g_ntp.status; tx->constant = g_ntp.constant;
	tx->precision = 1; tx->tolerance = MAXFREQ_SCALED_;
	tx->tick = g_ntp.tick; tx->tai = g_ntp.tai;
	tx->ppsfreq = tx->jitter = tx->stabil = tx->jitcnt = tx->calcnt = tx->errcnt = tx->stbcnt = 0;
	tx->shift = 0;
	int64_t s, n; real_time(&s, &n);
	tx->time_sec = s;
	tx->time_usec = (g_ntp.status & STA_NANO_) ? n : n / 1000;
	if (g_ntp.status & (STA_UNSYNC_ | STA_CLOCKERR_)) return 5;   /* TIME_ERROR */
	return __atomic_load_n(&g_leap_state, __ATOMIC_ACQUIRE);
}

/* Only the realtime clock is steered; Linux says EOPNOTSUPP for one it cannot
 * adjust and EINVAL for no clock at all. */
static long timex_clock_ok(long clk)
{
	if (clk == 0) return 0;   /* CLOCK_REALTIME */
	return (clk >= 1 && clk <= 11) ? -EOPNOTSUPP : -EINVAL;
}

static __attribute__((unused)) long sys_clock_adjtime64(long clk, k_timex_t *utx)
{
	long r = timex_clock_ok(clk);
	if (r) return r;
	k_timex_t tx;
	if (!utx || copy_from_user(&tx, utx, sizeof(tx)) != 0) return -EFAULT;
	r = timex_apply(&tx);
	if (r < 0) return r;
	return copy_to_user(utx, &tx, sizeof(tx)) ? -EFAULT : r;
}

static long sys_clock_adjtime(long clk, long_timex_t *utx)
{
	long r = timex_clock_ok(clk);
	if (r) return r;
	long_timex_t u;
	if (!utx || copy_from_user(&u, utx, sizeof(u)) != 0) return -EFAULT;
	k_timex_t tx;
	memset(&tx, 0, sizeof(tx));
	tx.modes = u.modes; tx.offset = u.offset; tx.freq = u.freq;
	tx.maxerror = u.maxerror; tx.esterror = u.esterror; tx.status = u.status;
	tx.constant = u.constant; tx.time_sec = u.time_sec; tx.time_usec = u.time_usec;
	tx.tick = u.tick;
	r = timex_apply(&tx);
	if (r < 0) return r;
	u.offset = (long)tx.offset; u.freq = (long)tx.freq; u.maxerror = (long)tx.maxerror;
	u.esterror = (long)tx.esterror; u.status = tx.status; u.tick = (long)tx.tick; u.tai = tx.tai;
	u.constant = (long)tx.constant; u.precision = (long)tx.precision; u.tolerance = (long)tx.tolerance;
	u.time_sec = (long)tx.time_sec; u.time_usec = (long)tx.time_usec;
	u.ppsfreq = u.jitter = u.stabil = u.jitcnt = u.calcnt = u.errcnt = u.stbcnt = 0; u.shift = 0;
	return copy_to_user(utx, &u, sizeof(u)) ? -EFAULT : r;
}

static long sys_adjtimex(long_timex_t *utx)
{
	return sys_clock_adjtime(0, utx);
}

/* EINTR with the time still to sleep in *urem, so a retry loop resumes */
static long sleep_eintr(uint64_t left_ns, linux_timespec_t *urem)
{
	if (urem) {
		linux_timespec_t r;
		r.tv_sec  = (long)(left_ns / 1000000000ULL);
		r.tv_nsec = (long)(left_ns % 1000000000ULL);
		if (copy_to_user(urem, &r, sizeof(r)) != 0) return -EFAULT;
	}
	return -EINTR;
}

/* Never shorter than asked (POSIX), and with a one-shot timer not much longer:
 * the sleep is to an instant on CLOCK_MONOTONIC (task_sleep_until_ns), which
 * the CPU's timer is set for; without one it ends on the tick after it. */
static long sleep_for(const linux_timespec_t *kts, linux_timespec_t *urem)
{
	linux_timespec_t k = *kts;
	if (k.tv_sec < 0 || k.tv_nsec < 0 || k.tv_nsec >= 1000000000L) return -EINVAL;
	/* a huge span must saturate: a wrapped end returns at once */
	int huge = (uint64_t)k.tv_sec >= (uint64_t)-1 / 2 / 1000000000ULL;
	uint64_t want = huge ? (uint64_t)-1 / 2 : (uint64_t)k.tv_sec * 1000000000ULL + (uint64_t)k.tv_nsec;
	uint64_t end = wait_end_resume(mono_ns() + want);
	for (;;) {
		uint64_t now = mono_ns();
		if (now >= end) return 0;
		if (task_has_actionable_signal())   /* EINTR (delivered signal only) */
			return sleep_eintr(end - now, urem);
		task_sleep_until_ns(end);
	}
}

static long sys_nanosleep(linux_timespec_t *req, linux_timespec_t *rem)
{
	if (!req) return -EFAULT;
	linux_timespec_t k;
	if (copy_from_user(&k, req, sizeof(k)) != 0) return -EFAULT;
	return sleep_for(&k, rem);
}

typedef struct { int64_t tv_sec; int64_t tv_usec; } itimerval_tv_t;
typedef struct { itimerval_tv_t it_interval; itimerval_tv_t it_value; } itimerval_t;

static long sys_setitimer(int which, const itimerval_t *new_v, itimerval_t *old_v)
{
    process_t *p = task_current();
    uint64_t *value, *interval;
    switch (which) {
    case 0: value = NULL; interval = &p->itimer_interval; break;             /* REAL    → SIGALRM, a deadline */
    case 1: value = &p->vtimer_value; interval = &p->vtimer_interval; break; /* VIRTUAL → SIGVTALRM */
    case 2: value = &p->ptimer_value; interval = &p->ptimer_interval; break; /* PROF    → SIGPROF   */
    default: return -EINVAL;
    }
    uint64_t hz = TIMER_HZ;
    if (old_v) {
        itimerval_t oval;
        if (which == 0) {   /* ITIMER_REAL: what is left to its deadline, to the microsecond */
            uint64_t sf = spin_lock_irq(&sched_lock);
            uint64_t left = itimer_real_left_ns(p);
            spin_unlock_irq(&sched_lock, sf);
            oval.it_value.tv_sec  = (int64_t)(left / 1000000000ULL);
            oval.it_value.tv_usec = (int64_t)((left % 1000000000ULL + 999) / 1000);
            if (oval.it_value.tv_usec == 1000000) { oval.it_value.tv_sec++; oval.it_value.tv_usec = 0; }
        } else {
            oval.it_value.tv_sec  = (int64_t)(*value / hz);
            oval.it_value.tv_usec = (int64_t)((*value % hz) * (1000000 / hz));
        }
        oval.it_interval.tv_sec = (int64_t)(*interval / hz);
        oval.it_interval.tv_usec= (int64_t)((*interval % hz) * (1000000 / hz));
        if (copy_to_user(old_v, &oval, sizeof(oval)) != 0) return -EFAULT;
    }
    if (new_v) {
        itimerval_t nval;
        if (copy_from_user(&nval, new_v, sizeof(nval)) != 0) return -EFAULT;
        if (nval.it_value.tv_sec < 0 || nval.it_interval.tv_sec < 0 ||
            (uint64_t)nval.it_value.tv_usec >= 1000000 ||
            (uint64_t)nval.it_interval.tv_usec >= 1000000) return -EINVAL;
        /* rounded up to whole ticks, as Linux rounds to its resolution: a time
         * under one tick rounded down to 0, which disarms the timer (CPython's
         * test_signal re-arms 1 us from its SIGALRM handler and waited forever) */
        uint64_t nv = (uint64_t)nval.it_value.tv_sec * hz +
                      ((uint64_t)nval.it_value.tv_usec * hz + 999999) / 1000000;
        uint64_t ni = (uint64_t)nval.it_interval.tv_sec * hz +
                      ((uint64_t)nval.it_interval.tv_usec * hz + 999999) / 1000000;
        /* store both fields under sched_lock so a nested timer tick (aarch64) or
         * a cross-CPU sched_tick can't decrement against a half-updated pair. */
        uint64_t sf = spin_lock_irq(&sched_lock);
        if (which == 0) itimer_real_set(p, nv, ni);   /* ITIMER_REAL: a deadline */
        else { *value = nv; *interval = ni; }
        spin_unlock_irq(&sched_lock, sf);
    }
    return 0;
}

static long sys_getitimer(int which, itimerval_t *val)
{
    return sys_setitimer(which, NULL, val);
}

static long sys_times(void *buf)
{
	if (buf) {
		process_t *p = task_current();
		long tms[4];   /* struct tms: four clock_t (long, 32-bit on a 32-bit arch), in USER_HZ ticks, as AT_CLKTCK says */
		uint64_t c[7] = {0};
		if (p) proc_rusage_counts(p, 0, c, NULL);   /* the whole process, as Linux */
		tms[0] = (long)TICKS_USER(c[5]);
		tms[1] = (long)TICKS_USER(c[6]);
		tms[2] = (long)TICKS_USER(p ? p->cutime_ticks : 0);
		tms[3] = (long)TICKS_USER(p ? p->cstime_ticks : 0);
		if (copy_to_user(buf, tms, sizeof(tms)) != 0) return -EFAULT;
	}
	return (long)(mono_ns() / (1000000000 / USER_HZ));   /* by the clock: interrupts may have been lost */
}

static long sys_sysinfo(void *info)
{
	if (!info) return -EFAULT;
	/* struct sysinfo (kernel ABI): the ABI's longs, so 64 bytes on a 32-bit CPU */
	struct {
		long          uptime;
		unsigned long loads[3];
		unsigned long totalram, freeram, sharedram, bufferram, totalswap, freeswap;
		unsigned short procs, pad;
		unsigned long totalhigh, freehigh;
		unsigned int  mem_unit;
		char          _f[20 - 2 * sizeof(long) - sizeof(int)];
	} si = {0};
	uint64_t tram = buddy_total_pages() * PAGE_SIZE, fram = buddy_free_pages() * PAGE_SIZE;
	uint64_t tswap, fswap, swap_cached;
	swap_totals(&tswap, &fswap, &swap_cached);   /* free(1) reads these */
	/* sizes in units a long holds: bytes where they fit, else pages (Linux) */
	unsigned unit = (sizeof(long) < 8 && (tram | tswap) > 0xFFFFFFFFULL) ? PAGE_SIZE : 1;
	{   /* as /proc/uptime; a started second counts, as Linux's do_sysinfo rounds up */
		int64_t us, un;
		clock_boottime_caller(&us, &un);
		si.uptime = (long)(us + (un ? 1 : 0));
	}
	si.totalram  = (unsigned long)(tram / unit);
	si.freeram   = (unsigned long)(fram / unit);
	si.totalswap = (unsigned long)(tswap / unit);
	si.freeswap  = (unsigned long)(fswap / unit);
	si.procs     = (unsigned short)task_nr_threads();   /* Linux nr_threads */
	/* the load averages, in 1/65536ths (SI_LOAD_SHIFT); Ranix keeps 1/1024ths.
	 * They were left 0 (LTP sysinfo01: 0.00 against /proc/loadavg's 0.12) */
	for (int i = 0; i < 3; i++) si.loads[i] = (unsigned long)(load_avg[i] << 6);
	si.mem_unit  = unit;
	return copy_to_user(info, &si, sizeof(si)) ? -14 : 0;
}

/* ── execve ──────────────────────────────────────────────────────────────────
 * Replace the running process image: read and validate the ELF, build a fresh
 * address space (stack + loaded segments), apply suid/sgid and the
 * capability transition, lay out the SysV initial stack (argv/envp/auxv), then
 * switch to the new space — freeing the old one only after the switch succeeds.
 * Relies on syscall.c helpers (vma_add, rng_next) and the
 * USER_STACK_/USER_MMAP_ macros, all in scope via the textual include.
 * ───────────────────────────────────────────────────────────────────────── */
static long sys_execve(const char *path, char * const argv[], char * const envp[]);

/* What execve was asked to run: a path, or with src the file src has open, which the
 * path only names. src_fd: the name is /dev/fd/src_fd, or a name in that directory
 * (else -1). nofollow: a link at the path's end is refused (ELOOP). */
typedef struct {
	vfs_file_t *src;
	int         src_fd;
	int         nofollow;
} exec_what_t;
static long do_execve(char *kpath, char * const argv[], char * const envp[], exec_what_t what);

/* ── pidfd (glibc 2.36+) ─────────────────────────────────────────────────────
 * A file descriptor referring to a process: the inode has its pid in priv and
 * in ino the serial it was born with (ino.h), which no later owner of the pid
 * has. Every use asks pidfd_proc for the process. As on Linux it polls
 * readable once the process has exited. Python's asyncio waits for a child that
 * way and then calls a blocking waitpid: with no poll the fd was always
 * readable, so asyncio stopped reading the child's output to wait for it, and a
 * child with more than a pipe's worth to say never finished (LTP's kirk, hung
 * five hours on copy_file_range01). */
/* the pid is stored inline in priv (not heap), so clear it before teardown
 * frees the inode — otherwise fd_table_put would kfree a bogus pointer */
static int pidfd_close_vfs(vfs_file_t *f) { if (f->inode) f->inode->priv = NULL; return 0; }

/* One that names a process (not before pidfd_bind) */
static int is_pidfd(const vfs_file_t *f)
{
	return f && f->inode && f->inode->fops == &pidfd_fops && __atomic_load_n(&f->inode->priv, __ATOMIC_ACQUIRE);
}

/* The process the pidfd f names, held (proc_put): alive, or a zombie not reaped
 * yet. NULL once it is reaped, whoever has its pid now. */
static process_t *pidfd_proc(const vfs_file_t *f)
{
	process_t *t = is_pidfd(f) ? proc_get((pid_t)(uint64_t)f->inode->priv) : NULL;
	if (t && t->born != f->inode->ino) {
		proc_put(t);
		t = NULL;
	}
	return t;
}

/* Has every task of it exited? The pid is asked first: if it is still the same
 * process afterwards, that was the answer about it. */
static int pidfd_ended(const vfs_file_t *f)
{
	int ended = !is_pidfd(f) || proc_group_exited((pid_t)(uint64_t)f->inode->priv);
	process_t *t = pidfd_proc(f);
	if (!t) return 1;
	proc_put(t);
	return ended;
}

/* The process fd names, as pidfd_proc: 0, *t NULL when it is gone; -EBADF for no
 * fd and for one that is no pidfd (Linux's pidfd_get_pid) */
static int pidfd_get(int fd, process_t **t, int *nonblock)
{
	*t = NULL;
	vfs_file_t *f = fget(task_current()->fds, fd);
	int r = is_pidfd(f) ? 0 : -EBADF;
	if (!r) {
		*t = pidfd_proc(f);
		if (nonblock) *nonblock = (f->flags & O_NONBLOCK) != 0;
	}
	if (f) fput(f);
	return r;
}

/* POLLIN once every task of the process has exited, for ever: task_exit tells
 * proc_exit_src when the group's last task goes. */
static int pidfd_poll(vfs_file_t *f) { return pidfd_ended(f) ? POLLIN_SET : 0; }
static struct poll_src *pidfd_poll_src(vfs_file_t *f)
{
	return proc_exit_src(f->inode ? (pid_t)(uint64_t)f->inode->priv : 0);
}
static vfs_fops_t pidfd_fops = { .close = pidfd_close_vfs, .poll = pidfd_poll, .poll_src = pidfd_poll_src,
                                 .anon_name = "[pidfd]" };

/* The "Pid:" and "NSpid:" lines of a pidfd's /proc/<pid>/fdinfo, as Linux's
 * pidfd_show_fdinfo: the process's number in the reader's pid namespace (0
 * when it is not visible there), then one per namespace from there down to its
 * own; -1 once it is gone. systemd reads Pid: to learn whom a pidfd from
 * pidfd_spawn names, and treats a pidfd without it as no pidfd (ENOTTY), so no
 * service started. 0 for any other file. */
int pidfd_fdinfo(vfs_file_t *f, char *buf, size_t sz)
{
	if (!f || !f->inode || f->inode->fops != &pidfd_fops || sz < 64) return 0;
	process_t *t = pidfd_proc(f);
	size_t n = 0;
	#define PUT(s) do { for (const char *q_ = (s); *q_ && n + 1 < sz; q_++) buf[n++] = *q_; } while (0)
	#define NUM(v) do { char d_[24]; int k_ = 0; uint64_t x_ = (v); \
		do { d_[k_++] = (char)('0' + x_ % 10); x_ /= 10; } while (x_); \
		while (k_ && n + 1 < sz) buf[n++] = d_[--k_]; } while (0)
	if (!t) { PUT("Pid:\t-1\nNSpid:\t-1\n"); buf[n] = 0; return (int)n; }
	pid_namespace_t *mine = current_pid_ns();
	int from = -1;
	for (int i = 0; i < t->pid_levels; i++)
		if (t->pidnrs[i].ns == mine) { from = i; break; }
	if (t->pid_levels == 0) { PUT("Pid:\t"); NUM((uint64_t)t->pid); PUT("\nNSpid:\t"); NUM((uint64_t)t->pid); }
	else if (from < 0) PUT("Pid:\t0\nNSpid:\t0");
	else {
		PUT("Pid:\t"); NUM((uint64_t)t->pidnrs[from].nr);
		PUT("\nNSpid:");
		for (int i = from; i < t->pid_levels; i++) { PUT("\t"); NUM((uint64_t)t->pidnrs[i].nr); }
	}
	PUT("\n");
	#undef PUT
	#undef NUM
	proc_put(t);
	buf[n] = 0;
	return (int)n;
}

/* As Linux's pidfd_open: PIDFD_NONBLOCK is O_NONBLOCK (0x80 on mips, so not a
 * fixed 0x800), the fd is always close-on-exec and opened O_RDWR (LTP
 * pidfd_open01, 04). */
static long sys_pidfd_open(pid_t pid, unsigned int flags)
{
	if (flags & ~(unsigned int)O_NONBLOCK) return -EINVAL;   /* PIDFD_NONBLOCK */
	if (pid <= 0) return -EINVAL;           /* Linux: no "this process" or group form */
	process_t *t = proc_get_user(pid);
	if (!t) return -ESRCH;
	pid_t global = (pid_t)t->pid;   /* the fd can reach another pid namespace */
	uint64_t born = t->born;
	proc_put(t);
	return pidfd_open_since(global, born, flags);
}

/* A pidfd for the process with global pid `global`, which must have been
 * born by the serial `since`: one born later under the same pid is another
 * process, and that is ESRCH, as Linux's pidfd_prepare for a struct pid with
 * no task left. SO_PEERPIDFD and SCM_PIDFD use it with the last serial given
 * when the peer's credentials were taken. */
int pidfd_open_since(pid_t global, uint64_t since, unsigned int flags)
{
	process_t *t = global > 0 ? proc_get(global) : NULL;
	if (!t) return -ESRCH;
	uint64_t born = t->born;
	proc_put(t);
	if (born > since) return -ESRCH;
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return -ENOMEM;
	memset(in, 0, sizeof(*in));
	in->fops     = &pidfd_fops;
	in->priv     = (void *)(uint64_t)global;
	in->ino      = born;
	in->refcount = 1;
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) { kfree(in); return -ENOMEM; }
	memset(f, 0, sizeof(*f));
	f->flags    = O_RDWR | (flags & O_NONBLOCK);
	int fd = fd_alloc_own(f, in, 1);
	if (fd < 0) { kfree(f); kfree(in); }
	return fd;
}

/* CLONE_PIDFD: the fd is made before the child, so a full table fails the
 * clone instead of leaving a child nobody was told of (Linux copy_process).
 * Until pidfd_bind it names no process: signals give EBADF, poll says gone. */
int pidfd_reserve(vfs_file_t **held)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return -ENOMEM;
	memset(in, 0, sizeof(*in));
	in->fops     = &pidfd_fops;
	in->refcount = 1;
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) { kfree(in); return -ENOMEM; }
	memset(f, 0, sizeof(*f));
	f->flags = O_RDWR;
	f->refcount = 1;   /* the caller's, before another thread can close the number */
	int fd = fd_alloc_own(f, in, 1);
	if (fd < 0) { kfree(f); kfree(in); }
	else *held = f;
	return fd;
}

/* The new child t is in the task table and does not run yet; sched_lock held */
void pidfd_bind(vfs_file_t *f, const process_t *t)
{
	f->inode->ino = t->born;
	__atomic_store_n(&f->inode->priv, (void *)(uint64_t)t->pid, __ATOMIC_RELEASE);
}

void pidfd_unreserve(int fd, const vfs_file_t *f)
{
	vfs_file_t *was = fd_remove_same(task_current()->fds, fd, f);
	if (was) fput(was);
}

static long sys_pidfd_send_signal(int pidfd, int sig, void *info, unsigned int flags)
{
	if (flags) return -EINVAL;
	vfs_file_t *f = fget(task_current()->fds, pidfd);
	if (!f) return -EBADF;
	/* a pidfd, or a /proc/<pid> directory: Linux takes both */
	process_t *t = NULL;
	int is = is_pidfd(f);
	if (is) t = pidfd_proc(f);
	else is = procfs_dir_task(f->inode, &t);
	fput(f);
	if (!is) return -EBADF;
	long r = (t && task_pid_nr_ns(t, current_pid_ns())) ? pidfd_signal_task(t, sig, info) : -3;
	proc_put(t);
	return r;
}

/* As Linux's pidfd_getfd: a copy of the target's open file, if ptrace could
 * attach to it; always close-on-exec. An O_PATH file may be taken too, so the
 * raw lookup. */
static long sys_pidfd_getfd(int pidfd, int targetfd, unsigned int flags)
{
	if (flags) return -EINVAL;
	process_t *t = NULL;
	int r = pidfd_get(pidfd, &t, NULL);
	if (r) return r;
	if (!t || !task_pid_nr_ns(t, current_pid_ns())) { proc_put(t); return -ESRCH; }
	/* asked and taken under the target's cred_guard, as Linux's __pidfd_fget
	 * under exec_update_lock: the file is not one that a program with more
	 * rights opened after the question */
	if (mutex_lock_killable(&t->cred_guard)) { proc_put(t); return -EINTR; }
	int may = ptrace_may_access(t);
	fd_table_t *tfds = may ? task_get_fds(t) : NULL;
	vfs_file_t *f = tfds ? fget_raw(tfds, targetfd) : NULL;
	if (tfds) fd_table_put(tfds);
	mutex_unlock(&t->cred_guard);
	proc_put(t);
	if (!may) return -EPERM;
	if (!tfds) return -ESRCH;
	if (!f) return -EBADF;
	int fd = fd_alloc_from(task_current()->fds, f, 0, 1);   /* takes its own reference */
	fput(f);
	return fd;
}

/* ── real-time scheduling policy (SCHED_FIFO/RR) ─────────────────────────────
 * Policy + priority stored per process; cpu_rq_add runs real-time tasks ahead
 * of SCHED_NORMAL ones. */
struct ranix_sched_param { int sched_priority; };

static int policy_rt(int policy) { return policy == SCHED_FIFO || policy == SCHED_RR; }
static int policy_known(int policy)
{
	return policy == SCHED_NORMAL || policy_rt(policy) || policy == SCHED_BATCH || policy == SCHED_IDLE;
}

/* The privileges every policy change asks for, on each of its paths
 * (sched_setscheduler, and sched_setattr's normal and real-time ones), as
 * Linux __sched_setscheduler: dropping SCHED_RESET_ON_FORK, so an unprivileged
 * task cannot let its children escape a reset it was given, and leaving
 * SCHED_IDLE (can_nice). Both take CAP_SYS_NICE; the second RLIMIT_NICE too. */
static int sched_change_refused(process_t *p, int policy, int reset)
{
	if (capable_task(task_current(), CAP_SYS_NICE)) return 0;
	if (p->sched_reset_on_fork && !reset) return 1;
	return p->sched_policy == SCHED_IDLE && policy != SCHED_IDLE && !rlimit_nice_ok(p, p->nice);
}

/* As Linux's sched_setscheduler: BATCH and IDLE are normal policies (priority
 * 0, no privilege; Ranix runs them as NORMAL), SCHED_RESET_ON_FORK may be or'ed
 * in, a negative pid or no param is EINVAL; leaving IDLE or dropping the reset
 * flag takes CAP_SYS_NICE; leaving IDLE takes it or RLIMIT_NICE. A real-time
 * policy needs CAP_SYS_NICE or the task's RLIMIT_RTPRIO (rlimit_rt_ok, 0 by
 * default): a real-time spinner starves every normal task on its CPU. */
static long sys_sched_setscheduler(pid_t pid, int policy, const void *uparam)
{
	if (pid < 0 || !uparam) return -EINVAL;
	int reset = (policy & SCHED_RESET_ON_FORK) != 0;
	policy &= ~SCHED_RESET_ON_FORK;
	if (!policy_known(policy)) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	if (pid && !task_may_control(p, CAP_SYS_NICE)) { proc_put(p); return -1; } /* EPERM */
	long ret = 0;
	int prio = 0;
	if (uparam) {
		struct ranix_sched_param sp;
		if (copy_from_user(&sp, uparam, sizeof(sp)) != 0) ret = -14;
		else prio = sp.sched_priority;
	}
	if (ret == 0) {
		if (!policy_rt(policy)) { if (prio != 0) ret = -22; }
		else if (prio < 1 || prio > 99) ret = -22;
	}
	if (ret == 0 && policy_rt(policy) && !capable_task(task_current(), CAP_SYS_NICE) && !rlimit_rt_ok(p, policy, prio)) ret = -1;
	if (ret == 0 && sched_change_refused(p, policy, reset)) ret = -1;
	if (ret == 0) { p->sched_policy = policy; p->rt_priority = prio; p->sched_reset_on_fork = (uint8_t)reset; futex_pi_reprio(p); }
	if (pid) proc_put(p);
	return ret;
}

static long sys_sched_setparam(pid_t pid, const void *uparam)
{
	if (pid < 0 || !uparam) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	if (pid && !task_may_control(p, CAP_SYS_NICE)) { proc_put(p); return -1; } /* EPERM */
	long ret = 0;
	struct ranix_sched_param sp;
	if (!uparam) ret = -14;
	else if (copy_from_user(&sp, uparam, sizeof(sp)) != 0) ret = -14;
	else if (!policy_rt(p->sched_policy)) { if (sp.sched_priority != 0) ret = -22; }
	else if (sp.sched_priority < 1 || sp.sched_priority > 99) ret = -22;
	else if (sp.sched_priority > p->rt_priority && !capable_task(task_current(), CAP_SYS_NICE) && !rlimit_rt_ok(p, p->sched_policy, sp.sched_priority)) ret = -1;
	if (ret == 0) { p->rt_priority = sp.sched_priority; futex_pi_reprio(p); }
	if (pid) proc_put(p);
	return ret;
}

static long sys_sched_getscheduler(pid_t pid)
{
	if (pid < 0) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	long r = p ? (long)p->sched_policy | (p->sched_reset_on_fork ? SCHED_RESET_ON_FORK : 0) : -3;
	if (pid) proc_put(p);
	return r;
}

/* sched_attr, as far as Ranix keeps it: policy, nice, rt priority. Batch and idle
 * are accepted as normal; deadline scheduling is not offered. */
struct ranix_sched_attr {
	uint32_t size, policy;
	uint64_t flags;
	int32_t  nice;
	uint32_t priority;
	uint64_t runtime, deadline, period;
	uint32_t util_min, util_max;
};

static long sys_sched_getattr(pid_t pid, void *uattr, unsigned int usize, unsigned int flags)
{
	if (flags || !uattr || usize < 48 || usize > 4096) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	struct ranix_sched_attr a;
	memset(&a, 0, sizeof(a));
	a.size     = usize < sizeof(a) ? usize : (uint32_t)sizeof(a);
	a.policy   = (uint32_t)p->sched_policy;
	a.flags    = p->sched_reset_on_fork ? 1 : 0;   /* SCHED_FLAG_RESET_ON_FORK */
	a.nice     = p->nice;
	a.priority = (uint32_t)p->rt_priority;
	if (pid) proc_put(p);
	return copy_to_user(uattr, &a, a.size) ? -14 : 0;
}

static long sys_sched_setattr(pid_t pid, const void *uattr, unsigned int flags)
{
	if (flags || !uattr) return -EINVAL;
	struct ranix_sched_attr a;
	memset(&a, 0, sizeof(a));
	uint32_t sz;
	if (copy_from_user(&sz, uattr, 4)) return -EFAULT;
	if (!sz) sz = 48;
	if (sz < 48 || sz > 4096) return -E2BIG;   /* as Linux */
	if (copy_from_user(&a, uattr, sz < sizeof(a) ? sz : sizeof(a))) return -EFAULT;
	int policy = (int)a.policy;
	if (pid < 0) return -EINVAL;
	if (a.flags & ~1ULL) return -EINVAL;   /* only SCHED_FLAG_RESET_ON_FORK here */
	if (!policy_known(policy)) return -EINVAL;
	if (!policy_rt(policy)) {   /* NORMAL, BATCH, IDLE: a nice, no priority */
		if (a.priority) return -EINVAL;
		process_t *p = pid ? proc_get_user(pid) : task_current();
		if (!p) return -ESRCH;
		long r = 0;
		int nice = a.nice < -20 ? -20 : a.nice > 19 ? 19 : a.nice;
		if (pid && !task_may_control(p, CAP_SYS_NICE)) r = -1;
		else if (nice < p->nice && !capable_task(task_current(), CAP_SYS_NICE) && !rlimit_nice_ok(p, nice)) r = -1;
		else if (sched_change_refused(p, policy, (int)(a.flags & 1))) r = -1;
		else { p->sched_policy = policy; p->rt_priority = 0; p->nice = nice; p->sched_reset_on_fork = (uint8_t)(a.flags & 1); futex_pi_reprio(p); }
		if (pid) proc_put(p);
		return r;
	}
	struct ranix_sched_param sp = { (int)a.priority };
	/* sys_sched_setscheduler copies from user memory: hand it the value through a
	 * kernel-side path instead */
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	long r = 0;
	if (pid && !task_may_control(p, CAP_SYS_NICE)) r = -1;
	else if (sp.sched_priority < 1 || sp.sched_priority > 99) r = -22;
	else if (!capable_task(task_current(), CAP_SYS_NICE) && !rlimit_rt_ok(p, policy, sp.sched_priority)) r = -1;
	else if (sched_change_refused(p, policy, (int)(a.flags & 1))) r = -1;
	else { p->sched_policy = policy; p->rt_priority = sp.sched_priority; p->sched_reset_on_fork = (uint8_t)(a.flags & 1); futex_pi_reprio(p); }
	if (pid) proc_put(p);
	return r;
}

/* Are two processes' resources the same object? 0 yes, 1/2 an order, 3 not
 * comparable. File, memory, file table and signal handlers are known here. */
static long sys_kcmp(pid_t pid1, pid_t pid2, int type, unsigned long idx1, unsigned long idx2)
{
	process_t *a = proc_get_user(pid1), *b = proc_get_user(pid2);
	long r = 0;
	if (!a || !b) { r = -3; goto out; }
	/* Linux PTRACE_MODE_READ_REALCREDS on both: kcmp tells what a task holds */
	if (!ptrace_may_access(a) || !ptrace_may_access(b)) { r = -1; goto out; }
	const void *x, *y;
	switch (type) {
	case 0: {                                   /* KCMP_FILE */
		fd_table_t *ta = task_get_fds(a), *tb = task_get_fds(b);   /* gone once they exit */
		vfs_file_t *fa = ta ? fget_raw(ta, (int)idx1) : NULL, *fb = tb ? fget_raw(tb, (int)idx2) : NULL;
		if (ta) fd_table_put(ta);
		if (tb) fd_table_put(tb);
		x = fa; y = fb;
		if (fa) fput(fa);
		if (fb) fput(fb);
		if (!x || !y) { r = -9; goto out; }
		break;
	}
	case 1: x = a->vm; y = b->vm; break;        /* KCMP_VM */
	case 2: x = a->fds; y = b->fds; break;      /* KCMP_FILES */
	case 3: x = a->fs; y = b->fs; break;        /* KCMP_FS: root, cwd and umask (CLONE_FS) */
	case 4: x = a->sighand; y = b->sighand; break;   /* KCMP_SIGHAND */
	case 5: x = (const void *)(uintptr_t)a->io_id; y = (const void *)(uintptr_t)b->io_id; break;   /* KCMP_IO (CLONE_IO) */
	case 6: x = a->semundo; y = b->semundo; break;   /* KCMP_SYSVSEM: the SEM_UNDO list (CLONE_SYSVSEM) */
	default: r = -22; goto out;
	}
	r = x == y ? 0 : (uintptr_t)x < (uintptr_t)y ? 1 : 2;
out:
	proc_put(a);
	proc_put(b);
	return r;
}

/* The memory of a process being killed goes back as it exits; nothing to hurry. */
static long sys_process_mrelease(int pidfd, unsigned int flags)
{
	if (flags) return -EINVAL;
	process_t *t = NULL;
	int e = pidfd_get(pidfd, &t, NULL);
	if (e) return e;
	if (!t) return -ESRCH;
	long r = (t->sig_pending & SIG_BIT(SIGKILL)) || t->state == PROC_ZOMBIE || t->state == PROC_DEAD ? 0 : -22;
	proc_put(t);
	return r;
}

static long sys_sched_getparam(pid_t pid, void *uparam)
{
	if (pid < 0 || !uparam) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	struct ranix_sched_param sp = { p->rt_priority };
	if (pid) proc_put(p);
	if (copy_to_user(uparam, &sp, sizeof(sp)) != 0) return -EFAULT;
	return 0;
}

static long sys_sched_get_priority_max(int policy)
{
	if (policy_rt(policy)) return 99;
	if (policy_known(policy) || policy == SCHED_DEADLINE) return 0;
	return -EINVAL;
}

static long sys_sched_get_priority_min(int policy)
{
	if (policy_rt(policy)) return 1;
	if (policy_known(policy) || policy == SCHED_DEADLINE) return 0;
	return -EINVAL;
}

/* execveat(dirfd, path, argv, envp, flags): resolve the dirfd-relative (or
 * AT_EMPTY_PATH) path to an absolute one, then run the normal execve. */
/* Does f's path still lead to f's file? A memfd has none, a removed or
 * replaced file one that leads elsewhere or nowhere. */
static int exec_path_is_file(vfs_file_t *f)
{
	if (!f->path[0] || f->path[0] != '/' || !f->inode) return 0;
	vfs_stat_t ps, fs;
	if (vfs_stat(f->path, &ps) != 0 || vfs_inode_getattr(f->inode, &fs) != 0) return 0;
	return ps.ino == fs.ino && (!ps.sdev || !f->sdev || ps.sdev == f->sdev);
}

/* "/dev/fd/N", the name Linux gives an image run from descriptor N */
static void exec_fd_name(char *kp, int fd)
{
	char d[12];
	int n = 0;
	unsigned v = (unsigned)fd;
	do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	memcpy(kp, "/dev/fd/", 8);
	for (int i = 0; i < n; i++) kp[8 + i] = d[n - 1 - i];
	kp[8 + n] = '\0';
}

static long sys_execveat(int dirfd, const char *path, char * const argv[],
                         char * const envp[], int flags)
{
	char first = 0;
	/* Linux do_execveat_common: other flag bits are EINVAL */
	if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;
	if (path && get_user(first, path) != 0) return -EFAULT;
	char *kp = kmalloc(PATH_MAX);
	if (!kp) return -ENOMEM;
	if ((flags & AT_EMPTY_PATH) && !first) {
		vfs_file_t *f = fget_raw(task_current()->fds, dirfd);
		if (!f) { kfree(kp); return -EBADF; }
		/* the image is the file itself. Its name is its path while that leads to
		 * it; a memfd, a removed or replaced file is named /dev/fd/N, as Linux
		 * names it (fexecve, runc's memfd copy) */
		int named = exec_path_is_file(f);
		if (named) memcpy(kp, f->path, strlen(f->path) + 1);
		else exec_fd_name(kp, dirfd);
		long r = do_execve(kp, argv, envp, (exec_what_t){ .src = f, .src_fd = named ? -1 : dirfd });
		fput(f);
		return r;
	}
	if (!path) { kfree(kp); return -EFAULT; }
	int r = resolve_path(kp, dirfd, path);
	if (r) { kfree(kp); return r; }
	/* Linux do_open_execat: no LOOKUP_FOLLOW, so a final symlink is ELOOP */
	return do_execve(kp, argv, envp, (exec_what_t){ .src_fd = first == '/' || dirfd == AT_FDCWD ? -1 : dirfd,
	                                                .nofollow = (flags & AT_SYMLINK_NOFOLLOW) != 0 });
}

#define SHEBANG_MAX_DEPTH 4
#define SHEBANG_LINE_MAX  127

static long sys_execve(const char *path, char * const argv[], char * const envp[])
{
	char *kp = kmalloc(PATH_MAX);
	if (!kp) return -ENOMEM;
	int r = copy_path_from_user(kp, path);
	size_t n = r ? 0 : strlen(kp);
	/* "prog/": nothing, no directory, or one, which does not run */
	if (n > 1 && kp[n - 1] == '/' && !(r = resolve_path(kp, AT_FDCWD, path))) r = -EACCES;
	if (!r) r = n ? vfs_path_given(kp) : -ENOENT;
	if (r) { kfree(kp); return r; }
	return do_execve(kp, argv, envp, (exec_what_t){ .src_fd = -1 });
}

/* Granted under any stack limit, and more than the longest single string (Linux) */
#define ARG_STR_MIN   (128 * 1024)

/* One user string into the staging area at *koff. -EFAULT on a bad pointer,
 * -E2BIG if it overruns the budget. */
static long exec_stage_ustr(char *kstrs, int *koff, int budget, const char *u)
{
	int room = budget - *koff;
	if (room <= 0) return -E2BIG;
	long n = strncpy_from_user(kstrs + *koff, u, (size_t)room);
	if (n < 0) return -EFAULT;
	if (n >= room || n >= ARG_STR_MIN) return -E2BIG;
	*koff += (int)n + 1;
	return 0;
}

/* Count a user pointer array up to its NULL. An array running past max is left
 * for the budget checks to refuse. */
static long exec_count_uvec(char * const *uv, int max)
{
	int n = 0;
	while (uv && n < max) {
		char *s;
		if (get_user(s, &uv[n]) != 0) return -EFAULT;
		if (!s) break;
		n++;
	}
	return n;
}

/* ── execve, in steps ────────────────────────────────────────────────────────
 * do_execve runs these in order: make the path absolute, open the image and
 * follow #! lines, copy argv/envp into the kernel, load the ELF (and its ld.so),
 * work out the new image's ids, map the stack, then past the point of no return
 * switch to the new address space and build the initial stack there. */

/* Staged argv/envp: the strings live in a heap budget (ARG_STR_MAX); the
 * pointer arrays are heap-sized to the actual count. Over-budget strings or
 * counts return -E2BIG (Linux). The staged user stack (strings + pointer arrays
 * + auxv) is later published into the top pages of the new stack, as many as it
 * takes of the ARG_WIN_PAGES that the window has. */
#define ARG_STR_MAX   (6 * 1024 * 1024)           /* Linux: 3/4 of the usual stack, whatever its limit */
#define ARG_WIN_PAGES 2048                        /* 8 MB */
#define ARG_FEW_PAGES 32                          /* what most take: their list lies on the kernel stack */
#define ARG_WIN_BYTES ((size_t)ARG_WIN_PAGES * PAGE_SIZE)
#define ARG_BASE      (USER_STACK_TOP_ - ARG_WIN_BYTES)
/* the kbuf byte that will land at user address va */
#define KB(va) (kbuf + (((va) - ARG_BASE) & (ARG_WIN_BYTES - 1)))

typedef struct {
	char  *kstrs;       /* argv then envp strings, each NUL-terminated */
	char **kargv;
	char **kenvp;
	int    argc, envc;
	int    koff;        /* bytes used in kstrs */
	int    argv_bytes;  /* the argv part: the /proc/<pid>/cmdline layout */
	size_t str_size, argv_size, envp_size;   /* of the three allocations */
} exec_args_t;

/* What an exec keeps for itself on the way. Large lists (rm * in a full directory, a
 * linker's command line) take megabytes that nobody is charged for, so all of them at
 * once may have a sixteenth of the memory and no more. */
static uint64_t exec_large;
static void exec_free(void *b, size_t n)
{
	if (b && n > ARG_STR_MIN) __atomic_sub_fetch(&exec_large, n, __ATOMIC_RELAXED);
	kfree(b);
}
static void *exec_alloc(size_t n)
{
	if (n <= ARG_STR_MIN) return kmalloc(n);
	if (__atomic_add_fetch(&exec_large, n, __ATOMIC_RELAXED) > buddy_total_pages() * PAGE_SIZE / 16) {
		__atomic_sub_fetch(&exec_large, n, __ATOMIC_RELAXED);
		return NULL;
	}
	void *b = kmalloc(n);
	if (!b) __atomic_sub_fetch(&exec_large, n, __ATOMIC_RELAXED);
	return b;
}
#define PTRS(n) (((size_t)(n) + 1) * sizeof(uint64_t))     /* n pointers and a NULL */

static void exec_args_free(exec_args_t *a)
{
	exec_free(a->kstrs, a->str_size);
	exec_free(a->kargv, a->argv_size);
	exec_free(a->kenvp, a->envp_size);
}

/* Strings and pointers together may take a quarter of the stack's limit (Linux) */
static int exec_arg_max(const process_t *p)
{
	uint64_t lim = (p->rlim_set ? p->rlim_cur[RLIMIT_STACK] : RLIMIT_STACK_DEFAULT) / 4;
	return lim > ARG_STR_MAX ? ARG_STR_MAX : lim < ARG_STR_MIN ? ARG_STR_MIN : (int)lim;
}

/* What leads to the program that execve starts in the end */
typedef struct {
	char *pre[SHEBANG_MAX_DEPTH * 3 + 1];   /* the words before the caller's argv, kmalloc'd */
	int   n;
	int   argv0;             /* the caller's argv[0] follows them too */
	int   preserved;         /* AT_FLAGS_PRESERVE_ARGV0: binfmt_misc kept an argv[0] */
	int   creds;             /* the new ids are prog's to give */
	vfs_file_t *prog;        /* the file the program finds open (AT_EXECFD), or NULL */
} exec_lead_t;

static void exec_lead_free(exec_lead_t *l)
{
	while (l->n) kfree(l->pre[--l->n]);
	if (l->prog) fput(l->prog);
	l->prog = NULL;
}

/* interp, opt (if there is one) and name go before the argv so far, whose first
 * word goes: a script's interpreter gets the script's name in its place. keep: it
 * stays, after the name. */
static void exec_prepend(exec_lead_t *l, char *interp, char *opt, char *name, int keep)
{
	int add = opt ? 3 : 2, drop = l->n > 0 && !keep;
	if (!l->n) l->argv0 = keep;
	if (drop) kfree(l->pre[0]);
	memmove(l->pre + add, l->pre + drop, (size_t)(l->n - drop) * sizeof(*l->pre));
	l->pre[0] = interp;
	if (opt) l->pre[1] = opt;
	l->pre[add - 1] = name;
	l->n += add - drop;
}

/* The interpreter of the file f, called name, by a rule of binfmt_misc: 1 and *next
 * says what to run instead, with *interp its path (a word of l), 0 when there is none,
 * or -errno. head: f's first bytes. */
static long exec_misc(process_t *p, exec_lead_t *l, vfs_file_t *f, const char *name, const char *head,
                      exec_what_t what, exec_what_t *next, const char **interp)
{
	binfmt_misc_t m;
	if (!binfmt_misc_find(head, name, &m)) return 0;
	size_t in = strlen(m.interp) + 1, nl = strlen(name) + 1;
	long r = 0;
	if (what.src_fd >= 0 && fd_is_cloexec(p->fds, what.src_fd)) r = -ENOENT;   /* as for a script */
	/* one file is handed over open, not two */
	else if ((m.flags & BINFMT_MISC_OPEN) && l->prog) r = -ENOEXEC;
	char *path = r ? NULL : kmalloc(in), *file = r ? NULL : kmalloc(nl);
	if (!r && (!path || !file)) r = -ENOMEM;
	if (r) {
		kfree(path);
		kfree(file);
		if (m.file) fput(m.file);
		return r;
	}
	memcpy(path, m.interp, in);
	memcpy(file, name, nl);
	if (m.flags & BINFMT_MISC_OPEN) {
		__atomic_add_fetch(&f->refcount, 1, __ATOMIC_RELAXED);   /* nobody writes to it while it is open so */
		l->prog = f;
		l->creds = !!(m.flags & BINFMT_MISC_CREDS);
	}
	if (m.flags & BINFMT_MISC_ARGV0) l->preserved = 1;
	exec_prepend(l, path, NULL, file, !!(m.flags & BINFMT_MISC_ARGV0));
	*next = (exec_what_t){ .src = m.file, .src_fd = -1 };
	*interp = path;
	return 1;
}

/* Open the image, interpreters resolved: those of binfmt_misc's rules first, as on
 * Linux, then #!. Each level puts its words before the argv so far (*l). The
 * shebang line is truncated at 127 bytes; nested up to SHEBANG_MAX_DEPTH levels.
 * On success kpath is the path of the image to load and *img its file, held; on
 * failure *l is freed. */
static long exec_resolve_shebang(process_t *p, char *kpath, const char *name, exec_lead_t *l,
                                 exec_what_t what, vfs_file_t **img)
{
	vfs_file_t *held = NULL;   /* what.src, when a rule brought it */
	long r;
	for (int depth = 0; ; depth++) {
		vfs_file_t *f;
		r = vfs_open_exec(kpath, what.src, what.nofollow, &f);
		if (held) fput(held);
		held = NULL;
		if (r) goto fail;
		char hdr[SHEBANG_LINE_MAX + 1];
		long got = vfs_file_kread(f, hdr, sizeof(hdr) - 1);
		if (__atomic_load_n(&binfmt_misc_active, __ATOMIC_RELAXED) && got > 0) {
			memset(hdr + got, 0, sizeof(hdr) - (size_t)got);
			r = exec_misc(p, l, f, name, hdr, what, &what, &name);
			if (r) fput(f);
			if (r < 0) goto fail;
			if (r) {
				held = what.src;
				r = -ELOOP;
				if (depth + 1 >= SHEBANG_MAX_DEPTH) goto fail;
				memcpy(kpath, name, strlen(name) + 1);
				if ((r = vfs_path_given(kpath))) goto fail;
				continue;
			}
		}
		if (got < 2 || hdr[0] != '#' || hdr[1] != '!') { *img = f; return 0; }   /* not a script */
		fput(f);
		/* a script run from a descriptor: the interpreter finds it at /dev/fd/N,
		 * which a close-on-exec one does not outlive (Linux: ENOENT) */
		r = -ENOENT;
		if (what.src_fd >= 0 && fd_is_cloexec(p->fds, what.src_fd)) goto fail;
		what = (exec_what_t){ .src_fd = -1 };   /* from here on the interpreter is a path */
		r = -ELOOP;
		if (depth + 1 >= SHEBANG_MAX_DEPTH) goto fail;

		int hn = (int)got;
		hdr[hn] = '\0';
		for (int e = 0; e < hn; e++) if (hdr[e] == '\n') { hdr[e] = '\0'; break; }

		int s2 = 2; while (hdr[s2] == ' ' || hdr[s2] == '\t') s2++;
		int ie = s2; while (hdr[ie] && hdr[ie] != ' ' && hdr[ie] != '\t') ie++;
		r = -ENOEXEC;
		if (ie == s2) goto fail;   /* empty interpreter */

		int as = ie, ae;
		while (hdr[as] == ' ' || hdr[as] == '\t') as++;
		ae = as; while (hdr[ae]) ae++;
		int has_arg = (ae > as);
		hdr[ie] = '\0';   /* terminate interpreter (must come after scanning past it) */

		size_t in = (size_t)(ie - s2) + 1, on = (size_t)(ae - as) + 1, nl = strlen(name) + 1;
		char *interp = kmalloc(in), *opt = has_arg ? kmalloc(on) : NULL, *script = kmalloc(nl);
		if (!interp || !script || (has_arg && !opt)) {
			kfree(interp); kfree(opt); kfree(script);
			r = -ENOMEM;
			goto fail;
		}
		memcpy(interp, hdr + s2, in);
		if (opt) memcpy(opt, hdr + as, on);
		memcpy(script, name, nl);
		exec_prepend(l, interp, opt, script, 0);   /* its name becomes the next positional */

		memcpy(kpath, interp, in);
		name = interp;
		if ((r = vfs_path_given(kpath))) goto fail;
	}
fail:
	if (held) fput(held);
	exec_lead_free(l);
	return r;
}

/* One try at staging into cap bytes of strings: l's words then the caller's argv,
 * skipping its argv[0] when they replace it, then envp. -E2BIG when
 * they do not fit. On failure nothing is left allocated in *a; l stays the
 * caller's. */
static long exec_stage_try(exec_args_t *a, const exec_lead_t *l,
                           char * const argv[], char * const envp[], int cap, int most)
{
	memset(a, 0, sizeof(*a));
	a->str_size = (size_t)cap;
	a->kstrs = exec_alloc(a->str_size);
	if (!a->kstrs) return -ENOMEM;

	/* count args/env (bounded so an unterminated user array can't loop forever) */
	int max_ptrs = most / (int)sizeof(uint64_t) + 1;
	const int shebang_n = l->n;
	int user_skip = shebang_n && !l->argv0;
	long user_argc = exec_count_uvec(argv, max_ptrs);
	long ucount_env = exec_count_uvec(envp, max_ptrs);
	if (user_argc < 0 || ucount_env < 0) { exec_args_free(a); return -EFAULT; }
	int user_start = (user_skip && user_argc > 0) ? 1 : 0;
	int argc = shebang_n + ((int)user_argc - user_start);
	/* Linux >= 5.18 do_execveat_common: an empty argv gets "" as argv[0] so a
	 * program never starts with argc == 0 (CVE-2021-4034 class) */
	int empty_argv = (argc == 0);
	if (empty_argv) argc = 1;
	int envc = (int)ucount_env;

	if ((size_t)(argc + envc) * sizeof(uint64_t) >= (size_t)most) { exec_args_free(a); return -E2BIG; }
	int room = most - (argc + envc) * (int)sizeof(uint64_t);   /* what the pointers leave to the strings */
	a->argv_size = PTRS(argc);
	a->envp_size = PTRS(envc);
	a->kargv = exec_alloc(a->argv_size);
	a->kenvp = exec_alloc(a->envp_size);
	if (!a->kargv || !a->kenvp) { exec_args_free(a); return -ENOMEM; }
	if (cap > room) cap = room;

	char *kstrs = a->kstrs;
	int koff = 0;
	for (int i = 0; i < argc; i++) {
		/* pre[] is kernel; argv[] and the strings it points at are user,
		 * and a sibling thread may change them under this second read. */
		int at = koff;
		long sr = -7;
		if (empty_argv) {
			if (koff + 1 <= cap) { kstrs[koff++] = 0; sr = 0; }
		} else if (i < shebang_n) {
			int n = strlen(l->pre[i]);
			if (koff + n + 1 <= cap) {
				memcpy(kstrs + koff, l->pre[i], (size_t)n + 1);
				koff += n + 1;
				sr = 0;
			}
		} else {
			char *s = NULL;
			sr = get_user(s, &argv[user_start + (i - shebang_n)]) != 0 || !s ? -14
			   : exec_stage_ustr(kstrs, &koff, cap, s);
		}
		if (sr) { exec_args_free(a); return sr; }
		a->kargv[i] = kstrs + at;
	}
	/* kstrs[0..koff) now holds the argv strings, each NUL-terminated and
	 * contiguous — exactly the /proc/<pid>/cmdline layout. Capture before envp
	 * strings get appended below. */
	a->argv_bytes = koff;
	for (int e = 0; e < envc; e++) {
		int at = koff;
		char *s = NULL;
		long sr = get_user(s, &envp[e]) != 0 || !s ? -14
		        : exec_stage_ustr(kstrs, &koff, cap, s);
		if (sr) { exec_args_free(a); return sr; }
		a->kenvp[e] = kstrs + at;
	}
	a->argc = argc;
	a->envc = envc;
	a->koff = koff;
	return 0;
}

/* Stage argv/envp into kernel memory before the VM switch, pre[] consumed. The
 * strings take what they need, from a page up to exec_arg_max: one 128 KB block
 * per exec failed on a modem whose 57 MB were in pieces, and then no program
 * started at all (busybox: Out of memory). */
static long exec_stage_args(exec_args_t *a, exec_lead_t *l,
                            char * const argv[], char * const envp[])
{
	long r;
	int most = exec_arg_max(task_current());
	for (int cap = PAGE_SIZE; ; cap *= 2) {
		if (cap > most) cap = most;
		r = exec_stage_try(a, l, argv, envp, cap, most);
		if (r != -E2BIG || cap == most) break;
	}
	while (l->n) kfree(l->pre[--l->n]);
	return r;
}

/* The new image's effective ids. no_new_privs (and a still-traced task)
 * suppresses S_ISUID/S_ISGID elevation: the image runs with the caller's ids.
 * A nosuid mount suppresses it too. So does a file owner with no id in the
 * caller's user namespace (Linux bprm_fill_uid): a setuid-root binary run
 * inside a user namespace must not give root of the machine. And so does a
 * root and cwd shared (CLONE_FS) with a task outside the thread group. */
static void exec_new_creds(process_t *p, const vfs_stat_t *st, unsigned long mnt_flags,
                           uid_t *euid, gid_t *egid)
{
	*euid = p->euid;
	*egid = p->egid;
	int nnp = p->no_new_privs || p->tracer != 0 || (mnt_flags & MS_NOSUID);
	user_namespace_t *ns = p->user_ns ? p->user_ns : &init_user_ns;
	if (!kuid_has_mapping(ns, st->uid) || !kgid_has_mapping(ns, st->gid)) nnp = 1;
	if ((st->mode & (S_ISUID | S_ISGID)) && fs_shared_outside_group(p)) nnp = 1;
	if (!nnp && (st->mode & S_ISUID)) *euid = st->uid;
	if (!nnp && (st->mode & S_ISGID)) *egid = st->gid;
}

/* secure-exec env scrub: a privilege-raising exec must not inherit the
 * caller's loader-controlling variables, or a suid binary runs attacker code
 * via ld.so. Drop them from kenvp[] in place; returns the new count. */
static int exec_scrub_env(char **kenvp, int envc)
{
	static const char *const unsafe[] = {
		"LD_PRELOAD=", "LD_LIBRARY_PATH=", "LD_AUDIT=", "LD_ORIGIN_PATH=",
		"LD_PROFILE=", "LD_DEBUG=", "LD_DYNAMIC_WEAK=", "LD_SHOW_AUXV=",
		"GCONV_PATH=", "GETCONF_DIR=", "TMPDIR=", 0 };
	int w = 0;
	for (int e = 0; e < envc; e++) {
		int drop = 0;
		for (int u = 0; unsafe[u]; u++) {
			const char *pfx = unsafe[u]; const char *s = kenvp[e];
			int i = 0; while (pfx[i] && pfx[i] == s[i]) i++;
			if (!pfx[i]) { drop = 1; break; }
		}
		if (!drop) kenvp[w++] = kenvp[e];
	}
	kenvp[w] = 0;
	return w;
}

/* /proc/<pid>/exe names the file itself, symlinks followed (Linux d_path):
 * a program run as /proc/self/exe, as Chromium starts its helpers, must
 * still find its $ORIGIN libraries next to the real binary. */
static void exec_real_path(const vfs_file_t *ef, char exe_real[PROC_NAME_MAX])
{
	exe_real[0] = '\0';
	const char *rp = ef->lpath ? ef->lpath : ef->path;
	size_t rl = rp ? strlen(rp) : 0;
	if (rp && rp[0] == '/' && rl < PROC_NAME_MAX)
		memcpy(exe_real, rp, rl + 1);
}

/* Where the loaded image starts and what auxv says about it. */
typedef struct {
	uint64_t jump_entry;              /* where the kernel transfers control */
	uint64_t at_base;                 /* AT_BASE: dynamic linker load base */
	uint64_t interp_lo, interp_hi;
	uint64_t mmap_base;
	int has_execfd, execfd;           /* AT_EXECFD: the program's file is open there */
	int preserve_argv0;               /* AT_FLAGS_PRESERVE_ARGV0 */
	int guarded;                      /* its user may run that file but not read it: no core, no ptrace */
} exec_entry_t;

/* Dynamically linked: load the interpreter (ld.so) too and enter it instead of
 * the executable. It performs relocations in userspace, then jumps to the
 * executable's entry (passed via AT_ENTRY). The caller destroys new_vm on
 * failure. */
static long exec_load_interp(process_t *p, vm_space_t *new_vm, const elf_info_t *ei,
                             exec_entry_t *en)
{
	/* A relative PT_INTERP is relative to the working directory, as on
	 * Linux: VS Code's C/C++ server ships its own musl as "./libc.so" and
	 * is started from its directory. */
	PATHBUF(ipath);
	if (!ipath) return -ENOMEM;
	memcpy(ipath, ei->interp, strlen(ei->interp) + 1);
	long r = vfs_path_given(ipath);
	if (r) return r;
	/* why it cannot be opened is why the program does not run, as Linux's open_exec
	 * of it: ENOENT for a missing one (a glibc program on a system without glibc),
	 * EACCES for a 0644 one or Landlock without EXECUTE on it. An empty one has no
	 * header to read, EIO (Linux 5.15 measured). */
	vfs_file_t *f;
	r = vfs_open_exec(ipath, NULL, 0, &f);
	if (r) return r;
	vfs_stat_t ist = {0};
	elf_info_t ii = {0};
	r = vfs_inode_getattr(f->inode, &ist) != 0 || ist.size == 0 ? -EIO
	  : elf_load_file(new_vm, f, (size_t)ist.size, en->mmap_base, &ii);
	fput(f);
	if (r) return r == -ENOMEM || r == -EPERM || r == -EIO ? r : -ENOEXEC;

	en->jump_entry = ii.entry;
	en->at_base    = en->mmap_base;
	en->interp_lo  = ii.load_bias;
	en->interp_hi  = ii.load_end;
	/* keep subsequent mmap allocations above the interpreter image */
	en->mmap_base  = (ii.load_end + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	return 0;
}

/* the auxv's pairs at most, as many as /proc/PID/auxv's copy holds; the bytes
 * the initial stack keeps for them and the padding above */
#define AUXV_PAIRS_MAX  ((int)(sizeof(((process_t *)0)->saved_auxv) / (2 * sizeof(uint64_t))))
#define AUXV_STACK_ROOM 512
_Static_assert(AUXV_PAIRS_MAX * 2 * sizeof(uint64_t) + 16 <= AUXV_STACK_ROOM, "exec_stack_need keeps too little for the auxv");

/* What the assembled initial stack takes at most: strings, execfn, AT_RANDOM,
 * auxv with its padding and the argv/envp pointers. */
static size_t exec_stack_need(const exec_args_t *a)
{
	return (size_t)a->koff + PATH_MAX + 16 + AUXV_STACK_ROOM +
	       (size_t)(a->argc + a->envc + 3) * sizeof(uint64_t);
}

/* the pages need reaches, one more for the ASLR shift of the top (< 4 KB) */
static int exec_stack_pages(size_t need)
{
	int top = (int)((need + PAGE_SIZE - 1) / PAGE_SIZE) + 1;
	return top > ARG_WIN_PAGES ? ARG_WIN_PAGES : top;
}

#define EXEC_STACK_ROOM (128UL << 10)   /* what a new stack has below its arguments before it grows (Linux: 128 KB) */

/* Map the user stack; remember the phys of its top pages (argpg[0] the lowest) so the
 * argv/envp/auxv block can be written through their kernel direct-map address
 * instead of raw user VAs. The caller destroys new_vm on failure. Only the top
 * `top` pages, the ones the argument block can reach, come now: the rest of
 * the stack faults in as it is touched. */
static long exec_map_stack(process_t *p, vm_space_t *new_vm, uint64_t *argpg, int top)
{
	if (cgroup_charge_mem(new_vm, p->cgroup, (uint64_t)top * PAGE_SIZE) != 0)
		return -ENOMEM;
	const uint64_t low = USER_STACK_TOP_ - (uint64_t)top * PAGE_SIZE;
	for (int j = 0; j < top; j++) {
		void *pg = pmm_alloc_colour(PMM_KEY_VA(low + (uint64_t)j * PAGE_SIZE));
		if (!pg) return -ENOMEM;
		memset((void *)PHYS_TO_VIRT(pg), 0, PAGE_SIZE);
		vm_map(new_vm, low + (uint64_t)j * PAGE_SIZE, (uint64_t)pg, VM_USER | VM_READ | VM_WRITE);
		argpg[j] = (uint64_t)pg;
	}
	/* its region: those pages and room below them, within RLIMIT_STACK. It
	 * grows down from there, and the fault handler keeps a gap to whatever
	 * lies below (vm.c, growsdown_expand) */
	uint64_t used = (uint64_t)top * PAGE_SIZE, len = used + EXEC_STACK_ROOM;
	uint64_t lim = p->rlim_set ? p->rlim_cur[RLIMIT_STACK] : RLIMIT_STACK_DEFAULT;
	if (len > lim) len = lim > used ? lim & ~(uint64_t)(PAGE_SIZE - 1) : used;
	new_vm->stack_top = USER_STACK_TOP_;
	return vma_add_space(new_vm, USER_STACK_TOP_ - len, len, VMA_STACK_FLAGS, 0);
}

/* comm, /proc/<pid>/exe and /proc/<pid>/cmdline for the new image: comm from
 * execfn, what was asked to run (a script's own name), exe from the image */
static void exec_set_names(process_t *p, const char *execfn, const char *kpath, const char *exe_real,
                           const exec_args_t *a)
{
	const char *last_slash = execfn;
	for (int j = 0; execfn[j]; j++) if (execfn[j] == '/') last_slash = execfn + j + 1;

	p->execed = 1;
	proc_set_comm(p, last_slash);

	/* remember the full path for /proc/<pid>/exe */
	const char *exe_src = exe_real[0] ? exe_real : vfs_path_text(kpath);
	int el = 0;
	while (exe_src[el] && el < PROC_NAME_MAX - 1) { p->exe_path[el] = exe_src[el]; el++; }
	p->exe_path[el] = '\0';

	/* publish the real argv for /proc/<pid>/cmdline (ps full command, pgrep -f) */
	proc_set_cmdline(p, a->kstrs, (uint32_t)a->argv_bytes);
}

/* close O_CLOEXEC file descriptors before exec */
static void exec_close_cloexec(process_t *p)
{
	if (!p->fds) return;
	for (int i = 0; i < fd_table_cap(p->fds); i++) {
		if (!fd_is_cloexec(p->fds, i)) continue;
		if (fd_close(p->fds, i)) fd_set_cloexec(p->fds, i, 0);   /* stale bit, slot not open */
	}
}

/* reset signal state: SIG_IGN stays, user handlers reset to SIG_DFL. If the
 * disposition table is still shared with sibling threads, detach to a private
 * copy first so the reset doesn't reach them. The blocked mask and the pending
 * signals (queued ones too) carry over, as POSIX and Linux keep them: a
 * posix_spawn with setsigmask blocks a signal for the new program this way. */
static void exec_reset_signals(process_t *p)
{
	p->altstack = (stack_t){0};   /* the old image's stack is gone */
	memset(p->hwbp, 0, sizeof p->hwbp);   /* and its breakpoints, as Linux flush_ptrace_hw_breakpoint */
	if (p->sighand->refcount > 1) {
		sighand_t *priv = sighand_alloc(p->sighand);
		if (priv) {
			priv->autoreap_zombies = p->sighand->autoreap_zombies;   /* its children still to free */
			uint64_t f = spin_lock_irq(&sched_lock);   /* senders read it under this */
			sighand_t *old = p->sighand;
			p->sighand = priv;
			spin_unlock_irq(&sched_lock, f);
			sighand_put(old);
		}
	}
	for (int i = 0; i < NSIG; i++) {
		if (p->sighand->actions[i].sa_handler != (void (*)(int))1 /* SIG_IGN */)
			p->sighand->actions[i] = (sigaction_t){0};
	}
	ptimer_drop(p->tgid);   /* POSIX timers do not survive exec (Linux exit_itimers), nor do their signals */
	task_signal_timer_drop(p->tgid, -1, 0);
}

/* apply credentials: suid/sgid set to new euid/egid after exec */
static void exec_apply_creds(process_t *p, uid_t new_euid, gid_t new_egid)
{
	/* a setuid/setgid exec drops the ambient set, as on Linux; every exec
	 * clears keepcaps */
	if (new_euid != p->uid || new_egid != p->gid) p->cap_ambient = 0;
	p->securebits &= ~SECBIT_KEEP_CAPS;
	p->euid = new_euid; p->suid = new_euid;
	p->egid = new_egid; p->sgid = new_egid;
	p->fs_uid_set = p->fs_gid_set = 0;   /* fsuid/fsgid = the new euid/egid */

	/* The capabilities after execve, capabilities(7), of a file that carries none
	 * itself. For the root of this user namespace, by its real or effective uid,
	 * the file counts as giving all: permitted is what the bounding set lets
	 * through and what was inheritable, effective the same if the effective uid is
	 * root's. Anyone else, and a root under SECBIT_NOROOT, goes on with the ambient
	 * set alone, whatever was inheritable. */
	uint32_t root = cred_root_kuid(p);
	int by_uid = root != (uint32_t)-1 && !(p->securebits & SECBIT_NOROOT);
	uint64_t all = p->cap_inheritable | ~p->cap_bset_dropped;
	p->cap_permitted = (p->cap_ambient | (by_uid && (new_euid == root || p->uid == root) ? all : 0)) & CAP_FULL;
	p->cap_effective = by_uid && new_euid == root ? p->cap_permitted : p->cap_ambient & CAP_FULL;
}

/* The initial stack's words (argc, argv[], envp[], auxv) are the user ABI's
 * long: 8 bytes on a 64-bit CPU, 4 on a 32-bit one */
typedef unsigned long uword_t;
#define UW ((uint64_t)sizeof(uword_t))

/* push the auxv (two words per pair, stack grows down) and keep a copy for
 * /proc/<pid>/auxv; returns the new sp */
static uint64_t exec_push_auxv(process_t *p, uint8_t *kbuf, uint64_t sp, const elf_info_t *ei,
                               const exec_entry_t *en, uint64_t at_execfn_addr,
                               uint64_t at_random_addr, uint64_t at_platform_addr, int secure_exec)
{
	enum { AUX_FIRST = __COUNTER__ + 1 };   /* each PUSH_AUX below counts one on */
#define PUSH_AUX(k, v) do { \
	_Static_assert(__COUNTER__ - AUX_FIRST < AUXV_PAIRS_MAX, "more pairs than saved_auxv holds"); \
	sp -= 2 * UW; \
	((uword_t *)KB(sp))[0] = (uword_t)(k); \
	((uword_t *)KB(sp))[1] = (uword_t)(v); \
} while (0)

	uint64_t aux_hi = sp;
	PUSH_AUX(0,  0);
	/* AT_SYSINFO_EHDR advertisement gated off until the signal-delivery latency
	 * to syscall-free loops (exposed by c-itimer) is root-caused. The vDSO is
	 * built, mapped and kept fresh; flip this on once that's fixed. */
	if (vdso_advertise && p->vm->vdso) PUSH_AUX(33, p->vm->vdso);
	PUSH_AUX(51, arch_sigframe_max());   /* AT_MINSIGSTKSZ: sysconf(_SC_MINSIGSTKSZ) */
	if (at_platform_addr) PUSH_AUX(15, at_platform_addr);   /* AT_PLATFORM: ld.so's $PLATFORM */
	PUSH_AUX(31, at_execfn_addr);
	PUSH_AUX(25, at_random_addr);
	PUSH_AUX(23, secure_exec ? 1 : 0);   /* AT_SECURE */
	PUSH_AUX(28, 32);  /* AT_RSEQ_ALIGN: struct rseq's alignment */
	PUSH_AUX(27, 28);  /* AT_RSEQ_FEATURE_SIZE: the rseq fields the kernel fills */
	PUSH_AUX(26, ARCH_ELF_HWCAP2);   /* AT_HWCAP2 */
	PUSH_AUX(17, USER_HZ);   /* AT_CLKTCK: the unit of times() and /proc's CPU times */
	PUSH_AUX(16, ARCH_ELF_HWCAP);   /* AT_HWCAP */
	user_namespace_t *ns = current_user_ns();   /* the ids as getuid() and its kin tell them */
	PUSH_AUX(14, from_kgid(ns, p->egid));
	PUSH_AUX(13, from_kgid(ns, p->gid));
	PUSH_AUX(12, from_kuid(ns, p->euid));
	PUSH_AUX(11, from_kuid(ns, p->uid));
	PUSH_AUX(9,  ei->entry);
	PUSH_AUX(8,  en->preserve_argv0);   /* AT_FLAGS: AT_FLAGS_PRESERVE_ARGV0 is 1 */
	if (en->has_execfd) PUSH_AUX(2, en->execfd);   /* AT_EXECFD */
	PUSH_AUX(7,  en->at_base);
	PUSH_AUX(6,  PAGE_SIZE);
	PUSH_AUX(5,  ei->phnum);
	PUSH_AUX(4,  ei->phentsize);
	PUSH_AUX(3,  ei->phdr_va);
#undef PUSH_AUX
	uint64_t an = aux_hi - sp;
	memcpy(p->saved_auxv, KB(sp), (size_t)an);
	p->saved_auxv_len = (uint32_t)an;
	return sp;
}

/* Stage the SysV initial stack (argv/envp/auxv) in a kernel buffer, then copy
 * it into the new stack's top pages via their kernel direct-map address rather
 * than storing through raw user VAs. User-VA stores into the freshly-switched
 * address space, with IRQs enabled in the syscall, are the execve corruption:
 * a nested trap re-enters mid-build with the half-initialised new vm active. The
 * staged copy is address-space- and IRQ-independent. The destination pages are
 * the already-mapped top stack pages (argpg[], captured above). */
/* Build the SysV ABI initial stack (strings, AT_RANDOM, execfn, auxv, envp[],
 * argv[], argc) in kbuf, laid out for user addresses below USER_STACK_TOP_.
 * Frees the staged strings. Returns the initial sp. */
static uint64_t exec_fill_stack(process_t *p, uint8_t *kbuf, uint64_t *uargv, uint64_t *uenvp,
                                exec_args_t *a, const char *execfn, const elf_info_t *ei,
                                const exec_entry_t *en, int no_aslr, int secure_exec)
{
	int argc = a->argc, envc = a->envc;
	memset(uargv, 0, (size_t)(argc + 1) * sizeof(uint64_t));
	memset(uenvp, 0, (size_t)(envc + 1) * sizeof(uint64_t));

	/* ASLR: randomize stack top within last stack page (up to 4080 bytes) */
	uint64_t sp = USER_STACK_TOP_ - (no_aslr ? 0 : ((rng_next() & 0xffULL) << 4));
	p->env_start = p->env_end = sp;   /* the strings run down from here, env[0] lowest */
	for (int j = envc - 1; j >= 0; j--) {
		int n = 0; while (a->kenvp[j][n]) n++;
		sp -= (uint64_t)(n + 1);
		memcpy(KB(sp), a->kenvp[j], (size_t)(n + 1));
		uenvp[j] = sp;
	}
	p->env_start = sp;
	for (int j = argc - 1; j >= 0; j--) {
		int n = 0; while (a->kargv[j][n]) n++;
		sp -= (uint64_t)(n + 1);
		memcpy(KB(sp), a->kargv[j], (size_t)(n + 1));
		uargv[j] = sp;
	}
	exec_args_free(a);
	sp &= ~15ULL;

	/* 16 random bytes for AT_RANDOM (libc stack canary / pointer guard): must be
	 * cryptographic, so draw from the CSPRNG rather than the ASLR PRNG. */
	sp -= 16;
	{
		csprng_bytes((void *)KB(sp), 16);
	}
	uint64_t at_random_addr = sp;

	/* execfn string */
	{
		int plen = 0; while (execfn[plen]) plen++;
		sp -= (uint64_t)(plen + 1);
		memcpy(KB(sp), execfn, (size_t)(plen + 1));
	}
	uint64_t at_execfn_addr = sp;

	uint64_t at_platform_addr = 0;
	if (sizeof(ARCH_ELF_PLATFORM) > 1) {
		sp -= sizeof(ARCH_ELF_PLATFORM);
		memcpy(KB(sp), ARCH_ELF_PLATFORM, sizeof(ARCH_ELF_PLATFORM));
		at_platform_addr = sp;
	}

	sp &= ~15ULL;

	uint64_t aux_top = sp;
	sp = exec_push_auxv(p, kbuf, sp, ei, en, at_execfn_addr, at_random_addr, at_platform_addr, secure_exec);
	/* the final sp 16-byte aligned: the auxv moves down by the slack, so the
	 * padding sits above it — never between envp[] and auxv, where musl would
	 * read it as AT_NULL */
	uint64_t vec = (uint64_t)(argc + envc + 3) * UW;
	uint64_t slack = (sp - vec) & 15;
	if (slack) {
		memmove(KB(sp - slack), KB(sp), (size_t)(aux_top - sp));
		sp -= slack;
	}

	/* envp[] */
	sp -= UW; *(uword_t *)KB(sp) = 0;
	for (int j = envc - 1; j >= 0; j--) { sp -= UW; *(uword_t *)KB(sp) = (uword_t)uenvp[j]; }
	/* argv[] */
	sp -= UW; *(uword_t *)KB(sp) = 0;
	for (int j = argc - 1; j >= 0; j--) { sp -= UW; *(uword_t *)KB(sp) = (uword_t)uargv[j]; }
	/* argc */
	sp -= UW; *(uword_t *)KB(sp) = (uword_t)argc;
	return sp;
}

/* Enter the new image: the syscall frame gets the entry point and stack, and
 * the TLS registers start clear. */
static void exec_start_context(process_t *p, uint64_t jump_entry, uint64_t sp)
{
	/* p->ctx is whatever frame the last sleep or preemption saved; loading a
	 * file can do either, and the entry point must land in the syscall's frame */
	p->ctx = p->uctx;
	arch_context_init_user(p->ctx, jump_entry, sp);
	arch_fpu_init(p);   /* the new image starts from the reset state, in the registers too */
	if (p == task_current()) arch_fpu_load(p);

	/* reset TLS */
	p->tls_base = 0;
	arch_reset_tls(p);
}

/* The point of no return: switch to the new address space, whose regions
 * (image, loader, stack, vDSO) are all in it already. The old one's VMAs are
 * freed by vm_destroy when its last reference drops. */
static void exec_switch_vm(process_t *p, vm_space_t *new_vm, const elf_info_t *ei,
                           const exec_entry_t *en, int secure_exec)
{
	vm_space_t *old_vm = p->vm;
	p->kthread = 0;   /* a program now (init, a kernel-started helper) */
	if (old_vm && (uint64_t)old_vm->rss_hiwater / 1024 > p->maxrss_kb)   /* ru_maxrss outlives exec */
		p->maxrss_kb = (uint64_t)old_vm->rss_hiwater / 1024;
	futex_exec(p);   /* locks it holds in the memory it leaves */
	rseq_exec(p);    /* and its rseq area */
	keys_exec(p);    /* the thread and process keyrings stay behind; the session one goes on */
	/* Linux begin_new_exec + commit_creds: an image that changed the ids, or
	 * runs with euid != ruid (or egid != rgid), gets suid_dumpable. Set on the
	 * new space before the task runs in it. */
	int d = (secure_exec || en->guarded || p->euid != p->uid || p->egid != p->gid) ? suid_dumpable : 1;
	new_vm->dumpable_x = (uint8_t)(d ^ 1);
	new_vm->brk       = ei->load_end;
	new_vm->start_brk = ei->load_end;
	new_vm->mmap_next = en->mmap_base;
	/* under sched_lock, as proc_get_vm reads p->vm */
	uint64_t f = spin_lock_irq(&sched_lock);
	p->vm = new_vm;
	vm_space_add(new_vm);
	spin_unlock_irq(&sched_lock, f);
	/* a setuid or setgid image keeps no parent-death signal, and its children
	 * see a new exec generation: their clone-chosen exit signal turns back
	 * into SIGCHLD (Linux begin_new_exec, do_notify_parent) */
	if (secure_exec) p->pdeathsig = 0;
	p->self_exec_id++;
	ptrace_exec_done(p);
	vfork_release(p);
	vm_space_load(new_vm);
	if (old_vm) {
		filecopy_sync(old_vm, 0, (uint64_t)-1);   /* written before anyone waits on the exec: see exit */
		vm_destroy(old_vm);
	}

}

/* The staged stack into the new stack's pages, through the direct map. They
 * are mapped for the user already: where the D-cache can hold the two views
 * apart (MIPS), each page's kernel view is written back to memory. */
static void exec_copy_stack(const uint64_t *argpg, int top, const uint8_t *kbuf, uint64_t sp)
{
	const uint64_t low = USER_STACK_TOP_ - (uint64_t)top * PAGE_SIZE;
	for (int i = (int)((sp - low) / PAGE_SIZE); i < top; i++) {
		memcpy((void *)PHYS_TO_VIRT(argpg[i]), kbuf + (uint64_t)i * PAGE_SIZE, PAGE_SIZE);
		arch_clean_dcache((uintptr_t)PHYS_TO_VIRT(argpg[i]), PAGE_SIZE);
	}
}

/* The list of those pages: few, the caller's own, or as many as it takes */
static uint64_t *exec_page_list(uint64_t few[ARG_FEW_PAGES], int top)
{
	return top <= ARG_FEW_PAGES ? few : kmalloc((size_t)top * sizeof(uint64_t));
}
static void exec_page_list_free(uint64_t few[ARG_FEW_PAGES], uint64_t *list)
{
	if (list != few) kfree(list);
}

/* The stack image: only the top pages of the arg window the stack reaches,
 * zeroed, not all of it in one block (a fragmented 57 MB modem had none).
 * *kwin is where the window would start, so KB() and exec_copy_stack address
 * the pages it holds. NULL with no memory. */
static uint8_t *exec_stack_buf(int top, uint8_t **kwin)
{
	size_t len = (size_t)top * PAGE_SIZE;
	uint8_t *b = exec_alloc(len);
	if (!b) return NULL;
	memset(b, 0, len);
	*kwin = b - (ARG_WIN_BYTES - len);
	return b;
}

/* Linux de_thread: the new image runs alone. Every other thread of the group
 * is killed and gone (its syscall over, its references dropped) before the
 * image gets its ids; one left behind would share the thread group, and with it
 * ptrace_may_access to the new image. A sibling's exec or exit_group that came
 * first wins, and this exec ends in its SIGKILL. */
static long exec_end_threads(process_t *p)
{
	int live;
	while ((live = task_exec_kill_others(p)) > 0) yield();
	return live < 0 ? -EAGAIN : 0;
}

static long exec_image(process_t *p, char *kpath, const char *execfn, char * const argv[],
                       char * const envp[], exec_what_t what);

/* kpath is the image's path, or the name of what.src: a kmalloc'd PATH_MAX kernel
 * buffer, consumed. argv and envp are user. execfn is what was asked to run, for comm and
 * AT_EXECFN: a script, where exec_image's kpath becomes its interpreter
 * (Linux's bprm->filename beside bprm->interp). The task's cred_guard is held from deciding
 * the new ids until they and the address space are in place, as Linux holds
 * cred_guard_mutex: a ptrace attach waits for it, so a tracer either came
 * first (and the exec raises no ids) or attaches to the new image with its
 * new ids. */
static long do_execve(char *kpath, char * const argv[], char * const envp[], exec_what_t what)
{
	process_t *p = task_current();
	fs_settle(p->fs);   /* for a task put into a new root by name only */
	/* what was asked for as it was written, from a directory's descriptor on as Linux
	 * names it: /dev/fd/N/name */
	const char *names = vfs_path_names(kpath);
	char at[24] = "";
	if (what.src_fd >= 0 && !what.src) {
		exec_fd_name(at, what.src_fd);
		strcat(at, "/");
	}
	size_t al = strlen(at), nl = strlen(names) + 1;
	char *execfn = kmalloc(al + nl);
	if (!execfn) { kfree(kpath); return -ENOMEM; }
	memcpy(execfn, at, al);
	memcpy(execfn + al, names, nl);
	if (mutex_lock_killable(&p->cred_guard)) { kfree(execfn); kfree(kpath); return -EINTR; }
	/* a set*uid left its user past RLIMIT_NPROC: EAGAIN while it still is */
	long r = -EAGAIN;
	if (cred_nproc_exec_refused(p)) kfree(kpath);
	else r = exec_image(p, kpath, execfn, argv, envp, what);
	mutex_unlock(&p->cred_guard);
	kfree(execfn);
	return r;
}

static long exec_image(process_t *p, char *kpath, const char *execfn, char * const argv[],
                       char * const envp[], exec_what_t what)
{
	exec_lead_t lead = { .n = 0 };
	vfs_file_t *img;   /* the program: every byte and every id comes from this file */
	long r = exec_resolve_shebang(p, kpath, execfn, &lead, what, &img);
	if (r) { kfree(kpath); return r; }

	exec_args_t a;
	r = exec_stage_args(&a, &lead, argv, envp);
	if (r) { fput(img); kfree(kpath); exec_lead_free(&lead); return r; }

	/* free the heap staging that is no longer needed once a pre-switch step fails
	 * (the args survive until the user stack is built; kpath until the exe path
	 * is recorded). */
#define EXEC_STAGE_FREE() do { kfree(kpath); exec_args_free(&a); exec_lead_free(&lead); } while (0)

	char exe_real[PROC_NAME_MAX];
	exec_real_path(img, exe_real);
	const unsigned long mnt_flags = vfs_exec_flags(lead.creds ? lead.prog : img);

	/* build new address space; an empty file is no program (ENOEXEC) */
	vfs_stat_t st = {0};
	elf_info_t ei = {0};
	vm_space_t *new_vm = vm_create();
	int load_rc = !new_vm ? -ENOMEM
	            : vfs_inode_getattr(img->inode, &st) != 0 ? -ENOENT
	            : !st.size ? -ENOEXEC : elf_load_file(new_vm, img, (size_t)st.size, 0, &ei);
	/* the ids once its bytes are in: a write takes the setuid bits away before it
	 * changes any, so what was read is what had them */
	if (!load_rc && vfs_inode_getattr(img->inode, &st) != 0) load_rc = -ENOENT;
	if (!load_rc && lead.creds && vfs_inode_getattr(lead.prog->inode, &st) != 0) load_rc = -ENOENT;
	if (new_vm) new_vm->exe_file = img;   /* /proc/PID/exe leads to it as long as the space lives */
	else fput(img);
	if (load_rc != 0) {
		if (new_vm) vm_destroy(new_vm);
		EXEC_STAGE_FREE();
		return load_rc == -ENOMEM || load_rc == -EPERM || load_rc == -ENOENT ? load_rc : -ENOEXEC;
	}

	/* AT_SECURE/env-scrub kick in only on an id change */
	uid_t new_euid;
	gid_t new_egid;
	exec_new_creds(p, &st, mnt_flags, &new_euid, &new_egid);
	int secure_exec = (new_euid != p->euid) || (new_egid != p->egid);
	if (secure_exec) a.envc = exec_scrub_env(a.kenvp, a.envc);

	/* entry point and aux values; overridden for dynamic executables */
	exec_entry_t en = { .jump_entry = ei.entry, .preserve_argv0 = lead.preserved };
	/* ASLR mmap base; the dynamic linker (if any) loads at its bottom.
	 * personality ADDR_NO_RANDOMIZE (0x0040000) pins it (setarch -R, debuggers).
	 * 24 page-bits of entropy → base in [1 GB, ~65 GB), leaving the rest of the
	 * 256 GB span for the mmap window below the 1 GB-hugepage ceiling. */
	/* a personality set by the caller must not weaken a setuid image */
	int no_aslr = (task_current()->personality & 0x0040000) != 0 && !secure_exec;
	en.mmap_base = USER_MMAP_BASE_ + (no_aslr ? 0 : ((rng_next() & ((1ULL << ARCH_MMAP_RND_BITS) - 1)) << 12));
	/* the bump allocator never skips: an image with no interpreter sits at
	 * 4 GB, so the window starts past it */
	if (!ei.interp[0] && ei.load_bias) en.mmap_base += ei.load_bias;

	/* Reject before anything changes a stack that would not fit the arg window:
	 * beyond it the KB() mask would wrap and silently corrupt; -E2BIG matches
	 * Linux. */
	size_t need = exec_stack_need(&a);
	if (need >= ARG_WIN_BYTES) { vm_destroy(new_vm); EXEC_STAGE_FREE(); return -E2BIG; }
	int top = exec_stack_pages(need);

	uint64_t few[ARG_FEW_PAGES], *argpg = exec_page_list(few, top);
	if ((r = argpg ? 0 : -ENOMEM) != 0 || (ei.interp[0] && (r = exec_load_interp(p, new_vm, &ei, &en)) != 0) ||
	    (r = exec_map_stack(p, new_vm, argpg, top)) != 0 ||
	    (r = vdso_map(new_vm)) != 0) {   /* the clocks without a system call (AT_SYSINFO_EHDR below) */
		exec_page_list_free(few, argpg);
		vm_destroy(new_vm); EXEC_STAGE_FREE(); return r;
	}

	/* all the memory the rest takes: once the task's descriptors, signals and ids
	 * change below, nothing may fail any more */
	const size_t an = PTRS(a.argc), en_ = PTRS(a.envc), kn = (size_t)top * PAGE_SIZE;
	uint64_t *uargv = exec_alloc(an), *uenvp = exec_alloc(en_);
	uint8_t  *kwin  = NULL, *kbuf = exec_stack_buf(top, &kwin);
	r = uargv && uenvp && kbuf ? 0 : -ENOMEM;
	if (!r) r = exec_end_threads(p);   /* their fd refs go with them */
	/* a table shared with another process (CLONE_FILES) becomes this one's
	 * before close-on-exec runs, or the new image would close the other's
	 * descriptors */
	if (!r) r = fd_table_unshare(&p->fds);
	if (!r && lead.prog) {   /* the table is this thread's alone now */
		en.guarded = vfs_may_open(lead.prog->inode, O_RDONLY) != 0;
		lead.prog->flags &= ~O_KEXEC;
		en.has_execfd = 1;
		en.execfd = fd_alloc(p->fds, lead.prog);
		if (en.execfd < 0) r = en.execfd;
	}
	if (r) {
		exec_free(uargv, an); exec_free(uenvp, en_); exec_free(kbuf, kn); exec_page_list_free(few, argpg);
		vm_destroy(new_vm);
		EXEC_STAGE_FREE();
		return r;
	}

	exec_set_names(p, execfn, kpath, exe_real, &a);
	exec_close_cloexec(p);
	exec_reset_signals(p);
	exec_apply_creds(p, new_euid, new_egid);

	exec_switch_vm(p, new_vm, &ei, &en, secure_exec);

	uint64_t sp = exec_fill_stack(p, kwin, uargv, uenvp, &a, execfn, &ei, &en,
	                              no_aslr, secure_exec);
	BUG_ON(sp < ARG_BASE + ARG_WIN_BYTES - (uint64_t)top * PAGE_SIZE);   /* need was short */

	/* publish the staged stack into the new address space via the pages' kernel
	 * direct-map address — no user-VA stores, so a nested trap can't land them in
	 * the wrong page. Only the pages actually written ([sp, top)) need copying. */
	exec_copy_stack(argpg, top, kbuf, sp);
	exec_page_list_free(few, argpg);
	exec_free(kbuf, kn);
	exec_free(uargv, an);
	exec_free(uenvp, en_);
	kfree(kpath);
	exec_lead_free(&lead);   /* prog's descriptor has its own hold */
#undef EXEC_STAGE_FREE

	exec_start_context(p, en.jump_entry, sp);
	return 0;
}

/* ── the first program ───────────────────────────────────────────────────────
 * PID 1's image is loaded by proc_exec_argv, which has no caller in user mode;
 * its stack, auxv, environment and vDSO are what execve gives any program. */

/* Linux's envp_init */
static const char *const first_envp[] = { "HOME=/", "TERM=linux" };
#define FIRST_ENVC  ((int)(sizeof(first_envp) / sizeof(first_envp[0])))
#define FIRST_WORDS 32   /* of each kind from the command line, as Linux */

/* str, of n bytes, one more string of the staged list */
static char *stage_str(exec_args_t *a, const char *str, size_t n)
{
	char *at = a->kstrs + a->koff;
	memcpy(at, str, n);
	at[n] = '\0';
	a->koff += (int)n + 1;
	return at;
}

/* KEY=value of n bytes for the first program: in place of the one it has by that name */
static void stage_env(exec_args_t *a, const char *str, size_t n)
{
	size_t key = 0;
	while (str[key] != '=') key++;
	int i = 0;
	while (i < a->envc && strncmp(a->kenvp[i], str, key + 1) != 0) i++;
	a->kenvp[i] = stage_str(a, str, n);
	if (i == a->envc) a->envc++;
}

/* argv and envp of kernel strings, staged as exec_stage_args leaves a user's, and with
 * them what the command line has for init */
static long exec_stage_kernel(exec_args_t *a, const char *const *argv, int argc)
{
	memset(a, 0, sizeof *a);
	size_t len = CMDLINE_MAX + 2 * FIRST_WORDS, n;
	for (int i = 0; i < argc; i++) len += strlen(argv[i]) + 1;
	for (int i = 0; i < FIRST_ENVC; i++) len += strlen(first_envp[i]) + 1;
	if (len > ARG_STR_MIN) return -E2BIG;
	a->str_size = len;
	a->argv_size = PTRS(argc + FIRST_WORDS);
	a->envp_size = PTRS(FIRST_ENVC + FIRST_WORDS);
	a->kstrs = exec_alloc(a->str_size);
	a->kargv = exec_alloc(a->argv_size);
	a->kenvp = exec_alloc(a->envp_size);
	if (!a->kstrs || !a->kargv || !a->kenvp) { exec_args_free(a); return -ENOMEM; }
	const char *at = NULL, *w;
	int env;
	for (int i = 0; i < argc; i++) a->kargv[a->argc++] = stage_str(a, argv[i], strlen(argv[i]));
	while ((w = cmdline_for_init(&at, &n, &env)))
		if (!env && a->argc < argc + FIRST_WORDS) a->kargv[a->argc++] = stage_str(a, w, n);
	a->argv_bytes = a->koff;
	for (int i = 0; i < FIRST_ENVC; i++) a->kenvp[a->envc++] = stage_str(a, first_envp[i], strlen(first_envp[i]));
	for (at = NULL; (w = cmdline_for_init(&at, &n, &env)); )
		if (env && a->envc < FIRST_ENVC + FIRST_WORDS) stage_env(a, w, n);
	return 0;
}

/* The proc_stack_fn for proc_exec_argv: p's stack and vDSO in p->vm. */
long exec_first_stack(process_t *p, const char *execfn, const char *const *argv,
                      const elf_info_t *ei, uint64_t at_base, uint64_t *sp)
{
	const char *const self[] = { execfn, NULL };
	if (!argv) argv = self;
	int argc = 0;
	while (argv[argc]) argc++;
	exec_args_t a;
	long r = exec_stage_kernel(&a, argv, argc);
	if (r) return r;
	proc_set_cmdline(p, a.kstrs, (uint32_t)a.argv_bytes);

	size_t need = exec_stack_need(&a);
	if (need >= ARG_WIN_BYTES) { exec_args_free(&a); return -E2BIG; }
	int top = exec_stack_pages(need);
	uint64_t few[ARG_FEW_PAGES], *argpg = exec_page_list(few, top);
	const size_t an = PTRS(a.argc), en_ = PTRS(a.envc), kn = (size_t)top * PAGE_SIZE;
	uint64_t *uargv = exec_alloc(an), *uenvp = exec_alloc(en_);
	uint8_t  *kwin = NULL, *kbuf = exec_stack_buf(top, &kwin);
	r = argpg && uargv && uenvp && kbuf ? exec_map_stack(p, p->vm, argpg, top) : -ENOMEM;
	if (r == 0) r = vdso_map(p->vm);
	if (r == 0) {
		exec_entry_t en = { .at_base = at_base };
		*sp = exec_fill_stack(p, kwin, uargv, uenvp, &a, execfn, ei, &en, 0, 0);   /* frees a */
		exec_copy_stack(argpg, top, kbuf, *sp);
	} else {
		exec_args_free(&a);
	}
	exec_page_list_free(few, argpg);
	exec_free(kbuf, kn);
	exec_free(uargv, an);
	exec_free(uenvp, en_);
	return r;
}
#undef KB
#undef ARG_BASE
#undef ARG_WIN_PAGES
#undef ARG_WIN_BYTES
#undef ARG_STR_MAX
#undef ARG_STR_MIN
#undef ARG_FEW_PAGES
#undef PTRS

/* ── process lifecycle ───────────────────────────────────────────────────────
 * exit, fork (the child gets a copy of the memory) and vfork (it shares it),
 * waitpid (reap a child or block until one is reapable), getpid, pipe2, and the
 * x86 arch_prctl (set FS/GS base for TLS). The heavy lifting lives in sched.c
 * (proc_fork, proc_reap, the wait helpers); these are the syscall entry points.
 * ───────────────────────────────────────────────────────────────────────── */

static long sys_exit(int code)
{
	process_t *p = task_current();
	p->exit_code  = code;
	task_exit();
	return 0;
}

static long sys_exit_group(int code)
{
	task_group_exit(task_current(), code, 0);
	return sys_exit(code);
}

static long sys_getpid(void)
{
	process_t *p = task_current();
	pid_t glead = p->tgid ? p->tgid : p->pid;
	process_t *leader = (glead == (pid_t)p->pid) ? NULL : proc_get(glead);
	int nr = task_pid_nr_ns(leader ? leader : p, current_pid_ns());
	proc_put(leader);
	return nr ? (long)nr : (long)glead;   /* nr==global in the init ns */
}

static long sys_fork(void)
{
	return (long)proc_fork(0, 0);
}

/* process_vm_readv/writev: copy between this task and another process's address
 * space, walking the local/remote iovecs in lockstep. Same vm-switch + bounce
 * mechanism as /proc/<pid>/mem (a remote page is read under the target's root,
 * then copied out under ours). */
/* One iovec of a process_vm call's array, read where it is needed: Linux takes
 * up to UIO_MAXIOV (1024) of them, and copying them all would not fit the stack. */
static int pvm_iov(const iovec_t *u, unsigned long i, iovec_t *out)
{
	return copy_from_user(out, u + i, sizeof *out) ? -EFAULT : 0;
}

/* Linux's import_iovec: a count past UIO_MAXIOV is EINVAL, an unreadable array
 * EFAULT, a length with the sign bit set (iov_len -1) EINVAL. Ranix took
 * iov_len -1 as a huge length and copied past the caller's buffer (LTP
 * process_vm_readv01: 6672 bytes written over its heap, then SIGSEGV), and
 * refused more than 16 iovecs. */
static long pvm_check(const iovec_t *u, unsigned long n)
{
	if (n > 1024) return -EINVAL;
	for (unsigned long i = 0; i < n; i++) {
		iovec_t v;
		if (pvm_iov(u, i, &v)) return -EFAULT;
		/* the sign bit of the ABI's own size_t: widening a 32-bit one to
		 * int64_t first made iov_len -1 a huge positive length on mips o32 */
		if (v.iov_len > ((size_t)-1 >> 1)) return -EINVAL;
	}
	return 0;
}

static long sys_process_vm(pid_t pid, const iovec_t *uliov, unsigned long lcnt,
                           const iovec_t *uriov, unsigned long rcnt,
                           unsigned long flags, int write)
{
	if (flags) return -EINVAL;
	long e = pvm_check(uliov, lcnt);
	if (!e) e = pvm_check(uriov, rcnt);
	if (e) return e;
	process_t *target = proc_get_user(pid);
	if (!target) return -ESRCH;
	/* Linux PTRACE_MODE_ATTACH_REALCREDS, as ptrace and /proc/<pid>/mem. Asked
	 * and pinned in one hold of the target's cred_guard: neither the image an
	 * exec is about to install nor the one it leaves goes by the other's ids. */
	int verr = 0;
	vm_space_t *tvm = task_access_vm(target, &verr);
	proc_put(target);
	if (!tvm) return verr;

	char tmp[256];
	long total = 0;
	unsigned long li = 0, ri = 0;
	size_t lo = 0, ro = 0;
	iovec_t lv = {0}, rv = {0};
	int faulted = 0;
	unsigned steps = 0;
	int lok = lcnt && !pvm_iov(uliov, 0, &lv), rok = rcnt && !pvm_iov(uriov, 0, &rv);
	while (lok && rok) {
		if (lo >= lv.iov_len) { lo = 0; lok = ++li < lcnt && !pvm_iov(uliov, li, &lv); continue; }
		if (ro >= rv.iov_len) { ro = 0; rok = ++ri < rcnt && !pvm_iov(uriov, ri, &rv); continue; }
		size_t n = lv.iov_len - lo;
		size_t rrem = rv.iov_len - ro;
		if (rrem < n) n = rrem;
		if (n > sizeof(tmp)) n = sizeof(tmp);
		uint64_t lva = (uint64_t)lv.iov_base + lo;
		uint64_t rva = (uint64_t)rv.iov_base + ro;
		size_t got;
		if (write) {
			if (copy_from_user(tmp, (void *)lva, n) != 0) { faulted = 1; break; }
			got = vm_access_remote(tvm, rva, tmp, n, VM_REMOTE_WRITE | VM_REMOTE_PLAIN);
		} else {
			got = vm_access_remote(tvm, rva, tmp, n, VM_REMOTE_PLAIN);
			if (got && copy_to_user((void *)lva, tmp, got) != 0) { faulted = 1; break; }
		}
		lo += got; ro += got; total += (long)got;
		if (got < n) { faulted = 1; break; }
		if ((++steps & 255) == 0) cond_resched();   /* a big copy yields */
	}
	/* what was copied, else EFAULT if a page could not be; nothing to copy is 0 */
	long ret = total ? total : (faulted ? -EFAULT : 0);
	vm_destroy(tvm);
	return ret;
}

/* vfork(2), and clone with CLONE_VFORK: the caller sleeps until the child execs
 * or ends. With CLONE_VM the child runs on the caller's memory, and on its stack
 * too unless given one (posix_spawn gives one): nothing is copied, however large
 * the caller, and what the child writes is there afterwards. Two would then run
 * on one stack if the caller went on early, so only its own death ends the sleep,
 * as on Linux; other signals wait. flags as clone(2) takes them. */
static long sys_vfork(uint64_t newsp, uint64_t flags)
{
	process_t *p = task_current();
	p->vfork_pending = 1;
	long pid = (long)proc_fork((flags & ~(uint64_t)CLONE_PIDFD) | CLONE_KEXITSIG, newsp);
	if (pid < 0) { p->vfork_pending = 0; return pid; }
	ptrace_event_stop(p);            /* before the wait: the tracer is to let the child go first */
	cgroup_stop_begin(p);            /* a freeze does not end this wait: the parent stands still in it */
	while (!task_has_deadly_signal()) {
		/* checked under the lock task_wake takes, so the release cannot slip
		 * between the test and the sleep; no deadline, no tick sweep */
		uint64_t f = spin_lock_irq(&sched_lock);
		if (!p->vfork_pending) { spin_unlock_irq(&sched_lock, f); break; }
		task_sleep_locked(f);
	}
	cgroup_stop_end(p, 0);
	if (p->vfork_pending) vfork_abandon(p);
	else ptrace_vfork_done(p);
	return pid;
}

static long sys_pipe2(int *pipefd, int flags)
{
	if (flags & ~(O_NONBLOCK | O_CLOEXEC | O_DIRECT)) return -EINVAL;
	int kfds[2];
	int pr = vfs_pipe(kfds, flags);
	if (pr != 0) return pr == -24 ? -24 : pr == -ENFILE ? -ENFILE : -12;
	if (copy_to_user(pipefd, kfds, sizeof(int) * 2) != 0) {
		vfs_close(kfds[0]);
		vfs_close(kfds[1]);
		return -EFAULT;
	}
	return 0;
}



/* wait4 rusage: the reaped child's CPU time and counters, including descendants it waited
 * for (Linux folds those into the child's own ru_*). Must run before proc_reap
 * frees the struct. */
static void fill_wait_rusage(void *urusage, process_t *child)
{
	if (!urusage) return;
	int64_t r[18];
	memset(r, 0, sizeof(r));
	uint64_t hz = TIMER_HZ;
	uint64_t ut = child->utime_ticks + child->dead_utime_ticks + child->cutime_ticks;   /* its threads too */
	uint64_t st = child->stime_ticks + child->dead_stime_ticks + child->cstime_ticks;
	r[0] = (int64_t)(ut / hz); r[1] = (int64_t)((ut % hz) * (1000000 / hz));
	r[2] = (int64_t)(st / hz); r[3] = (int64_t)((st % hz) * (1000000 / hz));
	/* the counters, the child's and its reaped descendants' (getrusage order) */
	r[4]  = (int64_t)(child->maxrss_kb > child->cmaxrss_kb ? child->maxrss_kb : child->cmaxrss_kb);
	r[8]  = (int64_t)(child->min_flt + child->dead_min_flt + child->cmin_flt);
	r[9]  = (int64_t)(child->maj_flt + child->dead_maj_flt + child->cmaj_flt);
	r[11] = (int64_t)((child->io.read_bytes + child->dead_io.read_bytes + child->cio.read_bytes) / 512);
	r[12] = (int64_t)((child->io.write_bytes + child->dead_io.write_bytes + child->cio.write_bytes) / 512);
	r[16] = (int64_t)(child->nvcsw + child->dead_nvcsw + child->cnvcsw);
	r[17] = (int64_t)(child->nivcsw + child->dead_nivcsw + child->cnivcsw);
	copy_to_user(urusage, r, sizeof(r));
}

/* waitpid(pid) with pid > 0: child is pinned by the caller */
static long wait_one_child(process_t *p, process_t *child, pid_t pid, wait_snap_t *ws,
                           int flags, void *rusage)
{
	int wnohang = (flags & WNOHANG) != 0;
	int intr = 0;
	while (1) {
		int r = proc_check_or_sleep(child, p, !wnohang && !intr, flags, ws);
		if (r < 0) return -ECHILD;   /* reaped by another wait, or exits not asked for */
		if (r == 1) break;           /* zombie, now ours */
		if (r == WAIT_HANDED) {      /* a tracee that is someone else's child: they reap it */
			fill_wait_rusage(rusage, child);
			proc_put(child);
			return (long)pid;
		}
		if (r && r != WAIT_ENDING) return (long)pid;   /* ptrace stop, job stop, continued */
		/* WNOHANG: a child mid-exit has sent its SIGCHLD already; it is
		 * waitable once off its CPU, a few microseconds away. Saying "nothing"
		 * now loses that exit for a caller that waits for the signal next
		 * (busybox ash's wait slept for good). */
		if (!r && wnohang) return 0;
		if (!r && intr) return -EINTR;
		arch_yield();
		p->in_wait = 0;
		if (task_has_actionable_signal()) intr = 1;   /* look once more, as do_waitpid */
	}

	if (flags & WNOWAIT) return (long)pid;
	fill_wait_rusage(rusage, child);
	proc_reap(child);
	return (long)pid;
}

/* One wait: ws gets the status word, pid number and uid of the child it
 * reports (wait_snap_t). flags: WNOHANG, WUNTRACED, WCONTINUED, WEXITED (an
 * exit counts only with it) and WNOWAIT (report, reap nothing). */
static long do_waitpid(pid_t pid, wait_snap_t *ws, int flags, void *rusage)
{
	process_t *p = task_current();
	int wnohang  = (flags & WNOHANG) != 0;

	/* -1: any child; 0: any in my process group; < -1: any in group -pid */
	if (pid <= 0) {
		pid_t pgrp = pid == -1 ? -1 : pid == 0 ? p->pgrp : pid_from_user(-pid);
		if (pgrp == 0 && pid < -1) return -ECHILD;   /* no such group in my pid namespace */
		int intr = 0;
		while (1) {
			process_t *child = NULL;
			int any_alive = 0, event = 0;
			proc_find_zombie_or_sleep(p->tgid, p, pgrp, !wnohang && !intr, flags, &child, &any_alive, &event, ws);
			if (child && event == 1 && !(flags & WNOWAIT)) {
				fill_wait_rusage(rusage, child);
				proc_reap(child);
				return (long)ws->nr;
			}
			if (child && event == WAIT_HANDED) {   /* a tracee that is someone else's child: they reap it */
				fill_wait_rusage(rusage, child);
				proc_put(child);
				return (long)ws->nr;
			}
			/* a stop, a continue, a ptrace stop, or an exit left waitable */
			if (child) return (long)ws->nr;
			if (!any_alive) return -ECHILD;
			if (wnohang && any_alive != 2) return 0;   /* 2: mid-exit, its SIGCHLD sent: see wait_one_child */
			if (intr && any_alive != 2) return -EINTR;   /* 2: one is mid-exit, wait for it */
			arch_yield();
			p->in_wait = 0;
			/* an exit and its SIGCHLD come together: look once more, and
			 * be interrupted only if there is still nothing to report */
			if (task_has_actionable_signal()) intr = 1;
		}
	}

	process_t *child = pid > 0 ? proc_find_child(p->tgid, current_pid_ns(), (int)pid) : NULL;
	if (!child) return -ECHILD;
	long ret = wait_one_child(p, child, pid, ws, flags, rusage);
	proc_put(child);   /* proc_find_child's pin; a reaped child is freed here */
	return ret;
}

/* The same for the one process t, which the caller holds and no other gets into the
 * place of. -ECHILD: it is no child of the caller, or none any more. */
static long do_wait_task(process_t *t, wait_snap_t *ws, int flags, void *rusage)
{
	process_t *p = task_current();
	int nr = task_pid_nr_ns(t, current_pid_ns());
	process_t *child = nr > 0 ? proc_find_child(p->tgid, current_pid_ns(), nr) : NULL;
	long ret = child == t ? wait_one_child(p, child, nr, ws, flags, rusage) : -ECHILD;
	if (child) proc_put(child);
	return ret;
}

/* wait4: exits always count; WEXITED and WNOWAIT are waitid's (Linux EINVAL) */
#define WAIT4_KNOWN (WNOHANG | WUNTRACED | 8 /* WCONTINUED */ | 0x20000000 /* __WNOTHREAD */ | \
                     0x40000000 /* __WALL */ | 0x80000000u /* __WCLONE */)
static long sys_waitpid(pid_t pid, int *ustatus, int flags, void *rusage)
{
	if (flags & (WEXITED | WNOWAIT)) return -EINVAL;
	if ((unsigned)flags & ~(unsigned)WAIT4_KNOWN) return -EINVAL;
	if (pid == (pid_t)0x80000000) return -ESRCH;   /* INT_MIN: no group -INT_MIN */
	wait_snap_t ws = { 0 };
	long r = do_waitpid(pid, &ws, flags | WEXITED, rusage);
	if (r > 0 && ustatus && put_user(ws.status, ustatus) != 0) return -EFAULT;
	return r;
}


