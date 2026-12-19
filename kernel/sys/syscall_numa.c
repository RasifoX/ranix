/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── move_pages, migrate_pages: NUMA page placement ─────────────────────────
 * (and the dispatch of every memory-policy call: mbind, set/get_mempolicy)
 *
 * Linux moves a process's pages between memory nodes with these two calls
 * (numactl --migrate, libnuma's numa_move_pages, CRIU and checkpointing tools
 * that ask which node each page is on). Ranix has one memory node, node 0, as
 * get_mempolicy already says, so every page is where any request could want it
 * and nothing is ever copied. What stays is what Linux checks and reports:
 *
 * move_pages(pid, count, pages, nodes, status, flags): flags other than
 * MPOL_MF_MOVE/MOVE_ALL are EINVAL, MOVE_ALL without CAP_SYS_NICE EPERM, pid 0
 * is the caller, another pid needs ptrace read access (EPERM) and must exist
 * (ESRCH). Each status is the page's node (0) if present; -ENOENT if a file's
 * page is not mapped in yet or the page is out on swap; -EFAULT for an
 * anonymous page never touched or an address with nothing mapped, as Linux's
 * follow_page(FOLL_DUMP) says of a missing anonymous page.
 * With nodes given, a node other than 0 is ENODEV for the whole call, as
 * Linux's answer for a node without memory; a page "moved" to node 0 reports
 * 0. Returns 0: no page was left unmoved.
 *
 * migrate_pages(pid, maxnode, old_nodes, new_nodes): the masks are read as
 * Linux's get_nodes (maxnode - 1 bits, EINVAL past PAGE_SIZE * 8 bits, EFAULT),
 * the same pid checks, EPERM for a target node the task may not use without
 * CAP_SYS_NICE, EINVAL if no usable node is left; else 0 pages left behind. */

#define MPOL_MF_MOVE      (1 << 1)
#define MPOL_MF_MOVE_ALL  (1 << 2)
#define NUMA_NODES        1                  /* memory nodes Ranix has: node 0 */

/* The address space a NUMA call acts on, pinned: pid 0 is the caller's own.
 * Linux's find_mm_struct: ESRCH for no such task, EPERM without ptrace read
 * access. Release with vm_destroy. */
static vm_space_t *numa_target_vm(pid_t pid, long *err)
{
	if (pid < 0) { *err = -ESRCH; return NULL; }
	if (!pid) return vm_get(task_current()->vm);
	process_t *t = proc_get_user(pid);
	if (!t) { *err = -ESRCH; return NULL; }
	vm_space_t *vm = NULL;
	if (!ptrace_may_access(t)) *err = -EPERM;
	else if (!(vm = proc_get_vm((pid_t)t->pid))) *err = -ESRCH;
	proc_put(t);
	return vm;
}

/* Linux's do_pages_stat answer for one address: its node if a page is there,
 * -ENOENT for a page out on swap or a file's page not mapped yet, -EFAULT for
 * anything else. The heap and stack have no VMA here, so a present page there
 * is found by its page table entry. */
static int numa_page_status(vm_space_t *vs, uint64_t va)
{
	va &= ~(uint64_t)(PAGE_SIZE - 1);
	int r = -EFAULT;
	uint64_t cf = spin_lock_irq(&vs->fault_lock);
	if (arch_vm_get_paddr(vs->root, va)) r = 0;
	else {
		uint64_t *pte = arch_pte_find(vs, va);
		if (pte && swp_pte_is(*pte)) r = -ENOENT;
		for (vma_t *v = vs->vmas; v && r == -EFAULT; v = v->next)
			if (va >= v->vaddr && va < v->vaddr + v->size && v->file && !(v->flags & VMA_ANON))
				r = -ENOENT;
	}
	spin_unlock_irq(&vs->fault_lock, cf);
	return r;
}

static long sys_move_pages(pid_t pid, unsigned long count, void *const *pages,
                           const int *nodes, int *status, int flags)
{
	if (flags & ~(MPOL_MF_MOVE | MPOL_MF_MOVE_ALL)) return -EINVAL;
	if ((flags & MPOL_MF_MOVE_ALL) && !capable_task(task_current(), CAP_SYS_NICE)) return -EPERM;
	long err = 0;
	vm_space_t *vs = numa_target_vm(pid, &err);
	if (!vs) return err;
	for (unsigned long i = 0; i < count && !err; i++) {
		void *addr;
		int st;
		if (copy_from_user(&addr, pages + i, sizeof addr)) { err = -EFAULT; break; }
		if (nodes) {
			int node;
			if (copy_from_user(&node, nodes + i, sizeof node)) { err = -EFAULT; break; }
			if (node < 0 || node >= NUMA_NODES) { err = -ENODEV; break; }
		}
		st = numa_page_status(vs, (uint64_t)(uintptr_t)addr);
		if (copy_to_user(status + i, &st, sizeof st)) err = -EFAULT;
		if ((i & 255) == 255) cond_resched();   /* a long array yields */
	}
	vm_destroy(vs);
	return err;
}

/* Linux's get_nodes: maxnode - 1 bits of mask, at most PAGE_SIZE * 8 of them;
 * *any is set if a node bit Ranix has is set, *other if any other bit is */
static long numa_read_mask(const unsigned long *mask, unsigned long maxnode, int *any, int *other)
{
	*any = *other = 0;
	if (maxnode) maxnode--;
	if (!maxnode || !mask) return 0;
	if (maxnode > 4096UL * 8) return -EINVAL;
	const unsigned long bits = 8 * sizeof(unsigned long);
	for (unsigned long w = 0; w * bits < maxnode; w++) {
		unsigned long v;
		if (copy_from_user(&v, mask + w, sizeof v)) return -EFAULT;
		unsigned long left = maxnode - w * bits;
		if (left < bits) v &= (1UL << left) - 1;
		unsigned long ours = w == 0 ? (1UL << NUMA_NODES) - 1 : 0;
		if (v & ours) *any = 1;
		if (v & ~ours) *other = 1;
	}
	return 0;
}

static long sys_migrate_pages(pid_t pid, unsigned long maxnode,
                              const unsigned long *old_nodes, const unsigned long *new_nodes)
{
	int old_any, old_other, new_any, new_other;
	long err = numa_read_mask(old_nodes, maxnode, &old_any, &old_other);
	if (!err) err = numa_read_mask(new_nodes, maxnode, &new_any, &new_other);
	if (err) return err;
	vm_space_t *vs = numa_target_vm(pid, &err);
	if (!vs) return err;
	vm_destroy(vs);
	/* a node the task may not use needs CAP_SYS_NICE; past that, nodes
	 * without memory drop out of the target set */
	if (new_other && !capable_task(task_current(), CAP_SYS_NICE)) return -EPERM;
	if (!new_any) return -EINVAL;
	return 0;   /* every page is on node 0 already: none left behind */
}

/* set_mempolicy_home_node(start, len, home_node, flags), Linux 5.17: the node
 * a range's MPOL_BIND or MPOL_PREFERRED_MANY policy allocates from first. As
 * Linux checks: start page-aligned, flags 0 and an online node (Ranix has node
 * 0 alone), else EINVAL, and a range that wraps EINVAL. Linux passes mappings
 * with no policy of their own by; mbind keeps none here (one node leaves
 * nothing to choose), so every range is such and the answer is 0. */
static long sys_set_mempolicy_home_node(uint64_t start, uint64_t len, uint64_t node, uint64_t flags)
{
	if ((start & (PAGE_SIZE - 1)) || flags || node != 0) return -EINVAL;
	uint64_t span = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if ((len && !span) || start + span < start) return -EINVAL;
	return 0;
}

/* The memory-policy and page-placement calls, process_madvise, memfd_secret,
 * mseal and map_shadow_stack. 1: n was one of them and *ret holds its result. */
static int syscall_numa(long n, const long *a, long *ret)
{
	switch (n) {
	case SYS_ARCH_MBIND:         *ret = sys_mbind((int)a[2]); break;
	case SYS_ARCH_SET_MEMPOLICY: *ret = sys_set_mempolicy((int)a[0]); break;
	case SYS_ARCH_GET_MEMPOLICY: *ret = sys_get_mempolicy((int *)a[0], (unsigned long *)a[1], (unsigned long)a[2], (unsigned long)a[4]); break;
	case SYS_ARCH_MOVE_PAGES:    *ret = sys_move_pages((pid_t)a[0], (unsigned long)a[1], (void *const *)a[2], (const int *)a[3], (int *)a[4], (int)a[5]); break;
	case SYS_ARCH_MIGRATE_PAGES: *ret = sys_migrate_pages((pid_t)a[0], (unsigned long)a[1], (const unsigned long *)a[2], (const unsigned long *)a[3]); break;
#ifdef SYS_ARCH_MEMFD_SECRET   /* not on mips: Linux gives it no number there */
	case SYS_ARCH_MEMFD_SECRET:   *ret = sys_memfd_secret((unsigned int)a[0]); break;
#endif
#ifdef SYS_ARCH_MSEAL
	case SYS_ARCH_MSEAL:          *ret = sys_mseal((uint64_t)a[0], (size_t)a[1], (unsigned long)a[2]); break;
#endif
	case SYS_ARCH_SET_MEMPOLICY_HOME_NODE:
		*ret = sys_set_mempolicy_home_node((unsigned long)a[0], (unsigned long)a[1], (unsigned long)a[2], (unsigned long)a[3]);
		break;
#ifdef SYS_ARCH_MAP_SHADOW_STACK
	/* map_shadow_stack (Linux 6.6, x86 CET; arm64 GCS from 6.13): Ranix gives
	 * user space no shadow stacks, so the call answers EOPNOTSUPP as Linux does
	 * on a CPU without them, and glibc runs without one */
	case SYS_ARCH_MAP_SHADOW_STACK: *ret = -EOPNOTSUPP; break;
#endif
	case SYS_ARCH_PROCESS_MADVISE: *ret = sys_process_madvise((int)a[0], (const iovec_t *)a[1], (unsigned long)a[2], (int)a[3], (unsigned int)a[4]); break;
	default:
		return 0;
	}
	return 1;
}
