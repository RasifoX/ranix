/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── shared mappings of files without a page cache ───────────────────────────
 * Most filesystems here cannot hand out a page of their own for a file (ext2
 * with 1 or 2 KiB blocks, FAT, ...), so mmap gives the process copies of the
 * file's pages. For MAP_SHARED those copies must still end up in the file, as on
 * Linux, where the mapping and read()/write() share one page cache.
 *
 * Each such mapping is an entry: the address range, the file and its offset,
 * and a snapshot of every page as the file last held it. Write-back compares a
 * page with its snapshot and writes only the bytes that differ, so a write() to
 * other bytes of the file since the mapping was made is kept. It runs on msync,
 * on munmap or a mapping laid over the range (drop), and when the address space
 * goes at exit or exec (vma_free_space). The file does not grow: bytes past EOF
 * stay in the mapping, as Linux drops them.
 *
 * Not done (unlike Linux): read() does not see a store before one of those
 * points, and a second mapping does not see the first one's stores (each has
 * its copy). A fork shares the pages (VMA_SHARED), and the parent's entry
 * writes back what the child stored; the child keeps no entry of its own.
 *
 * Entries sit on one list for the whole system, under one mutex: these
 * mappings are rare, and every lookup is O(entries). An empty list costs a
 * munmap one load.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/mm/filecopy.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/vfs.h>
#include <kernel/lib/string.h>
#include <kernel/mm/mmu.h>
#include <kernel/kprintf.h>
#include <asm/mmu.h>

typedef struct filecopy {
	vm_space_t      *vs;
	uint64_t         va, len;   /* page aligned */
	uint64_t         off;       /* file offset of va */
	vfs_file_t      *f;         /* one reference */
	uint64_t        *orig;      /* len / PAGE_SIZE physical pages: the snapshot */
	struct filecopy *next;
} filecopy_t;

static filecopy_t *fc_list;
static mutex_t     fc_lock = MUTEX_INIT;
/* Write-back's page buffer, under fc_lock. It was kmalloc'd per call, and when
 * that failed (a busy, short machine) every page of the range was skipped and,
 * on munmap, forgotten: the file kept what it had before, a link's output
 * left with zeroed pages that passed for written. */
static uint8_t     fc_buf[PAGE_SIZE] __attribute__((aligned(64)));

/* Copy the page mapped at va in vs into buf. 0 if nothing is mapped there. */
static int fc_read_page(vm_space_t *vs, uint64_t va, uint8_t *buf)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint64_t pa = arch_vm_get_paddr(vs->root, va);
	if (pa) memcpy(buf, (void *)PHYS_TO_VIRT(pa), PAGE_SIZE);
	spin_unlock_irq(&vs->fault_lock, lf);
	return pa != 0;
}

/* Write back page i of e: each run of bytes that differs from the snapshot,
 * up to EOF. buf is a page of scratch. */
static void fc_write_page(filecopy_t *e, uint64_t i, uint8_t *buf)
{
	uint64_t pos = e->off + i * PAGE_SIZE;
	uint64_t size = (uint64_t)e->f->inode->size;
	if (pos >= size) return;
	size_t n = size - pos < PAGE_SIZE ? (size_t)(size - pos) : PAGE_SIZE;
	if (!fc_read_page(e->vs, e->va + i * PAGE_SIZE, buf)) return;
	uint8_t *old = (uint8_t *)PHYS_TO_VIRT(e->orig[i]);
	size_t j = 0;
	while (j < n) {
		if (buf[j] == old[j]) { j++; continue; }
		size_t k = j;
		while (k < n && buf[k] != old[k]) k++;
		vfs_file_t tmp = *e->f;   /* own position; O_APPEND is the VFS's, not the fop's */
		tmp.pos = (off_t)(pos + j);
		ssize_t w = vfs_kwrite(&tmp, buf + j, k - j);
		if (w == (ssize_t)(k - j)) memcpy(old + j, buf + j, k - j);
		else kprintf(KERN_ERR "filecopy: write-back of %zu bytes at %llu of inode %llu failed (%lld)\n",
		             k - j, (unsigned long long)(pos + j), (unsigned long long)e->f->inode->ino, (long long)w);
		j = k;
	}
}

/* Pages [a, b) of e as an entry of their own, with its own file reference.
 * NULL when out of memory: those pages are written back now (what is stored in
 * them later is not), then freed. fc_lock held. */
static filecopy_t *fc_part(const filecopy_t *e, uint64_t a, uint64_t b)
{
	filecopy_t *p = kmalloc(sizeof(*p));
	uint64_t *o = kmalloc((size_t)(b - a) * sizeof(uint64_t));
	if (!p || !o) {
		kfree(p);
		kfree(o);
		kprintf(KERN_ERR "filecopy: out of memory splitting a shared mapping of inode %llu: "
		        "later stores to %llu pages are not written back\n",
		        (unsigned long long)e->f->inode->ino, (unsigned long long)(b - a));
		for (uint64_t i = a; i < b; i++) fc_write_page((filecopy_t *)e, i, fc_buf);
		for (uint64_t i = a; i < b; i++) buddy_free(e->orig[i], 0);
		return NULL;
	}
	memcpy(o, e->orig + a, (size_t)(b - a) * sizeof(uint64_t));
	p->vs   = e->vs;
	p->va   = e->va + a * PAGE_SIZE;
	p->len  = (b - a) * PAGE_SIZE;
	p->off  = e->off + a * PAGE_SIZE;
	p->f    = e->f;
	p->orig = o;
	p->next = NULL;
	atomic_fetch_add32((volatile uint32_t *)&e->f->refcount, 1);
	return p;
}

/* Pages [first, last) of e are gone: free e, and link in at *pp what stays on
 * either side. */
static void fc_cut(filecopy_t *e, uint64_t first, uint64_t last, filecopy_t **pp)
{
	uint64_t n = e->len / PAGE_SIZE;
	for (uint64_t i = first; i < last; i++) buddy_free(e->orig[i], 0);
	filecopy_t *l = first ? fc_part(e, 0, first) : NULL;
	filecopy_t *r = last < n ? fc_part(e, last, n) : NULL;
	if (r) { r->next = *pp; *pp = r; }
	if (l) { l->next = *pp; *pp = l; }
	fput(e->f);
	kfree(e->orig);
	kfree(e);
}

/* Write back [va, va+len) of vs; with drop, forget it as well. */
static void fc_range(vm_space_t *vs, uint64_t va, uint64_t len, int drop)
{
	if (!fc_list) return;
	uint64_t end = va + len < va ? (uint64_t)-1 : va + len;
	mutex_lock(&fc_lock);
	uint8_t *buf = fc_buf;
	filecopy_t **pp = &fc_list;
	while (*pp) {
		filecopy_t *e = *pp;
		uint64_t lo = e->va > va ? e->va : va;
		uint64_t hi = e->va + e->len < end ? e->va + e->len : end;
		if (e->vs != vs || lo >= hi) { pp = &e->next; continue; }
		uint64_t first = (lo - e->va) / PAGE_SIZE, last = (hi - e->va) / PAGE_SIZE;
		for (uint64_t i = first; i < last; i++) fc_write_page(e, i, buf);
		if (!drop) { pp = &e->next; continue; }
		*pp = e->next;
		fc_cut(e, first, last, pp);
	}
	mutex_unlock(&fc_lock);
}

void filecopy_sync(vm_space_t *vs, uint64_t va, uint64_t len)
{
	fc_range(vs, va, len, 0);
}

void filecopy_drop(vm_space_t *vs, uint64_t va, uint64_t len)
{
	fc_range(vs, va, len, 1);
}

/* An entry that holds at inside it becomes two that meet there. fc_lock held. */
static int fc_split_at(vm_space_t *vs, uint64_t at)
{
	filecopy_t *e = fc_list;
	while (e && !(e->vs == vs && at > e->va && at < e->va + e->len)) e = e->next;
	if (!e) return 0;
	uint64_t keep = (at - e->va) / PAGE_SIZE, n = e->len / PAGE_SIZE - keep;
	filecopy_t *p = kmalloc(sizeof(*p));
	uint64_t *o = kmalloc((size_t)n * sizeof(uint64_t));
	if (!p || !o) { kfree(p); kfree(o); return -ENOMEM; }
	memcpy(o, e->orig + keep, (size_t)n * sizeof(uint64_t));
	*p = *e;
	p->va   = at;
	p->len  = n * PAGE_SIZE;
	p->off  = e->off + keep * PAGE_SIZE;
	p->orig = o;
	atomic_fetch_add32((volatile uint32_t *)&e->f->refcount, 1);
	e->len  = keep * PAGE_SIZE;
	e->next = p;
	return 0;
}

int filecopy_move_begin(vm_space_t *vs, uint64_t va, uint64_t len)
{
	mutex_lock(&fc_lock);
	if (!fc_split_at(vs, va) && !fc_split_at(vs, va + len)) return 0;
	mutex_unlock(&fc_lock);
	return -ENOMEM;
}

void filecopy_moved(vm_space_t *vs, uint64_t va, uint64_t len, uint64_t to)
{
	for (filecopy_t *e = fc_list; e; e = e->next)
		if (e->vs == vs && e->va >= va && e->va < va + len) e->va += to - va;
}

void filecopy_move_end(void) { mutex_unlock(&fc_lock); }

vfs_file_t *filecopy_file_at(vm_space_t *vs, uint64_t va, uint64_t *off)
{
	vfs_file_t *f = NULL;
	mutex_lock(&fc_lock);
	for (filecopy_t *e = fc_list; e; e = e->next)
		if (e->vs == vs && va >= e->va && va < e->va + e->len) {
			f = e->f;
			*off = e->off + (va & ~(uint64_t)(PAGE_SIZE - 1)) - e->va;
			atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
			break;
		}
	mutex_unlock(&fc_lock);
	return f;
}

/* The first store to a page of a shared copy (VMA_MKWRITE): the file gives the
 * page's range the blocks its write-back will take, as Linux's page_mkwrite.
 * An error (ENOSPC) is the storer's SIGBUS. A forked child has no entry of its
 * own: its page (pa) is its parent's, whose entry writes it back, so that
 * entry is the one, found as the space mapping the same page at va. None (the
 * parent gone) or no fop: nothing to do. */
int filecopy_mkwrite(vm_space_t *vs, uint64_t va, uint64_t pa)
{
	uint64_t off = 0;
	vfs_file_t *f = filecopy_file_at(vs, va, &off);
	if (!f && pa) {
		uint64_t page = va & ~(uint64_t)(PAGE_SIZE - 1);
		mutex_lock(&fc_lock);
		for (filecopy_t *e = fc_list; e && !f; e = e->next) {
			if (e->vs == vs || page < e->va || page >= e->va + e->len) continue;
			uint64_t lf = spin_lock_irq(&e->vs->fault_lock);
			int same = arch_vm_get_paddr(e->vs->root, page) == (pa & ~(uint64_t)(PAGE_SIZE - 1));
			spin_unlock_irq(&e->vs->fault_lock, lf);
			if (!same) continue;
			f = e->f;
			off = e->off + page - e->va;
			atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
		}
		mutex_unlock(&fc_lock);
	}
	if (!f) return 0;
	int r = f->inode && f->inode->swapfile ? -ETXTBSY   /* swap's blocks: SIGBUS, as vm_fault's shared write */
	      : f->inode && f->inode->fops && f->inode->fops->mkwrite ? f->inode->fops->mkwrite(f->inode, off, PAGE_SIZE) : 0;
	fput(f);
	return r;
}

/* The file grew from was (truncate up, a write past its end): in each shared
 * copy of it, the page that held the old end goes read-only again, so a store
 * past that end asks the file for blocks first, as Linux's
 * pagecache_isize_extended. That page went writable when only its first
 * blocks were inside the file (LTP mmap16: a store there after ftruncate up
 * on a full disk was lost at write-back instead of SIGBUS). */
void filecopy_isize_extended(vfs_inode_t *in, uint64_t was)
{
	if (!__atomic_load_n(&fc_list, __ATOMIC_ACQUIRE) || !(was & (PAGE_SIZE - 1))) return;
	uint64_t pg = was & ~(uint64_t)(PAGE_SIZE - 1);
	uint64_t room = 0;   /* waited for without fc_lock: a task that is exiting to give memory back takes it */
again:
	mutex_lock(&fc_lock);
	for (filecopy_t *e = fc_list; e; e = e->next) {
		if (e->f->inode != in || pg < e->off || pg >= e->off + e->len) continue;
		uint64_t va = e->va + (pg - e->off);
		int done, r;
		do {
			uint64_t lf = spin_lock_irq(&e->vs->fault_lock);
			uint64_t pa = arch_vm_get_paddr(e->vs->root, va);
			vma_t *v = vma_find_locked(e->vs, va);
			done = pa && v && (v->flags & VMA_MKWRITE);
			r = done ? vm_protect_page(e->vs, va) : 0;   /* its region's rights, less the write (VMA_MKWRITE) */
			spin_unlock_irq(&e->vs->fault_lock, lf);
			vm_tables_settle(e->vs);
			if (r >= 0) continue;
			if (!room) {
				mutex_unlock(&fc_lock);
				room = vm_table_page();
				goto again;
			}
			vm_table_give(e->vs, room);
			room = 0;
		} while (r < 0);
		if (done) arch_tlb_flush_range(e->vs, va, va + PAGE_SIZE);   /* other CPUs drop the writable entry */
	}
	mutex_unlock(&fc_lock);
	if (room) buddy_free(room, 0);
}

int filecopy_add(vm_space_t *vs, uint64_t va, uint64_t len, vfs_file_t *f, uint64_t off)
{
	uint64_t n = len / PAGE_SIZE;
	filecopy_t *e = kmalloc(sizeof(*e));
	uint64_t *orig = kmalloc((size_t)n * sizeof(uint64_t));
	uint64_t got = 0;
	if (!e || !orig) goto oom;
	for (; got < n; got++) {
		void *pg = buddy_alloc(0);
		if (!pg) goto oom;
		orig[got] = (uint64_t)pg;
		uint8_t *s = (uint8_t *)PHYS_TO_VIRT((uint64_t)pg);
		if (!fc_read_page(vs, va + got * PAGE_SIZE, s)) memset(s, 0, PAGE_SIZE);
	}
	e->vs   = vs;
	e->va   = va;
	e->len  = len;
	e->off  = off;
	e->f    = f;
	e->orig = orig;
	mutex_lock(&fc_lock);
	if (f->inode->swapfile) {   /* swap took the file meanwhile: its blocks are swap's (filecopy_swap_claim) */
		mutex_unlock(&fc_lock);
		while (got) buddy_free(orig[--got], 0);
		kfree(orig);
		kfree(e);
		return -ETXTBSY;
	}
	atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	e->next = fc_list;
	fc_list = e;
	mutex_unlock(&fc_lock);
	return 0;
oom:
	while (got) buddy_free(orig[--got], 0);
	kfree(orig);
	kfree(e);
	return -ENOMEM;
}

/* Swap may take a file only while no shared mapping of it writes back: from
 * swapon on, the file's blocks hold other processes' pages, and a write-back
 * there would overwrite them (write(2), truncate and fallocate already get
 * ETXTBSY, and a new shared mapping is refused). Under fc_lock, so a mapping
 * made at the same time either is seen here or sees the flag in
 * filecopy_add. 0 with in->swapfile set, or -ETXTBSY. */
int filecopy_swap_claim(struct vfs_inode *in)
{
	int busy = 0;
	mutex_lock(&fc_lock);
	for (filecopy_t *e = fc_list; e && !busy; e = e->next) busy = e->f->inode == in;
	if (!busy) in->swapfile = 1;
	mutex_unlock(&fc_lock);
	return busy ? -ETXTBSY : 0;
}
