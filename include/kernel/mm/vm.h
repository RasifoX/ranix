/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef VM_H
#define VM_H

#include <uapi/types.h>
#include <kernel/sync.h>
#include <kernel/lib/avl.h>
#include <asm/mmu.h>   /* the user layout (HUGE1G window, VA end) is per arch */

#define VM_READ   (1 << 0)
#define VM_WRITE  (1 << 1)
#define VM_EXEC   (1 << 2)
#define VM_USER   (1 << 3)
#define VM_NOCACHE (1 << 4)
#define VM_DEVICE  (1 << 5)
#define VM_WC      (1 << 12)   /* write-combining: each arch maps its nearest (x86 PAT WC, aarch64 Normal-NC) */
#define VM_NOFREE  (1 << 6)   /* kernel-shared page (vDSO/vvar, rings): unmap, never free */

#define HUGE_PAGE_SIZE  (2UL * 1024 * 1024)
#define HUGE_PAGE_MASK  (~(HUGE_PAGE_SIZE - 1))

/* 1 GB hugepage mmaps live in their own high VA window, above the mmap ceiling
 * and below the stack, so a 1 GB-aligned block never collides with the normal
 * mmap region or the stack. Stays inside page-table slot 0 (< 512 GB). */
#ifdef ARCH_HUGE1G_VA_BASE
#define HUGE1G_VA_BASE  ARCH_HUGE1G_VA_BASE
#else
#define HUGE1G_VA_BASE  0x3F00000000UL   /* 252 GB */
#endif

#define VM_SPACE_MAGIC 0x564D5350u   /* "VMSP" — set at create, checked at lifecycle ops */

typedef struct vm_space {
	uint64_t  *root;       /* physical address of top-level page table */
	uint32_t   refcount;   /* number of processes/threads sharing this space */
	uint32_t   asid;       /* what marks its TLB entries: x86_64 vm_tag, aarch64 the ASID */
	uint64_t   tlb_tag;    /* aarch64: a number no other space has had, and who may hold */
	int        tlb_cpu;    /*  entries under it (arch/aarch64/tlb.c) */
	spinlock_t fault_lock; /* serializes fault resolution + the cursors below among shared threads */
	struct vma *vmas;      /* mapped regions in address order; shared by all threads of this space */
	struct avl_root vma_tree; /* the same regions by address (vma_find_locked) */
	struct vma *vma_gone;  /* removed file VMAs whose file is put after fault_lock is dropped */
	uint32_t   map_count;  /* VMAs in the list (under fault_lock): vm.max_map_count's count */
	uint64_t   mapped;     /* bytes the VMAs span (under fault_lock): RLIMIT_AS's count, kept by
	                        * vma_link/unlink and by each in-place resize */
	uint64_t   stack_top;  /* the main stack's region ends here */
	uint64_t   vdso;       /* the vDSO image, vvar the page below it; 0: none */
	uint64_t   mmap_next;  /* bump cursor for anon/file mmap placement (shared by all threads) */
	uint64_t   huge1g_next;/* bump cursor for the 1 GB-hugepage VA window (shared by all threads) */
	uint64_t   mmap32_next;/* MAP_32BIT's cursor where the arch has that window (0: its start) */
	uint64_t   brk;        /* program break: one per address space, not per task */
	uint64_t   start_brk;  /* where the heap begins (the image's end): brk never goes below */
	uint32_t   cow_flushing; /* copies of shared pages mapped while other CPUs may still read the
	                        * old page (under fault_lock): none goes writable without a flush */
	mutex_t    map_lock;   /* held while the layout changes (mmap, munmap, mremap, brk,
	                        * shmat, shmdt), as Linux's mmap_lock: from picking a free
	                        * range to mapping it, and from taking a region away until
	                        * its pages are gone. Outside fault_lock; faults never take it */
	void      *mem_cg;     /* cgroup holding mem_charged, set by the first charge */
	long       mem_charged;/* bytes this space asked for; the OOM killer's score */
	long       pt_charged; /* of which page tables, freed with the space */
	long       swap_charged;/* bytes of its pages out on swap: memory.swap.current, off memory.current */
	long       rss_hiwater;/* peak of rss - pt_charged: getrusage ru_maxrss */
	long       rss;        /* bytes mapped here (shared ones too) plus page tables: VmRSS, the
	                        * OOM score. mem_charged counts what this space paid for; a page
	                        * shared at fork is paid by one, freed by another */
	uint64_t   swap_scan;  /* reclaim's clock hand: the next VA it looks at (kernel/mm/reclaim.c) */
	uint64_t   swap_drain; /* and swap drain's (kernel/mm/swap.c) */
	struct vm_space *all_next, *all_prev;   /* the list of every space (kernel/mm/spaces.c) */
	struct vm_space *end_next;   /* its last reference is a walk's: on that task's spaces_ending */
	uint32_t   locked_all; /* mlockall: no page of the space is swapped, heap and stack too */
	uint32_t   membarrier_reg; /* MEMBARRIER_CMD_REGISTER_* bits this space asked for (Linux
	                            * mm->membarrier_state): kept by fork, gone at exec */
	uint32_t   test_hook;  /* PR_RANIX_TEST_HOOK, test kernels only (kernel/mm/reclaim.c) */
	uint32_t   magic;      /* VM_SPACE_MAGIC; corruption/use-after-free tripwire */
	long       fork_copied;/* vm_copy: pages copied for the child at once (pinned), to charge it */
	long       fork_shared;/* vm_copy: pages and swap slots the child shares with the parent */
	/* leak scan (kernel/mm/reclaim.c): the size at the last scan, how many scans
	 * in a row it grew, and from what; reported once per streak */
	long       leak_last, leak_from;
	uint32_t   leak_streak, leak_gen;
	uint8_t    leak_told;
	uint8_t    has_pinned; /* a page was pinned here once (vm_pin_user_page): fork looks for them */
	/* a user page was mapped at another cache colour than its own (pmm.h): the
	 * arch then keeps the space coherent the slow way at fork and exit */
	uint8_t    colour_mixed;
	/* PR_SET_DUMPABLE of every task in the space (Linux mm->flags), XOR 1 so a
	 * new space is dumpable (1); kept by fork, set by exec and id changes */
	uint8_t    dumpable_x;
	uint8_t    all_on;     /* on the list of every space */
	/* the open file of the image running here, what /proc/PID/exe leads to
	 * (Linux mm->exe_file): set by exec, kept by fork, let go with the space.
	 * NULL for one the kernel loaded from memory */
	struct vfs_file *exe_file;
} vm_space_t;

/* a user page or swap slot leaves vs's tables (kernel/mm/swap.c): anon_page_put or
 * swap_pte_free, then the charge if it was the last reference and vs's resident
 * size if it was anonymous */
void user_page_unmapped(vm_space_t *vs, uint64_t pa);
void user_pages_unmapped(vm_space_t *vs, const uint64_t *pa, int n);   /* the counters once for all n */
void swap_entry_unmapped(vm_space_t *vs, uint64_t e);

extern vm_space_t *kernel_vm_space;

vm_space_t *vm_create(void);
vm_space_t *vm_copy(vm_space_t *vs);
vm_space_t *vm_get(vm_space_t *vs);   /* increment refcount */
void        vm_destroy(vm_space_t *vs); /* decrement refcount; free when 0 */
/* every address space (kernel/mm/spaces.c): the walk over memory */
enum { VM_HAND_RECLAIM, VM_HAND_DRAIN, VM_HANDS };
void        vm_space_add(vm_space_t *vs);     /* complete, and a process lives in it */
void        vm_space_del(vm_space_t *vs);     /* its last reference is gone */
vm_space_t *vm_space_next(vm_space_t *prev);  /* the one after prev (NULL: the first) with a reference; prev's is given back */
vm_space_t *vm_space_turn(int hand);          /* the one a hand is at, with a reference; the hand moves on */
void        vm_space_put(vm_space_t *vs);     /* a walk gives its reference back */
int         vm_space_count(void);
/* A user page mapped with no access at all (PROT_NONE) stays with its entry
 * closed: out of reach, its contents and its owner as they were. */
static inline int vm_no_access(uint32_t flags) { return (flags & VM_USER) && !(flags & (VM_READ | VM_WRITE | VM_EXEC)); }
int         vm_map(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags);
int         vm_map_huge(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags);
int         vm_map_huge_1g(vm_space_t *vs, uint64_t vaddr, uint64_t paddr, uint32_t flags);
void        vm_unmap(vm_space_t *vs, uint64_t vaddr);
/* [lo, hi): a shootdown per batch, not per page; may sleep (no spinlock held) */
void        vm_unmap_range(vm_space_t *vs, uint64_t lo, uint64_t hi);
struct vfs_inode;
void        vm_unmap_file_beyond(struct vfs_inode *in, uint64_t len);   /* truncate: drop mapped pages past the new end */
int         vm_file_shared_writable(struct vfs_inode *in);            /* a writable shared mapping exists */
int         vm_file_vma_count(struct vfs_inode *in, int writable, int stop_at); /* mappings of in (shared and writable only, if asked), counting to stop_at (0: all) */
uint64_t    vm_skip_empty(vm_space_t *vs, uint64_t vaddr);
uint64_t    vm_skip_empty(vm_space_t *vs, uint64_t vaddr);   /* next VA whose page table exists */
uint64_t    vm_next_huge(vm_space_t *vs, uint64_t va, uint64_t end);   /* next huge mapping, end: none */
void        vm_activate(void);
void        vm_set_kernel_pt(uint64_t phys);

void        vm_init_kernel(uint64_t root_phys);
void       *ioremap(uint64_t phys_addr, size_t size, uint32_t flags);
int         vm_handle_fault(uint64_t vaddr, int is_write);   /* as from interrupts off: never sleeps */
int         vm_handle_fault_irq(uint64_t vaddr, int is_write, int irqs_on);
/* is_write besides 0 and 1: a read for a device that is to hold the page. Private
 * memory becomes this space's own, as at a write, whether it may be written or not. */
#define FAULT_OWN 2
void        vm_fault_quiet(int on);   /* no error log for an expected kernel fault */
int         vm_protect_page(vm_space_t *vs, uint64_t va);   /* the page there takes its region's rights */
#define VM_REMOTE_WRITE 1
#define VM_REMOTE_PLAIN 2   /* only what the program could do itself; without it, as a debugger */
size_t      vm_access_remote(vm_space_t *vs, uint64_t va, void *kbuf, size_t n, int how);
/* A page of the caller's space held for a device that reaches it by physical
 * address (KVM guest memory): physical address or 0. Unpin with the same space. */
uint64_t    vm_pin_user_page(uint64_t va, int write);
/* the present page at va is one the kernel shares with every space (VM_NOFREE:
 * the vDSO, the vvar page): outside a shared mapping it is never made writable
 * in place, only copied or refused. fault_lock held. */
int         vm_leaf_kernel_shared(vm_space_t *vs, uint64_t va);

/* fork (vm_copy): what the child gets of the page at va. FORK_SHARE a
 * copy-on-write share; FORK_SKIP nothing (MADV_DONTFORK, and the parent's page
 * keeps its write access); FORK_WIPE nothing yet, zero-filled when touched
 * (MADV_WIPEONFORK). c remembers the VMA last looked up; caller holds
 * vs->fault_lock. vm_fork_any: 0 when no VMA asks for either, so the walk can
 * skip the lookups. */
enum { FORK_SHARE = 0, FORK_SKIP = 1, FORK_WIPE = 2 };
typedef struct { uint64_t start, end; int pol; } fork_cache_t;
int         vm_fork_any(vm_space_t *vs);
int         vm_fork_policy(vm_space_t *vs, uint64_t va, fork_cache_t *c);
int         vm_fork_must_copy(const vm_space_t *vs, uint64_t pa);
/* A pinned page (vm_fork_must_copy) the child must not share: its own copy, or 0
 * when there is no memory. */
uint64_t    vm_fork_copy_page(uint64_t pa);
void        vm_unpin_user_page(vm_space_t *vs, uint64_t pa);

/* arch-specific: load the running task's page tables into hardware, asid being its
 * space's; the kernel's and 0 when it has no space. */
void arch_vm_switch(uint64_t root_phys, uint32_t asid);

/* Cross-CPU TLB shootdown after a PTE downgrade (unmap / COW write-protect /
 * mprotect), of [start, end) or, when that is empty, of all of vs. x86_64 sends
 * a software IPI to the CPUs that run vs; aarch64 has an instruction that
 * reaches them. Must NOT be called while holding vs->fault_lock. */
void arch_tlb_flush_range(vm_space_t *vs, uint64_t start, uint64_t end);
/* before freeing a page vs mapped: 1 if another CPU may translate through vs now
 * and must be shot down (vm.c) */
int  vm_tlb_elsewhere(vm_space_t *vs);
void vm_tlb_drop(vm_space_t *vs);   /* no CPU, this one included, keeps what it knew of vs's tables; no lock held */

uint64_t arch_vm_get_paddr(uint64_t *root, uint64_t vaddr);   /* a closed page's too */
int      arch_vm_closed(vm_space_t *vs, uint64_t va);         /* its page is there, out of reach (PROT_NONE) */

/* Leaf (4 KB) page-table entries, for swap (kernel/mm/swap.c). Callers hold
 * vs->fault_lock. arch_pte_next: the entry for the first page at or above *va
 * (moved there) below end whose page table exists, else NULL. arch_pte_set
 * stores an entry and drops this CPU's TLB entry; the caller shoots down the
 * others after the lock. arch_pte_young tests and clears the accessed bit.
 * arch_pte_page: the page of a present 4 KB user entry the kernel may take
 * away (not VM_NOFREE), else 0. */
uint64_t *arch_pte_next(vm_space_t *vs, uint64_t *va, uint64_t end);
uint64_t *arch_pte_find(vm_space_t *vs, uint64_t va);
void      arch_pte_set(vm_space_t *vs, uint64_t va, uint64_t *pte, uint64_t val);
int       arch_pte_young(uint64_t *pte);
uint64_t  arch_pte_page(uint64_t e);
/* For a batch: arch_pte_drop clears an entry and may leave this CPU's stale one
 * to arch_tlb_flush_local, called before fault_lock is dropped. */
void      arch_pte_drop(vm_space_t *vs, uint64_t va, uint64_t *pte);
void      arch_tlb_flush_local(vm_space_t *vs, uint64_t lo, uint64_t hi);
/* the user page-table pages of vs below its top level (VmPTE), and its leaf tables
 * that map nothing (fault_lock held) */
void      arch_vm_table_stats(vm_space_t *vs, uint64_t *tables, uint64_t *empty_leaves);

/* vm.mmap_min_addr: nothing is mapped below it for a task without
 * CAP_SYS_RAWIO, so a kernel NULL dereference never lands on user memory */
#define MMAP_MIN_ADDR 65536UL
/* vm.max_map_count: the most VMAs a space may hold (mmap, and a split by munmap
 * or mprotect, is ENOMEM past it) */
/* the space's VMAs (kernel/syscall.c), fault_lock held: link and unlink keep
 * the address-ordered list and the tree together; find gives the VMA holding
 * addr, first_after the first ending past it (Linux find_vma); split narrows
 * v to [lo, hi) with flags f and links the pieces left beside it. */
struct vma;
struct vfs_file;
void        vma_link_locked(vm_space_t *vs, struct vma *v);
/* v maps f: takes a reference on f and counts the mapping on its inode (every
 * VMA that gets a file goes through here; vma_put_file undoes it) */
void        vma_file_attach(struct vma *v, struct vfs_file *f);
void        vma_unlink_locked(vm_space_t *vs, struct vma *v);
struct vma *vma_find_locked(vm_space_t *vs, uint64_t addr);
struct vma *vma_first_after_locked(vm_space_t *vs, uint64_t addr);
void        vma_split_locked(vm_space_t *vs, struct vma *v, uint64_t lo, uint64_t hi, uint32_t f);

extern int vm_max_map_count;
void vma_free_space(vm_space_t *vs);

/* Page-table pages in use, in two counts. pt_pages: the tables below each user
 * space's top level, /proc/meminfo PageTables and the sum of every VmPTE, as
 * Linux counts NR_PAGETABLE and mm_pgtables_bytes (the top level and the
 * kernel's own tables are not in them). pt_pages_other: those two, the top
 * level of every space and the kernel's tables (/proc/vmstat
 * nr_page_table_pages_other, Ranix), so every table is in one count. Each
 * architecture's table allocator and every place that frees a table call
 * pt_pages_add with the space the table belongs to, NULL for a space's top
 * level. */
extern int64_t pt_pages, pt_pages_other;
static inline void pt_pages_add(vm_space_t *vs, long n)
{
	__atomic_add_fetch(vs && vs != kernel_vm_space ? &pt_pages : &pt_pages_other, n, __ATOMIC_RELAXED);
}

/* vm_handle_fault: the page is past the end of the file it maps (SIGBUS, BUS_ADRERR) */
/* What a fault resolver returns besides 0 (done) and -1 (SIGSEGV). One list,
 * so no two codes can share a value: FAULT_MEMCG once took -3, the value of
 * VM_FAULT_SIGBUS, and a file page past EOF then sent vm_handle_fault round
 * its reclaim loop for good (test_truncmap, a CPU stuck in the kernel). */
enum {
	FAULT_NOMEM     = -2,   /* the allocation failed: reclaim, then try again (vm.c) */
	VM_FAULT_SIGBUS = -3,   /* past the end of the file behind a mapping */
	FAULT_MEMCG     = -4,   /* the cgroup's memory.max refused: reclaim the cgroup, try again (vm.c) */
};
#define SEGV_MAPERR 1   /* si_code of a SIGSEGV */
#define SEGV_ACCERR 2
int vm_segv_code(vm_space_t *vs, uint64_t addr, int present);

#endif
