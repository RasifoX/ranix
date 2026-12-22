/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/landlock.h>
#include <kernel/keys.h>
#include <kernel/kexec.h>
#include <kernel/acct.h>
#include <kernel/pathbuf.h>
#include <kernel/syscall.h>
#include <kernel/psi.h>
#include <kernel/rseq.h>
#include <kernel/eventfd.h>
#include <uapi/vdso.h>
#include <kernel/vdso.h>
#include <kernel/capabilities.h>
#include <kernel/proc.h>
#include <kernel/tick.h>
#include <kernel/nsproxy.h>
#include <kernel/cgroup.h>
#include <kernel/elf.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/sysvipc.h>
#include <kernel/cmdline.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/bug.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/oom.h>
#include <kernel/mm/swap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/smp.h>
#include <kernel/tty/fb_tty.h>
#include <drivers/serial/uart.h>
#include <kernel/board.h>
#include <kernel/net/socket.h>
#include <kernel/net/eth.h>
#include <kernel/net/udp.h>
#include <kernel/net/icmp.h>
#include <kernel/net/ip.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/icmpv6.h>
#include <kernel/net/tcp.h>
#include <kernel/net/net.h>
#include <kernel/pci.h>
#include <kernel/net/netfilter.h>
#include <kernel/net/nat.h>
#include <kernel/net/route.h>
#include <kernel/io_uring.h>
#include <kernel/asess.h>
#include <asm/syscall_legacy.h>
#include <kernel/sigframe.h>
#include <kernel/sigset.h>
#include <kernel/config.h>
#include <kernel/time.h>
#include <kernel/fs/ramfs.h>
#include <kernel/fs/pagefile.h>   /* pagefile_alloc_bytes: a SysV segment's touched pages (sys/syscall_ipc.c) */
#include <kernel/errno.h>
#include <kernel/net/bpf.h>   /* struct sock_fprog_abi: seccomp */
#include <kernel/mm/filecopy.h>
#include <kernel/fscred.h>

/* mmap flags */
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_32BIT     0x40     /* x86_64: an address in the first 2 GB (old JITs, Wine) */
#define MAP_GROWSDOWN 0x0100   /* stack mapping — pages fault in on demand (auto-grow) */
#define MAP_LOCKED    0x2000   /* lock+prefault the mapping (mmap-time mlock) */
#define MAP_POPULATE  0x8000   /* prefault hint — honoured lazily (best-effort) */
#define MAP_HUGETLB   0x40000
#define MAP_FIXED_NOREPLACE 0x100000   /* MAP_FIXED, but EEXIST over anything that is there */
#define MAP_HUGE_SHIFT 26
#define MAP_HUGE_MASK (0x3FU << MAP_HUGE_SHIFT)   /* log2 of the page size */
#define MAP_HUGE_1GB  (30 << MAP_HUGE_SHIFT)

/* mmap prot */
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

/* stat struct (kernel ABI): each arch's own layout */
#include <asm/stat.h>

typedef struct {
	void  *iov_base;
	size_t iov_len;
} iovec_t;

/* ── helpers ─────────────────────────────────────────────── */

static int resolve_path(char *out, int dirfd, const char *upath);
static int resolve_path_slash(char *out, int dirfd, const char *upath, int *slash);
static int resolve_new_path(char *out, int dirfd, const char *upath, int directory);

/* read/write/open/stat syscalls → sys/syscall_io.c */
static long sys_write(int fd, const void *buf, size_t len);
static long sys_read(int fd, void *buf, size_t len);
static long sys_writev(int fd, const iovec_t *iov, int cnt);
static long sys_sendfile(int out_fd, int in_fd, int64_t *offset, size_t count);
static long sys_readv(int fd, const iovec_t *iov, int cnt);
static long sys_open(const char *path, int flags, mode_t mode);
static long sys_openat(int dirfd, const char *path, int flags, mode_t mode);
static long sys_close(int fd);
static off_t sys_lseek(int fd, off_t off, int whence);
static long sys_fstat(int fd, linux_stat_t *st);

/* VMAs describe the address space, not a single thread, so they live on the
 * shared vm_space and every thread sees the same list (Linux keeps the VMA
 * tree in mm_struct). Because all threads share the list, every traversal and
 * mutation runs under the space's fault_lock — the same lock the page-fault
 * handler already holds while it walks the list — so a concurrent mmap/mprotect/
 * munmap on another CPU can't corrupt it mid-scan. The *_locked helpers assume
 * the caller holds it; the public entry points take it. A thread that lacks a
 * vm only during teardown has no regions to track. */
/* v, not yet in the space, into its tree and list at v->vaddr. fault_lock held. */
void vma_link_locked(vm_space_t *vs, vma_t *v)
{
	struct avl_node *parent = NULL, *c = vs->vma_tree.node;
	int dir = 0;
	while (c) {
		parent = c;
		dir = v->vaddr >= avl_entry(c, vma_t, node)->vaddr;
		c = dir ? c->right : c->left;
	}
	avl_link(&vs->vma_tree, &v->node, parent, dir, NULL);
	vs->mapped += v->size;
	struct avl_node *pn = avl_prev(&v->node), *nn = avl_next(&v->node);
	v->prev = pn ? avl_entry(pn, vma_t, node) : NULL;
	v->next = nn ? avl_entry(nn, vma_t, node) : NULL;
	if (v->prev) v->prev->next = v; else vs->vmas = v;
	if (v->next) v->next->prev = v;
}

/* v out of its space's tree and list; v->next is then free for vma_gone. */
void vma_unlink_locked(vm_space_t *vs, vma_t *v)
{
	avl_erase(&vs->vma_tree, &v->node, NULL);
	vs->mapped -= v->size;
	if (v->prev) v->prev->next = v->next; else vs->vmas = v->next;
	if (v->next) v->next->prev = v->prev;
	v->prev = v->next = NULL;
}

/* The VMA holding addr, or NULL. fault_lock held. */
vma_t *vma_find_locked(vm_space_t *vs, uint64_t addr)
{
	vma_t *v = vma_first_after_locked(vs, addr);
	return v && v->vaddr <= addr ? v : NULL;
}

/* The first VMA ending past addr (the one holding it, else the next above it),
 * or NULL: Linux's find_vma. fault_lock held. */
vma_t *vma_first_after_locked(vm_space_t *vs, uint64_t addr)
{
	vma_t *best = NULL;
	for (struct avl_node *c = vs->vma_tree.node; c; ) {
		vma_t *v = avl_entry(c, vma_t, node);
		if (v->vaddr + v->size > addr) { best = v; c = c->left; }
		else c = c->right;
	}
	return best;
}

/* Does a VMA overlap [lo, hi)? fault_lock held. */
static int vma_overlaps_locked(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	vma_t *v = vma_first_after_locked(vs, lo);
	return v && v->vaddr < hi;
}

/* Is a sealed VMA (mseal) in [lo, hi)? Every call that would unmap, move or
 * reprotect the range asks first and answers EPERM, as Linux's can_modify_mm. */
static int vma_range_sealed(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	if (!vs || hi <= lo) return 0;
	int sealed = 0;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vma_first_after_locked(vs, lo); v && v->vaddr < hi && !sealed; v = v->next)
		sealed = (v->flags & VMA_SEALED) != 0;
	spin_unlock_irq(&vs->fault_lock, f);
	return sealed;
}

static vma_t *vma_add_locked(vm_space_t *vs, uint64_t vaddr, uint64_t size, uint32_t flags)
{
	vma_t *v = kmalloc(sizeof(*v));
	if (!v) return NULL;
	v->vaddr = vaddr;
	v->size  = size;
	v->flags = flags;
	v->file  = NULL;
	v->pgoff = 0;
	vma_link_locked(vs, v);
	vs->map_count++;
	return v;
}

/* A piece [vaddr, vaddr+size) of src, as a split leaves it: a file VMA's piece
 * holds its own file reference, at its own offset. */
static void vma_add_like_locked(vm_space_t *vs, const vma_t *src, uint64_t vaddr, uint64_t size,
                                uint32_t flags)
{
	vma_t *v = vma_add_locked(vs, vaddr, size, flags);
	if (!v) return;
	v->pgoff = src->pgoff + (vaddr - src->vaddr);   /* says nothing in anonymous memory */
	if (src->file) vma_file_attach(v, src->file);
}

/* v narrowed to [lo, hi), which lies in it, with flags f; what it leaves on
 * either side becomes a VMA of its own, like it (mprotect, madvise, mlock). v is
 * narrowed first: a piece linked while v still started at its old address
 * would sort after it and break the order. fault_lock held. */
void vma_split_locked(vm_space_t *vs, vma_t *v, uint64_t lo, uint64_t hi, uint32_t f)
{
	uint64_t vstart = v->vaddr, vend = v->vaddr + v->size;
	uint32_t oldf = v->flags;
	vma_t old = *v;   /* the pieces take the file and offsets from the old geometry */
	v->pgoff += lo - vstart;
	vs->mapped -= v->size - (hi - lo);   /* the pieces' links add theirs back */
	v->vaddr = lo; v->size = hi - lo; v->flags = f;
	if (vstart < lo) vma_add_like_locked(vs, &old, vstart, lo - vstart, oldf);
	if (hi < vend)   vma_add_like_locked(vs, &old, hi, vend - hi, oldf);
}

/* A removed VMA: one with a file waits on vma_gone, as putting the file may
 * sleep and the caller holds fault_lock. */
static void vma_drop_locked(vm_space_t *vs, vma_t *v)
{
	vs->map_count--;
	if (!v->file) { kfree(v); return; }
	v->next = vs->vma_gone;
	vs->vma_gone = v;
}

/* Two VMAs are one region if they meet and are alike: anonymous, private, not
 * hugetlb, no file, every flag the same (Linux vma_merge, for the anonymous
 * case). Ranix kept one VMA per mmap and per split, so a program that grew its
 * heap in pieces, or mprotected a range and back, held many where Linux holds
 * one, which /proc/PID/maps showed and a VMA limit would count. */
static int vma_mergeable(const vma_t *a, const vma_t *b)
{
	return !a->file && !b->file && a->flags == b->flags && (a->flags & VMA_ANON) &&
	       !(a->flags & (VMA_SHARED | VMA_HUGE | VMA_HUGE_1G | VMA_NOMERGE));
}

/* Merge the alike VMAs that meet in or at the edges of [lo, hi). fault_lock held;
 * the merged-away VMAs have no file, so they are freed at once. One pass finds
 * the few VMAs touching the range; the list is walked again only to unlink one
 * that merged (it was two nested walks per call: quadratic in the VMA count). */
static void vma_merge_locked(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	for (;;) {
		vma_t *near[16];
		int n = 0;
		/* the VMAs touching [lo, hi], edges included: from the one ending at or
		 * past lo (first_after(lo - 1)) up the address-ordered list */
		for (vma_t *v = vma_first_after_locked(vs, lo ? lo - 1 : 0); v && n < 16 && v->vaddr <= hi; v = v->next)
			near[n++] = v;
		vma_t *a = NULL, *b = NULL;
		for (int i = 0; i < n && !a; i++)
			for (int j = 0; j < n; j++)
				if (i != j && near[i]->vaddr + near[i]->size == near[j]->vaddr && vma_mergeable(near[i], near[j])) {
					a = near[i]; b = near[j];
					break;
				}
		if (!a) return;
		vma_unlink_locked(vs, b);   /* takes b's size out of vs->mapped ... */
		a->size += b->size;         /* ... a takes b's pages: anonymous, nothing else to move */
		vs->mapped += b->size;
		kfree(b);
		vs->map_count--;
	}
}

/* A gone VMA's file, put holding no lock; the last mapping of a SysV segment
 * removed while attached takes the segment with it (Linux shm_close). */
void vma_file_attach(vma_t *v, vfs_file_t *f)
{
	atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	if (f->inode) atomic_fetch_add32((volatile uint32_t *)&f->inode->vma_maps, 1);
	v->file = f;
}

static void vma_put_file(vma_t *v)
{
	if (!v->file) return;
	vfs_inode_t *in = v->file->inode;
	int dest = in && in->sysv_shm == 3;
	if (in) atomic_sub_fetch32((volatile uint32_t *)&in->vma_maps, 1);   /* before the put: the file holds in */
	fput(v->file);
	if (dest) shm_mapping_gone(in);
}

/* After fault_lock is dropped: put the files of the VMAs removed under it. */
static void vma_reap(vm_space_t *vs)
{
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vs->vma_gone;
	vs->vma_gone = NULL;
	spin_unlock_irq(&vs->fault_lock, f);
	while (v) {
		vma_t *next = v->next;
		vma_put_file(v);
		kfree(v);
		v = next;
	}
}

int vma_add_space(vm_space_t *vs, uint64_t vaddr, uint64_t size, uint32_t flags, uint64_t pgoff)
{
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_add_locked(vs, vaddr, size, flags);
	if (v) v->pgoff = pgoff;
	spin_unlock_irq(&vs->fault_lock, f);
	return v ? 0 : -ENOMEM;
}

void vma_add(process_t *p, uint64_t vaddr, uint64_t size, uint32_t flags)
{
	if (p->vm) vma_add_space(p->vm, vaddr, size, flags, 0);
}

static void vma_clip_locked(vm_space_t *vs, uint64_t va, uint64_t len)
{
	uint64_t end = va + len;
	int changed = 1;
	while (changed) {
		changed = 0;
		for (vma_t *v = vma_first_after_locked(vs, va); v && v->vaddr < end; v = v->next) {
			uint64_t vend = v->vaddr + v->size;
			uint64_t lv = v->vaddr, ls = (va > v->vaddr) ? va - v->vaddr : 0;
			uint64_t rv = end,      rs = (vend > end)    ? vend - end    : 0;
			uint32_t fl = v->flags;
			vma_unlink_locked(vs, v);
			if (ls) vma_add_like_locked(vs, v, lv, ls, fl);
			if (rs) vma_add_like_locked(vs, v, rv, rs, fl);
			vma_drop_locked(vs, v);
			changed = 1;   /* list mutated — restart the scan */
			break;
		}
	}
}

/* Unmap [va, va+len): the regions first, trimmed or split where they reach past
 * it, then the pages. The other way round a sibling's access between the two
 * found its region still there and got a new page: a read of unmapped memory
 * answered 0, and that page stayed under whatever was mapped there next. The
 * files go last, so a segment's pages are out before its last detach. Callers
 * hold map_lock: nothing else is mapped here until the pages are gone. */
void vm_unmap_region(process_t *p, uint64_t va, uint64_t len)
{
	if (!p->vm) return;
	uint64_t f = spin_lock_irq(&p->vm->fault_lock);
	vma_clip_locked(p->vm, va, len);
	spin_unlock_irq(&p->vm->fault_lock, f);
	filecopy_drop(p->vm, va, len);   /* a shared copy of a file writes back while its pages are here */
	vm_unmap_range(p->vm, va, va + len);
	vma_reap(p->vm);
}

/* Clip [va,va+len) and install one fresh VMA over it, atomically under the lock
 * so a concurrent fault never observes the gap between the clip and the add.
 * This is the install step every mmap variant uses. */
void vma_replace(process_t *p, uint64_t va, uint64_t len, uint32_t flags)
{
	if (!p->vm) return;
	uint64_t f = spin_lock_irq(&p->vm->fault_lock);
	vma_clip_locked(p->vm, va, len);
	vma_add_locked(p->vm, va, len, flags);
	vma_merge_locked(p->vm, va, va + len);
	spin_unlock_irq(&p->vm->fault_lock, f);
	vma_reap(p->vm);
}

/* vma_replace for a lazily filled file mapping: the VMA takes its own file
 * reference; its pages come in at the fault (mm/vm.c, fault_file). */
static int vma_replace_file(process_t *p, uint64_t va, uint64_t len, uint32_t flags,
                            vfs_file_t *file, uint64_t pgoff)
{
	if (!p->vm) return -ENOMEM;
	uint64_t f = spin_lock_irq(&p->vm->fault_lock);
	vma_clip_locked(p->vm, va, len);
	vma_t *v = vma_add_locked(p->vm, va, len, flags);
	if (v) {
		vma_file_attach(v, file);
		v->pgoff = pgoff;
	}
	spin_unlock_irq(&p->vm->fault_lock, f);
	vma_reap(p->vm);
	return v ? 0 : -ENOMEM;
}

/* VMAs over the parts of [lo, hi) no VMA covers yet: exec's record of the
 * image's eagerly loaded pages, around the file regions the loader made. */
/* The parts of [lo, hi) no VMA covers become anonymous VMAs with flags; the
 * space need not be any task's yet (exec builds the new image's first). */
void vma_add_gaps_space(vm_space_t *vs, uint64_t lo, uint64_t hi, uint32_t flags)
{
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	while (lo < hi) {
		uint64_t next = hi;   /* start of the first VMA at or above lo, or its end if lo is in it */
		int inside = 0;
		for (vma_t *v = vs->vmas; v; v = v->next) {
			uint64_t ve = v->vaddr + v->size;
			if (lo >= v->vaddr && lo < ve) { inside = 1; next = ve; break; }
			if (v->vaddr > lo && v->vaddr < next) next = v->vaddr;
		}
		if (next > hi) next = hi;
		if (!inside && !vma_add_locked(vs, lo, next - lo, flags)) break;
		lo = next;
	}
	spin_unlock_irq(&vs->fault_lock, f);
}

void vma_add_gaps(process_t *p, uint64_t lo, uint64_t hi, uint32_t flags)
{
	if (p->vm) vma_add_gaps_space(p->vm, lo, hi, flags);
}

/* A file region, filled at the fault, in a space no task runs yet (exec builds
 * the new image's before switching to it): taking its own file reference. */
int vma_add_file_space(vm_space_t *vs, uint64_t va, uint64_t len, uint32_t flags,
                       vfs_file_t *file, uint64_t pgoff)
{
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_clip_locked(vs, va, len);
	vma_t *v = vma_add_locked(vs, va, len, flags);
	if (v) {
		vma_file_attach(v, file);
		v->pgoff = pgoff;
	}
	spin_unlock_irq(&vs->fault_lock, f);
	vma_reap(vs);
	return v ? 0 : -ENOMEM;
}

/* Free the whole VMA list of an address space. Called from vm_destroy when the
 * last thread drops its reference — the regions outlive any single thread. */
void vma_free_space(vm_space_t *vs)
{
	if (!vs) return;
	vm_space_del(vs);   /* first: no walk over the spaces finds it half gone */
	filecopy_drop(vs, 0, (uint64_t)-1);   /* shared file copies go back first */
	vma_t *v = vs->vmas;
	while (v) {
		vma_t *next = v->next;
		vma_put_file(v);
		kfree(v);
		v = next;
	}
	vs->vmas = NULL;
	vs->vma_tree.node = NULL;
	vs->map_count = 0;
	vs->mapped = 0;
	vma_reap(vs);
	fput(vs->exe_file);
	vs->exe_file = NULL;
}

/* exit/getpid → sys/syscall_proc.c; reboot/syslog/utimensat → sys/syscall_misc.c */

static uint64_t rng_next(void); /* defined below, used by execve + getrandom */

#define USER_STACK_TOP_   ARCH_USER_STACK_TOP
#define USER_MMAP_BASE_   ARCH_USER_MMAP_BASE

/* sys_execve → sys/syscall_proc.c */

/* sys_rt_sigreturn → sys/syscall_sig.c */

/* pipe2/fork/vfork/waitpid/arch_prctl → sys/syscall_proc.c */

/* prlimit64/sched_yield/sched_*affinity/prctl → sys/syscall_misc.c */

/* splitmix64 — fast, high-quality 64-bit PRNG (Sebastiano Vigna) */
static uint64_t rng_state = 0xdeadbeefcafebabe;

static uint64_t rng_next(void)
{
	rng_state += 0x9e3779b97f4a7c15ULL ^ kernel_ticks;
	uint64_t z = rng_state;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

/* getrandom + statx (and linux_statx_t) → sys/syscall_misc.c */


/* memory-management syscalls (defined in sys/syscall_mm.c, included last) —
 * forward-declared so the other sys/*.c units can call them */
static long sys_brk(uint64_t addr);
static long sys_mmap(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off);
static long mmap_generic(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off);
static long sys_munmap(uint64_t addr, size_t len);
static long munmap_locked(process_t *p, uint64_t addr, size_t len);
static long sys_mprotect(uint64_t addr, size_t len, int prot);
static long sys_madvise(uint64_t addr, size_t len, int advice);
static long sys_msync(uint64_t addr, size_t len, int flags);
static long sys_mlock(uint64_t addr, size_t len);
static long sys_munlock(uint64_t addr, size_t len);
static long sys_mlock2(uint64_t addr, size_t len, int flags);
static long sys_mlockall(int flags);
static long sys_swapon(const char *path, int flags);
static long sys_swapoff(const char *path);
static long sys_munlockall(void);

/* signal-management syscalls (defined in sys/syscall_sig.c) */
static long sys_rt_sigaction(int sig, const sigaction_t *act, sigaction_t *oldact, size_t sigsetsize);
static long sys_rt_sigprocmask(int how, const uint64_t *set, uint64_t *oldset, size_t sigsetsize);
static long sys_kill(pid_t pid, int sig);
static long kill_task(process_t *t, int sig);
static long pidfd_signal_task(process_t *t, int sig, const void *uinfo);
static long sys_tgkill(pid_t tgid, pid_t tid, int sig);
static long sys_rt_sigqueueinfo(pid_t pid, int sig, const void *uinfo);
static long sys_rt_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig, const void *uinfo);

/* A struct that grows with new fields at its end, passed with its size: usize
 * bytes of the caller's into the ksize bytes known here. Fields an older caller
 * does not have read as 0; a newer caller's have to be 0 (E2BIG), so nothing
 * asked for is dropped. The least size is each call's own to check. */
static long struct_from_user(void *dst, size_t ksize, const void *usrc, size_t usize)
{
	if (usize > PAGE_SIZE) return -E2BIG;
	size_t have = usize < ksize ? usize : ksize;
	memset((uint8_t *)dst + have, 0, ksize - have);
	if (copy_from_user(dst, usrc, have)) return -EFAULT;
	for (size_t off = ksize; off < usize; ) {
		uint8_t b[64];
		size_t n = usize - off < sizeof b ? usize - off : sizeof b;
		if (copy_from_user(b, (const uint8_t *)usrc + off, n)) return -EFAULT;
		for (size_t i = 0; i < n; i++) if (b[i]) return -E2BIG;
		off += n;
	}
	return 0;
}

#include "sys/syscall_fs.c"
#include "sys/syscall_proc.c"
#include "sys/syscall_futex_pi.c"
#include "sys/syscall_futex2.c"   /* futex_wake, futex_wait, futex_requeue */
#include "sys/syscall_lsm.c"      /* lsm_list_modules, lsm_get/set_self_attr */
#include "sys/syscall_module.c"   /* init_module, finit_module, delete_module */
#include "sys/syscall_timer.c"
#include "sys/syscall_io.c"
#include "sys/syscall_event.c"
#include "sys/syscall_net.c"
#include "sys/syscall_misc.c"
#include "sys/syscall_splice.c"    /* splice, tee, vmsplice */
#include "sys/syscall_fhandle.c"   /* name_to_handle_at, open_by_handle_at */
#include "sys/syscall_quota.c"     /* quotactl, quotactl_fd */
#include "sys/syscall_mountapi.c"
#include "sys/syscall_ptrace.c"
#include "sys/syscall_ipc.c"
#include "sys/syscall_mm.c"
#include "sys/syscall_numa.c"   /* move_pages, migrate_pages */
#include "sys/syscall_sig.c"
#include "sys/syscall_compat.c"
#include "sys/syscall_time32.c"
#include "sys/syscall_ids16.c"
#include "sys/syscall_old32.c"

void syscall_eintr_final(void)
{
	task_current()->sys_eintr_final = 1;
}

/* The call a number reaches: an older number (o32's time32 forms, truncate64,
 * the pread pair...) as the call that replaced it, for rules that go by the
 * call, whatever number reached it (asm/syscall_legacy.h). */
long syscall_successor(long n)
{
#ifdef ARCH_SYSCALL_SUCCESSORS
#define SUCCESSOR(old, new) if (n == (old)) return (new);
	ARCH_SYSCALL_SUCCESSORS(SUCCESSOR)
#undef SUCCESSOR
#endif
	return n;
}

/* What becomes of a call that a signal interrupted, as Linux's ERESTART codes
 * and signal(7) sort them: SYSINTR_FINAL reports EINTR always, SYSINTR_NOHAND
 * goes on when no handler ran (a stop and a continue), SYSINTR_SA also after a
 * handler with SA_RESTART. */
static int syscall_restart_kind(long n)
{
	n = syscall_successor(n);
	switch (n) {
#ifdef SYS_ARCH_EPOLL_WAIT
	case SYS_ARCH_EPOLL_WAIT:
#endif
	case SYS_ARCH_EPOLL_PWAIT:
	case SYS_ARCH_EPOLL_PWAIT2:
	case SYS_ARCH_RT_SIGTIMEDWAIT:
	case SYS_ARCH_SEMOP:
	case SYS_ARCH_SEMTIMEDOP:
		return SYSINTR_FINAL;
#ifdef SYS_ARCH_PAUSE
	case SYS_ARCH_PAUSE:
#endif
#ifdef SYS_ARCH_POLL
	case SYS_ARCH_POLL:
#endif
#ifdef SYS_ARCH_SELECT
	case SYS_ARCH_SELECT:
#endif
	case SYS_ARCH_PPOLL:
	case SYS_ARCH_PSELECT6:
	case SYS_ARCH_NANOSLEEP:
	case SYS_ARCH_CLOCK_NANOSLEEP:
	case SYS_ARCH_RT_SIGSUSPEND:
	case SYS_ARCH_MSGRCV:
	case SYS_ARCH_MSGSND:
		return SYSINTR_NOHAND;
	default:
		return SYSINTR_SA;
	}
}

/* The end of a wait that may be entered again after a signal without a handler:
 * the instant the first entry worked out, not a whole span from now. */
uint64_t wait_end_resume(uint64_t end)
{
	process_t *p = task_current();
	if (p->resume_end) end = p->resume_end;
	p->resume_end = 0;
	p->sys_end = end;
	return end;
}

/* ── seccomp BPF (cBPF subset) ───────────────────────────────────────────────
 * Runs the installed classic-BPF programs over a seccomp_data record; the
 * action they return (SECCOMP_RET_*, with its data) is applied in syscall_gate. */
struct seccomp_data { uint32_t nr; uint32_t arch; uint64_t instruction_pointer; uint64_t args[6]; };
_Static_assert(sizeof(struct seccomp_data) == SECCOMP_DATA_SIZE, "seccomp_check bounds loads by this");

#define SECCOMP_AUDIT_ARCH ARCH_AUDIT_ARCH   /* seccomp_data.arch: this ABI's AUDIT_ARCH_* */

static long seccomp_action(uint32_t r)
{
	return (long)r;
}

/* An action's rank. Every filter runs and the most restrictive action wins, as
 * on Linux: KILL_PROCESS, KILL_THREAD, TRAP, ERRNO, USER_NOTIF, TRACE, LOG,
 * ALLOW. An action it does not know counts as KILL_PROCESS. */
static int seccomp_rank(uint32_t r)
{
	switch (r & 0xffff0000u) {
	case SECCOMP_RET_KILL_THREAD: return 1;
	case SECCOMP_RET_TRAP: return 2;
	case SECCOMP_RET_ERRNO: return 3;
	case SECCOMP_RET_USER_NOTIF: return 4;
	case SECCOMP_RET_TRACE: return 5;
	case SECCOMP_RET_LOG: return 6;
	case SECCOMP_RET_ALLOW: return 7;
	default:          return 0;   /* KILL_PROCESS, unknown */
	}
}

/* The 32-bit word at byte offset k of the record, 0 past its end. Copied, not
 * read through a uint32_t pointer: the record's fields are 64-bit, and a
 * mismatched-type load lets the compiler drop the stores that filled them. */
static int seccomp_load(const struct seccomp_data *d, uint32_t k, uint32_t *w)
{
	if ((size_t)k + 4 > sizeof(*d)) return 0;
	__builtin_memcpy(w, (const uint8_t *)d + k, 4);
	return 1;
}

/* A = A op s; 0 for a division by X == 0 (the program then kills, as on Linux) */
static int seccomp_alu(uint16_t code, uint32_t *A, uint32_t s)
{
	switch (BPF_OP(code)) {
	case BPF_ADD: *A += s; break;
	case BPF_SUB: *A -= s; break;
	case BPF_MUL: *A *= s; break;
	case BPF_DIV: if (!s) return 0; *A /= s; break;
	case BPF_OR:  *A |= s; break;
	case BPF_AND: *A &= s; break;
	case BPF_LSH: *A <<= (s & 31); break;
	case BPF_RSH: *A >>= (s & 31); break;
	case BPF_NEG: *A = -*A; break;
	case BPF_XOR: *A ^= s; break;
	default: return 0;
	}
	return 1;
}

/* Runs what seccomp_check let in (kernel/sys/syscall_misc.c). Jumps stay in
 * the program and loads in seccomp_data by that check; the bounds are kept
 * here too. pc and offsets are 64-bit so a huge k cannot wrap back into it. */
static long seccomp_run_filter(const struct seccomp_filter *flt, const struct seccomp_data *d)
{
	const struct sock_filter *f = flt->insns;
	uint32_t A = 0, X = 0, M[BPF_MEMWORDS] = { 0 };
	for (size_t pc = 0; pc < flt->len; pc++) {
		const struct sock_filter *i = &f[pc];
		uint32_t s = (i->code & BPF_X) ? X : i->k;
		if (BPF_CLASS(i->code) == BPF_CL_ALU) {
			if (!seccomp_alu(i->code, &A, s)) return 0;
			continue;
		}
		if (BPF_CLASS(i->code) == BPF_CL_JMP) {
			int t;
			switch (BPF_OP(i->code)) {
			case BPF_JA:   pc += i->k; continue;
			case BPF_JEQ:  t = A == s; break;
			case BPF_JGT:  t = A > s; break;
			case BPF_JGE:  t = A >= s; break;
			case BPF_JSET: t = (A & s) != 0; break;
			default:       return 0;
			}
			pc += t ? i->jt : i->jf;
			continue;
		}
		switch (i->code) {
		case BPF_LD_W_ABS:  if (!seccomp_load(d, i->k, &A)) return 0; break;
		case BPF_LD_W_LEN:  A = (uint32_t)sizeof(*d); break;
		case BPF_LDX_W_LEN: X = (uint32_t)sizeof(*d); break;
		case BPF_LD_IMM:    A = i->k; break;
		case BPF_LDX_IMM:   X = i->k; break;
		case BPF_LD_MEM:    if (i->k >= BPF_MEMWORDS) return 0; A = M[i->k]; break;
		case BPF_LDX_MEM:   if (i->k >= BPF_MEMWORDS) return 0; X = M[i->k]; break;
		case BPF_ST:        if (i->k >= BPF_MEMWORDS) return 0; M[i->k] = A; break;
		case BPF_STX:       if (i->k >= BPF_MEMWORDS) return 0; M[i->k] = X; break;
		case BPF_TAX:       X = A; break;
		case BPF_TXA:       A = X; break;
		case BPF_RET_K:     return seccomp_action(i->k);
		case BPF_RET_A:     return seccomp_action(A);
		default:            return 0;   /* unknown → kill */
		}
	}
	return 0;   /* fell off the end without RET → kill */
}

/* A kill and SECCOMP_RET_LOG always say so in the kernel log; another refusal
 * does when its filter was installed with SECCOMP_FILTER_FLAG_LOG */
static void seccomp_log(const process_t *p, const struct seccomp_data *d, uint32_t act, int asked)
{
	int rank = seccomp_rank(act);
	if (!asked && rank > seccomp_rank(SECCOMP_RET_KILL_THREAD) && rank != seccomp_rank(SECCOMP_RET_LOG)) return;
	kprintf(KERN_INFO "seccomp: pid=%llu comm=\"%s\" syscall=%u arch=%x ip=%llx action=%x\n",
	        (unsigned long long)p->pid, p->name, d->nr, d->arch,
	        (unsigned long long)d->instruction_pointer, act);
}

/* Every filter in the chain runs; the highest-ranked action wins, and among
 * equals the newest filter's (its data). */
static uint32_t seccomp_run_chain(process_t *p, uint64_t ip, long nr,
                                  long a0, long a1, long a2, long a3, long a4, long a5)
{
	struct seccomp_data d;
	d.nr = (uint32_t)nr; d.arch = SECCOMP_AUDIT_ARCH; d.instruction_pointer = ip;
	d.args[0]=(uint64_t)a0; d.args[1]=(uint64_t)a1; d.args[2]=(uint64_t)a2;
	d.args[3]=(uint64_t)a3; d.args[4]=(uint64_t)a4; d.args[5]=(uint64_t)a5;

	uint32_t act = SECCOMP_RET_ALLOW;
	int log = 0;
	for (const struct seccomp_filter *f = p->seccomp_filter; f; f = f->prev) {
		uint32_t r = (uint32_t)seccomp_run_filter(f, &d);
		if (seccomp_rank(r) < seccomp_rank(act)) { act = r; log = f->log; }
	}
	if ((act & 0xffff0000u) != SECCOMP_RET_ALLOW) seccomp_log(p, &d, act, log);
	return act;
}

/* SECCOMP_RET_KILL_*: end here with SIGSYS, before the call runs, with no
 * handler and nothing after it, as Linux does. KILL_THREAD ends only this
 * thread, the others run on; for the group's last thread it is KILL_PROCESS,
 * the whole group killed by SIGSYS. Linux dumps core for that if allowed. */
static void seccomp_kill(process_t *p, int thread_only)
{
	p->exit_code     = SIGSYS;
	p->killed_by_sig = !thread_only || proc_thread_count(p->tgid) <= 1;
	task_exit();
}

/* seccomp: filter the syscall before dispatch. STRICT allows only
 * read/write/exit/sigreturn; FILTER runs the installed BPF program. A session
 * is gated first, so no filter a task installs can change the gate's answer.
 * 1: the syscall is not run, and *ret is its result. GATE_TRACE: a filter wants
 * the tracer asked, with *ret as the message. */
#define GATE_TRACE 2
static int syscall_gate(process_t *sc, uint64_t ip, long n, const long *a, long *ret)
{
	if (sc->asess && !asess_syscall_allowed(sc, n, a[0], a[1], a[2])) {
		*ret = -1;   /* EPERM */
		return 1;
	} else if (sc->ptrace_options & PTRACE_O_SUSPEND_SECCOMP) {
		return 0;
	} else if (sc->seccomp_mode == 1) {
		if (n != SYS_ARCH_READ && n != SYS_ARCH_WRITE && n != SYS_ARCH_EXIT &&
		    n != SYS_ARCH_EXIT_GROUP && n != SYS_ARCH_RT_SIGRETURN) {
			task_signal_group(sc, SIGKILL);
			return 1;
		}
	} else if (sc->seccomp_mode == 2) {
		uint32_t r = seccomp_run_chain(sc, ip, n, a[0], a[1], a[2], a[3], a[4], a[5]);
		uint32_t data = r & 0xffffu;
		switch (r & 0xffff0000u) {
		case SECCOMP_RET_ALLOW:
		case SECCOMP_RET_LOG:
			return 0;
		case SECCOMP_RET_ERRNO:   /* -data, at most MAX_ERRNO; 0 is success */
			/* data is the filter's errno in the ABI's own numbers, returned
			 * as it is: on mips 77 came back as whatever 77 renumbers to */
			*ret = -(long)arch_errno_generic((int)(data > 4095 ? 4095 : data));
			return 1;
		case SECCOMP_RET_TRAP:    /* not run, rolled back, SIGSYS on the way out */
			*ret = CTX_SYSCALL_ROLLBACK(n, a[0]);
			task_force_seccomp(ip, (int)n, SECCOMP_AUDIT_ARCH, (int)data);
			return 1;
		case SECCOMP_RET_TRACE:
			*ret = (long)data;
			return GATE_TRACE;
		case SECCOMP_RET_USER_NOTIF:   /* no listener here */
			*ret = -38;
			return 1;
		case SECCOMP_RET_KILL_THREAD:
			seccomp_kill(sc, 1);
			return 1;
		default:                     /* KILL_PROCESS, unknown */
			seccomp_kill(sc, 0);
			return 1;
		}
	}
	return 0;
}

/* Syscalls whose first argument is a fd. Their handlers look the file up and may
 * sleep with it, while a sibling thread can close the fd: the dispatcher holds a
 * reference for the whole call, so the file outlives every path through them. */
static int syscall_takes_fd0(long n)
{
	switch (n) {
	case SYS_ARCH_READ: case SYS_ARCH_WRITE: case SYS_ARCH_READV: case SYS_ARCH_WRITEV:
	case SYS_ARCH_LSEEK: case SYS_ARCH_IOCTL: case SYS_ARCH_FCNTL: case SYS_ARCH_FSTAT:
	case SYS_ARCH_GETDENTS64: case SYS_ARCH_FTRUNCATE: case SYS_ARCH_FCHMOD:
	case SYS_ARCH_FCHOWN: case SYS_ARCH_FSYNC: case SYS_ARCH_FDATASYNC:
	case SYS_ARCH_SYNC_FILE_RANGE: case SYS_ARCH_FCHDIR: case SYS_ARCH_FLOCK:
	case SYS_ARCH_FSTATFS: case SYS_ARCH_FGETXATTR: case SYS_ARCH_PREAD64:
#ifdef SYS_ARCH_FSTATFS64
	case SYS_ARCH_FSTATFS64:
#endif
	case SYS_ARCH_PWRITE64: case SYS_ARCH_SENDFILE: case SYS_ARCH_SENDTO:
	case SYS_ARCH_RECVFROM: case SYS_ARCH_SENDMSG: case SYS_ARCH_RECVMSG:
	case SYS_ARCH_SENDMMSG: case SYS_ARCH_RECVMMSG: case SYS_ARCH_CONNECT:
	case SYS_ARCH_BIND: case SYS_ARCH_LISTEN: case SYS_ARCH_ACCEPT: case SYS_ARCH_ACCEPT4:
	case SYS_ARCH_SHUTDOWN: case SYS_ARCH_GETSOCKNAME: case SYS_ARCH_GETPEERNAME:
	case SYS_ARCH_SETSOCKOPT: case SYS_ARCH_GETSOCKOPT: case SYS_ARCH_EPOLL_CTL:
	case SYS_ARCH_EPOLL_PWAIT: case SYS_ARCH_TIMERFD_SETTIME: case SYS_ARCH_TIMERFD_GETTIME:
	case SYS_ARCH_SIGNALFD4: case SYS_ARCH_INOTIFY_ADD_WATCH: case SYS_ARCH_INOTIFY_RM_WATCH:
	case SYS_ARCH_MQ_TIMEDSEND: case SYS_ARCH_MQ_TIMEDRECEIVE: case SYS_ARCH_MQ_GETSETATTR:
	case SYS_ARCH_MQ_NOTIFY:
	case SYS_ARCH_SPLICE: case SYS_ARCH_COPY_FILE_RANGE: case SYS_ARCH_FALLOCATE:
	case SYS_ARCH_TEE: case SYS_ARCH_VMSPLICE:
	case SYS_ARCH_IO_URING_ENTER: case SYS_ARCH_IO_URING_REGISTER:
	case SYS_ARCH_PIDFD_SEND_SIGNAL: case SYS_ARCH_SETNS:
	ARCH_SYSCALL_LEGACY_FD_CASES
		return 1;
	default:
		return 0;
	}
}

/* ranix.slowsys on the command line: log each syscall that held its caller
 * longer than 150 ms, except the ones that exist to wait. A trace for "where
 * does this program spend its time" without stopping it under ptrace. */
int slowsys_on = -1;
uint64_t slowsys_ns(void) { int64_t s, ns; mono_time(&s, &ns); return (uint64_t)(s * 1000000000LL + ns); }
static int slowsys_waits(long n)
{
	switch (n) {
	case SYS_ARCH_NANOSLEEP: case SYS_ARCH_CLOCK_NANOSLEEP: case SYS_ARCH_WAIT4:
	case SYS_ARCH_WAITID: case SYS_ARCH_FUTEX: case SYS_ARCH_FUTEX_WAITV: case SYS_ARCH_FUTEX_WAIT2: case SYS_ARCH_PSELECT6: case SYS_ARCH_PPOLL:
	case SYS_ARCH_EPOLL_PWAIT: case SYS_ARCH_EPOLL_PWAIT2:
	ARCH_SYSCALL_LEGACY_WAIT_CASES
		return 1;
	}
	return 0;
}

/* Syscall entry under slowsys: note the start time in *ss_s and *ss_ns, and log a
 * long stretch back in user mode since the last syscall. */
static void slowsys_enter(arch_context_t *ctx, int64_t *ss_s, int64_t *ss_ns)
{
	if (slowsys_on < 0) slowsys_on = cmdline_has("ranix.slowsys") ? 1 : 0;
	if (!slowsys_on) return;
	mono_time(ss_s, ss_ns);
	/* time back in user mode since the last syscall: CPU, faults or waiting to run */
	process_t *sc = task_current();
	uint64_t now = (uint64_t)(*ss_s * 1000000000LL + *ss_ns);
	if (sc->ss_exit_ns && now - sc->ss_exit_ns >= 500000000ULL)
		kprintf(KERN_INFO "slowsys: user pid=%u tid=%llu %lu ms faults=%u in %lu ms prev=%d next=%ld\n",
		        sc->tgid, sc->pid, (unsigned long)((now - sc->ss_exit_ns) / 1000000), sc->ss_faults,
		        (unsigned long)(sc->ss_fault_ns / 1000000), sc->ss_prevnr, (long)CTX_SYSCALL_N(ctx));
}

/* Syscall exit under slowsys: log syscall n if it took too long. */
static void slowsys_exit(long n, long ret, const long *a, int64_t ss_s, int64_t ss_ns)
{
	if (!slowsys_on) return;
	/* a wait is logged only when it ran 500 ms or more, with its arguments */
	int w = slowsys_waits(n);
	int64_t e_s, e_ns; mono_time(&e_s, &e_ns);
	int64_t ms = (e_s - ss_s) * 1000 + (e_ns - ss_ns) / 1000000;
	if (ms >= (w ? 500 : 150))
		kprintf(KERN_INFO "slowsys: %s pid=%u tid=%llu nr=%ld ret=%ld %ld ms a0=%lx a1=%lx a2=%lx a3=%lx\n",
		        w ? "wait" : "call", task_current()->tgid, task_current()->pid, n, ret, (long)ms,
		        a[0], a[1], a[2], a[3]);
	process_t *sc = task_current();
	sc->ss_exit_ns = (uint64_t)(e_s * 1000000000LL + e_ns); sc->ss_faults = 0; sc->ss_fault_ns = 0; sc->ss_prevnr = (int)n;
}

/* Flags clone(2) and clone3(2) act on (Linux values). */
#define CLONE_VM       0x00000100
#define CLONE_THREAD   0x00010000
#define CLONE_SETTLS   0x00080000
#define CLONE_PTID     0x00100000 /* CLONE_PARENT_SETTID */
#define CLONE_CTID     0x00200000 /* CLONE_CHILD_CLEARTID */
#define CLONE_CSETTID  0x01000000 /* CLONE_CHILD_SETTID */
#define CLONE_VFORK    0x00004000
#define CLONE_SIGHAND_ 0x00000800
#define CLONE_PARENT_  0x00008000
#define CLONE_PIDFD    0x00001000
#define CLONE_DETACHED 0x00400000
#define CLONE_CLEAR_SIGHAND (1ULL << 32)
#define CLONE_INTO_CGROUP   (1ULL << 33)

/* The checks Linux's copy_process makes for every clone: signal handlers are
 * shared only with the address space, a thread only with the handlers, a new
 * user namespace takes a private fs, and a pidfd is for a process, not a
 * thread. */
static long clone_flags_check(uint64_t flags)
{
	if ((flags & CLONE_SIGHAND_) && !(flags & CLONE_VM)) return -EINVAL;
	if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND_)) return -EINVAL;
	if ((flags & CLONE_NEWUSER) && (flags & CLONE_FS)) return -EINVAL;
	if ((flags & CLONE_PIDFD) && (flags & (CLONE_THREAD | CLONE_DETACHED))) return -EINVAL;
	return 0;
}

/* Run fork(flags) for clone/clone3 with CLONE_PIDFD: the fd first, written to
 * *where before the child exists (a bad address is EFAULT, no child), bound
 * to the child after. */
static long clone_with_pidfd(uint64_t flags, int *where, long (*go)(const void *), const void *arg)
{
	if (!(flags & CLONE_PIDFD)) return go(arg);
	int fd = pidfd_reserve(0);
	if (fd < 0) return fd;
	if (copy_to_user(where, &fd, sizeof(fd)) != 0) { pidfd_unreserve(fd); return -EFAULT; }
	long pid = go(arg);
	if (pid <= 0) { pidfd_unreserve(fd); return pid; }
	pidfd_bind(fd, (pid_t)pid);
	return pid;
}

/* clone(2): a vfork child, a thread sharing the address space, or a fork. */
static long syscall_clone_go(const void *arg);

static long syscall_clone(const long *a)
{
	uint64_t flags = (uint64_t)(unsigned long)a[0];
	long e = clone_flags_check(flags);
	if (e) return e;
	/* CLONE_PIDFD writes the fd where the parent tid would go */
	if ((flags & CLONE_PIDFD) && (flags & CLONE_PTID)) return -EINVAL;
	return clone_with_pidfd(flags, (int *)a[2], syscall_clone_go, a);
}

static long syscall_clone_go(const void *arg)
{
	const long *a = arg;
	uint64_t flags = (uint64_t)(unsigned long)a[0];
	/* the child starts straight in iretq and fs_base goes through wrmsr: both
	 * fault in ring 0 on a non-canonical address */
	if (!access_ok((void *)a[1], 0)) return -EINVAL;
	if ((flags & CLONE_SETTLS) &&
	    !access_ok((void *)a[ARCH_CLONE_ARG_TLS], 0)
	   ) return -EPERM;
	if (flags & CLONE_VFORK)
		return sys_vfork((uint64_t)a[1], flags);   /* a[1] = child stack, if any */
	/* a task sharing the address space gets no namespaces of its own here:
	 * refuse rather than make a child that silently keeps the parent's */
	/* namespaces for a process that shares the memory, as Linux allows
	 * (clone09: CLONE_NEWNET | CLONE_VM); not for a thread, and a pid
	 * namespace only through fork's path, so those stay EINVAL here; and
	 * Linux's own: a new mount or user namespace may not share CLONE_FS */
	if ((flags & CLONE_VM) && (flags & CLONE_NEW_ANY) &&
	    ((flags & CLONE_THREAD) || (flags & CLONE_NEWPID))) return -EINVAL;
	if ((flags & (CLONE_NEWNS | CLONE_NEWUSER)) && (flags & CLONE_FS)) return -EINVAL;
	if (flags & CLONE_VM) {
		/* Thread: share address space */
		uint64_t newsp  = (uint64_t)a[1];
		/* ABI: x86_64 clone(flags,newsp,ptid,ctid,tls)
		 *            aarch64 clone(flags,newsp,ptid,tls,ctid) */
		uint32_t *ptid  = (flags & CLONE_PTID)   ? (uint32_t*)a[2] : NULL;
		uint64_t tls    = (flags & CLONE_SETTLS) ? (uint64_t)a[ARCH_CLONE_ARG_TLS] : 0;
		uint32_t *ctid_arg = (uint32_t*)a[ARCH_CLONE_ARG_CTID];
		/* CLEARTID: clear+wake on exit (don't touch at creation).
		 * SETTID: write the tid into *ctid at creation. These are
		 * distinct flags sharing the one ctid argument. */
		uint32_t *clear_tid = (flags & CLONE_CTID)    ? ctid_arg : NULL;
		uint32_t *set_tid   = (flags & CLONE_CSETTID) ? ctid_arg : NULL;
		return (long)proc_clone_vm_ns(newsp, tls, clear_tid, ptid, set_tid, (flags & CLONE_THREAD) ? 0 : (int)((flags & 0xC00) | 1), (flags & CLONE_FS) != 0, flags & CLONE_NEW_ANY);
	}
	uint32_t *ctid = (flags & CLONE_CSETTID) ? (uint32_t *)a[ARCH_CLONE_ARG_CTID] : NULL;
	/* its own stack, if it gave one; the low byte is the exit signal */
	return (long)proc_fork_settid((flags & ~(uint64_t)CLONE_PIDFD) | CLONE_KEXITSIG, (uint64_t)a[1], ctid);
}

/* clone3(2), glibc 2.34+ thread creation. The struct clone_args prefix we use:
 * flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls. */
typedef struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls,
                 set_tid, set_tid_size, cgroup; } clone_args_t;
#define CLONE_ARGS_SIZE_VER0 64

static long syscall_clone3_go(const void *arg);

static long syscall_clone3(const long *a)
{
	clone_args_t ca;
	size_t sz = (size_t)a[1];
	if (sz < CLONE_ARGS_SIZE_VER0) return -EINVAL;
	long e = struct_from_user(&ca, sizeof(ca), (const void *)a[0], sz);
	if (e) return e;
	uint64_t flags = ca.flags;
	/* clone3_args_valid: no flags outside the known ones, the exit signal in
	 * its own field (a valid signal, none for a thread or a sibling), and a
	 * stack is a base with a size */
	if (flags & ~(0xffffffffULL | CLONE_CLEAR_SIGHAND | CLONE_INTO_CGROUP)) return -EINVAL;
	if (flags & (CLONE_DETACHED | (0xff & ~0x80ULL))) return -EINVAL;   /* 0x80: CLONE_NEWTIME */
	if ((flags & (CLONE_SIGHAND_ | CLONE_CLEAR_SIGHAND)) == (CLONE_SIGHAND_ | CLONE_CLEAR_SIGHAND)) return -EINVAL;
	if (ca.exit_signal > NSIG) return -EINVAL;
	if ((flags & (CLONE_THREAD | CLONE_PARENT_)) && ca.exit_signal) return -EINVAL;
	if (ca.stack ? !ca.stack_size : ca.stack_size != 0) return -EINVAL;
	if (ca.stack && !access_ok((void *)ca.stack, ca.stack_size)) return -EFAULT;
	e = clone_flags_check(flags);
	if (e) return e;
	if (!(flags & CLONE_INTO_CGROUP)) return clone_with_pidfd(flags, (int *)ca.pidfd, syscall_clone3_go, &ca);
	/* CLONE_INTO_CGROUP: the child is born in the cgroup the fd names, as
	 * Linux's (systemd and container runtimes start services this way); a
	 * thread stays with its group's (EINVAL). Ranix took the flag and left the
	 * child in its parent's cgroup (LTP clone303). */
	if (ca.cgroup > 0x7fffffffULL || (flags & CLONE_THREAD)) return -EINVAL;
	process_t *me = task_current();
	vfs_file_t *cf = fget_raw(me->fds, (int)ca.cgroup);   /* an O_PATH fd too, as Linux's fdget_raw (LTP opens it so) */
	int err;
	void *cg = cgroup_fork_target(cf, &err);
	if (cf) fput(cf);
	if (!cg) return err;
	me->fork_into_cg = cg;
	long r = clone_with_pidfd(flags, (int *)ca.pidfd, syscall_clone3_go, &ca);
	me->fork_into_cg = NULL;
	cgroup_put(cg);
	return r;
}

static long syscall_clone3_go(const void *arg)
{
	clone_args_t ca = *(const clone_args_t *)arg;
	/* the exit signal goes in the low byte, where clone(2) has it. That byte
	 * is also CLONE_NEWTIME (0x80) here, which fork does not act on (as before):
	 * clearing it keeps it from reading as part of the signal */
	uint64_t flags = (ca.flags & ~(uint64_t)(0xff | CLONE_PIDFD | CLONE_CLEAR_SIGHAND | CLONE_INTO_CGROUP));
	/* set_tid (a chosen pid, for checkpoint/restore) takes CAP_SYS_ADMIN over
	 * the pid namespace (EPERM, as Linux). Choosing pids is not implemented:
	 * a privileged caller is told EINVAL rather than given another pid. */
	if (ca.set_tid_size) {
		if (ca.set_tid_size > 32 || !ca.set_tid) return -EINVAL;
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
		return -EINVAL;
	}
	uint64_t newsp = ca.stack + ca.stack_size;   /* clone3 gives stack base+size */
	if (!access_ok((void *)newsp, 0)) return -EINVAL;
	if ((flags & CLONE_SETTLS) && !access_ok((void *)ca.tls, 0)) return -EPERM;
	if (flags & CLONE_VFORK) {
		/* posix_spawn: a child sharing nothing but running on its own stack
		 * until it execs. CLONE_THREAD is what marks a real thread; VFORK
		 * without it is a spawn, so give it a private (COW) space + that stack. */
		return sys_vfork(newsp, flags);
	}
	/* namespaces for a process that shares the memory, as Linux allows
	 * (clone09: CLONE_NEWNET | CLONE_VM); not for a thread, and a pid
	 * namespace only through fork's path, so those stay EINVAL here; and
	 * Linux's own: a new mount or user namespace may not share CLONE_FS */
	if ((flags & CLONE_VM) && (flags & CLONE_NEW_ANY) &&
	    ((flags & CLONE_THREAD) || (flags & CLONE_NEWPID))) return -EINVAL;
	if ((flags & (CLONE_NEWNS | CLONE_NEWUSER)) && (flags & CLONE_FS)) return -EINVAL;
	if (flags & CLONE_VM) {
		uint32_t *ptid = (flags & CLONE_PTID) ? (uint32_t*)ca.parent_tid : NULL;
		uint64_t tls   = (flags & CLONE_SETTLS) ? ca.tls : 0;
		uint32_t *clear_tid = (flags & CLONE_CTID)    ? (uint32_t*)ca.child_tid : NULL;
		uint32_t *set_tid   = (flags & CLONE_CSETTID) ? (uint32_t*)ca.child_tid : NULL;
		return (long)proc_clone_vm_ns(newsp, tls, clear_tid, ptid, set_tid, (flags & CLONE_THREAD) ? 0 : (int)((flags & 0xC00) | 1), (flags & CLONE_FS) != 0, flags & CLONE_NEW_ANY);
	}
	return (long)proc_fork_settid(flags | CLONE_KEXITSIG | (ca.exit_signal & 0xff), ca.stack ? newsp : 0,
	                              (flags & CLONE_CSETTID) ? (uint32_t *)ca.child_tid : NULL);
}


/* Reading, writing, opening, file system calls and polling. 1: n was one of them and *ret holds its result. */
static int syscall_files(long n, const long *a, long *ret)
{
	switch (n) {
	/* ── I/O ─────────────────────────────────────────────── */
	case SYS_ARCH_READ:     *ret = sys_read((int)a[0], (void*)a[1], (size_t)a[2]); break;
	case SYS_ARCH_WRITE:    *ret = sys_write((int)a[0], (void*)a[1], (size_t)a[2]); break;
	case SYS_ARCH_SENDFILE: *ret = sys_sendfile((int)a[0], (int)a[1], (int64_t*)a[2], (size_t)a[3]); break;
	case SYS_ARCH_READV:   *ret = sys_readv((int)a[0], (const iovec_t*)a[1], (int)a[2]); break;
	case SYS_ARCH_WRITEV:  *ret = sys_writev((int)a[0], (const iovec_t*)a[1], (int)a[2]); break;
	case SYS_ARCH_CLOSE:   *ret = sys_close((int)a[0]); break;
	case SYS_ARCH_CACHESTAT: *ret = sys_cachestat((int)a[0], (const struct cachestat_range_u *)a[1], (struct cachestat_u *)a[2], (unsigned)a[3]); break;
	case SYS_ARCH_QUOTACTL:    *ret = sys_quotactl((unsigned int)a[0], (const char*)a[1], (uint32_t)a[2], (void*)a[3]); break;
	case SYS_ARCH_ACCT:        *ret = sys_acct((const char*)a[0]); break;
	case SYS_ARCH_QUOTACTL_FD: *ret = sys_quotactl_fd((unsigned int)a[0], (unsigned int)a[1], (uint32_t)a[2], (void*)a[3]); break;
	case SYS_ARCH_LSEEK: {   /* the position moves even where a long cannot say it (Linux) */
		off_t at = sys_lseek((int)a[0], (off_t)a[1], (int)a[2]);
		*ret = (long)at == at ? (long)at : -EOVERFLOW;
		break; }
	case SYS_ARCH_IOCTL:   *ret = sys_ioctl((int)a[0], (uint32_t)a[1], (uint64_t)a[2]); break;
	case SYS_ARCH_DUP:     *ret = sys_dup((int)a[0]); break;
	case SYS_ARCH_DUP3:    *ret = sys_dup3((int)a[0], (int)a[1], (int)a[2]); break;
	case SYS_ARCH_FCNTL:   *ret = sys_fcntl((int)a[0], (int)a[1], (uint64_t)a[2]); break;
	case SYS_ARCH_PIPE2:   *ret = sys_pipe2((int*)a[0], (int)a[1]); break;
	case SYS_ARCH_EPOLL_CREATE1: *ret = sys_epoll_create1((int)a[0]); break;
	case SYS_ARCH_EPOLL_CTL:     *ret = sys_epoll_ctl((int)a[0], (int)a[1], (int)a[2], (linux_epoll_event_t*)a[3]); break;
	case SYS_ARCH_EPOLL_PWAIT:   *ret = sys_epoll_pwait((int)a[0], (linux_epoll_event_t*)a[1], (int)a[2], (int)a[3], (void*)a[4], (size_t)a[5]); break;
	case SYS_ARCH_EPOLL_PWAIT2:  *ret = sys_epoll_pwait2((int)a[0], (linux_epoll_event_t*)a[1], (int)a[2], (const linux_timespec_t*)a[3], (void*)a[4], (size_t)a[5]); break;
	/* ── open / stat ─────────────────────────────────────── */
	case SYS_ARCH_OPENAT:     *ret = sys_openat((int)a[0], (const char*)a[1], (int)a[2], (mode_t)a[3]); break;
	case SYS_ARCH_FSTAT:      *ret = sys_fstat((int)a[0], (linux_stat_t*)a[1]); break;
	case SYS_ARCH_NEWFSTATAT: *ret = sys_newfstatat((int)a[0], (const char*)a[1], (linux_stat_t*)a[2], (int)a[3]); break;
	case SYS_ARCH_GETDENTS64: *ret = sys_getdents64((int)a[0], (void*)a[1], (size_t)a[2]); break;
	/* ── fs ops ──────────────────────────────────────────── */
	case SYS_ARCH_CHDIR:    *ret = sys_chdir((const char*)a[0]); break;
	case SYS_ARCH_CHROOT:   *ret = sys_chroot((const char*)a[0]); break;
	case SYS_ARCH_PIVOT_ROOT: *ret = sys_pivot_root((const char*)a[0], (const char*)a[1]); break;
	case SYS_ARCH_GETCWD:   *ret = sys_getcwd((char*)a[0], (size_t)a[1]); break;
	case SYS_ARCH_MKDIRAT:  *ret = sys_mkdirat((int)a[0], (const char*)a[1], (mode_t)a[2]); break;
	case SYS_ARCH_UNLINKAT: *ret = sys_unlinkat((int)a[0], (const char*)a[1], (int)a[2]); break;
	case SYS_ARCH_RENAMEAT: *ret = sys_renameat((int)a[0], (const char*)a[1], (int)a[2], (const char*)a[3]); break;
	case SYS_ARCH_TRUNCATE:  *ret = sys_truncate((const char*)a[0], (off_t)a[1]); break;
	case SYS_ARCH_FTRUNCATE: *ret = sys_ftruncate((int)a[0], (off_t)a[1]); break;
	case SYS_ARCH_FCHMOD:   *ret = sys_fchmod((int)a[0], (mode_t)a[1]); break;
	case SYS_ARCH_FCHMODAT: *ret = sys_fchmodat((int)a[0], (const char*)a[1], (mode_t)a[2]); break;
	case SYS_ARCH_FCHOWN:   *ret = sys_fchown((int)a[0], (uid_t)a[1], (gid_t)a[2]); break;
	case SYS_ARCH_FCHOWNAT: *ret = sys_fchownat((int)a[0], (const char*)a[1], (uid_t)a[2], (gid_t)a[3], (int)a[4]); break;
	case SYS_ARCH_READLINKAT: *ret = sys_readlinkat_vfs((int)a[0], (const char*)a[1], (char*)a[2], (size_t)a[3]); break;
	case SYS_ARCH_SYMLINKAT: *ret = sys_symlinkat((const char*)a[0], (int)a[1], (const char*)a[2]); break;
	case SYS_ARCH_LINKAT:   *ret = sys_linkat((int)a[0], (const char*)a[1], (int)a[2], (const char*)a[3], (int)a[4]); break;   /* flags: AT_SYMLINK_FOLLOW was dropped */
	case SYS_ARCH_FACCESSAT:  *ret = sys_faccessat((int)a[0], (const char*)a[1], (int)a[2], 0); break;   /* three arguments */
	case SYS_ARCH_FACCESSAT2: *ret = sys_faccessat((int)a[0], (const char*)a[1], (int)a[2], (int)a[3]); break;
	/* ── poll / select ───────────────────────────────────── */
	case SYS_ARCH_PSELECT6: *ret = sys_pselect6((int)a[0], (uint64_t*)a[1], (uint64_t*)a[2], (uint64_t*)a[3], (linux_timespec_t*)a[4], (void*)a[5]); break;
	case SYS_ARCH_PPOLL:    *ret = sys_ppoll((linux_pollfd_t*)a[0], (uint64_t)a[1], (linux_timespec_t*)a[2], (void*)a[3], (size_t)a[4]); break;
	default:
		return 0;
	}
	return 1;
}

/* Memory, processes, threads, credentials, scheduling and signals. 1: n was one of them and *ret holds its result. */
static int syscall_process(arch_context_t *ctx, long n, const long *a, long *ret)
{
	switch (n) {
	/* ── memory ──────────────────────────────────────────── */
	case SYS_ARCH_BRK:     *ret = sys_brk((uint64_t)a[0]); break;
	case SYS_ARCH_MMAP:
		*ret = sys_mmap((uint64_t)a[0], (size_t)a[1], (int)a[2], (int)a[3], (int)a[4], (uint64_t)a[5]);
		break;
#ifdef SYS_ARCH_MMAP2
	/* a 32-bit arch's mmap2: the offset counts 4096-byte units whatever the page
	 * size, so files past 4 GB can be mapped (taking it as bytes mapped every
	 * nonzero offset 4096 times too low: /dev/mem at 0x10000000 hit RAM) */
	case SYS_ARCH_MMAP2:
		*ret = sys_mmap((uint64_t)a[0], (size_t)a[1], (int)a[2], (int)a[3], (int)a[4],
		                (uint64_t)(unsigned long)a[5] << 12);
		break;
#endif
	case SYS_ARCH_MUNMAP:  *ret = sys_munmap((uint64_t)a[0], (size_t)a[1]); break;
	case SYS_ARCH_MPROTECT: *ret = sys_mprotect((uint64_t)a[0], (size_t)a[1], (int)a[2]); break;
	case SYS_ARCH_MADVISE: *ret = sys_madvise((uint64_t)a[0], (size_t)a[1], (int)a[2]); break;
	case SYS_ARCH_MSYNC:   *ret = sys_msync((uint64_t)a[0], (size_t)a[1], (int)a[2]); break;
	case SYS_ARCH_PRLIMIT64: *ret = sys_prlimit64((pid_t)a[0], (int)a[1], (void*)a[2], (void*)a[3]); break;
	/* ── process ─────────────────────────────────────────── */
	case SYS_ARCH_EXIT:        *ret = sys_exit((int)a[0]); break;
	case SYS_ARCH_EXIT_GROUP:  *ret = sys_exit_group((int)a[0]); break;
	case SYS_ARCH_REBOOT:      *ret = sys_reboot((int)a[0], (int)a[1], (int)a[2], (void*)a[3]); break;
	case SYS_ARCH_KEXEC_LOAD:  *ret = sys_kexec_load((unsigned long)a[0], (unsigned long)a[1], (const void*)a[2], (unsigned long)a[3]); break;
#ifdef SYS_ARCH_KEXEC_FILE_LOAD   /* Linux gives mips none */
	case SYS_ARCH_KEXEC_FILE_LOAD: *ret = sys_kexec_file_load((int)a[0], (int)a[1], (unsigned long)a[2], (const char*)a[3], (unsigned long)a[4]); break;
#endif
	case SYS_ARCH_SYSLOG:      *ret = sys_syslog((int)a[0], (char*)a[1], (int)a[2]); break;
	case SYS_ARCH_UTIMENSAT:   *ret = sys_utimensat((int)a[0], (const char*)a[1], (const void*)a[2], (int)a[3]); break;
	case SYS_ARCH_GETPID:      *ret = sys_getpid(); break;
	case SYS_ARCH_GETPPID:     *ret = sys_getppid(); break;
	case SYS_ARCH_GETUID:      *ret = sys_getuid(); break;
	case SYS_ARCH_GETEUID:     *ret = sys_geteuid(); break;
	case SYS_ARCH_GETGID:      *ret = sys_getgid(); break;
	case SYS_ARCH_GETEGID:     *ret = sys_getegid(); break;
	case SYS_ARCH_GETTID:      *ret = sys_gettid(); break;
	case SYS_ARCH_GETGROUPS:   *ret = sys_getgroups((int)a[0], (gid_t*)a[1]); break;
	case SYS_ARCH_SETGROUPS:   *ret = sys_setgroups((int)a[0], (const gid_t*)a[1]); break;
	case SYS_ARCH_GETRLIMIT:   *ret = sys_getrlimit((int)a[0], (void*)a[1]); break;
	case SYS_ARCH_SETRLIMIT:   *ret = sys_setrlimit((int)a[0], (const void*)a[1]); break;
	case SYS_ARCH_SETUID:      *ret = sys_setuid((uid_t)a[0]); break;
	case SYS_ARCH_SETGID:      *ret = sys_setgid((gid_t)a[0]); break;
	case SYS_ARCH_SETPGID:     *ret = sys_setpgid((pid_t)a[0], (pid_t)a[1]); break;
	case SYS_ARCH_GETPGID:     *ret = sys_getpgid((pid_t)a[0]); break;
	case SYS_ARCH_SETSID:      *ret = sys_setsid(); break;
	case SYS_ARCH_GETSID:      *ret = sys_getsid((pid_t)a[0]); break;
	case SYS_ARCH_GETPRIORITY: *ret = sys_getpriority((int)a[0], (int)a[1]); break;
	case SYS_ARCH_SETPRIORITY: *ret = sys_setpriority((int)a[0], (int)a[1], (int)a[2]); break;
	case SYS_ARCH_SIGALTSTACK: *ret = sys_sigaltstack((const stack_t *)a[0], (stack_t *)a[1], CTX_SP(ctx)); break;
	case SYS_ARCH_UMASK:       *ret = sys_umask((mode_t)a[0]); break;
	case SYS_ARCH_SET_TID_ADDR:
		/* ABI: record the clear-on-exit address and return the tid. On
		 * thread exit the kernel writes 0 there and futex-wakes it. */
		task_current()->clear_child_tid = (uint32_t *)a[0];
		*ret = (long)task_vpid(task_current());
		break;
	case SYS_ARCH_KILL:        *ret = sys_kill((pid_t)a[0], (int)a[1]); break;
	case SYS_ARCH_TGKILL:     *ret = sys_tgkill((pid_t)a[0], (pid_t)a[1], (int)a[2]); break;
	case SYS_ARCH_RT_SIGQUEUEINFO:   *ret = sys_rt_sigqueueinfo((pid_t)a[0], (int)a[1], (const void*)a[2]); break;
	case SYS_ARCH_RT_TGSIGQUEUEINFO: *ret = sys_rt_tgsigqueueinfo((pid_t)a[0], (pid_t)a[1], (int)a[2], (const void*)a[3]); break;
	case SYS_ARCH_LANDLOCK_CREATE_RULESET: *ret = sys_landlock(0, a[0], a[1], a[2], 0); break;
	case SYS_ARCH_LANDLOCK_ADD_RULE:       *ret = sys_landlock(1, a[0], a[1], a[2], a[3]); break;
	case SYS_ARCH_LANDLOCK_RESTRICT_SELF:  *ret = sys_landlock(2, a[0], a[1], 0, 0); break;
	case SYS_ARCH_FUTEX_WAITV: *ret = sys_futex_waitv((const struct futex_waitv_u *)a[0], (unsigned)a[1], (unsigned)a[2], (const linux_timespec_t *)a[3], (int)a[4]); break;
	case SYS_ARCH_FUTEX:      *ret = sys_futex((uint32_t*)a[0], (int)a[1], (uint32_t)a[2], (linux_timespec_t*)a[3], (uint32_t*)a[4], (uint32_t)a[5]); break;
	case SYS_ARCH_SCHED_YIELD: *ret = sys_sched_yield(); break;
	case SYS_ARCH_SCHED_SETAFFINITY: *ret = sys_sched_setaffinity((pid_t)a[0], (size_t)a[1], (void*)a[2]); break;
	case SYS_ARCH_SCHED_GETAFFINITY: *ret = sys_sched_getaffinity((pid_t)a[0], (size_t)a[1], (void*)a[2]); break;
	case SYS_ARCH_SCHED_SETSCHEDULER: *ret = sys_sched_setscheduler((pid_t)a[0], (int)a[1], (const void*)a[2]); break;
	case SYS_ARCH_SCHED_GETSCHEDULER: *ret = sys_sched_getscheduler((pid_t)a[0]); break;
	case SYS_ARCH_SCHED_GETATTR: *ret = sys_sched_getattr((pid_t)a[0], (void *)a[1], (unsigned int)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_SCHED_SETATTR: *ret = sys_sched_setattr((pid_t)a[0], (const void *)a[1], (unsigned int)a[2]); break;
	case SYS_ARCH_KCMP: *ret = sys_kcmp((pid_t)a[0], (pid_t)a[1], (int)a[2], (unsigned long)a[3], (unsigned long)a[4]); break;
	case SYS_ARCH_PROCESS_MRELEASE: *ret = sys_process_mrelease((int)a[0], (unsigned int)a[1]); break;
	case SYS_ARCH_SCHED_SETPARAM: *ret = sys_sched_setparam((pid_t)a[0], (const void*)a[1]); break;
	case SYS_ARCH_SCHED_GETPARAM: *ret = sys_sched_getparam((pid_t)a[0], (void*)a[1]); break;
	case SYS_ARCH_SCHED_GET_PRIORITY_MAX: *ret = sys_sched_get_priority_max((int)a[0]); break;
	case SYS_ARCH_SCHED_GET_PRIORITY_MIN: *ret = sys_sched_get_priority_min((int)a[0]); break;
	case SYS_ARCH_PRCTL:      *ret = sys_prctl((int)a[0], (uint64_t)a[1], (uint64_t)a[2], (uint64_t)a[3], (uint64_t)a[4]); break;
	case SYS_ARCH_GETRANDOM:  *ret = sys_getrandom((void*)a[0], (size_t)a[1], (unsigned int)a[2]); break;
	case SYS_ARCH_STATX:      *ret = sys_statx((int)a[0], (const char*)a[1], (int)a[2], (unsigned int)a[3], (linux_statx_t*)a[4]); break;
	case SYS_ARCH_NAME_TO_HANDLE_AT: *ret = sys_name_to_handle_at((int)a[0], (const char*)a[1], (void*)a[2], (int*)a[3], (int)a[4]); break;
	case SYS_ARCH_OPEN_BY_HANDLE_AT: *ret = sys_open_by_handle_at((int)a[0], (const void*)a[1], (int)a[2]); break;
	case SYS_ARCH_MEMBARRIER: *ret = sys_membarrier((int)a[0], (unsigned int)a[1]); break;
	case SYS_ARCH_RSEQ:       *ret = sys_rseq((void*)a[0], (uint32_t)a[1], (int)a[2], (uint32_t)a[3]); break;
	case SYS_ARCH_SET_ROBUST_LIST: *ret = sys_set_robust_list((void*)a[0], (size_t)a[1]); break;
	case SYS_ARCH_GET_ROBUST_LIST: *ret = sys_get_robust_list((pid_t)a[0], (void**)a[1], (size_t*)a[2]); break;
	case SYS_ARCH_RT_SIGACTION: *ret = sys_rt_sigaction((int)a[0], (const sigaction_t*)a[1], (sigaction_t*)a[2], (size_t)a[3]); break;
	case SYS_ARCH_RT_SIGPROCMASK: *ret = sys_rt_sigprocmask((int)a[0], (const uint64_t*)a[1], (uint64_t*)a[2], (size_t)a[3]); break;
#ifdef SYS_ARCH_FORK
	case SYS_ARCH_FORK:   *ret = sys_fork(); break;
#endif
	case SYS_ARCH_CLONE:  *ret = syscall_clone(a); break;
	case SYS_ARCH_UNSHARE: *ret = sys_unshare((unsigned long)a[0]); break;
	case SYS_ARCH_SETNS:   *ret = sys_setns((int)a[0], (int)a[1]); break;
	case SYS_ARCH_EXECVE: *ret = sys_execve((const char*)a[0], (char * const *)a[1], (char * const *)a[2]); break;
	case SYS_ARCH_EXECVEAT: *ret = sys_execveat((int)a[0], (const char*)a[1], (char * const *)a[2], (char * const *)a[3], (int)a[4]); break;
	case SYS_ARCH_PIDFD_OPEN: *ret = sys_pidfd_open((pid_t)a[0], (unsigned int)a[1]); break;
	case SYS_ARCH_PIDFD_GETFD: *ret = sys_pidfd_getfd((int)a[0], (int)a[1], (unsigned int)a[2]); break;
	case SYS_ARCH_PIDFD_SEND_SIGNAL: *ret = sys_pidfd_send_signal((int)a[0], (int)a[1], (void*)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_CLOSE_RANGE: *ret = sys_close_range((unsigned int)a[0], (unsigned int)a[1], (unsigned int)a[2]); break;
	case SYS_ARCH_SECCOMP: *ret = sys_seccomp((unsigned int)a[0], (unsigned int)a[1], (uint64_t)a[2]); break;
	case SYS_ARCH_ASESS:   *ret = sys_asess((unsigned int)a[0], (int)a[1], (void*)a[2], (size_t)a[3]); break;
	case SYS_ARCH_CLONE3: *ret = syscall_clone3(a); break;
	case SYS_ARCH_WAIT4:  *ret = sys_waitpid((pid_t)a[0], (int*)a[1], (int)a[2], (void*)a[3]); break;
	case SYS_ARCH_PROCESS_VM_READV:
		*ret = sys_process_vm((pid_t)a[0], (const iovec_t*)a[1], (unsigned long)a[2],
		                     (const iovec_t*)a[3], (unsigned long)a[4], (unsigned long)a[5], 0); break;
	case SYS_ARCH_PROCESS_VM_WRITEV:
		*ret = sys_process_vm((pid_t)a[0], (const iovec_t*)a[1], (unsigned long)a[2],
		                     (const iovec_t*)a[3], (unsigned long)a[4], (unsigned long)a[5], 1); break;
	case SYS_ARCH_FADVISE64: *ret = sys_fadvise64((int)a[0], (int64_t)a[1], (int64_t)a[2], (int)a[3]); break;
	default:
		return 0;
	}
	return 1;
}

/* Clocks and timers, sockets, and the remaining file, id and memory calls. 1: n was one of them and *ret holds its result. */
static int syscall_time_net(long n, const long *a, long *ret)
{
	switch (n) {
	/* ── time ────────────────────────────────────────────── */
	case SYS_ARCH_CLOCK_GETTIME: *ret = sys_clock_gettime((int)a[0], (linux_timespec_t*)a[1]); break;
	case SYS_ARCH_CLOCK_SETTIME: *ret = sys_clock_settime((int)a[0], (const linux_timespec_t*)a[1]); break;
	case SYS_ARCH_GETTIMEOFDAY:  *ret = sys_gettimeofday((linux_timeval_t*)a[0], (void*)a[1]); break;
	case SYS_ARCH_CLOCK_GETRES:  *ret = sys_clock_getres((int)a[0], (linux_timespec_t*)a[1]); break;
	case SYS_ARCH_ADJTIMEX:      *ret = sys_adjtimex((long_timex_t*)a[0]); break;
#ifdef SYS_ARCH_CLOCK_ADJTIME
	case SYS_ARCH_CLOCK_ADJTIME: *ret = sys_clock_adjtime((long)a[0], (long_timex_t*)a[1]); break;
#endif
#ifdef SYS_ARCH_CLOCK_ADJTIME64
	case SYS_ARCH_CLOCK_ADJTIME64: *ret = sys_clock_adjtime64((long)a[0], (k_timex_t*)a[1]); break;
#endif
#ifdef SYS_ARCH_SETTIMEOFDAY
	case SYS_ARCH_SETTIMEOFDAY:  *ret = sys_settimeofday((const linux_timeval_t*)a[0], (const void*)a[1]); break;
#endif
	case SYS_ARCH_NANOSLEEP:     *ret = sys_nanosleep((linux_timespec_t*)a[0], (linux_timespec_t*)a[1]); break;
	case SYS_ARCH_GETITIMER:     *ret = sys_getitimer((int)a[0], (itimerval_t*)a[1]); break;
	case SYS_ARCH_SETITIMER:     *ret = sys_setitimer((int)a[0], (const itimerval_t*)a[1], (itimerval_t*)a[2]); break;
	case SYS_ARCH_TIMES:         *ret = sys_times((void*)a[0]); break;
	/* ── misc ────────────────────────────────────────────── */
	case SYS_ARCH_UNAME:   *ret = sys_uname((linux_utsname_t*)a[0]); break;
	case SYS_ARCH_SYSINFO: *ret = sys_sysinfo((void*)a[0]); break;
	/* ── sockets ─────────────────────────────────────────── */
	case SYS_ARCH_SOCKET:      *ret = sys_socket((int)a[0], arch_sock_type((int)a[1]), (int)a[2]); break;
	case SYS_ARCH_BIND:        *ret = sys_bind((int)a[0], (const void*)a[1], (uint32_t)a[2]); break;
	case SYS_ARCH_CONNECT:     *ret = sys_connect((int)a[0], (const void*)a[1], (uint32_t)a[2]); break;
	case SYS_ARCH_LISTEN:      *ret = sys_listen((int)a[0], (int)a[1]); break;
	case SYS_ARCH_ACCEPT:      *ret = sys_accept4((int)a[0], (void*)a[1], (uint32_t*)a[2], 0); break;
	case SYS_ARCH_ACCEPT4:     *ret = sys_accept4((int)a[0], (void*)a[1], (uint32_t*)a[2], arch_sock_type((int)a[3])); break;
	case SYS_ARCH_SENDTO:      *ret = sys_sendto((int)a[0], (void*)a[1], (size_t)a[2], (int)a[3], (void*)a[4], (uint32_t)a[5]); break;
	case SYS_ARCH_RECVFROM:    *ret = sys_recvfrom((int)a[0], (void*)a[1], (size_t)a[2], (int)a[3], (void*)a[4], (uint32_t*)a[5]); break;
	case SYS_ARCH_SENDMSG:     *ret = sys_sendmsg((int)a[0], (const void*)a[1], (int)a[2]); break;
	case SYS_ARCH_RECVMSG:     *ret = sys_recvmsg((int)a[0], (void*)a[1], (int)a[2]); break;
	case SYS_ARCH_SENDMMSG:    *ret = sys_sendmmsg((int)a[0], (void*)a[1], (uint32_t)a[2], (int)a[3]); break;
	case SYS_ARCH_RECVMMSG:    *ret = sys_recvmmsg((int)a[0], (void*)a[1], (uint32_t)a[2], (int)a[3], (linux_timespec_t*)a[4]); break;
	case SYS_ARCH_GETSOCKNAME: *ret = sys_getsockname((int)a[0], (void*)a[1], (uint32_t*)a[2]); break;
	case SYS_ARCH_GETPEERNAME: *ret = sys_getpeername((int)a[0], (void*)a[1], (uint32_t*)a[2]); break;
	case SYS_ARCH_SETSOCKOPT: {   /* the ABI's SOL_SOCKET/SO_ numbers to the generic ones */
		int lv = (int)a[1], op = (int)a[2];
		arch_sockopt(&lv, &op);
		*ret = sys_setsockopt((int)a[0], lv, op, (void*)a[3], (uint32_t)a[4]);
		break; }
	case SYS_ARCH_GETSOCKOPT: {
		int lv = (int)a[1], op = (int)a[2];
		arch_sockopt(&lv, &op);
		*ret = sys_getsockopt((int)a[0], lv, op, (void*)a[3], (uint32_t*)a[4]);
		if (*ret == 0) arch_getsockopt_result(lv, op, (void*)a[3]);
		break; }
	case SYS_ARCH_SHUTDOWN:    *ret = sys_shutdown((int)a[0], (int)a[1]); break;
	/* ── missing batch ───────────────────────────────────────── */
	case SYS_ARCH_PREAD64:     *ret = sys_pread64((int)a[0], (void*)a[1], (size_t)a[2], (off_t)a[3]); break;
	case SYS_ARCH_PWRITE64:    *ret = sys_pwrite64((int)a[0], (void*)a[1], (size_t)a[2], (off_t)a[3]); break;
	case SYS_ARCH_MREMAP:      *ret = sys_mremap((uint64_t)a[0], (size_t)a[1], (size_t)a[2], (int)a[3], (uint64_t)a[4]); break;
	case SYS_ARCH_REMAP_FILE_PAGES: *ret = sys_remap_file_pages((uint64_t)a[0], (size_t)a[1], (int)a[2], (uint64_t)a[3], (int)a[4]); break;
	case SYS_ARCH_FLOCK:       *ret = sys_flock((int)a[0], (int)a[1]); break;
	case SYS_ARCH_FSYNC:       *ret = sys_fsync((int)a[0]); break;
	case SYS_ARCH_FDATASYNC:   *ret = sys_fdatasync((int)a[0]); break;
	case SYS_ARCH_SYNC_FILE_RANGE: *ret = sys_sync_file_range((int)a[0], (off_t)a[1], (off_t)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_FCHDIR:      *ret = sys_fchdir((int)a[0]); break;
	case SYS_ARCH_GETRUSAGE:   *ret = sys_getrusage((int)a[0], (void*)a[1]); break;
	case SYS_ARCH_SETREUID:    *ret = sys_setreuid((uid_t)a[0], (uid_t)a[1]); break;
	case SYS_ARCH_SETREGID:    *ret = sys_setregid((gid_t)a[0], (gid_t)a[1]); break;
	case SYS_ARCH_SETRESUID:   *ret = sys_setresuid((uid_t)a[0], (uid_t)a[1], (uid_t)a[2]); break;
	case SYS_ARCH_GETRESUID:   *ret = sys_getresuid((uid_t*)a[0], (uid_t*)a[1], (uid_t*)a[2]); break;
	case SYS_ARCH_SETRESGID:   *ret = sys_setresgid((gid_t)a[0], (gid_t)a[1], (gid_t)a[2]); break;
	case SYS_ARCH_GETRESGID:   *ret = sys_getresgid((gid_t*)a[0], (gid_t*)a[1], (gid_t*)a[2]); break;
	case SYS_ARCH_SETFSUID:    *ret = sys_setfsuid((uid_t)a[0]); break;
	case SYS_ARCH_SETFSGID:    *ret = sys_setfsgid((gid_t)a[0]); break;
	case SYS_ARCH_PERSONALITY: *ret = sys_personality((unsigned int)a[0]); break;
	case SYS_ARCH_GETCPU:      *ret = sys_getcpu((unsigned int*)a[0], (unsigned int*)a[1], (void*)a[2]); break;
	case SYS_ARCH_RT_SIGPENDING: *ret = sys_rt_sigpending((uint64_t*)a[0], (size_t)a[1]); break;
	case SYS_ARCH_RT_SIGSUSPEND: *ret = sys_rt_sigsuspend((const uint64_t*)a[0], (size_t)a[1]); break;
	case SYS_ARCH_MLOCK:       *ret = sys_mlock((uint64_t)a[0], (size_t)a[1]); break;
	case SYS_ARCH_MUNLOCK:     *ret = sys_munlock((uint64_t)a[0], (size_t)a[1]); break;
	case SYS_ARCH_MLOCK2:      *ret = sys_mlock2((uint64_t)a[0], (size_t)a[1], (int)a[2]); break;
	case SYS_ARCH_MLOCKALL:    *ret = sys_mlockall((int)a[0]); break;
	case SYS_ARCH_MUNLOCKALL:  *ret = sys_munlockall(); break;
	case SYS_ARCH_SWAPON:      *ret = sys_swapon((const char*)a[0], (int)a[1]); break;
	case SYS_ARCH_SWAPOFF:     *ret = sys_swapoff((const char*)a[0]); break;
	case SYS_ARCH_SYNC:        *ret = sys_sync(); break;
	case SYS_ARCH_MOUNT:       *ret = sys_mount((const char*)a[0], (const char*)a[1], (const char*)a[2], (unsigned long)a[3], (const void*)a[4]);
	                           if (*ret == 0) vfs_mounts_changed(); break;
	case SYS_ARCH_UMOUNT2:     *ret = sys_umount2((const char*)a[0], (int)a[1]);
	                           if (*ret == 0) vfs_mounts_changed(); break;
	case SYS_ARCH_SETHOSTNAME: *ret = sys_sethostname((const char*)a[0], (size_t)a[1]); break;
	case SYS_ARCH_RT_SIGTIMEDWAIT: *ret = sys_rt_sigtimedwait((const uint64_t *)a[0], (void *)a[1], (const linux_timespec_t *)a[2], (size_t)a[3]); break;
	case SYS_ARCH_TKILL:       *ret = sys_tkill((pid_t)a[0], (int)a[1]); break;
	case SYS_ARCH_CLOCK_NANOSLEEP: *ret = sys_clock_nanosleep((int)a[0], (int)a[1], (linux_timespec_t*)a[2], (linux_timespec_t*)a[3]); break;
	case SYS_ARCH_WAITID:      *ret = sys_waitid((int)a[0], (int)a[1], (void*)a[2], (int)a[3], (void*)a[4]); break;
	case SYS_ARCH_TEE:         *ret = sys_tee((int)a[0], (int)a[1], (size_t)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_VMSPLICE:    *ret = sys_vmsplice((int)a[0], (const void *)a[1], (unsigned long)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_SPLICE:      *ret = sys_splice((int)a[0], (off_t*)a[1], (int)a[2], (off_t*)a[3], (size_t)a[4], (unsigned int)a[5]); break;
	case SYS_ARCH_FALLOCATE:   *ret = sys_fallocate((int)a[0], (int)a[1], (off_t)a[2], (off_t)a[3]); break;
	case SYS_ARCH_COPY_FILE_RANGE: *ret = sys_copy_file_range((int)a[0], (off_t*)a[1], (int)a[2], (off_t*)a[3], (size_t)a[4], (unsigned int)a[5]); break;
	case SYS_ARCH_SOCKETPAIR:  *ret = sys_socketpair((int)a[0], arch_sock_type((int)a[1]), (int)a[2], (int*)a[3]); break;
	default:
		return 0;
	}
	return 1;
}

/* Event fds, io_uring, arch-only calls, statfs, xattrs, ptrace and IPC. 1: n was one of them and *ret holds its result. */
static int syscall_events_ipc(long n, const long *a, long *ret)
{
	switch (n) {
	/* the kernel key retention service (kernel/keys.c) */
	case SYS_ARCH_ADD_KEY:     *ret = sys_add_key((const char *)a[0], (const char *)a[1], (const void *)a[2], (size_t)a[3], (int32_t)a[4]); break;
	case SYS_ARCH_REQUEST_KEY: *ret = sys_request_key((const char *)a[0], (const char *)a[1], (const char *)a[2], (int32_t)a[3]); break;
	case SYS_ARCH_KEYCTL:      *ret = sys_keyctl((int)a[0], (unsigned long)a[1], (unsigned long)a[2], (unsigned long)a[3], (unsigned long)a[4]); break;
	/* ── fd-based notifications ──────────────────────────────── */
	case SYS_ARCH_EVENTFD2:    *ret = sys_eventfd2((unsigned int)a[0], (int)a[1]); break;
	case SYS_ARCH_PREADV:     *ret = sys_preadv((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)a[3]); break;
	case SYS_ARCH_PWRITEV:    *ret = sys_pwritev((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)a[3]); break;
	case SYS_ARCH_PREADV2:    *ret = sys_preadv2((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)a[3], (int)a[5]); break;
	case SYS_ARCH_PWRITEV2:   *ret = sys_pwritev2((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)a[3], (int)a[5]); break;
	case SYS_ARCH_MINCORE:    *ret = sys_mincore((uint64_t)a[0], (size_t)a[1], (uint8_t *)a[2]); break;
	case SYS_ARCH_READAHEAD:  *ret = sys_readahead((int)a[0], (off_t)a[1], (size_t)a[2]); break;
	case SYS_ARCH_SYNCFS:     *ret = sys_syncfs((int)a[0]); break;
	case SYS_ARCH_FSETXATTR:  *ret = sys_fsetxattr((int)a[0], (const char *)a[1], (const void *)a[2], (size_t)a[3], (int)a[4]); break;
	case SYS_ARCH_FLISTXATTR: *ret = sys_flistxattr((int)a[0], (char *)a[1], (size_t)a[2]); break;
	case SYS_ARCH_LREMOVEXATTR: *ret = sys_lremovexattr((const char *)a[0], (const char *)a[1]); break;
	case SYS_ARCH_FREMOVEXATTR: *ret = sys_fremovexattr((int)a[0], (const char *)a[1]); break;
	case SYS_ARCH_SCHED_RR_GET_INTERVAL: *ret = sys_sched_rr_get_interval((pid_t)a[0], (int64_t *)a[1]); break;
	case SYS_ARCH_SETDOMAINNAME: *ret = sys_setdomainname((const char *)a[0], (size_t)a[1]); break;
	case SYS_ARCH_IOPRIO_SET: *ret = 0; break;
	case SYS_ARCH_IOPRIO_GET: *ret = 0; break;
	case SYS_ARCH_PKEY_ALLOC: *ret = sys_pkey_alloc((unsigned long)a[0], (unsigned long)a[1]); break;
	case SYS_ARCH_PKEY_FREE:  *ret = -22; break;
	case SYS_ARCH_PKEY_MPROTECT: *ret = sys_pkey_mprotect((uint64_t)a[0], (size_t)a[1], (int)a[2], (int)a[3]); break;
	case SYS_ARCH_OPENAT2:    *ret = sys_openat2((int)a[0], (const char *)a[1], (const void *)a[2], (size_t)a[3]); break;
	case SYS_ARCH_FCHMODAT2:  *ret = sys_fchmodat2((int)a[0], (const char *)a[1], (mode_t)a[2], (int)a[3]); break;
	case SYS_ARCH_RESTART_SYSCALL: *ret = -4; break;
#ifdef SYS_ARCH_UTIME
	case SYS_ARCH_UTIME:      *ret = sys_utime((const char *)a[0], (const int64_t *)a[1]); break;
	case SYS_ARCH_UTIMES:     *ret = sys_utimes((const char *)a[0], (const ktv_t *)a[1]); break;
	case SYS_ARCH_FUTIMESAT:  *ret = sys_futimesat((int)a[0], (const char *)a[1], (const ktv_t *)a[2]); break;
	case SYS_ARCH_SIGNALFD:   *ret = sys_signalfd4((int)a[0], (const uint64_t *)a[1], (size_t)a[2], 0); break;
#endif
	case SYS_ARCH_TIMER_CREATE:     *ret = sys_timer_create((int)a[0], (const void *)a[1], (int *)a[2]); break;
	case SYS_ARCH_TIMER_SETTIME:    *ret = sys_timer_settime((int)a[0], (int)a[1], (const kits_t *)a[2], (kits_t *)a[3]); break;
	case SYS_ARCH_TIMER_GETTIME:    *ret = sys_timer_gettime((int)a[0], (kits_t *)a[1]); break;
	case SYS_ARCH_TIMER_GETOVERRUN: *ret = sys_timer_getoverrun((int)a[0]); break;
	case SYS_ARCH_TIMER_DELETE:     *ret = sys_timer_delete((int)a[0]); break;
	case SYS_ARCH_TIMERFD_CREATE:  *ret = sys_timerfd_create((int)a[0], (int)a[1]); break;
	case SYS_ARCH_TIMERFD_SETTIME: *ret = sys_timerfd_settime((int)a[0], (int)a[1], (linux_itimerspec_t*)a[2], (linux_itimerspec_t*)a[3]); break;
	case SYS_ARCH_TIMERFD_GETTIME: *ret = sys_timerfd_gettime((int)a[0], (linux_itimerspec_t*)a[1]); break;
	case SYS_ARCH_INOTIFY_INIT1:      *ret = sys_inotify_init1((int)a[0]); break;
	case SYS_ARCH_INOTIFY_ADD_WATCH:  *ret = sys_inotify_add_watch((int)a[0], (const char*)a[1], (uint32_t)a[2]); break;
	case SYS_ARCH_INOTIFY_RM_WATCH:   *ret = sys_inotify_rm_watch((int)a[0], (int)a[1]); break;
	case SYS_ARCH_SIGNALFD4:   *ret = sys_signalfd4((int)a[0], (const uint64_t*)a[1], (size_t)a[2], (int)a[3]); break;
	case SYS_ARCH_MEMFD_CREATE: *ret = sys_memfd_create((const char*)a[0], (unsigned int)a[1]); break;
	/* ── io_uring ────────────────────────────────────────────── */
	case SYS_ARCH_IO_URING_SETUP:    *ret = io_uring_setup((uint32_t)a[0], (struct io_uring_params*)a[1]); break;
	case SYS_ARCH_IO_URING_ENTER:    *ret = io_uring_enter((int)a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (const void*)a[4], (size_t)a[5]); break;
	case SYS_ARCH_IO_URING_REGISTER: *ret = io_uring_register((int)a[0], (unsigned int)a[1], (void*)a[2], (unsigned int)a[3]); break;
	case SYS_ARCH_MKNODAT:     *ret = sys_mknodat((int)a[0], (const char*)a[1], (mode_t)a[2], (uint64_t)a[3]); break;
	case SYS_ARCH_RENAMEAT2:   *ret = sys_renameat2((int)a[0], (const char*)a[1], (int)a[2], (const char*)a[3], (unsigned int)a[4]); break;
	case SYS_ARCH_STATFS:    *ret = sys_statfs((const char*)a[0], 0, (void*)a[1]); break;
	case SYS_ARCH_FSTATFS:   *ret = sys_fstatfs((int)a[0], 0, (void*)a[1]); break;
#ifdef SYS_ARCH_USTAT
	case SYS_ARCH_USTAT:     *ret = sys_ustat((unsigned int)a[0], (void*)a[1]); break;
	case SYS_ARCH_SYSFS:     *ret = sys_sysfs((int)a[0], (uint64_t)a[1], (uint64_t)a[2]); break;
#endif
	case SYS_ARCH_VHANGUP:   *ret = sys_vhangup(); break;
#ifdef SYS_ARCH_STATFS64
	case SYS_ARCH_STATFS64:  *ret = sys_statfs((const char*)a[0], (unsigned long)a[1], (void*)a[2]); break;
	case SYS_ARCH_FSTATFS64: *ret = sys_fstatfs((int)a[0], (unsigned long)a[1], (void*)a[2]); break;
#endif
	case SYS_ARCH_CAPGET:    *ret = sys_capget((void*)a[0], (void*)a[1]); break;
	case SYS_ARCH_CAPSET:    *ret = sys_capset((void*)a[0], (const void*)a[1]); break;
	case SYS_ARCH_GETXATTR:  *ret = sys_getxattr((const char*)a[0],(const char*)a[1],(void*)a[2],(size_t)a[3]); break;
	case SYS_ARCH_LGETXATTR: *ret = sys_lgetxattr((const char*)a[0],(const char*)a[1],(void*)a[2],(size_t)a[3]); break;
	case SYS_ARCH_FGETXATTR: *ret = sys_fgetxattr((int)a[0],(const char*)a[1],(void*)a[2],(size_t)a[3]); break;
	case SYS_ARCH_SETXATTR:  *ret = sys_setxattr((const char*)a[0],(const char*)a[1],(const void*)a[2],(size_t)a[3],(int)a[4]); break;
	case SYS_ARCH_LSETXATTR: *ret = sys_lsetxattr((const char*)a[0],(const char*)a[1],(const void*)a[2],(size_t)a[3],(int)a[4]); break;
	case SYS_ARCH_LISTXATTR: *ret = sys_listxattr((const char*)a[0],(char*)a[1],(size_t)a[2]); break;
	case SYS_ARCH_LLISTXATTR:*ret = sys_llistxattr((const char*)a[0],(char*)a[1],(size_t)a[2]); break;
	case SYS_ARCH_REMOVEXATTR:*ret = sys_removexattr((const char*)a[0],(const char*)a[1]); break;
	case SYS_ARCH_SETXATTRAT: *ret = sys_setxattrat((int)a[0], (const char *)a[1], (int)a[2], (const char *)a[3], (const void *)a[4], (size_t)a[5]); break;
	case SYS_ARCH_GETXATTRAT: *ret = sys_getxattrat((int)a[0], (const char *)a[1], (int)a[2], (const char *)a[3], (const void *)a[4], (size_t)a[5]); break;
	case SYS_ARCH_LISTXATTRAT: *ret = sys_listxattrat((int)a[0], (const char *)a[1], (int)a[2], (char *)a[3], (size_t)a[4]); break;
	case SYS_ARCH_REMOVEXATTRAT: *ret = sys_removexattrat((int)a[0], (const char *)a[1], (int)a[2], (const char *)a[3]); break;
	case SYS_ARCH_PTRACE:    *ret = sys_ptrace((long)a[0], (pid_t)a[1], (uint64_t)a[2], (uint64_t)a[3]); break;
	/* SysV IPC */
	case SYS_ARCH_SHMGET:   *ret = sys_shmget((key_t)a[0], (size_t)a[1], (int)a[2]); break;
	case SYS_ARCH_SHMAT:    *ret = sys_shmat((int)a[0], (const void*)a[1], (int)a[2]); break;
	case SYS_ARCH_SHMDT:    *ret = sys_shmdt((const void*)a[0]); break;
	case SYS_ARCH_SHMCTL:   *ret = sys_shmctl((int)a[0], (int)a[1], (void*)a[2]); break;
	case SYS_ARCH_SEMGET:   *ret = sys_semget((key_t)a[0], (int)a[1], (int)a[2]); break;
	case SYS_ARCH_SEMOP:    *ret = sys_semop((int)a[0], (const sembuf_t*)a[1], (size_t)a[2]); break;
	case SYS_ARCH_SEMTIMEDOP: *ret = sys_semtimedop((int)a[0], (const sembuf_t*)a[1], (size_t)a[2], (const void *)a[3], 0); break;
	case SYS_ARCH_SEMCTL:   *ret = sys_semctl((int)a[0], (int)a[1], (int)a[2], (uint64_t)a[3]); break;
	case SYS_ARCH_MSGGET:   *ret = sys_msgget((key_t)a[0], (int)a[1]); break;
	case SYS_ARCH_MSGSND:   *ret = sys_msgsnd((int)a[0], (const void*)a[1], (size_t)a[2], (int)a[3]); break;
	case SYS_ARCH_MSGRCV:   *ret = sys_msgrcv((int)a[0], (void*)a[1], (size_t)a[2], (long)a[3], (int)a[4]); break;
	case SYS_ARCH_MSGCTL:   *ret = sys_msgctl((int)a[0], (int)a[1], (void*)a[2]); break;
	/* POSIX IPC */
	case SYS_ARCH_MQ_OPEN:         *ret = sys_mq_open((const char*)a[0],(int)a[1],(mode_t)a[2],(mq_attr_t*)a[3]); break;
	case SYS_ARCH_MQ_UNLINK:       *ret = sys_mq_unlink((const char*)a[0]); break;
	case SYS_ARCH_MQ_TIMEDSEND:    *ret = sys_mq_timedsend((int)a[0],(const char*)a[1],(size_t)a[2],(uint32_t)a[3],(const void*)a[4]); break;
	case SYS_ARCH_MQ_TIMEDRECEIVE: *ret = sys_mq_timedreceive((int)a[0],(char*)a[1],(size_t)a[2],(uint32_t*)a[3],(const void*)a[4]); break;
	case SYS_ARCH_MQ_NOTIFY:       *ret = sys_mq_notify((int)a[0],(const void*)a[1]); break;
	case SYS_ARCH_MQ_GETSETATTR:   *ret = sys_mq_getsetattr((int)a[0],(const mq_attr_t*)a[1],(mq_attr_t*)a[2]); break;
	default:
		return 0;
	}
	return 1;
}

/* an ABI from before real-time signals has a second one, for the frame of a
 * handler without SA_SIGINFO (arch_rt_sigreturn tells the two apart) */
static inline int is_sigreturn(long n)
{
#ifdef SYS_ARCH_SIGRETURN
	if (n == SYS_ARCH_SIGRETURN) return 1;
#endif
	return n == SYS_ARCH_RT_SIGRETURN;
}

/* The syscall entry from both arches: gate, dispatch by number, then the
 * bookkeeping every return to user mode needs. */
/* The calls only this arch's ABI still has (open, stat, pipe...): each one
 * the same kernel function its generic successor reaches (asm/syscall_legacy.h).
 * ctx is the call's own frame: task->ctx is not, once the call has slept (on
 * mips it then names the frame the task yielded from, and pipe's second fd,
 * written there, never reached v1: LTP-style tests hung on a pipe never closed). */
static int syscall_legacy(arch_context_t *ctx, long n, const long *a, long *ret)
{
	switch (n) {
	ARCH_SYSCALL_LEGACY
	default:
		return 0;
	}
	return 1;
}

#ifdef SYS_ARCH_INDIRECT
/* syscall(n, ...) as a call of its own (mips o32 4000): n with the rest */
static void syscall_indirect(long *n, long *a)
{
	if (*n != SYS_ARCH_INDIRECT || a[0] == SYS_ARCH_INDIRECT) return;
	*n = a[0];
	for (int i = 0; i < 5; i++) a[i] = a[i + 1];
	a[5] = 0;
}
#else
static void syscall_indirect(long *n, long *a) { (void)n; (void)a; }
#endif

/* The call as its tracer left it: number and arguments again. 1: the tracer made
 * the number -1, no call runs and *ret is what it put in the return register. */
static int syscall_refetch(arch_context_t *ctx, long *n, long *a, long *ret)
{
	long was = *n;
	*n   = task_current()->last_syscall;
	a[0] = (long)CTX_SYSCALL_ARG0(ctx);
	a[1] = (long)CTX_SYSCALL_ARG1(ctx);
	a[2] = (long)CTX_SYSCALL_ARG2(ctx);
	a[3] = (long)CTX_SYSCALL_ARG3(ctx);
	a[4] = (long)CTX_SYSCALL_ARG4(ctx);
	a[5] = (long)CTX_SYSCALL_ARG5(ctx);
	if (*n == -1 && was != -1) {
		*ret = CTX_SYSCALL_RESULT(ctx);
		return 1;
	}
	syscall_indirect(n, a);
	return 0;
}

/* SECCOMP_RET_TRACE: the tracer's turn, then the call it left goes through the
 * gate again (it may be another one), where TRACE now lets it run. ENOSYS if no
 * tracer asked for these. */
static int syscall_gate_traced(arch_context_t *ctx, long *n, long *a, long *ret)
{
	process_t *p = task_current();
	uint32_t data = (uint32_t)*ret;
	*ret = -ENOSYS;
	if (!ptrace_seccomp_stop(p, data) || (p->sig_pending & SIG_BIT(SIGKILL))) return 1;
	if (syscall_refetch(ctx, n, a, ret)) return 1;
	int g = syscall_gate(p, CTX_SYSCALL_IP(ctx), *n, a, ret);
	return g == GATE_TRACE ? 0 : g;
}

/* A call that is not there is told to the log once per number: a program that
 * tries a new one and falls back does so again and again. Numbers past the map
 * share its bits, so nobody fills the log by counting up. */
static void syscall_missing(long n)
{
	static uint32_t said[32];
	unsigned bit = (unsigned long)n % (32 * (sizeof said / sizeof said[0]));
	if (__atomic_fetch_or(&said[bit / 32], 1u << (bit % 32), __ATOMIC_RELAXED) & (1u << (bit % 32))) return;
	kprintf(KERN_WARN "syscall: unimplemented %ld (pid=%llu)\n", n, task_current()->pid);
}

void syscall_handle(arch_context_t *ctx)
{
	int64_t ss_s = 0, ss_ns = 0;
	slowsys_enter(ctx, &ss_s, &ss_ns);
	arch_get_cpu_ctx()->wd_where = "syscall";
	/* Kernel-stack canary on trap entry too (not just on the way back out in
	 * signal_dispatch): catch an overflow from the previous kernel path before
	 * this syscall builds more frames on a already-clobbered stack. */
	kstack_check();
	{ process_t *cur = task_current(); if (cur) { cur->uctx = ctx; cur->in_syscall = 1; cur->sys_end = 0; cur->last_syscall = (int)CTX_SYSCALL_N(ctx); } }   /* ptrace task_pt_regs: syscalls always enter from user */
	long n    = (long)CTX_SYSCALL_N(ctx);
	long arg0 = (long)CTX_SYSCALL_ARG0(ctx);
	long arg1 = (long)CTX_SYSCALL_ARG1(ctx);
	long arg2 = (long)CTX_SYSCALL_ARG2(ctx);
	long arg3 = (long)CTX_SYSCALL_ARG3(ctx);
	long arg4 = (long)CTX_SYSCALL_ARG4(ctx);
	long arg5 = (long)CTX_SYSCALL_ARG5(ctx);
	long ret  = -ENOSYS;

	task_current()->ctx = ctx;
	task_current()->walk_denied = 0;
	task_current()->walk_err = 0;
	CTX_SYSCALL_ENTERED(ctx);
	int traced = task_current()->tracer != 0;
	ptrace_stop_check(ctx, 0);

	long sargs[6] = { arg0, arg1, arg2, arg3, arg4, arg5 };
	int sec_skip = 0;
	if (!traced) syscall_indirect(&n, sargs);
	else if (task_current()->sig_pending & SIG_BIT(SIGKILL)) sec_skip = 1;   /* killed in the stop: no call */
	else sec_skip = syscall_refetch(ctx, &n, sargs, &ret);
	if (!sec_skip) sec_skip = syscall_gate(task_current(), CTX_SYSCALL_IP(ctx), n, sargs, &ret);

	if (sec_skip == GATE_TRACE) sec_skip = syscall_gate_traced(ctx, &n, sargs, &ret);

	vfs_file_t *fd0_pin = (!sec_skip && syscall_takes_fd0(n))
	                    ? fget_raw(task_current()->fds, (int)sargs[0]) : NULL;

	if (!sec_skip && is_sigreturn(n)) {
		/* returns directly (no ret value), but must still clear in_syscall. Its
		 * exit stop is a tracer's like any other call's: strace pairs entry and
		 * exit stops by counting, and one missing shifted every later result
		 * (wait4 = 61). The restored frame is no call, so orig_rax reads -1
		 * there, as Linux sets it. */
		sys_rt_sigreturn(ctx); task_current()->in_syscall = 0;
		task_current()->last_syscall = -1;
		ptrace_stop_check(ctx, 1);
		return;
	}
	if (!sec_skip && !syscall_files(n, sargs, &ret) && !syscall_process(ctx, n, sargs, &ret) &&
	    !syscall_time_net(n, sargs, &ret) && !syscall_events_ipc(n, sargs, &ret) &&
	    !syscall_legacy(ctx, n, sargs, &ret) && !syscall_mountapi(n, sargs, &ret) &&
	    !syscall_numa(n, sargs, &ret) && !syscall_futex2(n, sargs, &ret) &&
	    !syscall_lsm(n, sargs, &ret) && !syscall_module(n, sargs, &ret)) {
		syscall_missing(n);
		ret = -ENOSYS;
	}

	if (fd0_pin) fput(fd0_pin);

	/* Every caller reports a failed walk as ENOENT; the walk noted why. A session
	 * keeps that answer: what it may not search is simply not in its view. */
	if (ret == -ENOENT && !task_current()->asess) {
		if (task_current()->walk_err) ret = -task_current()->walk_err;
		else if (task_current()->walk_denied) ret = -EACCES;
	}
	/* a session's call refused by its view rather than its gate: a write to the
	 * read-only files, a connect with no network. Recorded with the gate's. */
	if (task_current()->asess && !sec_skip && (ret == -EROFS || ret == -ENETUNREACH))
		asess_note_refusal(task_current(), n, ret == -EROFS ? ASESS_RULE_FS : ASESS_RULE_NET);

	vfs_task_exit(task_current());
	slowsys_exit(n, ret, sargs, ss_s, ss_ns);
	CTX_SYSCALL_RET(ctx, ret);
	task_current()->ctx = ctx;
	task_current()->resume_end = 0;   /* for this entry only, whether it waited or not */
	if (ret == -EINTR && !task_current()->sys_eintr_final) {
		process_t *cur = task_current();
		cur->sys_intr = cur->sys_nointr ? SYSINTR_ALWAYS : syscall_restart_kind(n);
		cur->sys_arg0 = (uint64_t)sargs[0];
	}
	task_current()->sys_eintr_final = 0;
	task_current()->sys_nointr = 0;
	/* a kernel caller's buffer kind ends with its call (hal.h): user code never
	 * runs with its buffers taken for the kernel's */
	if (task_current()->fop_kbuf) {
		kprintf(KERN_WARN "syscall %ld: kernel buffer kind left set\n", n);
		task_current()->fop_kbuf = BUF_USER;
	}
	task_current()->in_syscall = 0;
	ptrace_stop_check(ctx, 1);
}
