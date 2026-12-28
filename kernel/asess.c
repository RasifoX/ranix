/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/asess.h>
#include <kernel/capabilities.h>
#include <kernel/cgroup.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/sync.h>
#include <kernel/vfs.h>
#include <kernel/mm/swap.h>
#include <kernel/net/net.h>
#include <kernel/errno.h>
#include <kernel/termios_abi.h>

/*
 * Agent sessions: a process tree confined from its first instruction. The only
 * way in is ASESS_SPAWN, a fork whose child is complete before it can run. There
 * is no call to enter from a running process and none to leave, and every path
 * that creates a task copies p->asess.
 *
 * Confinement is one syscall gate plus a private set of namespaces. The file
 * view is the caller's directory as the task's root, with a mount table of its
 * own (see asess_create): read-only and nosuid below root, private tmpfs on /tmp,
 * filtered proc and devfs, and at most one directory bound writable. The creator's
 * mounts are not in that table, so a mount on the host side is simply absent here. Teardown is the pid namespace's:
 * when the child, pid 1 there, dies, the namespace kills the rest. Closing the
 * last sfd kills the session too.
 *
 * Memory is a cgroup of its own under /cgroup/asess, entered by ASESS_SPAWN and
 * not named from inside, since cgroupfs is not in the view. It covers user pages,
 * page tables, and file data the session writes to tmpfs, ramfs, memfd or SysV
 * shm. It does not cover kernel objects: pipes, sockets, the heap.
 */

typedef struct asess {
	uint64_t         id;
	uint32_t         refcount;      /* the sfd plus every live task */
	int              spawned;
	uid_t            owner, uid;
	gid_t            gid;
	uint32_t         tasks, max_tasks;
	uint32_t         ever_ran;
	vfs_dentry_t    *root;
	mnt_namespace_t *mnt_ns;
	vfs_mount_t     *from[2];       /* the caller's mounts root and the bound directory are in: busy as long */
	void            *cg;
	int             *keep;          /* fds surviving into the child */
	uint32_t         nkeep;
	uint32_t         denied;
	uint32_t         net_mode;      /* ASESS_NET_*: what the session's network is */
	struct { int nr; int pid; int rule; } recent[ASESS_DENIALS_KEPT];   /* ring, by denied */
	char             label[ASESS_LABEL_MAX];
	struct asess    *next;
} asess_t;

static asess_t   *asess_list;
static uint64_t   asess_next_id = 1;
static spinlock_t asess_lock = SPINLOCK_INIT;   /* inside sched_lock on the fork path */

/* Default deny: a syscall added to Ranix is refused in sessions until it is
 * listed here. GATE_ARGS entries are decided by gate_args from the argument
 * registers; a check that needs user memory would race a sibling thread, so it
 * belongs at the point of use, as CLONE_NEW* does in do_fork. Not listed on
 * purpose, beside the design's list: capset (nothing to raise), inotify (watches
 * match path strings across views), setpriority and sched_setscheduler/setparam
 * (they take no privilege here), adjtimex. */
enum { GATE_DENY = 0, GATE_ALLOW, GATE_ARGS };

#define A(name) [SYS_ARCH_##name] = GATE_ALLOW
static const uint8_t gate[ARCH_SYSCALL_NR_MAX + 1] = {   /* indexed by the ABI's numbers */
	A(READ), A(WRITE), A(READV), A(WRITEV), A(PREAD64), A(PWRITE64), A(CLOSE),
	A(CLOSE_RANGE), A(LSEEK), A(DUP), A(DUP3), A(FCNTL), A(PIPE2), A(FLOCK),
	A(SENDFILE), A(SPLICE), A(COPY_FILE_RANGE), A(FSYNC), A(FDATASYNC), A(SYNC),
	A(SYNC_FILE_RANGE), A(FALLOCATE), A(TRUNCATE), A(FTRUNCATE), A(FADVISE64),
	A(EPOLL_CREATE1), A(EPOLL_CTL), A(EPOLL_PWAIT), A(PSELECT6), A(PPOLL),
	A(EVENTFD2), A(TIMERFD_CREATE), A(TIMERFD_SETTIME), A(TIMERFD_GETTIME),
	A(SIGNALFD4), A(MEMFD_CREATE),

	A(OPENAT), A(FSTAT), A(NEWFSTATAT), A(STATX), A(GETDENTS64), A(CHDIR), A(FCHDIR),
	A(GETCWD), A(MKDIRAT), A(UNLINKAT), A(RENAMEAT), A(RENAMEAT2), A(FCHMOD), A(FCHMODAT),
	A(FCHOWN), A(FCHOWNAT), A(READLINKAT), A(SYMLINKAT), A(LINKAT), A(FACCESSAT),
	A(FACCESSAT2), A(UTIMENSAT), A(UMASK), A(STATFS), A(FSTATFS), A(GETXATTR),
	A(LGETXATTR), A(FGETXATTR), A(LISTXATTR), A(LLISTXATTR), A(SETXATTR), A(LSETXATTR),
	A(REMOVEXATTR),

	A(BRK), A(MMAP), A(MUNMAP), A(MPROTECT), A(MREMAP), A(MADVISE), A(MSYNC), A(MLOCK),
	A(MLOCK2), A(MUNLOCK), A(MLOCKALL), A(MUNLOCKALL), A(MEMBARRIER),

	A(CLONE), A(CLONE3), A(EXECVE), A(EXECVEAT), A(EXIT), A(EXIT_GROUP),
	A(WAIT4), A(WAITID), A(GETPID), A(GETPPID), A(GETTID), A(GETPGID), A(SETPGID),
	A(GETSID), A(SETSID), A(SET_TID_ADDR), A(SET_ROBUST_LIST), A(GET_ROBUST_LIST), A(RSEQ),
	A(FUTEX), A(GETUID), A(GETEUID), A(GETGID), A(GETEGID), A(GETGROUPS), A(SETGROUPS),
	A(SETUID), A(SETGID), A(SETREUID), A(SETREGID), A(SETRESUID), A(SETRESGID),
	A(GETRESUID), A(GETRESGID), A(SETFSUID), A(SETFSGID), A(CAPGET), A(GETRLIMIT),
	A(SETRLIMIT), A(PRLIMIT64), A(GETRUSAGE), A(GETPRIORITY), A(PRCTL), A(PERSONALITY),
	A(SECCOMP), A(SCHED_YIELD), A(SCHED_GETAFFINITY), A(SCHED_SETAFFINITY),
	A(SCHED_GETSCHEDULER), A(SCHED_GETPARAM), A(SCHED_GET_PRIORITY_MAX),
	A(SCHED_GET_PRIORITY_MIN), A(GETCPU), A(GETRANDOM), A(UNAME), A(SYSINFO), A(TIMES),
	A(PTRACE), A(PROCESS_VM_READV), A(PROCESS_VM_WRITEV),

	A(RT_SIGACTION), A(RT_SIGPROCMASK), A(RT_SIGRETURN), A(RT_SIGPENDING), A(RT_SIGSUSPEND),
	A(SIGALTSTACK), A(KILL), A(TKILL), A(TGKILL), A(RT_SIGQUEUEINFO), A(RT_TGSIGQUEUEINFO),
	A(PIDFD_OPEN), A(PIDFD_SEND_SIGNAL), A(PIDFD_GETFD),

	A(CLOCK_GETTIME), A(CLOCK_GETRES), A(CLOCK_NANOSLEEP), A(GETTIMEOFDAY), A(NANOSLEEP),
	A(GETITIMER), A(SETITIMER),

	A(BIND), A(CONNECT), A(LISTEN), A(ACCEPT), A(ACCEPT4), A(SENDTO), A(RECVFROM),
	A(SENDMSG), A(RECVMSG), A(GETSOCKNAME), A(GETPEERNAME), A(SETSOCKOPT), A(GETSOCKOPT),
	A(SHUTDOWN), A(SOCKETPAIR),

	A(SHMGET), A(SHMAT), A(SHMDT), A(SHMCTL), A(SEMGET), A(SEMOP), A(SEMTIMEDOP), A(SEMCTL), A(MSGGET),
	A(MSGSND), A(MSGRCV), A(MSGCTL), A(MQ_OPEN), A(MQ_UNLINK), A(MQ_TIMEDSEND),
	A(MQ_TIMEDRECEIVE), A(MQ_GETSETATTR),

	A(ASESS),

	[SYS_ARCH_SOCKET]  = GATE_ARGS,
	[SYS_ARCH_MKNODAT] = GATE_ARGS,
	[SYS_ARCH_IOCTL]   = GATE_ARGS,   /* by command: ioctl_cmd_ok */
	/* the calls only this arch's ABI still has (open, stat, fork...), as safe
	 * here as their *at/generic forms above; mknod gated like mknodat */
	ARCH_ASESS_LEGACY(A, GATE_ARGS)
};
#undef A

#define AF_NETLINK_ 16
#define SOCK_RAW_   3
#define S_IFMT_     0170000

static int mknod_mode_ok(mode_t mode)
{
	return (mode & S_IFMT_) == 0 || S_ISREG(mode) || S_ISFIFO(mode);
}

/* The ioctls a session may send, by command (the register, so no race with a
 * sibling thread): a terminal's settings and size, how much is queued,
 * blocking and close-on-exec, and an interface's name, flags, address and
 * index read back. Default deny as the gate itself: a session keeps the
 * terminal it was started from (fds 0-2), and a command added to the tty layer
 * later (TIOCSTI, TIOCLINUX paste, KD and VT ones) must not reach it. Numbers
 * are the generic ones, after the ABI's own are mapped (arch_ioctl_cmd). */
static int ioctl_cmd_ok(uint32_t cmd)
{
	static const uint32_t ok[] = {
		0x5401, 0x5402, 0x5403, 0x5404,       /* TCGETS, TCSETS, TCSETSW, TCSETSF */
		TCGETS2, TCSETS2, TCSETSW2, TCSETSF2,
		0x5409, 0x540A, 0x540B, 0x5425,       /* TCSBRK, TCXONC, TCFLSH, TCSBRKP */
		0x5413, 0x5414,                       /* TIOCGWINSZ, TIOCSWINSZ */
		0x540F, 0x5429,                       /* TIOCGPGRP, TIOCGSID */
		0x5411, 0x541B,                       /* TIOCOUTQ (SIOCOUTQ), FIONREAD (SIOCINQ) */
		0x5421, 0x5450, 0x5451,               /* FIONBIO, FIONCLEX, FIOCLEX */
		0x8905, 0x8906, 0x8907,               /* SIOCATMARK, SIOCGSTAMP, SIOCGSTAMPNS */
		0x8910, 0x8912, 0x8913, 0x8915,       /* SIOCGIFNAME, SIOCGIFCONF, SIOCGIFFLAGS, SIOCGIFADDR */
		0x8921, 0x8927, 0x8933,               /* SIOCGIFMTU, SIOCGIFHWADDR, SIOCGIFINDEX */
	};
	for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++)
		if (cmd == ok[i]) return 1;
	return 0;
}

static int gate_args(long nr, long a0, long a1, long a2)
{
	switch (nr) {
	case SYS_ARCH_IOCTL:
		return ioctl_cmd_ok(arch_ioctl_cmd((uint32_t)a1));
	case SYS_ARCH_SOCKET:
		/* netlink is always SOCK_RAW; its writes need CAP_NET_ADMIN */
		return (a1 & 0xf) != SOCK_RAW_ || a0 == AF_NETLINK_;
	case SYS_ARCH_MKNODAT:
		return mknod_mode_ok((mode_t)a2);
	case ARCH_SYS_MKNOD_OR_NONE:         /* the old mknod(path, mode, dev), where the ABI has it */
		return mknod_mode_ok((mode_t)a1);
	}
	return 0;
}

int asess_syscall_allowed(process_t *p, long nr, long a0, long a1, long a2)
{
	long asked = nr;
#ifdef SYS_ARCH_INDIRECT
	if (nr == SYS_ARCH_INDIRECT) {   /* syscall(n, ...) on o32: the gate is n's */
		nr = a0; a0 = a1; a1 = a2; a2 = 0;
		if (nr == SYS_ARCH_INDIRECT) nr = -1;   /* no nesting */
	}
#endif
	nr = syscall_successor(nr);   /* an older number goes by the call it reaches */
	if (nr >= 0 && nr < (long)sizeof(gate)) {
		if (gate[nr] == GATE_ALLOW) return 1;
		if (gate[nr] == GATE_ARGS && gate_args(nr, a0, a1, a2)) return 1;
	}
	asess_note_refusal(p, asked, ASESS_RULE_GATE);
	return 0;
}

void asess_note_refusal(process_t *p, long nr, int rule)
{
	asess_t *s = p->asess;
	if (!s) return;
	uint64_t f = spin_lock_irq(&asess_lock);
	uint32_t slot = s->denied++ % ASESS_DENIALS_KEPT;
	s->recent[slot].nr   = (int)nr;
	s->recent[slot].pid  = task_vpid(p);
	s->recent[slot].rule = rule;
	spin_unlock_irq(&asess_lock, f);
}

/* Pipes, sockets and terminals carry bytes only. Anything with a path or a
 * capability behind it (a file or directory, an sfd, a pidfd, a namespace fd, a
 * device) would reach past the view, so it stays out. */
int asess_file_allowed(vfs_file_t *f)
{
	vfs_inode_t *in = f->inode;
	if (!in) return 0;
	if (S_ISFIFO(in->mode) || vfs_file_is_socket(f)) return 1;
	if (!S_ISCHR(in->mode)) return 0;
	unsigned major = in->rdev >> 8, minor = in->rdev & 0xff;
	return major == 4 || major == 136 || (major == 5 && minor < 2) ||
	       (major == 1 && minor == 3);   /* /dev/null */
}

static void mounts_let_go(asess_t *s)
{
	for (int i = 0; i < 2; i++)
		if (s->from[i]) vfs_mount_put(s->from[i]);
}

static void asess_put(asess_t *s)
{
	uint64_t f = spin_lock_irq(&asess_lock);
	int last = --s->refcount == 0;
	if (last)
		for (asess_t **pp = &asess_list; *pp; pp = &(*pp)->next)
			if (*pp == s) { *pp = s->next; break; }
	spin_unlock_irq(&asess_lock, f);
	if (!last) return;
	mnt_ns_put(s->mnt_ns);
	cgroup_put(s->cg);
	vfs_root_put(s->root);
	mounts_let_go(s);
	kfree(s->keep);
	kfree(s);
}

void *asess_cgroup(asess_t *s)
{
	return s->cg;
}

/* ── fork path ──────────────────────────────────────────────── */

/* Runs on the caller, on a child nothing can reach yet. p->asess comes last, in
 * asess_fork, so a failure here leaves no half-entered task. */
/* The session's network namespace is new, and a new one's loopback starts down,
 * as Linux's. The session's setup is what userspace (bwrap, systemd) does after
 * unshare(CLONE_NEWNET), done here because the session is made by the kernel:
 * each net_mode is set up to what its contract in uapi/asess.h says. */
static void asess_net_setup(net_namespace_t *ns, uint32_t mode)
{
	switch (mode) {
	case ASESS_NET_NONE:   /* loopback only: lo up with 127.0.0.1 and ::1 */
		net_set_admin_up(&ns->lo, 1);
		break;
	}
}

int asess_prepare_child(process_t *c, asess_t *s)
{
	/* c->fds is private now, so no sibling of the caller can swap a file in
	 * behind this check */
	for (uint32_t i = 0; i < s->nkeep; i++) {
		vfs_file_t *f = fget_raw(c->fds, s->keep[i]);
		if (!f) return -EBADF;
		int allowed = asess_file_allowed(f);
		fput(f);
		if (!allowed) return -EINVAL;
	}

	c->uid = c->euid = c->suid = s->uid;
	c->gid = c->egid = c->sgid = s->gid;
	c->fs_uid_set = c->fs_gid_set = 0;
	groups_set(c, NULL);
	c->cap_permitted = c->cap_effective = c->cap_inheritable = c->cap_ambient = 0;
	c->no_new_privs = 1;

	fd_table_keep_only(c->fds, s->keep, (int)s->nkeep);
	asess_net_setup(c->net_ns, s->net_mode);

	mnt_ns_put(c->mnt_ns);
	c->mnt_ns = mnt_ns_get(s->mnt_ns);
	vfs_root_dup(s->root);
	fs_set_root(c->fs, s->root, NULL, NULL, "/");   /* the fork gave it a private fs (no CLONE_FS); takes no memory: 0 */
	c->ctty = NULL; c->ctty_fops = NULL;
	return 0;
}

int asess_fork(process_t *child, process_t *parent, asess_t *enter)
{
	asess_t *s = enter ? enter : parent->asess;
	if (!s) return 0;
	/* a task the pid namespace's teardown walk has already passed would outlive it */
	if (!enter && parent->pid_ns && parent->pid_ns->dead) return -1;
	uint64_t f = spin_lock_irq(&asess_lock);
	int ok = s->tasks < s->max_tasks;
	if (ok) { s->tasks++; s->refcount++; s->ever_ran = 1; child->asess = s; }
	spin_unlock_irq(&asess_lock, f);
	return ok ? 0 : -1;
}

/* undoes asess_fork; the parent or the sfd still holds s, so this is never the last */
void asess_fork_cancel(process_t *child)
{
	asess_t *s = child->asess;
	if (!s) return;
	child->asess = NULL;
	uint64_t f = spin_lock_irq(&asess_lock);
	s->tasks--; s->refcount--;
	spin_unlock_irq(&asess_lock, f);
}

void asess_task_exit(asess_t *s)
{
	if (!s) return;
	uint64_t f = spin_lock_irq(&asess_lock);
	s->tasks--;
	spin_unlock_irq(&asess_lock, f);
	asess_put(s);
}

/* ── introspection ──────────────────────────────────────────── */

/* Under asess_lock: the task may exit meanwhile, and its session can only be freed
 * after the exit path takes this lock, by which time p->asess is NULL. */
uint64_t asess_id_of(process_t *p)
{
	uint64_t f = spin_lock_irq(&asess_lock);
	uint64_t id = p->asess ? p->asess->id : 0;
	spin_unlock_irq(&asess_lock, f);
	return id;
}

/* inside: the caller's own session; outside: its owner or root */
static int asess_visible(const asess_t *s)
{
	process_t *c = task_current();
	if (c->asess) return c->asess == s;
	return c->euid == s->owner || capable_task(c, CAP_SYS_ADMIN);   /* a root that dropped its capabilities manages no one else's session */
}

static int asess_state(const asess_t *s)
{
	return !s->ever_ran ? ASESS_STATE_CREATED : s->tasks ? ASESS_STATE_RUNNING : ASESS_STATE_DEAD;
}

int asess_view(uint64_t id, asess_view_t *out)
{
	int r = -1;
	uint64_t f = spin_lock_irq(&asess_lock);
	for (asess_t *s = asess_list; s; s = s->next) {
		if (s->id != id) continue;
		if (asess_visible(s)) {
			out->id = s->id;
			out->state = asess_state(s);
			out->uid = s->uid;
			out->tasks = s->tasks;
			out->max_tasks = s->max_tasks;
			out->denied = s->denied;
			cgroup_mem_usage(s->cg, &out->mem_cur, &out->mem_max);
			memcpy(out->label, s->label, sizeof(out->label));
			uint32_t n = s->denied < ASESS_DENIALS_KEPT ? s->denied : ASESS_DENIALS_KEPT;
			out->nrecent = n;
			for (uint32_t i = 0; i < n; i++) {
				uint32_t slot = (s->denied - n + i) % ASESS_DENIALS_KEPT;
				out->recent[i].nr  = s->recent[slot].nr;
				out->recent[i].pid = s->recent[slot].pid;
				out->recent[i].rule = s->recent[slot].rule;
			}
			r = 0;
		}
		break;
	}
	spin_unlock_irq(&asess_lock, f);
	return r;
}

uint64_t asess_nth_visible(uint32_t idx)
{
	uint64_t id = 0;
	uint64_t f = spin_lock_irq(&asess_lock);
	for (asess_t *s = asess_list; s && !id; s = s->next)
		if (asess_visible(s) && idx-- == 0) id = s->id;
	spin_unlock_irq(&asess_lock, f);
	return id;
}

/* ── syscall ────────────────────────────────────────────────── */

/* Nothing outside can reach the session once its last sfd is gone, so it ends
 * with its supervisor. The design freezes it instead; that waits for the freeze
 * work. */
static int sfd_close(vfs_file_t *f)
{
	task_kill_session(f->inode->priv);
	asess_put(f->inode->priv);
	f->inode->priv = NULL;
	return 0;
}

static vfs_fops_t sfd_fops = { .close = sfd_close };

static int sfd_alloc(asess_t *s)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	vfs_file_t  *f  = kmalloc(sizeof(*f));
	if (!in || !f) { kfree(in); kfree(f); return -ENOMEM; }
	memset(in, 0, sizeof(*in));
	memset(f, 0, sizeof(*f));
	in->fops = &sfd_fops;
	in->priv = s;
	in->priv_static = 1;
	in->refcount = 1;
	int fd = fd_alloc_own(f, in, 1);
	if (fd < 0) { kfree(in); kfree(f); }
	return fd;
}

/* mount fstype on the directory path names directly under root. A name that is
 * missing, or not a real directory, stays absent: the view only ever loses. */
static vfs_mount_t *view_mount(asess_t *s, const char *path, const char *fstype,
                               void *data, unsigned long flags, int *err)
{
	vfs_dentry_t *mp = vfs_dentry_child(s->root, path + 1);
	if (!mp || !mp->inode || !S_ISDIR(mp->inode->mode)) return NULL;
	vfs_mount_t *m = vfs_mount_at(s->mnt_ns, mp, fstype, data, flags);
	if (!m) *err = -12;
	return m;
}

static void put_decimal(char *out, unsigned v)
{
	char rev[12]; int n = 0;
	do { rev[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) *out++ = rev[--n];
	*out = '\0';
}

/* The dentry rel names in the view, not following symlinks: the caller named a
 * real location, and a link in the path could aim it elsewhere. A missing name is
 * made where the view is writable, which means /tmp. */
static vfs_place_t view_walk(asess_t *s, const char *rel, int *err)
{
	const vfs_place_t none = { NULL, NULL };
	vfs_place_t cur = { s->mnt_ns->top, s->root };
	char name[256];
	int in_view_fs = 0;
	while (*rel) {
		const char *end = rel;
		while (*end && *end != '/') end++;
		size_t n = (size_t)(end - rel);
		if (n == 0 || n >= sizeof(name) || (rel[0] == '.' && (n == 1 || (n == 2 && rel[1] == '.')))) {
			*err = -22;
			return none;
		}
		memcpy(name, rel, n);
		name[n] = '\0';
		rel = *end ? end + 1 : end;

		cur = vfs_place_top(cur);
		vfs_dentry_t *top = cur.d;
		in_view_fs |= cur.m != s->mnt_ns->top;
		vfs_dentry_t *c = vfs_dentry_child(top, name);
		if (!c && in_view_fs && top->inode->iops->mkdir &&
		    top->inode->iops->mkdir(top->inode, name, 0755) == 0) {
			c = vfs_dentry_child(top, name);
			if (c && c->inode) { c->inode->uid = s->uid; c->inode->gid = s->gid; }
		}
		if (!c || !c->inode) { *err = -2; return none; }
		if (S_ISLNK(c->inode->mode)) { *err = -40; return none; }
		if (!S_ISDIR(c->inode->mode)) { *err = -20; return none; }
		cur.d = c;
	}
	return cur;
}

/* vfs_dentry_resolve hands back the task's reused slot once the dentry cache is
 * full (or below a no_cache directory), and a mount or p->root must not hold
 * that. Walk the canonical path again through vfs_dentry_child, which always
 * makes real dentries. Where that cannot be done (no_cache, a symlink, "." or
 * ".." in the path) the slot is returned and the caller refuses it as before. */
static vfs_place_t resolve_stable(const char *path)
{
	vfs_place_t cur = vfs_place_walked(vfs_dentry_resolve("/"));   /* first: a walk takes the slot of the one before */
	int real = cur.d && !vfs_dentry_is_volatile(cur.d);
	vfs_place_t v = vfs_place_walked(vfs_dentry_resolve(path));   /* a no_cache tree has no real dentries: stays volatile */
	if (!v.d || !vfs_dentry_is_volatile(v.d) || !real) return v;
	char name[256];
	const char *p = path;
	while (*p) {
		while (*p == '/') p++;
		if (!*p) break;
		const char *end = p;
		while (*end && *end != '/') end++;
		size_t n = (size_t)(end - p);
		if (n >= sizeof(name) || (p[0] == '.' && (n == 1 || (n == 2 && p[1] == '.')))) return v;
		memcpy(name, p, n);
		name[n] = '\0';
		p = end;
		cur = vfs_place_top(cur);
		if (!cur.d->inode || !S_ISDIR(cur.d->inode->mode) || !vfs_may_search(cur.d->inode)) return v;
		vfs_dentry_t *c = vfs_dentry_child(cur.d, name);
		if (!c || !c->inode || S_ISLNK(c->inode->mode)) return v;
		cur.d = c;
	}
	return vfs_place_top(cur);
}

/* dir is the place in the view; src, if given, the host directory bound there.
 * Without src the place binds to itself. */
static int view_bind(asess_t *s, const char *root, const char *dir, const char *src)
{
	vfs_place_t of = resolve_stable(src ? src : dir);
	if (!of.d || !of.d->inode) return -ENOENT;
	if (!S_ISDIR(of.d->inode->mode)) return -ENOTDIR;
	if (vfs_dentry_is_volatile(of.d)) return -EINVAL;   /* the slot is reused, the mount outlives it */

	size_t l = strlen(root);
	while (l && root[l - 1] == '/') l--;
	const char *rel = dir;
	if (strncmp(dir, root, l) == 0 && (dir[l] == '/' || dir[l] == '\0')) rel = dir + l;
	if (rel[0] != '/' && rel[0] != '\0') return -EINVAL;
	if (rel[0] == '/') rel++;

	int err = 0;
	vfs_place_t mp = view_walk(s, rel, &err);
	if (!mp.d) return err;
	if (vfs_place_top(mp).m != mp.m) return -EBUSY;   /* the view has a mount there */
	if (src && mp.d == s->root) return -EBUSY;   /* staging the whole root is not supported */
	if (!vfs_mount_hold(of.m)) return -ENOENT;   /* taken away meanwhile */
	s->from[1] = of.m;
	return vfs_bind(s->mnt_ns, mp, of, MS_NOSUID | MS_NODEV, 0);   /* the caller's mounts stay out of the view */
}

static int view_build(asess_t *s, vfs_place_t root, unsigned tmp_mib)
{
	const unsigned long hard = MS_NOSUID | MS_NODEV;
	int err = 0;
	s->mnt_ns = mnt_ns_rooted(root, MS_RDONLY | hard);
	if (!s->mnt_ns) return -ENOMEM;

	char opt[24];
	memcpy(opt, "size=", 5);
	put_decimal(opt + 5, tmp_mib);
	int l = (int)strlen(opt);
	opt[l] = 'M'; opt[l + 1] = '\0';
	vfs_mount_t *tmp = view_mount(s, "/tmp", "tmpfs", opt, hard, &err);
	if (tmp && tmp->root && tmp->root->inode) {
		tmp->root->inode->uid  = s->uid;
		tmp->root->inode->gid  = s->gid;
		tmp->root->inode->mode = S_IFDIR | 01777;
	}
	/* no noexec: a link in proc counts for both mounts, and /proc/self/exe has to run */
	if (!err) view_mount(s, "/proc", "proc", ASESS_MOUNT_OPT, MS_RDONLY | hard, &err);
	if (!err) view_mount(s, "/dev", "devtmpfs", ASESS_MOUNT_OPT, MS_NOSUID | MS_NOEXEC, &err);
	return err;
}

/* The defaults: min(R/2, R-1 GiB) a session, with a floor of
 * ASESS_MEM_FLOOR_MIB but never past R/2, and min(1 GiB, R/4) of R held back
 * from all sessions together. The floor alone (256 MB) was more than the
 * modem's 57 MB, so no session could be made on any machine under 512 MB. */
static int budget_build(asess_t *s, const struct asess_attr *a)
{
	const long gib = 1L << 30, floor = (long)ASESS_MEM_FLOOR_MIB << 20;
	long ram = (long)(buddy_total_pages() * PAGE_SIZE);
	long mem = ram / 2 < ram - gib ? ram / 2 : ram - gib;
	if (mem < floor) mem = floor < ram / 2 ? floor : ram / 2;
	if (mem <= 0) return -ENOMEM;
	/* a limit past what a long holds (2^63 on 64-bit, 2 GiB on 32-bit) means "no
	 * limit of its own", as a huge memory.max does on Linux: the largest long,
	 * never a negative or zero one (cg_over reads a negative limit as none) */
	if (a->mem_max) mem = a->mem_max > (unsigned long long)((~0UL) >> 1) ? (long)((~0UL) >> 1) : (long)a->mem_max;
	long reserve = gib < ram / 4 ? gib : ram / 4;

	char name[24];
	put_decimal(name, (unsigned)s->id);
	/* Free memory is what sessions may share, but caches count as used until
	 * reclaim takes them: with the dentry cache full, a session was refused
	 * with most of RAM reclaimable. Take caches back (never anonymous memory)
	 * until a session's budget fits beside the reserve, then measure. */
	long avail = (long)(buddy_free_pages() * PAGE_SIZE);
	if (avail < mem + reserve) swap_reclaim((mem + reserve - avail) / PAGE_SIZE + 1, 0);
	s->cg = cgroup_session_create(name, mem, s->max_tasks,
	                              (long)(buddy_free_pages() * PAGE_SIZE), reserve);
	return s->cg ? 0 : -12;
}

static int cred_for(asess_t *s, const struct asess_attr *a)
{
	process_t *c = task_current();
	if (a->uid && a->uid != c->euid && !capable_task(c, CAP_SETUID)) return -1;
	if (a->gid && a->gid != c->egid && !capable_task(c, CAP_SETGID)) return -1;
	s->owner = c->euid;
	s->uid = a->uid ? a->uid : c->euid;
	s->gid = a->gid ? a->gid : c->egid;
	/* exec gives uid 0 every capability back and vfs_check_perm lets it past
	 * every mode, so no session runs as root */
	return s->uid && s->gid ? 0 : -1;
}

static char *path_in(uint64_t upath, long *err)
{
	char *path = kmalloc(PATH_MAX);
	*err = -12;
	if (!path) return NULL;
	*err = -14;
	long n = strncpy_from_user(path, (const char *)(uintptr_t)upath, PATH_MAX);
	if (n < 0) { kfree(path); return NULL; }
	/* no NUL within PATH_MAX: refused, as Linux's getname does, never cut short
	 * into a different directory */
	*err = -ENAMETOOLONG;
	if (n >= PATH_MAX) { kfree(path); return NULL; }
	*err = -22;
	if (path[0] != '/') { kfree(path); return NULL; }
	return path;
}

static long asess_create(const void *uattr, size_t size)
{
	struct asess_attr a;
	if (size != sizeof(a)) return -EINVAL;
	if (copy_from_user(&a, uattr, sizeof(a)) != 0) return -EFAULT;
	if (a.size != sizeof(a) || a.flags || a.net_mode != ASESS_NET_NONE) return -EINVAL;
	if (a.nkeep > 64) return -EINVAL;

	asess_t *s = kmalloc(sizeof(*s));
	if (!s) return -ENOMEM;
	memset(s, 0, sizeof(*s));
	s->refcount = 1;
	s->max_tasks = a.max_tasks ? a.max_tasks : ASESS_DEFAULT_TASKS;
	s->net_mode = a.net_mode;
	memcpy(s->label, a.label, sizeof(s->label));
	s->label[sizeof(s->label) - 1] = '\0';

	long r = cred_for(s, &a);
	if (r) goto fail;

	r = -12;
	if (a.nkeep) {
		s->keep = kmalloc(a.nkeep * sizeof(int));
		if (!s->keep) goto fail;
		r = -14;
		if (copy_from_user(s->keep, (const void *)(uintptr_t)a.keep_fds, a.nkeep * sizeof(int)) != 0)
			goto fail;
		s->nkeep = a.nkeep;
	}

	char *path = path_in(a.root, &r);
	if (!path) goto fail;
	const vfs_place_t root = resolve_stable(path);
	vfs_dentry_t *d = root.d;
	r = -2;
	if (!d || !d->inode) goto fail_path;
	r = -20;
	if (!S_ISDIR(d->inode->mode)) goto fail_path;
	r = -22;
	if (vfs_dentry_is_volatile(d)) goto fail_path;   /* the slot is reused, p->root outlives it */
	r = -2;
	if (!vfs_root_get(d)) goto fail_path;   /* removed meanwhile */
	s->root = d;
	if (!vfs_mount_hold(root.m)) goto fail_path;
	s->from[0] = root.m;

	r = view_build(s, root, a.tmp_mib ? a.tmp_mib : ASESS_DEFAULT_TMP_MIB);
	if (r) goto fail_path;
	r = -22;
	if (a.rw_src && !a.rw_dir) goto fail_path;
	if (a.rw_dir) {
		char *dir = path_in(a.rw_dir, &r);
		if (!dir) goto fail_path;
		char *src = NULL;
		if (a.rw_src && !(src = path_in(a.rw_src, &r))) { kfree(dir); goto fail_path; }
		r = view_bind(s, path, dir, src);
		kfree(src);
		kfree(dir);
		if (r) goto fail_path;
	}
	kfree(path);

	uint64_t f = spin_lock_irq(&asess_lock);
	s->id = asess_next_id++;
	spin_unlock_irq(&asess_lock, f);
	r = budget_build(s, &a);
	if (r) goto fail;

	f = spin_lock_irq(&asess_lock);
	s->next = asess_list;
	asess_list = s;
	spin_unlock_irq(&asess_lock, f);

	r = sfd_alloc(s);
	if (r >= 0) return r;
	asess_put(s);
	return r;
fail_path:
	kfree(path);
fail:
	if (s->mnt_ns) mnt_ns_put(s->mnt_ns);
	vfs_root_put(s->root);
	mounts_let_go(s);
	kfree(s->keep);
	kfree(s);
	return r;
}

static long asess_spawn(asess_t *s)
{
	process_t *c = task_current();
	if (c->tracer) return -1;   /* the tracer would hold the child from outside */

	uint64_t f = spin_lock_irq(&asess_lock);
	int busy = s->spawned;
	s->spawned = 1;
	spin_unlock_irq(&asess_lock, f);
	if (busy) return -EBUSY;   /* pid 1 of a session exists once */

	long pid = proc_fork_asess(s);
	if (pid < 0) s->spawned = 0;
	return pid;
}

static long asess_info(asess_t *s, void *uinfo, size_t size)
{
	struct asess_info in;
	if (size != sizeof(in)) return -EINVAL;
	uint64_t f = spin_lock_irq(&asess_lock);
	in.id = s->id;
	in.state = (unsigned)asess_state(s);
	in.tasks = s->tasks;
	in.max_tasks = s->max_tasks;
	in.denied = s->denied;
	spin_unlock_irq(&asess_lock, f);
	long cur, max;
	cgroup_mem_usage(s->cg, &cur, &max);
	in.mem_cur = (unsigned long long)cur;
	in.mem_max = (unsigned long long)max;
	return copy_to_user(uinfo, &in, sizeof(in)) ? -14 : 0;
}

long sys_asess(unsigned int op, int sfd, void *arg, size_t size)
{
	process_t *c = task_current();
	if (c->asess) {
		if (op == ASESS_INFO && sfd == -1) return asess_info(c->asess, arg, size);
		return -EPERM;   /* no nesting, and nothing here to steer from inside */
	}
	if (op == ASESS_CREATE) return asess_create(arg, size);

	/* the file reference keeps s alive if a sibling closes sfd meanwhile */
	vfs_file_t *f = fget(c->fds, sfd);
	if (!f) return -EBADF;
	long r = -9;
	if (f->inode && f->inode->fops == &sfd_fops) {
		asess_t *s = f->inode->priv;
		r = op == ASESS_SPAWN ? asess_spawn(s)
		  : op == ASESS_INFO  ? asess_info(s, arg, size) : -22;
	}
	fput(f);
	return r;
}
