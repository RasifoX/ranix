/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── process lifecycle ────────────────────────────────────────────────────────
 * Creating processes (proc_create / proc_exec for kernel tasks, proc_fork /
 * proc_clone_thread for the clone family), tearing them down
 * (task_exit), and reaping (proc_find_zombie, the wait helpers, proc_reap).
 * Looking up a process by pid lives here too. The scheduling mechanics these
 * lean on — runqueues, alloc_pid, schedule() — stay in sched.c.
 *
 * Compiled as part of sched.c (textual include): the scheduler statics
 * (proctab, sched_lock, alloc_pid, runqueue_add, kstack_order_val) are in scope.
 * ───────────────────────────────────────────────────────────────────────── */

_Static_assert(sizeof(process_t) <= (PAGE_SIZE << PCB_ORDER),
               "process_t exceeds its PCB allocation (raise PCB_ORDER)");

static spinlock_t sighand_lock;

/* p->cmdline and its length change together, under this lock: an exec replaces
 * them while /proc/<pid>/cmdline is read or another thread forks. */
static spinlock_t cmdline_lock = SPINLOCK_INIT;

static void proc_cmdline_swap(process_t *p, char *text, uint32_t len)
{
	uint64_t f = spin_lock_irq(&cmdline_lock);
	char *old = p->cmdline;
	p->cmdline = text;
	p->cmdline_len = len;
	spin_unlock_irq(&cmdline_lock, f);
	kfree(old);
}

static void proc_cmdline_free(process_t *p)
{
	proc_cmdline_swap(p, NULL, 0);
}

/* p's argv block, at most sz bytes of it in buf: its length, 0 when there is none */
uint32_t proc_get_cmdline(process_t *p, char *buf, size_t sz)
{
	uint64_t f = spin_lock_irq(&cmdline_lock);
	uint32_t n = p->cmdline ? p->cmdline_len : 0;
	if (n > sz) n = (uint32_t)sz;
	if (n) memcpy(buf, p->cmdline, n);
	spin_unlock_irq(&cmdline_lock, f);
	return n;
}

/* what a PCB still owns when it is freed, with no /proc reader left on it */
static void proc_free_parts(process_t *p)
{
	proc_cmdline_free(p);
	groups_set(p, NULL);
	arch_task_release(p);
}

#define PROC_CMDLINE_MAX 4096   /* Linux caps /proc/<pid>/cmdline at the arg page */

void proc_set_cmdline(process_t *p, const char *block, uint32_t len)
{
	if (len > PROC_CMDLINE_MAX) len = PROC_CMDLINE_MAX;
	char *copy = block && len ? kmalloc(len) : NULL;
	if (copy) memcpy(copy, block, len);
	proc_cmdline_swap(p, copy, copy ? len : 0);
}

sighand_t *sighand_alloc(sighand_t *copy_from)
{
	sighand_t *sh = kmalloc(sizeof(*sh));
	if (!sh) return NULL;
	if (copy_from) memcpy(sh->actions, copy_from->actions, sizeof(sh->actions));
	else           memset(sh->actions, 0, sizeof(sh->actions));
	sh->refcount = 1;
	sh->autoreap_zombies = 0;
	return sh;
}

sighand_t *sighand_get(sighand_t *sh)
{
	if (sh) {
		uint64_t f = spin_lock_irq(&sighand_lock);
		sh->refcount++;
		spin_unlock_irq(&sighand_lock, f);
	}
	return sh;
}

void sighand_put(sighand_t *sh)
{
	if (!sh) return;
	uint64_t f = spin_lock_irq(&sighand_lock);
	int r = --sh->refcount;
	spin_unlock_irq(&sighand_lock, f);
	if (r == 0) kfree(sh);
}

pid_t proc_create(const char *name, void (*fn)(void))
{
	void *pcb_phys = buddy_alloc(PCB_ORDER);
	if (!pcb_phys) return -1;
	process_t *p = (process_t *)PHYS_TO_VIRT(pcb_phys);
	memset(p, 0, sizeof(*p));
	p->cred_guard = (mutex_t)MUTEX_INIT;
	p->sighand = sighand_alloc(NULL);
	if (!p->sighand) { buddy_free(VIRT_TO_PHYS(p), PCB_ORDER); return -1; }
	p->magic = PROC_MAGIC;
	p->start_tick = kernel_ticks;
	p->start_boot_ns = clock_boottime_ns();

	/* Nobody's child and root's, whoever's call it is that needs the thread
	 * (Linux: kthreadd's). As a child of that program it never exits: the
	 * program's wait() for its last child would not return. */
	p->ppid  = 0;
	p->state = PROC_READY;
	p->uid   = 0;
	p->gid   = 0;
	p->entry = fn;
	p->kthread = 1;   /* until an exec makes it a program (init) */
	p->ticks_remaining = sched_quantum_val;

	proc_set_comm(p, name);

	p->kstack = kstack_alloc();
	if (!p->kstack) {
		buddy_free(VIRT_TO_PHYS(p), PCB_ORDER);
		return -1;
	}

	p->fds = fd_table_create();
	p->fs  = fs_new();

	uint8_t *sp_top = kstack_top(p);
	arch_context_t *ctx = (arch_context_t *)(sp_top - sizeof(arch_context_t));
	arch_context_init(ctx, fn, (uint64_t)sp_top);
	p->ctx = ctx;

	uint64_t f = spin_lock_irq(&sched_lock);
	int pid = alloc_pid();
	if (pid < 0) {
		spin_unlock_irq(&sched_lock, f);
		kstack_free(p->kstack);
		buddy_free(VIRT_TO_PHYS(p), PCB_ORDER);
		return -1;
	}
	p->pid  = pid;
	p->tgid = pid;
	p->pgrp = pid;
	task_enlist(p);
	runqueue_add(p);
	proctab_set(pid, p);
	pidns_attach(p, &init_pid_ns, pid);
	spin_unlock_irq(&sched_lock, f);
	return p->pid;
}

/* A reader without a lock (/proc, a trace) may see a mix of two names, never
 * one without its end: the last byte is never anything but NUL. */
void proc_set_comm(process_t *p, const char *name)
{
	int n = 0;
	while (n < TASK_COMM_LEN - 1 && name[n]) { p->name[n] = name[n]; n++; }
	memset(p->name + n, 0, TASK_COMM_LEN - n);
}

/* The first user task's ids: the creator's. suid/sgid become the new
 * euid/egid (no setuid bit here); as root it gets every capability. */
static void init_creds(process_t *p, const process_t *current)
{
	p->uid  = current->uid;
	p->euid = current->euid;
	p->suid = current->euid; /* suid = euid after exec */
	p->gid  = current->gid;
	p->egid = current->egid;
	p->sgid = current->egid;
	/* init (PID 1) runs as root with full capabilities */
	if (p->euid == 0) {   /* as Linux's init: inheritable empty, the rest whole */
		p->cap_permitted   = CAP_FULL;
		p->cap_effective   = CAP_FULL;
		p->cap_inheritable = 0;
	}
}

/* name is the image's full path: comm is its basename, exe_path the whole
 * path (glibc readlinks /proc/self/exe and asserts it is absolute). */
static void init_names(process_t *p, const char *name)
{
	const char *base = name;
	for (const char *s = name; *s; s++) if (*s == '/') base = s + 1;
	proc_set_comm(p, base);
	if (name[0] == '/') {
		int el = 0;
		while (name[el] && el < PROC_NAME_MAX - 1) { p->exe_path[el] = name[el]; el++; }
		p->exe_path[el] = '\0';
	}
}

/* Dynamically linked init: load its interpreter (ld.so) and enter that
 * instead — the loader relocates the image and jumps to the real entry,
 * which it reads from AT_ENTRY. Same contract execve(2) honours.
 * Nothing changes if it cannot be loaded. */
static void init_load_interp(process_t *p, const elf_info_t *ei, uint64_t *jump_entry,
                             uint64_t *at_base)
{
	vfs_stat_t ist = {0};
	if (vfs_stat(ei->interp, &ist) == 0 && ist.size > 0) {
		uint8_t *ibuf = kmalloc(ist.size);
		if (ibuf) {
			int ifd = vfs_open(ei->interp, O_RDONLY, 0);
			if (ifd >= 0) {
				vfs_kread_fd(ifd, ibuf, ist.size);
				vfs_close(ifd);
				elf_info_t ii = {0};
				if (elf_load(p->vm, ibuf, (size_t)ist.size, p->vm->mmap_next, &ii) == 0) {
					*jump_entry  = ii.entry;
					*at_base     = p->vm->mmap_next;
					p->vm->mmap_next = (ii.load_end + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
				}
			}
			kfree(ibuf);
		}
	}
}

/* ranix.uname=linux: uname -s says "Linux" to init and so to all it starts. An
 * installed distribution is written for that name (CMake takes any other for an
 * unknown system); its boot entry asks for it (scripts/grub/40_ranix). */
static int init_uname_linux(void)
{
	char v[8];
	if (!cmdline_get("ranix.uname", v, sizeof v)) return 0;
	if (strcmp(v, "linux") == 0) return 1;
	if (strcmp(v, "ranix")) kprintf(KERN_WARN "ranix.uname=%s: only linux and ranix are known; taking ranix\n", v);
	return 0;
}

/* argv NULL: { name }. stack builds the initial stack, for which exec's code is
 * a layer above this one. */
pid_t proc_exec_argv(const char *name, const void *elf_data, size_t elf_len, const char *const *argv,
                     proc_stack_fn stack)
{
	void *pcb_phys = buddy_alloc(PCB_ORDER);
	if (!pcb_phys) return -1;
	process_t *p = (process_t *)PHYS_TO_VIRT(pcb_phys);
	memset(p, 0, sizeof(*p));
	p->cred_guard = (mutex_t)MUTEX_INIT;
	p->magic = PROC_MAGIC;
	p->start_tick = kernel_ticks;
	p->start_boot_ns = clock_boottime_ns();
	p->uname_linux = init_uname_linux();
	p->sighand = sighand_alloc(NULL);
	if (!p->sighand) { buddy_free(VIRT_TO_PHYS(p), PCB_ORDER); return -1; }

	process_t *current = task_current();
	p->ppid  = current->pid;
	p->state = PROC_READY;
	init_creds(p, current);

	init_names(p, name);

	p->vm = vm_create();
	if (!p->vm) goto fail;

	elf_info_t ei = {0};
	if (elf_load(p->vm, elf_data, elf_len, 0, &ei) != 0) {
		kprintf(KERN_WARN "init: elf_load failed\n");
		goto fail;
	}

	p->vm->brk      = ei.load_end;
	p->vm->start_brk = ei.load_end;
	p->vm->mmap_next    = ARCH_USER_MMAP_BASE;
	p->vm->huge1g_next  = HUGE1G_VA_BASE;
	p->reaped       = 0;

	uint64_t jump_entry = ei.entry;
	uint64_t at_base    = 0;
	if (ei.interp[0]) init_load_interp(p, &ei, &jump_entry, &at_base);

	uint64_t sp;
	if (stack(p, name, argv, &ei, at_base, &sp)) goto fail;

	p->kstack = kstack_alloc();
	if (!p->kstack) goto fail;

	uint8_t *ksp = kstack_top(p);
	arch_context_t *ctx = (arch_context_t *)(ksp - sizeof(arch_context_t));

	arch_context_init_user(ctx, jump_entry, sp);
	arch_fpu_init(p);   /* loaded when it is first switched to */
	p->ctx = ctx;

	p->fds = fd_table_create();
	/* pid 1 is handed fd 0/1/2 = /dev/console by the kernel — a
	 * freestanding C runtime (glibc) assumes the standard descriptors already
	 * exist and aborts otherwise. */
	if (p->fds) {
		mode_t um = fs_umask_of((struct process *)current);
		vfs_open_fds(p->fds, p->euid, p->egid, um, "/dev/console", O_RDONLY, 0);
		vfs_open_fds(p->fds, p->euid, p->egid, um, "/dev/console", O_WRONLY, 0);
		vfs_open_fds(p->fds, p->euid, p->egid, um, "/dev/console", O_WRONLY, 0);
	}
	/* the creator's root (chroot survives exec), cwd and umask */
	p->fs = fs_copy(current->fs);
	if (!p->fs) goto fail;
	fs_settle(p->fs);

	{
		uint64_t f = spin_lock_irq(&sched_lock);
		int pid = proctab[1] ? alloc_pid() : 1;
		if (pid < 0) {
			spin_unlock_irq(&sched_lock, f);
			goto fail;
		}
		cgroup_can_fork(current->cgroup);   /* the root has no limit, so this holds */
		cgroup_fork_attach(p, current->cgroup);
		p->pid  = pid;
		p->tgid = pid;
		p->pgrp = pid;
		task_enlist(p);
		runqueue_add(p);
		proctab_set(pid, p);
		vm_space_add(p->vm);
		pidns_attach(p, &init_pid_ns, pid);
		spin_unlock_irq(&sched_lock, f);
	}
	return p->pid;

fail:
	if (p->vm) vm_destroy(p->vm);
	fd_table_put(p->fds);
	fs_put(p->fs);
	sighand_put(p->sighand);
	if (p->kstack) kstack_free(p->kstack);
	proc_free_parts(p);
	buddy_free(VIRT_TO_PHYS(p), PCB_ORDER);
	return -1;
}

static void reap_dead_threads(void);

/* CLONE_FS: the same root, cwd and umask as the parent; else a copy of them. */
static fs_struct_t *task_fs_for_child(process_t *parent, int share)
{
	return share && parent->fs ? fs_get(parent->fs) : fs_copy(parent->fs);
}

/* What a new task carries over from its creator besides ids, memory, files and
 * its place in the file tree: the same for fork and for a new thread. */
#define CLONE_IO_ 0x80000000ULL

/* Linux's io_context, as far as kcmp(KCMP_IO) can tell: made lazily (two tasks
 * without one compare equal), shared by CLONE_IO. */
static void io_ctx_for_child(process_t *child, process_t *parent, uint64_t clone_flags)
{
	static uint64_t next_io_id;
	if (!(clone_flags & CLONE_IO_)) return;
	if (!parent->io_id) parent->io_id = __atomic_add_fetch(&next_io_id, 1, __ATOMIC_RELAXED);
	child->io_id = parent->io_id;
}

static void copy_task_state(process_t *child, process_t *parent, uint64_t clone_flags)
{
	io_ctx_for_child(child, parent, clone_flags);
	memcpy(child->exe_path, parent->exe_path, sizeof(child->exe_path));
	memcpy(child->saved_auxv, parent->saved_auxv, sizeof(child->saved_auxv));
	child->saved_auxv_len = parent->saved_auxv_len;
	child->env_start = parent->env_start;
	child->env_end   = parent->env_end;

	/* a new task runs the same image: inherit the parent's argv so
	 * /proc/<pid>/cmdline (ps full command) reflects the real command line. */
	uint32_t cl = parent->cmdline_len;
	if (cl) {
		child->cmdline = kmalloc(cl);
		if (child->cmdline) child->cmdline_len = proc_get_cmdline(parent, child->cmdline, cl);
	}
	child->oom_score_adj = parent->oom_score_adj;
	child->coredump_filter_x = parent->coredump_filter_x;
	/* CLONE_SYSVSEM: one SEM_UNDO list for both, as threads have; else none
	 * (a new thread takes the group's after this, in proc_clone_thread_ex) */
	child->semundo = (clone_flags & 0x00040000) ? sem_undo_share(parent, 1) : NULL;
	child->uname_linux   = parent->uname_linux;
	child->ctty          = parent->ctty;
	child->ctty_fops     = parent->ctty_fops;
}

/* The child gets its own (COW) address space, so deep-copy the parent space's
 * VMA list into the child space. Threads share a space and thus its VMAs;
 * only this fork-a-new-space path duplicates them. Read the parent list under
 * its fault_lock so a sibling thread's concurrent mmap/munmap can't tear it.
 * -1: out of memory. */
static int fork_copy_vmas(process_t *child, process_t *parent)
{
	uint64_t vlf = spin_lock_irq(&parent->vm->fault_lock);
	for (vma_t *v = parent->vm->vmas; v; v = v->next) {
		if (v->flags & VMA_DONTFORK) continue;   /* MADV_DONTFORK: not the child's (vm_copy left it out) */
		vma_t *nv = kmalloc(sizeof(*nv));
		if (!nv) { spin_unlock_irq(&parent->vm->fault_lock, vlf); return -1; }
		*nv = *v;
		nv->file = NULL;
		/* the child's copy of a private anonymous region shares its pages'
		 * origin with the parent's: as Linux (find_mergeable_anon_vma, LTP
		 * vma01), a region the child maps beside it stays apart */
		if ((nv->flags & VMA_ANON) && !(nv->flags & VMA_SHARED)) nv->flags |= VMA_NOMERGE;
		if (v->file) vma_file_attach(nv, v->file);
		vma_link_locked(child->vm, nv);   /* the child's space is not yet shared: no lock of its own needed */
		child->vm->map_count++;
	}
	spin_unlock_irq(&parent->vm->fault_lock, vlf);
	return 0;
}

/* A new task's first frame: the parent's syscall frame returning 0 (from
 * clone, for a thread), on the stack the caller gave if any. */
static void new_task_ctx(process_t *child, process_t *parent, uint64_t newsp)
{
	uint8_t *ksp = kstack_top(child);
	arch_context_t *cctx = (arch_context_t *)(ksp - sizeof(arch_context_t));
	memcpy(cctx, parent->in_syscall ? parent->uctx : parent->ctx, sizeof(arch_context_t));   /* a sleep moves ctx */
	/* the FPU as the parent has it now: in the registers if it is running here */
	if (parent == task_current()) arch_fpu_save(parent);
	memcpy(child->fpu, parent->fpu, sizeof child->fpu);
	child->step_tf = parent->step_tf;   /* it came with the frame */
	CTX_SYSCALL_RET(cctx, 0);
	/* clone/vfork with an explicit child stack (e.g. glibc posix_spawn passes
	 * CLONE_VM|CLONE_VFORK + a stack): the child must run on it, not inherit
	 * the parent's SP, or the two corrupt each other's frames. */
	if (newsp) {
		CTX_SP(cctx) = newsp;
	}
	child->ctx = cctx;
}

/* The child's namespaces: new ones for the CLONE_NEW* flags, else the
 * parent's. -1: out of memory (the caller releases what was taken). */
static int fork_namespaces(process_t *child, process_t *parent, uint64_t clone_flags)
{
	/* the user namespace first: the others made with it belong to it */
	if (clone_flags & CLONE_NEWUSER) {
		child->user_ns = user_ns_create_child(parent);
		if (!child->user_ns) return -1;
		child->cap_effective = child->cap_permitted = CAP_FULL;
	} else {
		child->user_ns = user_ns_get(parent->user_ns);
	}
	if (clone_flags & CLONE_NEWUTS) {
		child->uts_ns = uts_ns_clone(parent->uts_ns, child->user_ns);
		if (!child->uts_ns) return -1;
	} else {
		child->uts_ns = uts_ns_get(parent->uts_ns);
	}
	if (clone_flags & CLONE_NEWIPC) {
		child->ipc_ns = ipc_ns_clone(parent->ipc_ns);
		if (!child->ipc_ns) return -1;
	} else {
		child->ipc_ns = ipc_ns_get(parent->ipc_ns);
	}
	/* a pending time ns (from the parent's unshare) applies to its children */
	child->time_ns = parent->time_ns_new
	               ? time_ns_get(parent->time_ns_new)
	               : time_ns_get(parent->time_ns);
	/* CLONE_NEWNS: the child's own copy of the mount table, as unshare makes */
	if (clone_flags & CLONE_NEWNS) {
		child->mnt_ns = mnt_ns_clone(parent->mnt_ns, child->user_ns);
		if (!child->mnt_ns) return -1;
		fs_enter_mnt_ns(child->fs, child->mnt_ns);
	} else {
		child->mnt_ns = mnt_ns_get(parent->mnt_ns);
	}
	if (clone_flags & CLONE_NEWNET) {
		child->net_ns = net_ns_create(child->user_ns);
		if (!child->net_ns) return -1;
	} else {
		child->net_ns = net_ns_get(parent->net_ns);
	}
	child->cgroup_ns = (clone_flags & CLONE_NEWCGROUP)
	                 ? cgroup_ns_create()
	                 : cgroup_ns_get(parent->cgroup_ns);
	return 0;
}

/* Make the child a task: charge it, give it a pid, put it on the lists and the
 * run queue, all under sched_lock. Returns its pid as the caller sees it, or
 * -EAGAIN/-ENOMEM with nothing published. */
#define CLONE_PARENT 0x00008000   /* the child is the caller's sibling */

/* why a new child does not run yet: its tid goes into its memory; it may have pages a
 * file had when they were copied, and has no more */
#define HOLD_CTID   1
#define HOLD_FORGET 2

static pid_t fork_publish(process_t *child, process_t *parent, struct asess *enter,
                          pid_namespace_t *target_pidns, int *hold)
{
	pid_t ret;
	uint64_t f = spin_lock_irq(&sched_lock);
	/* a parent being killed makes no child (Linux copy_process: fatal signal
	 * pending, ERESTARTNOINTR): cgroup.kill's walk holds this lock, and a child
	 * published after it would outlive the kill */
	if (parent->sig_pending & SIG_BIT(SIGKILL)) {
		spin_unlock_irq(&sched_lock, f);
		return -EINTR;
	}
	if (target_pidns->dead) {   /* its init is gone (pid_namespaces(7)) */
		spin_unlock_irq(&sched_lock, f);
		return -ENOMEM;
	}
	/* Charged under sched_lock, with the publish below: proc_move_cgroup
	 * holds it too, so parent->cgroup cannot change between the two. */
	if (asess_fork(child, parent, enter) != 0) {
		spin_unlock_irq(&sched_lock, f);
		return -EAGAIN;
	}
	void *cg = enter ? asess_cgroup(enter) : parent->fork_into_cg ? parent->fork_into_cg : parent->cgroup;
	if (cgroup_can_fork(cg) != 0) {
		asess_fork_cancel(child);
		spin_unlock_irq(&sched_lock, f);
		return -EAGAIN;
	}
	int pid = alloc_pid();
	if (pid < 0) {
		asess_fork_cancel(child);
		cgroup_cancel_fork(cg);
		spin_unlock_irq(&sched_lock, f);
		return -ENOMEM;
	}
	cgroup_fork_attach(child, cg);
	child->pid  = pid;
	child->tgid = pid;
	child->vfork_waiter  = parent->vfork_pending ? parent->pid : 0;
	child->vfork_pending = 0;
	child->pgrp = enter ? pid : parent->pgrp;
	if (enter) child->sid = pid;
	if (child->ppid != parent->tgid) child->ppid = parent->ppid;   /* CLONE_PARENT: it may have changed since */
	seccomp_fork(child, parent);
	task_enlist(child);
	if (parent->fork_pidfd) pidfd_bind(parent->fork_pidfd, child);
	ptrace_follow_fork(parent, child);
	if (child->vm != parent->vm) {   /* a vfork child's is on the list already */
		vm_space_add(child->vm);
		if (vm_file_walks() != child->vm->file_walks) *hold |= HOLD_FORGET;
	}
	if (!*hold) runqueue_add(child);   /* hold: the caller still has to do with the child's memory */
	proctab_set(pid, child);
	pidns_attach(child, target_pidns, pid);
	/* setns can aim a child at a pid ns the parent cannot see */
	ret = task_pid_nr_ns(child, current_pid_ns());
	if (!ret) ret = pid;
	spin_unlock_irq(&sched_lock, f);
	return ret;
}

/* one task's own part of what proc_rusage_counts gives; under sched_lock */
static void rusage_add(uint64_t c[7], task_io_t *io, const process_t *t)
{
	c[0] += t->min_flt; c[1] += t->maj_flt; c[2] += t->nvcsw; c[3] += t->nivcsw;
	if (t->maxrss_kb > c[4]) c[4] = t->maxrss_kb;
	c[5] += t->utime_ticks; c[6] += t->stime_ticks;
	task_io_add(io, &t->io);
}

void proc_rusage_counts(process_t *p, int thread_only, uint64_t out[7], task_io_t *io)
{
	uint64_t c[7] = { 0 };
	task_io_t tio = { 0 };
	uint64_t f = spin_lock_irq(&sched_lock);
	if (thread_only) rusage_add(c, &tio, p);
	else for_each_group_task(t, p->tgid) {
		rusage_add(c, &tio, t);
		if (t->pid != t->tgid) continue;
		c[0] += t->dead_min_flt; c[1] += t->dead_maj_flt; c[2] += t->dead_nvcsw; c[3] += t->dead_nivcsw;
		c[5] += t->dead_utime_ticks; c[6] += t->dead_stime_ticks;
		task_io_add(&tio, &t->dead_io);
	}
	spin_unlock_irq(&sched_lock, f);
	if (out) memcpy(out, c, sizeof c);
	if (io) *io = tio;
}

/* Release what a half-made forked child holds (not the PCB, not its pid ns). */
/* A SEM_UNDO list made now is the whole thread group's: set it on every live
 * task of p's group that has none (sem_lock held by the caller, then sched_lock). */
int proc_group_set_semundo(process_t *p, struct sem_undo_list *l)
{
	int n = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for_each_group_task(t, p->tgid)
		if (!t->semundo && t->state != PROC_DEAD && t->state != PROC_ZOMBIE) {
			t->semundo = l;
			n++;
		}
	spin_unlock_irq(&sched_lock, f);
	return n;
}

static void fork_undo(process_t *child)
{
	landlock_put(child->landlock);   /* copy_creds took a reference */
	child->landlock = NULL;
	keys_release(child);
	fs_put(child->fs);
	proc_free_parts(child);
	if (child->vm)     vm_destroy(child->vm);
	fd_table_put(child->fds);   /* the caller's own with CLONE_FILES */
	sighand_put(child->sighand);
	if (child->kstack) kstack_free(child->kstack);
	if (child->uts_ns) uts_ns_put(child->uts_ns);
	if (child->ipc_ns) ipc_ns_put(child->ipc_ns);
	if (child->time_ns) time_ns_put(child->time_ns);
	if (child->mnt_ns) mnt_ns_put(child->mnt_ns);
	if (child->user_ns) user_ns_put(child->user_ns);
	if (child->net_ns) net_ns_put(child->net_ns);
	if (child->cgroup_ns) cgroup_ns_put(child->cgroup_ns);
	if (child->semundo) sem_undo_put(child);   /* a CLONE_SYSVSEM hold it never used */
}

/* CLONE_CHILD_SETTID on a fork: the tid goes into the child's own copy of
 * memory (breaking COW there, not in ours), then the held child may run */
static void fork_start_held(process_t *child, uint32_t *ctid, int hold)
{
	if (hold & HOLD_FORGET) vm_file_pages_forget(child->vm);
	if (hold & HOLD_CTID) {
		uint32_t v = (uint32_t)task_vpid(child);
		vm_access_remote(child->vm, (uint64_t)(uintptr_t)ctid, &v, sizeof(v), VM_REMOTE_WRITE | VM_REMOTE_PLAIN);
	}
	uint64_t f = spin_lock_irq(&sched_lock);
	runqueue_add(child);
	spin_unlock_irq(&sched_lock, f);
}

/* The child's exit signal, as Linux copy_process: a CLONE_PARENT sibling's
 * comes from the caller's own (its new parent hears what it would have);
 * clone(2)/clone3 with no signal, or none valid, sends nothing; every other
 * fork sends SIGCHLD (0). */
/* The child's fd table: the parent's one with CLONE_FILES (Linux), else a
 * copy, which may not hold an fd past fs.nr_open (EMFILE, as dup_fd). */
static long fork_fds(process_t *child, process_t *parent, uint64_t clone_flags)
{
	if (clone_flags & CLONE_FILES) child->fds = fd_table_get(parent->fds);
	else if (fd_table_over_nr_open(parent->fds)) return -EMFILE;
	else child->fds = fd_table_copy(parent->fds);
	return child->fds ? 0 : -ENOMEM;
}

static uint8_t fork_exit_signal(process_t *parent, uint64_t clone_flags)
{
	if (clone_flags & CLONE_PARENT) return parent->exit_signal;
	if (!(clone_flags & CLONE_KEXITSIG)) return 0;
	unsigned es = (unsigned)(clone_flags & 0xff);
	return (es == 0 || es > NSIG) ? EXIT_SIG_NONE : es == SIGCHLD ? 0 : (uint8_t)es;
}

/* The exec generation, as Linux copy_process: the child is of its parent's,
 * and the parent it reports to is the caller, or with CLONE_PARENT (or for a
 * thread) the caller's own parent, whose generation the caller recorded. */
static void fork_exec_ids(process_t *child, process_t *parent, int sibling)
{
	child->self_exec_id   = parent->self_exec_id;
	child->parent_exec_id = sibling ? parent->parent_exec_id : parent->self_exec_id;
}

/* What a forked address space carries over besides its pages: they stay
 * charged where they are, its page tables are new, and so are the copies
 * vm_copy made of pinned pages; the membarrier registrations, as Linux's dup_mm. */
static void fork_vm_carry(vm_space_t *child, const vm_space_t *parent)
{
	child->start_brk = parent->start_brk;
	child->stack_top = parent->stack_top;
	child->vdso = parent->vdso;
	child->membarrier_reg = parent->membarrier_reg;
	child->dumpable_x = parent->dumpable_x;
	child->exe_file = parent->exe_file;
	if (child->exe_file) atomic_fetch_add32((volatile uint32_t *)&child->exe_file->refcount, 1);
}

/* The clone flags a caller may not use: 0, or the error. Checked in do_fork,
 * not in the syscall gate: clone3 passes its flags in user memory, which
 * another thread can change after a gate has read them. */
static long fork_flags_refused(process_t *parent, uint64_t clone_flags, struct asess *enter)
{
	if (parent->asess && (clone_flags & ASESS_CLONE_DENIED)) return -EPERM;
	/* the low byte of clone flags is the exit signal, not CLONE_NEWTIME */
	if (!enter && !may_create_ns(parent, clone_flags & ~0xffUL)) return -EPERM;
	if (clone_flags & CLONE_NEWUSER) {
		int e = user_ns_may_create(parent);
		if (e) return e;
	}
	/* a shared root and cwd would reach across the new mount namespace (Linux EINVAL) */
	if ((clone_flags & (CLONE_NEWNS | CLONE_FS)) == (CLONE_NEWNS | CLONE_FS)) return -EINVAL;
	/* init has no parent to give a sibling to (Linux EINVAL) */
	if ((clone_flags & CLONE_PARENT) && parent->tgid == 1) return -EINVAL;
	return 0;
}

/* A copy of the parent's address space for the child. map_lock held. */
static int fork_copy_space(process_t *child, process_t *parent, void *cg)
{
	uint32_t walks = vm_file_walks_done();
	child->vm = vm_copy(parent->vm);
	if (!child->vm) return -ENOMEM;
	child->vm->file_walks = walks;
	fork_vm_carry(child->vm, parent->vm);
	long pt = child->vm->fork_tables ? child->vm->fork_tables * (long)PAGE_SIZE : parent->vm->pt_charged;
	if (cgroup_charge_fork(child->vm, cg, pt + child->vm->fork_copied * (long)PAGE_SIZE, pt) != 0) return -ENOMEM;
	cgroup_note_mapped(child->vm, child->vm->fork_shared * (long)PAGE_SIZE);
	return fork_copy_vmas(child, parent) ? -ENOMEM : 0;
}

/* The child's memory: with CLONE_VM the parent's own (vfork, posix_spawn: the
 * parent sleeps, so its stack has one user at a time), else a copy of it, charged
 * to cg. Outside sched_lock: vm_copy flushes TLBs. 0 or -ENOMEM; what is there by
 * then goes in fork_undo. */
static int fork_memory(process_t *child, process_t *parent, uint64_t clone_flags, void *cg)
{
	if (clone_flags & CLONE_VM) {
		child->vm = vm_get(parent->vm);
		return child->vm ? 0 : -ENOMEM;
	}
	/* the pages and the regions are copied one after the other: under map_lock no
	 * sibling moves or replaces a mapping between the two */
	mutex_lock(&parent->vm->map_lock);
	int r = fork_copy_space(child, parent, cg);
	mutex_unlock(&parent->vm->map_lock);
	return r;
}

static pid_t do_fork(uint64_t clone_flags, uint64_t newsp, struct asess *enter, uint32_t *ctid)
{
	reap_dead_threads();
	process_t *parent = task_current();
	long err = fork_flags_refused(parent, clone_flags, enter);
	if (err) return (pid_t)err;
	err = -12;   /* out of memory, not the EPERM a bare -1 would read as */
	arch_save_tls(parent);

	/* RLIMIT_NPROC: a non-root caller may not exceed its soft cap on live
	 * processes owned by its real uid. Only enforced once the limit is set
	 * (rlim_set), so the default stays unbounded; root is exempt. */
	if (parent->uid != 0 && parent->rlim_set &&   /* Linux: root's real uid, or the capabilities */
	    !capable_task(parent, CAP_SYS_RESOURCE) && !capable_task(parent, CAP_SYS_ADMIN)) {
		uint64_t cap = parent->rlim_cur[RLIMIT_NPROC];
		if (cap != (uint64_t)-1 && (uint64_t)proc_count_uid(parent->uid) >= cap)
			return -EAGAIN;
	}

	void *pcb_phys = buddy_alloc(PCB_ORDER);
	if (!pcb_phys) return -ENOMEM;
	process_t *child = (process_t *)PHYS_TO_VIRT(pcb_phys);
	memset(child, 0, sizeof(*child));
	child->cred_guard = (mutex_t)MUTEX_INIT;
	child->magic = PROC_MAGIC;
	child->start_tick = kernel_ticks;
	child->start_boot_ns = clock_boottime_ns();

	/* pick the child's pid namespace: a fresh one for clone(CLONE_NEWPID), the
	 * parent's pending ns (unshare CLONE_NEWPID), else the parent's own. */
	pid_namespace_t *target_pidns;
	int owns_pidns = 0;
	if (clone_flags & CLONE_NEWPID) {
		target_pidns = pid_ns_create_child(parent->pid_ns ? parent->pid_ns : &init_pid_ns);
		if (!target_pidns) { buddy_free(VIRT_TO_PHYS(child), PCB_ORDER); return -ENOMEM; }
		owns_pidns = 1;
	} else {
		target_pidns = parent->pid_ns_new ? parent->pid_ns_new
		             : (parent->pid_ns ? parent->pid_ns : &init_pid_ns);
	}

	/* a child belongs to the group, not the thread; CLONE_PARENT makes it a
	 * sibling: the caller's parent gets it (and its SIGCHLD, and reaps it) */
	child->ppid      = (clone_flags & CLONE_PARENT) ? parent->ppid : parent->tgid;
	child->pgrp      = parent->pgrp;
	child->sid       = parent->sid;
	child->state     = PROC_READY;
	copy_creds(child, parent);   /* pdeathsig is NOT inherited */
	keys_fork(child, parent, 0);
	child->exit_signal = fork_exit_signal(parent, clone_flags);
	fork_exec_ids(child, parent, clone_flags & CLONE_PARENT);
	/* the child's slack, current and default, is the parent's current one */
	child->timer_slack = child->timer_slack_default = parent->timer_slack ? parent->timer_slack
	                                                : parent->timer_slack_default;
	child->mlock_future = parent->mlock_future;
	task_affinity_read(parent, &child->cpu_affinity);   /* another thread may be changing it */

	proc_set_comm(child, parent->name);

	if ((err = fork_memory(child, parent, clone_flags, enter ? asess_cgroup(enter) : parent->cgroup)) != 0) goto fail_early;
	if ((err = fork_fds(child, parent, clone_flags)) != 0) goto fail_early;
	err = -ENOMEM;
	child->fs = task_fs_for_child(parent, clone_flags & CLONE_FS);
	if (!child->fs) goto fail_early;
	copy_task_state(child, parent, clone_flags);

	child->sighand = (clone_flags & CLONE_SIGHAND) ? sighand_get(parent->sighand) : sighand_alloc(parent->sighand);
	if (!child->sighand) goto fail_early;
	child->sig_mask = parent->sig_mask;
	child->altstack = parent->altstack;   /* fork keeps it, and vfork; a thread starts without one */
	rseq_fork(child, parent, clone_flags);   /* so does the rseq area; a thread registers its own */

	child->kstack = kstack_alloc();
	if (!child->kstack) goto fail_early;

	new_task_ctx(child, parent, newsp);
	child->tls_base        = parent->tls_base;
	child->user_gs_base    = parent->user_gs_base;
	if (fork_namespaces(child, parent, clone_flags)) goto fail_early;
	child->ticks_remaining = sched_quantum_val;
	sched_fork_share(child, parent);

	if (enter) {
		err = asess_prepare_child(child, enter);
		if (err) goto fail_early;
		err = -12;
	}

	int hold = ctid ? HOLD_CTID : 0;
	pid_t ret = fork_publish(child, parent, enter, target_pidns, &hold);
	if (ret < 0) { err = ret; goto fail_early; }
	if (owns_pidns) pid_ns_put(target_pidns);   /* child holds its own ref now */
	if (hold) fork_start_held(child, ctid, hold);
	return ret;

fail_early:
	fork_undo(child);
	if (owns_pidns) pid_ns_put(target_pidns);
	buddy_free(VIRT_TO_PHYS(child), PCB_ORDER);
	return err;
}

pid_t proc_fork(uint64_t clone_flags, uint64_t newsp)
{
	return do_fork(clone_flags, newsp, NULL, NULL);
}

pid_t proc_fork_settid(uint64_t clone_flags, uint64_t newsp, uint32_t *ctid)
{
	return do_fork(clone_flags, newsp, NULL, ctid);
}

pid_t proc_fork_asess(struct asess *s)
{
	return do_fork(ASESS_CLONE_NS, 0, s, NULL);
}

/* A thread has no parent to collect it, and an exited one keeps its pid and PCB
 * until someone does. Every new task clears them, so they cannot pile up. */
static void reap_dead_threads(void)
{
	while (dead_threads) {
		uint64_t f = spin_lock_irq(&sched_lock);
		process_t *z = dead_threads;
		if (z) { z->reaped = 1; task_link_del(z, l_traced); }
		spin_unlock_irq(&sched_lock, f);
		if (!z) return;
		proc_reap(z);
	}
}

/* Free p's children that ended while it ignored SIGCHLD (task_exit marked them
 * autoreap; sched_retire_dead counted them once off their CPU). Called on p's
 * way back to user mode, so the zombie is gone by the time the parent looks:
 * Linux frees it in the child's exit. Their time is not the parent's. */
void proc_reap_auto(process_t *p)
{
	sighand_t *sh = p->sighand;
	while (sh && sh->autoreap_zombies > 0) {
		process_t *z = NULL;
		uint64_t f = spin_lock_irq(&sched_lock);
		for_each_kid(c, p->tgid)
			if (c->autoreap && c->state == PROC_ZOMBIE && !c->reaped) {
				z = c;
				break;
			}
		if (z) { z->reaped = 1; sh->autoreap_zombies--; }
		else sh->autoreap_zombies = 0;
		spin_unlock_irq(&sched_lock, f);
		if (!z) return;
		proc_reap(z);
	}
}

/* clone(CLONE_VM) without CLONE_THREAD: a process of its own that shares the
 * memory, the way a thread does, but has its own id group and its parent waits
 * for it. Set for the one clone in progress (the caller's syscall). */
pid_t proc_clone_thread_ex(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                           int as_process, int share_fs);

/* A new task (process or thread) runs as its creator does: nice, policy and
 * real-time priority, as Linux's sched_fork. With SCHED_RESET_ON_FORK it starts
 * as a normal task instead: a real-time one at nice 0, any other with its nice
 * raised to 0 if it was below; the flag is not passed on. Ranix started
 * every child at nice 0 and SCHED_NORMAL, so "nice make"
 * ran its compilers unniced. */
static void sched_fork(process_t *child, const process_t *parent)
{
	child->nice         = parent->nice;
	child->sched_policy = parent->sched_policy;
	child->rt_priority  = parent->rt_priority;
	if (parent->sched_reset_on_fork) {
		if (child->sched_policy == SCHED_FIFO || child->sched_policy == SCHED_RR) {
			child->sched_policy = SCHED_NORMAL;   /* and nice 0, whatever it was */
			child->rt_priority  = 0;
			child->nice         = 0;
		} else if (child->nice < 0) {
			child->nice = 0;
		}
	}
}

/* Who a new task is and what it may do, the same for fork and for a new thread:
 * one place, so the two paths cannot drift apart again (a thread once started
 * with unset, i.e. infinite, limits). */
void copy_creds(process_t *child, const process_t *parent)
{
	sched_fork(child, parent);   /* how it is scheduled, too */
	child->uid  = parent->uid;  child->euid = parent->euid; child->suid = parent->suid;
	child->gid  = parent->gid;  child->egid = parent->egid; child->sgid = parent->sgid;
	/* the filesystem ids too, as Linux copies the whole cred: a child of a
	 * setfsuid() caller opened files as its euid (LTP setfsuid04) */
	child->fsuid = parent->fsuid; child->fs_uid_set = parent->fs_uid_set;
	child->fsgid = parent->fsgid; child->fs_gid_set = parent->fs_gid_set;
	groups_set(child, groups_get((process_t *)parent));
	child->cap_permitted   = parent->cap_permitted;
	child->cap_effective   = parent->cap_effective;
	child->cap_inheritable = parent->cap_inheritable;
	child->cap_ambient     = parent->cap_ambient;
	child->cap_bset_dropped = parent->cap_bset_dropped;
	child->securebits      = parent->securebits;
	child->loginuid_inv    = parent->loginuid_inv;
	child->sessionid_inv   = parent->sessionid_inv;
	child->no_new_privs = parent->no_new_privs;   /* sticky */
	child->landlock = parent->landlock;           /* a domain only ever narrows */
	landlock_get(child->landlock);
	arch_task_fork(child, parent);                /* x86_64: the ioperm bitmap, shared */
	child->mdwe         = parent->mdwe;           /* irreversible */
	child->rlim_set     = parent->rlim_set;
	memcpy(child->rlim_cur, parent->rlim_cur, sizeof child->rlim_cur);
	child->xcpu_sent    = 0;   /* its own CPU time starts at 0 */
	memcpy(child->rlim_max, parent->rlim_max, sizeof child->rlim_max);
}

pid_t proc_clone_thread(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid)
{
	return proc_clone_thread_ex(newsp, tls, ctid, ptid, set_tid, 0, 1);
}

/* Make a new thread (or clone(CLONE_VM) process) a task: under sched_lock
 * charge it and give it a tid, then with no lock held write the tid where the
 * caller asked, then run it. The child is in the table but not on a run queue
 * in between (READY, which no wakeup touches), as fork holds its child for
 * CLONE_CHILD_SETTID. Returns the tid as the caller sees it, or
 * -EAGAIN/-ENOMEM with nothing published. */
static pid_t thread_publish(process_t *child, process_t *parent, int as_process,
                            uint32_t *ptid, uint32_t *set_tid)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (asess_fork(child, parent, NULL) != 0) {
		spin_unlock_irq(&sched_lock, f);
		return -EAGAIN;
	}
	void *born_cg = parent->fork_into_cg ? parent->fork_into_cg : parent->cgroup;   /* CLONE_INTO_CGROUP */
	if (cgroup_can_fork(born_cg) != 0) {
		asess_fork_cancel(child);
		spin_unlock_irq(&sched_lock, f);
		return -EAGAIN;
	}
	int pid = alloc_pid();
	if (pid < 0) {
		asess_fork_cancel(child);
		cgroup_cancel_fork(born_cg);
		spin_unlock_irq(&sched_lock, f);
		return -ENOMEM;
	}
	cgroup_fork_attach(child, born_cg);
	child->pid  = pid;
	child->tgid = as_process ? pid : parent->tgid;
	child->ppid = as_process ? parent->tgid : parent->ppid;   /* a thread has the group's parent; asked under the lock that changes it */
	if (parent->group_exiting) {   /* created behind task_group_exit's walk */
		child->group_exiting = 1;
		child->exit_code     = parent->exit_code;
		child->killed_by_sig = parent->killed_by_sig;
		child->sig_pending  |= SIG_BIT(SIGKILL);
	}
	seccomp_fork(child, parent);
	task_enlist(child);
	if (parent->fork_pidfd) pidfd_bind(parent->fork_pidfd, child);
	proctab_set(pid, child);
	pidns_attach(child, parent->pid_ns ? parent->pid_ns : &init_pid_ns, pid);
	pid_t vtid = task_vpid(child);
	spin_unlock_irq(&sched_lock, f);
	/* Write the real child TID before the child is runnable, for the flags
	 * that demand it at creation: CLONE_PARENT_SETTID (*ptid) and
	 * CLONE_CHILD_SETTID (*set_tid). musl keys __tl_lock on
	 * pthread_self()->tid (via PARENT_SETTID), so a 0 tid would silently
	 * disable thread-list locking under SMP.
	 * The CLONE_CHILD_CLEARTID address (ctid) is NOT written here — it is
	 * cleared to 0 (and futex-woken) only on exit. musl points it at the
	 * global __thread_list_lock; writing the tid into it at creation would
	 * set the lock to the new thread's own tid, making that thread's
	 * __tl_lock take the recursive (no-op) path and corrupt the list.
	 * Written outside sched_lock: the page may have to be faulted in, swapped
	 * in or copied, which sleeps and takes the space's locks. */
	if (ptid)    put_user((uint32_t)vtid, ptid);       /* a fault here is the caller's: Linux ignores it too */
	if (set_tid) put_user((uint32_t)vtid, set_tid);
	f = spin_lock_irq(&sched_lock);
	/* Publish the tid (and all child setup) to memory before the child can
	 * be observed runnable on another CPU. On weakly-ordered aarch64 a stale
	 * tid=0 read makes musl's __tl_lock a no-op and corrupts the thread list. */
	smp_mb();
	ptrace_follow_clone(parent, child);
	runqueue_add(child);

	spin_unlock_irq(&sched_lock, f);
	return vtid;
}

/* Release what a half-made thread holds (not the PCB). */
static void thread_undo(process_t *child)
{
	landlock_put(child->landlock);   /* copy_creds took a reference */
	child->landlock = NULL;
	keys_release(child);
	fs_put(child->fs);
	proc_free_parts(child);
	if (child->vm) vm_destroy(child->vm);
	if (child->fds) fd_table_put(child->fds);
	sighand_put(child->sighand);
	if (child->kstack) kstack_free(child->kstack);
	if (child->uts_ns) uts_ns_put(child->uts_ns);
	if (child->ipc_ns) ipc_ns_put(child->ipc_ns);
	if (child->time_ns) time_ns_put(child->time_ns);
	if (child->mnt_ns) mnt_ns_put(child->mnt_ns);
	if (child->user_ns) user_ns_put(child->user_ns);
	if (child->net_ns) net_ns_put(child->net_ns);
	if (child->cgroup_ns) cgroup_ns_put(child->cgroup_ns);
	if (child->semundo) sem_undo_put(child);   /* the group's list, which it never used */
}

/* ns_flags: CLONE_NEW* for a clone(CLONE_VM) process (never a thread), made as
 * fork makes them; 0 shares the parent's. */
static pid_t proc_clone_task(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                             int as_process, int share_fs, uint64_t ns_flags)
{
	reap_dead_threads();
	process_t *parent = task_current();
	long err = -12;   /* out of memory, not the EPERM a bare -1 would read as */
	arch_save_tls(parent);   /* a program may have set it without a system call */
	void *pcb_phys = buddy_alloc(PCB_ORDER);
	if (!pcb_phys) return -ENOMEM;
	process_t *child  = (process_t *)PHYS_TO_VIRT(pcb_phys);
	memset(child, 0, sizeof(*child));
	child->cred_guard = (mutex_t)MUTEX_INIT;
	child->magic = PROC_MAGIC;
	child->start_tick = kernel_ticks;
	child->start_boot_ns = clock_boottime_ns();

	child->pgrp         = parent->pgrp;
	child->sid          = parent->sid;
	child->state        = PROC_READY;
	copy_creds(child, parent);   /* limits too: they are the group's */
	keys_fork(child, parent, !as_process);   /* a thread shares the process keyring */
	fork_exec_ids(child, parent, !as_process);
	task_affinity_read(parent, &child->cpu_affinity);   /* another thread may be changing it */

	proc_set_comm(child, parent->name);

	/* Threads share the VM space */
	child->vm = vm_get(parent->vm);
	if (!child->vm) goto fail;

	/* Threads share the fd table — bump the table's refcount */
	/* a clone(CLONE_VM) process without CLONE_FILES gets its own table, as after fork */
	child->fds = (as_process && !(as_process & 0x400)) ? fd_table_copy(parent->fds)
	                                                    : fd_table_get(parent->fds);
	if (!child->fds) goto fail;
	child->fs = task_fs_for_child(parent, share_fs);
	if (!child->fs) goto fail;

	copy_task_state(child, parent, 0);
	child->semundo = sem_undo_share(parent, 0);   /* the group's list, if it has one */

	/* Threads share signal dispositions (CLONE_SIGHAND) but each has its own
	 * blocked mask, inherited from the creator. */
	child->sighand  = (as_process && !(as_process & 0x800)) ? sighand_alloc(parent->sighand)
	                                                        : sighand_get(parent->sighand);
	if (!child->sighand) goto fail;
	child->sig_mask = parent->sig_mask;

	child->kstack = kstack_alloc();
	if (!child->kstack) goto fail;

	new_task_ctx(child, parent, newsp);   /* starts at clone() returning 0 */

	child->tls_base = tls ? tls : parent->tls_base;
	child->user_gs_base = parent->user_gs_base;
	if (ns_flags && as_process) {
		/* a process of its own sharing the memory: its namespaces as fork makes
		 * them (LTP clone09, CLONE_NEWNET | CLONE_VM) */
		if (fork_namespaces(child, parent, ns_flags)) goto fail;
	} else {
		child->uts_ns   = uts_ns_get(parent->uts_ns);
		child->ipc_ns   = ipc_ns_get(parent->ipc_ns);
		child->time_ns  = time_ns_get(parent->time_ns);
		child->mnt_ns   = mnt_ns_get(parent->mnt_ns);
		child->user_ns  = user_ns_get(parent->user_ns);
		child->net_ns   = net_ns_get(parent->net_ns);
		child->cgroup_ns = cgroup_ns_get(parent->cgroup_ns);
	}

	child->clear_child_tid = ctid;
	child->ticks_remaining = sched_quantum_val;
	sched_fork_share(child, parent);

	pid_t vtid = thread_publish(child, parent, as_process, ptid, set_tid);
	if (vtid < 0) { err = vtid; goto fail; }
	return vtid;

fail:
	thread_undo(child);
	buddy_free(VIRT_TO_PHYS(child), PCB_ORDER);
	return err;
}

pid_t proc_clone_thread_ex(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                           int as_process, int share_fs)
{
	return proc_clone_task(newsp, tls, ctid, ptid, set_tid, as_process, share_fs, 0);
}

pid_t proc_clone_vm_ns(uint64_t newsp, uint64_t tls, uint32_t *ctid, uint32_t *ptid, uint32_t *set_tid,
                       int as_process, int share_fs, uint64_t ns_flags)
{
	return proc_clone_task(newsp, tls, ctid, ptid, set_tid, as_process, share_fs, ns_flags);
}

/* Threads of a group share one cgroup: sched_lock keeps a clone or an exit from
 * slipping past the count, and a group member with no cgroup has already left. */
int proc_move_cgroup(process_t *t, void *cg)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	void *from = NULL;
	vm_space_t *vm = NULL;
	long n = 0, stopped = 0;
	for_each_group_task(c, t->tgid) {
		if (!c->cgroup) continue;
		from = c->cgroup;
		if (c->vm && !c->vfork_waiter) vm = c->vm;   /* a vfork child's is its parent's and stays */
		n++;
		stopped += c->cg_stopped;
	}
	int r = !n ? -3 : from == cg ? 0 : cgroup_migrate(from, cg, n, stopped, vm);
	if (r == 0)
		for_each_group_task(c, t->tgid)
			if (c->cgroup) c->cgroup = cg;
	int look = r == 0 && n && cgroup_freezing(from) != cgroup_freezing(cg);
	spin_unlock_irq(&sched_lock, f);
	if (look) task_kick_cgroup(cg);   /* into a frozen cgroup, or out of one */
	return r;
}

process_t *proc_find_locked(pid_t pid)
{
	return pid < 0 || pid >= proc_cnt ? NULL : proctab[pid];
}

/* Has every task of thread group tgid exited (what a pidfd waits for)? */
int proc_group_exited(pid_t tgid)
{
	int live = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *s0 = proctab[0];
	int walk = 0, walk_max = proc_cnt + 8;
	for (process_t *c = s0 ? s0->next : NULL; c && c != s0 && !live && ++walk <= walk_max; c = c->next)
		live = c->tgid == tgid && c->state != PROC_DEAD && c->state != PROC_ZOMBIE;
	spin_unlock_irq(&sched_lock, f);
	return !live;
}

/*
 * get_task_struct/put_task_struct equivalent. proc_find_locked returns a raw
 * pointer that proc_reap can free the moment sched_lock is dropped. proc_get
 * pins the PCB under sched_lock so reap defers the free, and proc_put releases
 * the pin (running the deferred free when it is the last one). refcount counts
 * only outstanding pins; the PCB is freed when the count reaches 0 after
 * proc_reap has marked it reaped.
 */
process_t *proc_get(pid_t pid)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *p = proc_find_locked(pid);
	if (p) p->refcount++;
	spin_unlock_irq(&sched_lock, f);
	return p;
}

void proc_hold(process_t *p)
{
	if (!p) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	p->refcount++;
	spin_unlock_irq(&sched_lock, f);
}

void proc_put(process_t *p)
{
	if (!p) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	int free_now = (--p->refcount == 0 && p->pcb_dead);
	spin_unlock_irq(&sched_lock, f);
	if (free_now) {
		proc_free_parts(p);
		p->magic = 0;   /* poison before free: trips a later use-after-free */
		buddy_free(VIRT_TO_PHYS(p), PCB_ORDER);
	}
}

/*
 * Pin a target process's address space for cross-process access
 * (/proc/<pid>/mem). task_exit steals p->vm under sched_lock and only then
 * vm_destroy()s it, so grabbing a vm_get() ref under the same lock races it
 * safely: either we ref it before the steal (the exit's vm_destroy defers to
 * our ref) or we already see NULL and return it. The space is walked via the
 * direct map, never activated, so it is safe to use from another process's
 * context. Release with vm_destroy().
 */
vm_space_t *proc_get_vm(pid_t pid)
{
	/* A walk over every number asks here, and the table is as long as the highest
	 * pid ever: a number nobody has costs a look, not the lock. */
	if (pid < 0 || pid >= proc_cnt || !__atomic_load_n(&proctab[pid], __ATOMIC_ACQUIRE)) return NULL;
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *p = (pid < 0 || pid >= proc_cnt) ? NULL : proctab[pid];
	vm_space_t *vm = (p && p->vm) ? vm_get(p->vm) : NULL;
	spin_unlock_irq(&sched_lock, f);
	return vm;
}

/* Linux cap_emulate_setxuid: when a process drops the last uid 0 from its
 * {real,effective,saved} set, its permitted/effective caps are cleared; when
 * only euid leaves 0, the effective set is cleared. Call after a setuid-family
 * change with the pre-change root status and euid. Keeps a su/setuid drop from
 * silently retaining CAP_SYS_PTRACE et al. */
/* Root is uid 0 of the task's user namespace, as Linux's cap_task_fix_setuid
 * takes root_uid = make_kuid(ns, 0): a container's root dropping to one of its
 * users loses its capabilities as the machine's root does. */
uint32_t cred_root_kuid(const process_t *p)
{
	return make_kuid(p->user_ns, 0);
}

int cred_has_root(const process_t *p)
{
	uint32_t r = cred_root_kuid(p);
	return r != (uint32_t)-1 && (p->uid == r || p->euid == r || p->suid == r);
}

/* RLIMIT_NPROC follows the real uid: processes are counted per real uid
 * (proc_count_uid), so a set*uid moves this one to its new user's count. As
 * Linux's flag_nproc_exceeded, a move to a user who already has more than
 * the limit (root's forks are not held to it) is noted, and the next execve
 * fails with EAGAIN while the user, this one included, still has more: a
 * daemon that drops to such a user cannot start a program as it. The
 * machine's root is never held to it. others: count without p. */
static int nproc_over(process_t *p, int others)
{
	if (!p->rlim_set || p->uid == 0) return 0;
	uint64_t cap = p->rlim_cur[RLIMIT_NPROC];
	return cap != (uint64_t)-1 && (uint64_t)(proc_count_uid(p->uid) - others) > cap;
}

void cred_nproc_charge(process_t *p, uid_t old_ruid)
{
	if (p->uid != old_ruid) p->nproc_exceeded = (uint8_t)nproc_over(p, 1);
}

int cred_nproc_exec_refused(process_t *p)
{
	if (p->nproc_exceeded && nproc_over(p, 0)) return 1;
	p->nproc_exceeded = 0;
	return 0;
}

void cred_setxuid_fixup(process_t *p, int was_priv, uid_t old_euid)
{
	if (p->securebits & SECBIT_NO_SETUID_FIXUP) return;   /* as Linux: the sets stay */
	int has_root = cred_has_root(p);
	uint32_t root = cred_root_kuid(p);
	if (was_priv && !has_root) {
		/* with PR_SET_KEEPCAPS the permitted set survives; the inheritable set
		 * always does, as Linux (an exec passes only the ambient set on, so it
		 * gives nothing back by itself) */
		if (!(p->securebits & SECBIT_KEEP_CAPS)) p->cap_permitted = 0;
		p->cap_effective = 0;
		p->cap_ambient   = 0;
	} else if (old_euid == root && p->euid != root) {
		p->cap_effective = 0;
	}
	/* Linux cap_emulate_setxuid: a temporary drop (seteuid(user)) comes back
	 * with seteuid(0), and the effective set with it */
	if (old_euid != root && p->euid == root && root != (uint32_t)-1)
		p->cap_effective = p->cap_permitted;
}

/* ptrace_may_access gate for cross-process /proc readers (maps, mem). Pins the
 * target so the credential read is safe, then applies the ptrace permission
 * rule. Reading one's own /proc entry always passes. */
int proc_may_access(pid_t pid)
{
	process_t *t = proc_get(pid);
	if (!t) return 0;
	int ok = ptrace_may_access(t);
	proc_put(t);
	return ok;
}

/* The address space of t, which the caller holds, for a caller that may trace
 * it, pinned (release with vm_destroy), or NULL with *err set: -EPERM, -ESRCH
 * when it has none left, -EINTR. The check and the pin are made under the
 * target's cred_guard, as Linux mm_access under exec_update_lock: an exec
 * cannot install new ids and a new image between them. */
vm_space_t *task_access_vm(process_t *t, int *err)
{
	vm_space_t *vm = NULL;
	if (mutex_lock_killable(&t->cred_guard)) {
		*err = -EINTR;
	} else {
		if (!ptrace_may_access(t)) *err = -EPERM;
		else if (!(vm = proc_get_vm((pid_t)t->pid))) *err = -ESRCH;
		mutex_unlock(&t->cred_guard);
	}
	return vm;
}

/* the same by pid; -EPERM for no such task */
vm_space_t *proc_access_vm(pid_t pid, int *err)
{
	process_t *t = proc_get(pid);
	if (!t) { *err = -EPERM; return NULL; }
	vm_space_t *vm = task_access_vm(t, err);
	proc_put(t);
	return vm;
}

/*
 * Pin a target process's fd table for /proc/<pid>/fd readers. Same race
 * discipline as proc_get_vm: task_exit steals p->fds under sched_lock before
 * fd_table_put()ing it, so an fd_table_get() under the lock either refs it
 * first or sees NULL. Reading proctab[pid] under the lock also never touches a
 * reaped PCB (proc_reap NULLs the slot under the lock before freeing). Release
 * with fd_table_put().
 */
fd_table_t *task_get_fds(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	fd_table_t *fds = p->fds ? fd_table_get(p->fds) : NULL;
	spin_unlock_irq(&sched_lock, f);
	return fds;
}

fd_table_t *proc_get_fds(pid_t pid)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *p = (pid < 0 || pid >= proc_cnt) ? NULL : proctab[pid];
	fd_table_t *fds = (p && p->fds) ? fd_table_get(p->fds) : NULL;
	spin_unlock_irq(&sched_lock, f);
	return fds;
}

/*
 * Pin a target's namespace for an ns-link open (/proc/<pid>/ns/<kind>). Same
 * race discipline as proc_get_vm: task_exit steals the ns pointer under
 * sched_lock before xxx_ns_put()ing it, so reading it + xxx_ns_get() here under
 * the lock either refs it first or sees that p has let go of it: NULL then, as
 * for no such task. A zombie keeps two kinds until it is reaped, as on Linux: the
 * pid and the user namespace. Release with the matching put.
 */
void *proc_get_ns(pid_t pid, int kind)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *p = (pid < 0 || pid >= proc_cnt) ? NULL : proctab[pid];
	void *ns = NULL;
	int ended = p && !p->fs && !p->kthread;   /* exit_release took fs and them; a kernel thread is in the first ones */
	if (p && (!ended || kind == PROC_NS_USER || kind == PROC_NS_PID)) switch (kind) {
	case PROC_NS_UTS:    ns = uts_ns_get(p->uts_ns);       break;
	case PROC_NS_IPC:    ns = ipc_ns_get(p->ipc_ns);       break;
	case PROC_NS_TIME:   ns = time_ns_get(p->time_ns);     break;
	case PROC_NS_MNT:    ns = mnt_ns_get(p->mnt_ns);       break;
	case PROC_NS_PID:    ns = pid_ns_get(p->pid_ns ? p->pid_ns : p->pid_ns_left); break;
	case PROC_NS_USER:   ns = user_ns_get(p->user_ns);     break;
	case PROC_NS_NET:    ns = net_ns_get(p->net_ns);       break;
	case PROC_NS_CGROUP: ns = cgroup_ns_get(p->cgroup_ns); break;
	case PROC_NS_TIME_CHILDREN: ns = time_ns_get(p->time_ns_new ? p->time_ns_new : p->time_ns); break;
	}
	spin_unlock_irq(&sched_lock, f);
	return ns;
}

/* p, the caller, changes a namespace (unshare, setns): under the lock its readers
 * take, as at its exit. ns is p's from here on; the one it had comes back, for
 * the caller to put when the lock is let go. */
void *proc_swap_ns(process_t *p, int kind, void *ns)
{
	void *old = NULL;
	uint64_t f = spin_lock_irq(&sched_lock);
	switch (kind) {
	case PROC_NS_UTS:    old = p->uts_ns;    p->uts_ns = ns;    break;
	case PROC_NS_IPC:    old = p->ipc_ns;    p->ipc_ns = ns;    break;
	case PROC_NS_TIME:   old = p->time_ns;   p->time_ns = ns;   break;
	case PROC_NS_MNT:    old = p->mnt_ns;    p->mnt_ns = ns;    break;
	case PROC_NS_USER:   old = p->user_ns;   p->user_ns = ns;   break;
	case PROC_NS_NET:    old = p->net_ns;    p->net_ns = ns;    break;
	case PROC_NS_CGROUP: old = p->cgroup_ns; p->cgroup_ns = ns; break;
	/* the ones its next child gets: its own pid namespace never changes */
	case PROC_NS_PID:    old = p->pid_ns_new; p->pid_ns_new = ns; break;
	case PROC_NS_TIME_CHILDREN: old = p->time_ns_new; p->time_ns_new = ns; break;
	}
	spin_unlock_irq(&sched_lock, f);
	return old;
}

/* Count live threads sharing a thread group (for /proc/<pid>/status Threads). */
process_t *proc_other_threads_locked(process_t *p, int (*fn)(process_t *t, void *arg), void *arg)
{
	for_each_group_task(t, p->tgid) {
		if (t == p || t->state == PROC_DEAD || t->state == PROC_ZOMBIE) continue;
		if (fn(t, arg)) return t;
	}
	return NULL;
}

int proc_thread_count(pid_t tgid)
{
	int n = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for_each_group_task(p, tgid)
		if (p->state != PROC_DEAD && p->state != PROC_ZOMBIE) n++;
	spin_unlock_irq(&sched_lock, f);
	return n ? n : 1;
}

/* OOM-killer victim selection (policy in kernel/mm/oom.c). Pick the live user
 * process with the largest charged footprint, never init (pid 1) or a kernel
 * thread (no ->vm), nor one already condemned. Returns it pinned (proc_put to
 * release) so the policy can read/kill it after sched_lock drops. */
/* An OOM victim still dying: its memory is on the way back, killing more before it
 * lands only takes bystanders (sshd, the shell) with it. 1 if one exists, 2 if the
 * caller itself is it. */
/* In a cgroup's OOM: a task whose memory is charged there. Charges follow the
 * space (vm->mem_cg, the cgroup its pages went to), as Linux's memcg follows
 * the mm's owner; a space not charged yet goes by the task's cgroup. The walk
 * up needs no cg_lock: each cgroup holds its parent. */
static int oom_in_scope(process_t *p, void *cg)
{
	return cgroup_within(p->vm->mem_cg ? p->vm->mem_cg : p->cgroup, cg);
}

int oom_victim_pending(void *cg)
{
	int r = 0;
	process_t *me = task_current();
	uint64_t f = spin_lock_irq(&sched_lock);
	for (int i = task_next(2); i >= 0 && r != 2; i = task_next(i + 1)) {
		process_t *p = proctab[i];
		if (p->magic != PROC_MAGIC || !p->oom_victim) continue;
		/* a victim is pending until its memory is back: exit_release clears
		 * oom_victim after vm_destroy, not when it lets go of p->vm (a large
		 * space takes a while to free, and the next kill took a bystander) */
		if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) continue;
		if (cg && p->vm && !oom_in_scope(p, cg)) continue;
		r = (me && p->vm && p->vm == me->vm) ? 2 : 1;
	}
	spin_unlock_irq(&sched_lock, f);
	return r;
}

/* What the OOM killer weighs, as Linux's oom_badness: the space's resident
 * size (its pages, swap entries and page tables), shifted by oom_score_adj in
 * thousandths of all memory. */
long oom_badness(process_t *p)
{
	return p->vm->rss + (long)p->oom_score_adj * (long)(buddy_total_pages() * 4096UL / 1000);
}

process_t *oom_select_victim(void *cg, long *charged)
{
	uint64_t bit = SIG_BIT(SIGKILL);
	uint64_t f = spin_lock_irq(&sched_lock);
	process_t *best = NULL;
	long best_mem = -1;
	for (int i = task_next(2); i >= 0; i = task_next(i + 1)) {
		process_t *p = proctab[i];
		if (!p->vm || p->magic != PROC_MAGIC) continue;
		if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) continue;
		if (p->sig_pending & bit) continue;   /* already condemned, will free soon */
		if (p->oom_score_adj <= -1000) continue;   /* asked never to be chosen */
		if (cg && !oom_in_scope(p, cg)) continue;   /* outside the scope */
		long mem = oom_badness(p);
		if (mem > best_mem) { best_mem = mem; best = p; }
	}
	if (best) { best->refcount++; *charged = best_mem; }
	spin_unlock_irq(&sched_lock, f);
	return best;
}

/* SIGKILL a chosen OOM victim, lock-free (set the bit, inline-wake if asleep)
 * exactly as cgroup_oom_kill — no cross-CPU IPI / task_signal that could
 * deadlock against a held mm lock on the faulting path. */
/* Every task of the victim's address space goes, as Linux's __oom_kill_process
 * kills each process sharing the mm: the memory comes back only when the last
 * of them is gone, and a thread left running kept it while the killer, seeing
 * the first one dead, went on to the next largest. */
void oom_kill_victim(process_t *v)
{
	if (!v) return;
	uint64_t f = spin_lock_irq(&sched_lock);
	vm_space_t *vm = v->vm;
	for (int i = task_next(0); i >= 0; i = task_next(i + 1)) {
		process_t *t = proctab[i];
		if (t->magic != PROC_MAGIC || (t != v && (!vm || t->vm != vm))) continue;
		if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE) continue;
		t->sig_pending |= SIG_BIT(SIGKILL);
		t->oom_victim = 1;
		if (t->state == PROC_SLEEPING) {
			t->state = PROC_READY;
			if (!t->on_cpu) runqueue_add(t);
			arch_get_cpu_ctx()->need_resched = 1;
		}
	}
	spin_unlock_irq(&sched_lock, f);
}

/* Is p's root/cwd/umask shared with a live task outside its thread group
 * (CLONE_FS without CLONE_THREAD)? Linux check_unsafe_exec: a setuid exec must
 * then not raise ids, or that task could move the new image's root and cwd. */
int fs_shared_outside_group(process_t *p)
{
	fs_struct_t *fs = p->fs;
	if (!fs || fs->users <= 1) return 0;
	int found = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (int i = task_next(1); i >= 0 && !found; i = task_next(i + 1)) {
		process_t *t = proctab[i];
		if (t->state == PROC_DEAD || t->state == PROC_ZOMBIE) continue;
		found = t->fs == fs && t->tgid != p->tgid;
	}
	spin_unlock_irq(&sched_lock, f);
	return found;
}

/* 1 if a live task's root lies at or under the dentry top */
int proc_root_under(const void *top)
{
	int found = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (int i = task_next(1); i >= 0 && !found; i = task_next(i + 1)) {
		process_t *p = proctab[i];
		if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) continue;
		for (vfs_dentry_t *d = fs_root_of((struct process *)p); d && !found; d = d->parent)
			found = d == top;
	}
	spin_unlock_irq(&sched_lock, f);
	return found;
}


/*
 * Called from assembly after the stack switch (mov sp, x0) in irq_handler and
 * .yield.  At that point we are on the NEW process's kstack, so it is safe to
 * release resources belonging to the process we just switched away from.
 */


/* A vfork child that execs or exits lets its parent go on. */
void vfork_release(process_t *c)
{
	pid_t w = c->vfork_waiter;
	if (!w) return;
	c->vfork_waiter = 0;
	process_t *pp = proc_get(w);
	if (pp) {
		pp->vfork_pending = 0;
		task_wake(pp);
		proc_put(pp);
	}
}

/* p dies before its vfork child lets go: the child must not wake whoever has p's
 * number by then. */
void vfork_abandon(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	for (process_t *c = proctab[0]->next; c && c != proctab[0]; c = c->next)
		if (c->vfork_waiter == p->pid) c->vfork_waiter = 0;
	p->vfork_pending = 0;
	spin_unlock_irq(&sched_lock, f);
}

/* Is p the last task of its thread group to reach task_exit? Asked once per
 * task under sched_lock, so when threads end together exactly one says yes
 * (Linux: the group's live count reaching 0). */
static int exit_group_last(process_t *p)
{
	int last = 1;
	uint64_t f = spin_lock_irq(&sched_lock);
	p->acct_passed = 1;
	for_each_group_task(t, p->tgid)
		if (t != p && !t->acct_passed && t->state != PROC_DEAD) {
			last = 0;
			break;
		}
	spin_unlock_irq(&sched_lock, f);
	return last;
}

/* What the thread leaves in user memory, done while p->vm is still live and
 * outside sched_lock (futex before sched): clear_child_tid, robust futexes,
 * and the accounting record of a group's last task. */
static void exit_user_state(process_t *p)
{
	uint32_t *cctid = p->clear_child_tid;

	/* Write tid=0 and wake futex waiter while p->vm is still set.
	 * Must happen before stealing p->vm: a preemption between p->vm=NULL
	 * and this write would cause vm_activate to load the kernel PT, making
	 * the user-address write fault at EL1. futex_wake_addr must also be
	 * called outside sched_lock to preserve lock order (futex→sched). */
	if (cctid) {
		/* CLONE_CHILD_CLEARTID / set_tid_address: write 0 to the address and
		 * futex-wake it on exit. A threading library may use this address as a
		 * lock it holds across SYS_exit (released by this write); the thread's
		 * prior user writes must be globally visible before the release, and
		 * the 0 before the wake — release ordering the bare store lacks. */
		arch_get_cpu_ctx()->wd_where = "exit:ctid";
		smp_mb();
		uint32_t zero = 0;
		copy_to_user(cctid, &zero, sizeof(zero));   /* fault → ignore, like Linux put_user */
		smp_mb();
		arch_get_cpu_ctx()->wd_where = "exit:futex";
		futex_wake_addr(cctid);
	}

	/* Robust-mutex handoff: while p->vm is still live (the list and futex words
	 * are in user memory) and outside sched_lock (futex→sched order), tag every
	 * futex this thread still owns OWNER_DIED and wake a survivor. */
	arch_get_cpu_ctx()->wd_where = "exit:robust";
	futex_exit_robust(p);
	p->robust_list = NULL;
	futex_exit_pi(p);
	seccomp_put(p->seccomp_filter);
	p->seccomp_filter = NULL;
	landlock_put(p->landlock);
	p->landlock = NULL;
	keys_release(p);
	/* the process's accounting record, while its memory is mapped (its size goes in) */
	if (exit_group_last(p) && !p->kthread) acct_group_exit(p);
}

/* Controlling-terminal hangup: when a session leader exits, SIGHUP+SIGCONT
 * its session and detach that ctty from every member. */
static void exit_hangup_session(process_t *p)
{
	if (!(p->ctty && p->sid == (pid_t)p->pid)) return;
	void *dead_ctty = p->ctty;
	pid_t dead_sid  = p->sid;
	uint64_t hf = spin_lock_irq(&sched_lock);
	process_t *hs = proctab[0];
	for (process_t *t = hs->next; t && t != hs; t = t->next) {
		if (t->ctty == dead_ctty && t->sid == dead_sid && t != p) {
			sig_add_locked(t, SIG_BIT(SIGHUP) | SIG_BIT(SIGCONT));
			sig_cancel_locked(t, SIG_BIT(SIGTSTP) | SIG_BIT(SIGTTIN) | SIG_BIT(SIGTTOU));
			t->job_stop_due = 0;
			if (t->job_stopped) { t->job_stopped = 0; t->job_continued = 1; }
			if (t->state == PROC_SLEEPING) {
				t->state = PROC_READY;
				if (!t->on_cpu) runqueue_add(t);
				arch_get_cpu_ctx()->need_resched = 1;
			}
			t->ctty = NULL; t->ctty_fops = NULL;
		}
	}
	spin_unlock_irq(&sched_lock, hf);
	poll_run_later();
}

/* Let go of the memory, files, signal table and namespaces. The pointers are
 * taken under sched_lock (a pinned-PCB /proc reader looks under it too); the
 * puts happen outside it, while the task is still schedulable. */
static void exit_release(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (p->vm && (uint64_t)p->vm->rss_hiwater / 1024 > p->maxrss_kb)   /* getrusage ru_maxrss */
		p->maxrss_kb = (uint64_t)p->vm->rss_hiwater / 1024;
	vm_space_t *dying_vm  = p->vm;   p->vm  = NULL;
	fd_table_t *dying_fds = p->fds;  p->fds = NULL;
	sighand_t  *dying_sh  = p->sighand; p->sighand = NULL;
	fs_struct_t *dying_fs = p->fs;      p->fs = NULL;   /* fs_of_task reads it under this lock */
	/* Steal the namespace pointers under the same lock as vm/fds: a pinned-PCB
	 * /proc reader (proc_get_ns) reads ns + xxx_ns_get under sched_lock, so it
	 * either refs before the steal or sees NULL — never a dangling ns. */
	uts_namespace_t  *dying_uts  = p->uts_ns;     p->uts_ns     = NULL;
	ipc_namespace_t  *dying_ipc  = p->ipc_ns;     p->ipc_ns     = NULL;
	time_namespace_t *dying_time = p->time_ns;    p->time_ns    = NULL;
	time_namespace_t *dying_tnew = p->time_ns_new; p->time_ns_new = NULL;
	mnt_namespace_t  *dying_mnt  = p->mnt_ns;     p->mnt_ns     = NULL;
	net_namespace_t  *dying_net  = p->net_ns;     p->net_ns     = NULL;
	struct cgroup_namespace *dying_cgns = p->cgroup_ns; p->cgroup_ns = NULL;
	struct asess *dying_asess = p->asess;         p->asess      = NULL;
	spin_unlock_irq(&sched_lock, f);

	asess_task_exit(dying_asess);
	uts_ns_put(dying_uts);
	ipc_ns_put(dying_ipc);
	time_ns_put(dying_time);
	if (dying_tnew) time_ns_put(dying_tnew);
	mnt_ns_put(dying_mnt);
	net_ns_put(dying_net);
	cgroup_ns_put(dying_cgns);

	/* Free resources — process is still schedulable during this. */
	sighand_put(dying_sh);
	if (dying_fs != &init_fs) fs_put(dying_fs);
	arch_get_cpu_ctx()->wd_where = "exit:fdput";
	if (dying_fds) fd_table_put(dying_fds);
	if (dying_vm) {
		arch_get_cpu_ctx()->wd_where = "exit:vmdestroy";
		/* stores through shared copies of files reach them now, before the
		 * parent hears of the exit: the last reference, which writes them
		 * back, may be a /proc reader's or a sibling's, after the wait has
		 * returned (a linker's output read back before it was written) */
		filecopy_sync(dying_vm, 0, (uint64_t)-1);
		vm_activate();
		vm_destroy(dying_vm);
	}
	__atomic_store_n(&p->oom_victim, 0, __ATOMIC_RELEASE);   /* its memory is back (oom_victim_pending) */
}

static int task_ended(const process_t *t)
{
	return t->state == PROC_DEAD || t->state == PROC_ZOMBIE;
}

/* Under sched_lock: parent hears of c's end: the process's (ended), or that of a
 * traced thread of it. It is woken, and gets c's exit signal, a traced thread's
 * being SIGCHLD. A parent that ignores SIGCHLD, or asks SA_NOCLDWAIT, leaves no
 * zombie to wait for, as Linux's do_notify_parent (SIG_IGN: no signal either).
 * Ranix kept it, and a parent that polled for it to go waited for ever (LTP
 * getrusage03). */
static void tell_parent(process_t *parent, process_t *c, int ended)
{
	int ign = 0;
	if (parent->state == PROC_SLEEPING) {
		parent->state = PROC_READY;
		if (!parent->on_cpu) runqueue_add(parent);
		arch_get_cpu_ctx()->need_resched = 1;
	}
	if (ended && !c->tracer && c->exit_signal == 0 && parent->sighand) {
		sigaction_t *sa = &parent->sighand->actions[SIGCHLD - 1];
		ign = (uintptr_t)sa->sa_handler == 1;   /* SIG_IGN */
		c->autoreap = (uint8_t)(ign || (sa->sa_flags & 2 /* SA_NOCLDWAIT */));
		/* sched_retire_dead counts one that is still on its CPU */
		if (c->autoreap && c->state == PROC_ZOMBIE) parent->sighand->autoreap_zombies++;
	}
	if (ign) return;
	if (ended) sig_post_exit_locked(parent, c);
	else sig_post_chld_locked(parent, c);
}

/* Under sched_lock: wake the tracer, then the parent with SIGCHLD. */
static void exit_notify(process_t *p, int group_left)
{
	if (p->tracer > 0 && (int)p->tracer < proc_cnt && proctab[p->tracer]) {
		process_t *t = proctab[p->tracer];     /* the tracer hears of the exit first */
		if (t->state == PROC_SLEEPING) {
			t->state = PROC_READY;
			if (!t->on_cpu) runqueue_add(t);
		}
		sig_post_chld_locked(t, p);
	}
	/* A thread is nobody's child: no wakeup, no SIGCHLD. The process ends with its
	 * last thread, which need not be the leader; what the parent hears of, and waits
	 * for, is the leader all the same. */
	if (!group_left || p->tracer) {
		process_t *parent = (p->ppid < proc_cnt) ? proctab[p->ppid] : NULL;
		process_t *leader = group_left ? NULL : task_peek_locked((int)p->tgid);
		if (parent) tell_parent(parent, leader ? leader : p, !group_left);
		wake_group_waiters(p->ppid);
	}
}

/* A pid namespace's init dying takes the whole namespace down: SIGKILL
 * every remaining task that has a number in it, those of the namespaces made
 * inside it too (pid_namespaces(7)). Under sched_lock. */
static void exit_kill_pidns(process_t *p, pid_namespace_t *exit_pidns)
{
	exit_pidns->dead = 1;
	for (process_t *c = proctab[0]->next; c && c != proctab[0]; c = c->next)
		if (c != p && c->pid_ns && task_pid_nr_ns(c, exit_pidns)) {
			c->sig_pending |= SIG_BIT(SIGKILL);
			if (c->state == PROC_SLEEPING) {
				c->state = PROC_READY;
				if (!c->on_cpu) runqueue_add(c);
				arch_get_cpu_ctx()->need_resched = 1;
			}
		}
}

/* Under sched_lock: whatever p was tracing runs free, or dies with it if it
 * asked for that (PTRACE_O_EXITKILL). */
static void exit_free_tracees(process_t *p)
{
	for_each_tracee(c, p->pid) {       /* its tracer is gone: run free */
		task_set_tracer_locked(c, 0);
		if (c->ptrace_options & PTRACE_O_EXITKILL) c->sig_pending |= SIG_BIT(SIGKILL);
		c->ptrace_opts = c->ptrace_options = 0;
		c->ptrace_stop = 0;
		c->ptrace_in_syscall = 0;
		if (c->state == PROC_SLEEPING) {
			c->state = PROC_READY;
			if (!c->on_cpu) runqueue_add(c);
		}
	}
}

/* The machine's init gone leaves nothing to run user space: panic, as Linux
 * does, so the panic policy (reboot, the watchdog) takes over instead of an
 * idle kernel nobody can reach. */
static void init_exit_check(const process_t *p)
{
	if (p->pid != 1 || p->tgid != 1 || p->pid_ns != &init_pid_ns) return;
	static char msg[64] = "Attempted to kill init! exitcode=0x";
	static const char hx[] = "0123456789abcdef";
	uint32_t code = (uint32_t)(p->killed_by_sig ? p->exit_code : (uint32_t)p->exit_code << 8);
	for (int i = 0; i < 8; i++) msg[35 + i] = hx[(code >> (28 - 4 * i)) & 15];
	msg[43] = 0;
	char line[128];
	kout_t o;
	kout_init(&o, line, sizeof line);
	kout_s(&o, "init    ");
	kout_s(&o, p->name);
	kout_s(&o, p->killed_by_sig ? " was ended by signal " : " exited with status ");
	kout_u(&o, p->exit_code & (p->killed_by_sig ? 0x7F : 0xFF));
	if (!p->killed_by_sig && (p->exit_code & 0xFF) == 127) kout_s(&o, ": usually a program or library that is missing");
	kpanic_note(line);
	kpanic_wants_last_words();
	kpanic(msg);
}

/* Who inherits the children of the dying p, those that have ended included: the
 * nearest live ancestor in p's own pid namespace ns that is marked
 * PR_SET_CHILD_SUBREAPER, else that namespace's init, else the machine's. It is
 * p's place that counts, not the child's: a container's init has a namespace of
 * its own and goes to the supervisor outside that had it made, and a child that
 * has ended is in none. sched_lock held: it guards the ppid links, the mark and
 * ns->init_tgid. */
static process_t *heir_of(process_t *p, pid_namespace_t *ns)
{
	process_t *init = task_peek_locked(ns && ns->init_tgid ? (int)ns->init_tgid : 1);
	process_t *a = task_peek_locked((int)p->ppid);
	for (int hops = proc_cnt; a && a != init && a->pid > 0 && hops > 0; hops--) {
		if ((a->pid_ns ? a->pid_ns : a->pid_ns_left) != ns) break;   /* above p's namespace */
		/* a process whose first thread has ended is there until the last has */
		if (a->child_subreaper && (!task_ended(a) || a->outlived)) return a;
		a = task_peek_locked((int)a->ppid);
	}
	return init;
}

/* sched_lock held: the dying p, the last of its process, leaves its children to
 * their heir, who hears of one that has ended as if it ended now. */
static void leave_children(process_t *p, pid_namespace_t *ns)
{
	process_t *heir = heir_of(p, ns);
	int told = 0;
	for_each_kid(c, p->tgid) {
		if (c->tgid == p->tgid) continue;
		task_set_ppid(c, heir ? (pid_t)heir->pid : 0);
		c->exit_signal = 0;   /* the heir hears SIGCHLD (Linux reparent_leader) */
		if (c->pdeathsig > 0 && c->pdeathsig <= NSIG) {
			sig_add_locked(c, SIG_BIT(c->pdeathsig));
			if (c->state == PROC_SLEEPING) {
				c->state = PROC_READY;
				if (!c->on_cpu) runqueue_add(c);
			}
		}
		if (!heir || c->pid != c->tgid || !task_ended(c) || c->outlived) continue;
		if (!c->autoreap) {
			tell_parent(heir, c, 1);
			told = 1;
		} else if (c->state == PROC_ZOMBIE && heir->sighand) {
			heir->sighand->autoreap_zombies++;   /* p ignored it: no child to wait for, and it stays so */
		}
	}
	if (told) wake_group_waiters((pid_t)heir->pid);
}

/* Re-entry guard: a process already exiting (a second fatal signal, or resumed
 * from a runqueue while dying) does not run the teardown again. It leaves the
 * CPU and never returns. */
static void exit_again(process_t *p)
{
	for (;;) {
		uint64_t f = spin_lock_irq(&sched_lock);
		p->state = PROC_DEAD;
		spin_unlock_irq(&sched_lock, f);
		arch_yield();
	}
}

/* Who waits for the end of a process (pidfd): as sig_src in signal.c */
#define EXIT_SRCS 32
static poll_later_t exit_src[EXIT_SRCS] = { [0 ... EXIT_SRCS - 1] = POLL_LATER_INIT };

static poll_later_t *exit_later(pid_t tgid) { return &exit_src[(uint32_t)tgid % EXIT_SRCS]; }

struct poll_src *proc_exit_src(pid_t tgid) { return &exit_later(tgid)->src; }

/* The end of the current task, whatever brought it here: exit(2), a signal's
 * default action, another thread's exit_group, a kernel thread that is done.
 * It gives the memory back and waits for locks and disks, and nothing returns
 * to the caller, so interrupts are on from here. The return to user mode, where
 * a signal ends a task, holds them off. */
void task_exit(void)
{
	process_t *p = task_current();
	KASSERT(p->magic == PROC_MAGIC);
	irq_enable();
	tty_task_gone(p->pid);
	if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) exit_again(p);
	init_exit_check(p);
	if (p->killed_by_sig && !p->group_exiting)
		task_group_exit(p, p->exit_code, 1);
	ptrace_exit_stop(p);
	p->exiting = 1;
	vfork_release(p);
	/* release the process's fcntl record locks: they are the thread group's,
	 * so only the last thread using its fd table lets them go */
	if (!p->fds || (int32_t)p->fds->refcount <= 1)
		vfs_posix_drop_pid((int)p->tgid);
	/* SEM_UNDO: the last task holding the list applies it */
	sem_undo_put(p);

	exit_user_state(p);

	pid_namespace_t *ns = p->pid_ns;
	pidns_detach(p);
	if (p->pid_ns_new) { pid_ns_put(p->pid_ns_new); p->pid_ns_new = NULL; }
	{
		uint64_t cf = spin_lock_irq(&sched_lock);
		p->pid_ns = NULL;        /* left, but held until proc_reap: a zombie is told by its */
		p->pid_ns_left = ns;     /* number in it, and who inherits p's children is found in it */
		cgroup_exit(p);
		spin_unlock_irq(&sched_lock, cf);
	}
	sigqueue_drop(p);

	exit_hangup_session(p);

	exit_release(p);
	/* The VMA list belongs to the address space, freed by vm_destroy above when
	 * the last thread drops its reference — not per-thread here. */

	/* Cleanup done — now mark dead and wake parent. */
	arch_get_cpu_ctx()->wd_where = "exit:reparent";
	vfs_task_exit(p);
	uint64_t f = spin_lock_irq(&sched_lock);
	if (p->pid != p->tgid && p->tgid > 0 && p->tgid < proc_cnt && proctab[p->tgid]) {
		/* a thread's CPU time is its process's: kept by the leader apart from its
		 * own (RUSAGE_SELF and times() add it, RUSAGE_THREAD does not) */
		proctab[p->tgid]->dead_utime_ticks += p->utime_ticks;
		proctab[p->tgid]->dead_stime_ticks += p->stime_ticks;
		p->utime_ticks = p->stime_ticks = 0;
	}
	p->state = PROC_DEAD;
	itimer_real_set(p, 0, 0);

	process_t *leader = task_peek_locked((int)p->tgid);
	int group_left = 0;   /* children stay with the group until its last thread goes */
	for_each_group_task(c, p->tgid)
		if (c != p && !task_ended(c)) {
			group_left = 1;
			break;
		}
	if (leader && (p == leader || !group_left)) leader->outlived = (uint8_t)group_left;
	exit_free_tracees(p);
	if (!group_left) {
		/* a pid namespace ends with its init (nr 1), whichever of its threads was the last */
		int ns_ends = ns && ns->init_tgid && ns->init_tgid == p->tgid;
		if (ns_ends) ns->init_tgid = 0;
		ptimer_drop(p->tgid);
		leave_children(p, ns);
		if (ns_ends) exit_kill_pidns(p, ns);
	}
	exit_notify(p, group_left);
	if (!group_left) poll_wake_later(exit_later(p->tgid), POLLIN_SET);   /* its pidfds are readable now */

	spin_unlock_irq(&sched_lock, f);
	poll_run_later();   /* should this task lose the CPU here, for good, the tick does it */

	arch_yield();
}

/* Is c the child of ppid, or the tracee of me, that namespace ns numbers nr? Asked of
 * the tasks: a zombie has already left the namespace's map. */
static int child_is(process_t *c, pid_t ppid, pid_t me, pid_namespace_t *ns, int nr)
{
	return ((c->ppid == ppid && (c->pid == c->tgid || c->tracer)) || c->tracer == me) &&
	       task_pid_nr_ns(c, ns) == nr && !(c->state == PROC_ZOMBIE && c->reaped);
}

/* The caller's child numbered nr, pinned (release with proc_put): another
 * thread of the caller may reap and free it meanwhile. A zombie another wait
 * has already claimed is no longer a child. */
process_t *proc_find_child(pid_t ppid, pid_namespace_t *ns, int nr)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	pid_t me = (pid_t)task_current()->pid;
	/* in the first namespace the number is the task's own: no search */
	process_t *found = nr > 0 && nr < proc_cnt ? proctab[nr] : NULL;
	if (found && !child_is(found, ppid, me, ns, nr)) found = NULL;
	if (!found) for_each_kid(c, ppid)  if (child_is(c, ppid, me, ns, nr)) { found = c; break; }
	if (!found) for_each_tracee(c, me) if (child_is(c, ppid, me, ns, nr)) { found = c; break; }
	if (found) found->refcount++;
	spin_unlock_irq(&sched_lock, f);
	return found;
}

/* A thread is not a child: wait(-1) must neither return one nor block on one. */
#define WAITABLE(c) (((c)->pid == (c)->tgid || (c)->tracer) && !(c)->autoreap)

/* wait sees its children and the tasks it traces, which may be nobody's child of it */
#define WAIT_MINE(c, ppid, me) (((c)->ppid == (ppid) && WAITABLE(c)) || (c)->tracer == (pid_t)(me)->pid)

void proc_find_zombie(pid_t ppid, process_t **out_child, int *out_any_alive)
{
	*out_child = NULL;
	*out_any_alive = 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	for_each_kid(c, ppid) {
		if (WAITABLE(c)) {
			if (c->state == PROC_ZOMBIE && !c->reaped) {
				c->reaped = 1;
				*out_child = c;
				break;
			}
			if (c->state != PROC_ZOMBIE)
				*out_any_alive = 1;
		}
	}
	spin_unlock_irq(&sched_lock, f);
}

/* event: 1 exit, 2/5 ptrace stop, 3 job stop, 4 continued (wait4 status words) */
static void wait_snap(process_t *c, int event, wait_snap_t *s)
{
	if (!s) return;
	if (event == 1)
		s->status = c->killed_by_sig ? (c->exit_code & 0xFF)   /* the signal, 0x80 for a core */
		                             : (c->exit_code & 0xFF) << 8;
	else if (event == 2 || event == 5)
		s->status = ((c->ptrace_stop_sig ? c->ptrace_stop_sig : SIGTRAP) << 8) | 0x7f;
	else if (event == 3)
		s->status = (c->job_stop_sig << 8) | 0x7f;
	else
		s->status = 0xffff;
	int v = task_pid_nr_ns(c, current_pid_ns());
	s->nr  = v ? v : (int)c->pid;
	s->uid = c->uid;
	s->trapped = event == 2 || event == 5;
}

/* waiter has the end of child: it reaps it (0). A tracer that is not the parent does
 * not: the child is its parent's to wait for from here on (1), in one step with the
 * tracer's own claim, so that the parent never finds it taken. It may be reaped and
 * freed at once then; the pin taken here keeps it for the waiter, who drops it.
 * sched_lock held. */
static int wait_claim(process_t *child, process_t *waiter)
{
	if (child->pid != child->tgid || child->ppid == (pid_t)waiter->tgid) {
		child->reaped = 1;
		return 0;
	}
	child->refcount++;
	task_set_tracer_locked(child, 0);
	wake_group_waiters(child->ppid);
	return 1;
}

/* Like proc_find_zombie but, if no zombie is found and will_sleep is set,
 * atomically marks parent PROC_SLEEPING under sched_lock so that a
 * concurrent task_exit cannot sneak its wakeup between our check and sleep.
 * event: 0 none, 1 zombie (reaped), 3 stopped (WUNTRACED), 4 continued
 * (WCONTINUED), 5 ptrace stop. pgrp >= 0 looks only at children in that process
 * group (waitpid 0 and -pgid). An exit counts only with WEXITED; with WNOWAIT
 * nothing is marked reaped or reported, so the next wait sees it again. */
void proc_find_zombie_or_sleep(pid_t ppid, process_t *parent, pid_t pgrp, int will_sleep, int flags,
                               process_t **out_child, int *out_any_alive, int *out_event,
                               wait_snap_t *snap)
{
	*out_child = NULL;
	*out_any_alive = 0;
	*out_event = 0;
	int keep = (flags & WNOWAIT) != 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	int dead_pending = 0, traced = 0;   /* the children first, then the tracees */
	for (process_t *c = by_parent[TASK_CHAIN(ppid)]; ; c = traced ? c->l_traced.next : c->l_kids.next) {
		if (!c && !traced) { traced = 1; c = by_tracer[TASK_CHAIN(parent->pid)]; }
		if (!c) break;
		if (WAIT_MINE(c, ppid, parent) && (pgrp < 0 || c->pgrp == pgrp)) {
			int ev = 0;
			int held = (c->tracer && c->tracer != (pid_t)parent->pid) || c->outlived;
			if (c->tracer == (pid_t)parent->pid && c->ptrace_stop && !c->ptrace_stop_reported) {
				if (!keep) c->ptrace_stop_reported = 1;
				ev = 5;
			} else if (c->state == PROC_ZOMBIE && !c->reaped && !held && (flags & WEXITED)) {
				ev = 1;
			} else if ((flags & WUNTRACED) && c->job_stopped && !c->job_stop_reported) {
				if (!keep) c->job_stop_reported = 1;
				ev = 3;
			} else if ((flags & WCONTINUED) && c->job_continued) {
				if (!keep) c->job_continued = 0;
				ev = 4;
			}
			if (ev) {
				wait_snap(c, ev, snap);
				if (ev == 1 && !keep && wait_claim(c, parent)) ev = WAIT_HANDED;
				*out_child = c;
				*out_event = ev;
				break;
			}
			if (c->state == PROC_DEAD)
				dead_pending = 1;   /* exiting; becomes ZOMBIE shortly */
			/* a tracer hears of an exit before the parent may reap it */
			if (c->state != PROC_ZOMBIE || held)
				*out_any_alive = 1;
		}
	}
	/* Don't sleep while a child is mid-exit (PROC_DEAD): its task_exit wakeup
	 * has already fired, and it only turns ZOMBIE later in schedule(). Yield
	 * and retry instead, or the wakeup is lost forever. */
	if (!*out_child && dead_pending) *out_any_alive = 2;   /* a child is mid-exit: soon waitable */
	if (!*out_child && *out_any_alive && will_sleep && !dead_pending) {
		parent->state = PROC_SLEEPING;
		parent->sleeping_on_queue = 1;  /* woken by task_exit, not the per-tick poll */
		parent->in_wait = 1;
	}
	spin_unlock_irq(&sched_lock, f);
}

/* Atomically check child state; if there is nothing to report and will_sleep
 * is set, marks parent PROC_SLEEPING under the same lock hold that checked the
 * child — no wakeup can slip through.
 * zombie=1, ptrace=2, job-stopped(WUNTRACED)=3, continued(WCONTINUED)=4,
 * sleep=0, -1: a zombie but no WEXITED (nothing will ever come: ECHILD),
 * WAIT_ENDING: on its way out, its SIGCHLD sent, a zombie once off its CPU. The
 * caller goes by this one look: a second one, without the lock, found the
 * zombie and took the 0 of the first for "still running". */
int proc_check_or_sleep(process_t *child, process_t *parent, int will_sleep, int flags,
                        wait_snap_t *snap)
{
	int keep = (flags & WNOWAIT) != 0;
	uint64_t f = spin_lock_irq(&sched_lock);
	/* another thread's wait reaped it first: it is gone (Linux: ECHILD). Two
	 * waits on one pid both reaped it, freed the process twice, and two new
	 * processes shared its memory, which looped the process list (CPython's
	 * asyncio subprocess tests froze the machine). One the parent ignores is
	 * nobody's to wait for either. */
	if (child->state == PROC_ZOMBIE && (child->reaped || child->autoreap)) {
		spin_unlock_irq(&sched_lock, f);
		return -2;
	}
	int zombie = (child->state == PROC_ZOMBIE) && !child->outlived &&
	             !(child->tracer && child->tracer != (pid_t)parent->pid);
	int ptrace = !zombie && child->ptrace_stop && !child->ptrace_stop_reported &&
	             child->tracer == (pid_t)parent->pid;
	int jstop  = !zombie && !ptrace && (flags & WUNTRACED)
	             && child->job_stopped && !child->job_stop_reported;
	int jcont  = !zombie && !ptrace && !jstop && (flags & WCONTINUED) && child->job_continued;
	int ev = zombie ? 1 : (ptrace ? 2 : (jstop ? 3 : (jcont ? 4 : 0)));
	if (zombie && !(flags & WEXITED)) ev = -1;
	if (ptrace && !keep) child->ptrace_stop_reported = 1;
	if (jstop && !keep)  child->job_stop_reported = 1;
	if (jcont && !keep)  child->job_continued = 0;
	if (ev > 0) wait_snap(child, ev, snap);
	if (ev == 1 && !keep && wait_claim(child, parent)) ev = WAIT_HANDED;   /* else this wait reaps it, no other */
	/* A child in PROC_DEAD has exited and already passed its wakeup in
	 * task_exit; it only becomes PROC_ZOMBIE later in schedule(). Sleeping now
	 * would miss that wakeup forever — yield and retry until it is ZOMBIE. */
	if (!ev && child->state == PROC_DEAD) ev = WAIT_ENDING;
	if (!ev && will_sleep) {
		parent->state = PROC_SLEEPING;
		parent->sleeping_on_queue = 1;  /* woken by task_exit, not the per-tick poll */
		parent->in_wait = 1;
	}
	spin_unlock_irq(&sched_lock, f);
	return ev;
}

void proc_reap(process_t *child)
{
	KASSERT(child->magic == PROC_MAGIC);
	pid_t cpid = child->pid;

	uint64_t f = spin_lock_irq(&sched_lock);
	if (cpid >= 0 && cpid < proc_cnt)
		proctab_set(cpid, NULL);
	sched_timers_drop(child);

	task_delist(child);
	/* times(2): a reaped child's CPU time (and its own reaped children's) rolls
	 * up into the parent's cutime/cstime. */
	pid_t up = child->pid == child->tgid ? child->ppid : child->tgid;   /* a thread's time is its group's */
	process_t *par = (up >= 0 && up < proc_cnt) ? proctab[up] : NULL;
	if (par && !child->autoreap) {   /* an ignored child's time is nobody's (Linux) */
		/* times(2): a thread's time is its group's own (the leader keeps it),
		 * a child process's (its threads' and its reaped children's included)
		 * the parent's cutime/cstime */
		if (child->pid != child->tgid) {
			par->dead_utime_ticks += child->utime_ticks;
			par->dead_stime_ticks += child->stime_ticks;
		} else {
			par->cutime_ticks += child->utime_ticks + child->dead_utime_ticks + child->cutime_ticks;
			par->cstime_ticks += child->stime_ticks + child->dead_stime_ticks + child->cstime_ticks;
		}
		/* getrusage: a thread's counters are its group's (dead_*), a child's (its
		 * ended threads' and its reaped children's too) go to RUSAGE_CHILDREN */
		int thread = child->pid != child->tgid;
		if (thread) {
			par->dead_min_flt += child->min_flt;
			par->dead_maj_flt += child->maj_flt;
			par->dead_nvcsw   += child->nvcsw;
			par->dead_nivcsw  += child->nivcsw;
		} else {
			par->cmin_flt += child->min_flt + child->dead_min_flt + child->cmin_flt;
			par->cmaj_flt += child->maj_flt + child->dead_maj_flt + child->cmaj_flt;
			par->cnvcsw   += child->nvcsw + child->dead_nvcsw + child->cnvcsw;
			par->cnivcsw  += child->nivcsw + child->dead_nivcsw + child->cnivcsw;
		}
		task_io_add(thread ? &par->dead_io : &par->cio, &child->io);
		if (!thread) {
			task_io_add(&par->cio, &child->dead_io);
			task_io_add(&par->cio, &child->cio);
			uint64_t kb = child->maxrss_kb > child->cmaxrss_kb ? child->maxrss_kb : child->cmaxrss_kb;
			if (kb > par->cmaxrss_kb) par->cmaxrss_kb = kb;
		}
	}
	user_namespace_t *uns = child->user_ns;   /* a zombie has one still; who pinned it may read it under this lock */
	child->user_ns = NULL;
	/* the last to let go frees it, a /proc reader that holds it or the put below:
	 * without a hold of its own the reader's could be the last while this reads on */
	child->pcb_dead = 1;
	child->refcount++;
	spin_unlock_irq(&sched_lock, f);

	/*
	 * kstack was already freed by sched_free_dying_kstack() (called from
	 * assembly after the stack switch), and schedule() cleared child->kstack.
	 * proc_find_zombie only returns PROC_ZOMBIE processes, meaning schedule()
	 * has completed — no CPU has child as cpu->current anymore.
	 */
	if (child->kstack)
		kstack_free(child->kstack);
	pid_ns_put(child->pid_ns_left);
	user_ns_put(uns);
	proc_put(child);
}
