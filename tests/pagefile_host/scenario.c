/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/fs/pagefile.c on stubbed memory: fallocate allocates only the holes and
 * is all or nothing (the limit, memory or index pages running out leaves nothing
 * behind); KEEP_SIZE keeps i_size. A page's "physical address" is its host
 * address less the direct-map base, so PHYS_TO_VIRT gives the pointer back. */
#include <kernel/vfs.h>
#include <kernel/fs/pagefile.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/mmu.h>
#include <kernel/sync.h>
#include <kernel/cgroup.h>
#include <kernel/hal.h>
#include <kernel/time.h>
#include <kernel/errno.h>

extern void *calloc(unsigned long, unsigned long);
extern void *aligned_alloc(unsigned long, unsigned long);
extern void *malloc(unsigned long);
extern void free(void *);
extern void *memcpy(void *, const void *, unsigned long);
extern int printf(const char *, ...);
extern void *memset(void *, int, unsigned long);

#define BASE 0xFFFF800000000000UL
static long live, cap = 1L << 40;
static page_t pg = { .refcount = 1 };

static void *newpage(void)
{
	if (live >= cap) return 0;
	void *p = aligned_alloc(4096, 4096);
	memset(p, 0xEE, 4096);
	live++;
	return (void *)((uint64_t)p - BASE);
}
void *pmm_alloc_colour(uint64_t k) { return newpage(); }
void *buddy_alloc(int o) { return newpage(); }
static void *held;
int pmm_free(void *p) { if (p == held) { held = 0; return 0; }  free((void *)((uint64_t)p + BASE)); live--; return 1; }
void pmm_hold(void *p) { held = p; }
page_t *paddr_to_page(uint64_t pa) { return &pg; }
int cgroup_charge_file(void **o, long h, long n) { return 0; }
void cgroup_file_release(void *o, long n) {}
void cgroup_file_uncharge(void *o, long n) {}
long copy_to_buf(void *d, const void *s, size_t n, int kind) { (void)kind; memcpy(d, s, n); return 0; }
long copy_from_buf(void *d, const void *s, size_t n, int kind) { (void)kind; memcpy(d, s, n); return 0; }
int fop_kbuf(void) { return BUF_KERNEL; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
int kprintf(const char *f, ...) { return 0; }
void ranix_walltime(int64_t *s, int64_t *n) { *s = 1; *n = 0; }
void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f) {}
uint64_t spin_lock_irq(spinlock_t *l) { return 0; }
void spin_unlock_irq(spinlock_t *l, uint64_t f) {}
int vfs_seal_resize(vfs_inode_t *in, uint64_t len) { return 0; }
void vm_unmap_file_beyond(struct vfs_inode *in, uint64_t len) {}
void wait_queue_init(wait_queue_t *q) {}
void wake_up(wait_queue_t *q) {}

static uint64_t budget, used;
static int ch(void *c, uint64_t n) { if (used + n > budget) return -1; used += n; return 0; }
static void unch(void *c, uint64_t n) { if (n > used) printf("FAIL: uncharge below zero\n"); used -= n; }
static const pagefile_limit_t lim = { ch, unch };

static int fails;
#define EXPECT(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
#define P 4096ULL

static vfs_inode_t *mk(void)
{
	vfs_inode_t *in = calloc(1, sizeof *in);
	in->priv = pagefile_new(&lim, 0);
	return in;
}

static int memcmp_(const uint8_t *a, const uint8_t *b) { for (int i = 0; i < 4096; i++) if (a[i] != b[i]) return 1; return 0; }

static int zero_page(vfs_inode_t *in, uint64_t idx)
{
	vfs_file_t f = { .inode = in, .pos = (off_t)(idx * P) };
	static uint8_t b[4096], z[4096];
	if (pagefile_read(&f, b, 4096) != 4096) return 0;
	return !memcmp_(b, z);
}

int main(void)
{
	budget = 64 * P;
	vfs_inode_t *a = mk();
	EXPECT(pagefile_fallocate(a, 0, 0, 16 * P) == 0, "plain");
	EXPECT(a->size == 16 * P && pagefile_alloc_bytes(a) == 16 * P && used == 16 * P, "size %lu alloc %lu used %lu", a->size, pagefile_alloc_bytes(a), used);
	EXPECT(zero_page(a, 3) && zero_page(a, 15), "zeroed");
	/* unaligned range: partial pages at both ends are whole pages */
	vfs_inode_t *b = mk();
	EXPECT(pagefile_fallocate(b, 1, 100, 2 * P) == 0, "keep");
	EXPECT(b->size == 0 && pagefile_alloc_bytes(b) == 3 * P, "keep size %lu alloc %lu", b->size, pagefile_alloc_bytes(b));
	/* ENOSPC: 64 - 19 = 45 pages left */
	long live0 = live;
	uint64_t u0 = used;
	EXPECT(pagefile_fallocate(b, 1, 0, 50 * P) == -ENOSPC, "enospc");
	EXPECT(used == u0 && live == live0 && pagefile_alloc_bytes(b) == 3 * P && b->size == 0, "enospc changed things");
	EXPECT(pagefile_fallocate(a, 0, 16 * P, 22ULL << 40) == -ENOSPC, "22T");
	EXPECT(a->size == 16 * P && used == u0, "22T changed things");
	EXPECT(pagefile_fallocate(a, 0, 1ULL << 46, (1ULL << 46) + 1) == -EFBIG, "efbig");
	/* memory runs out in the middle of taking the pages: nothing stays */
	live0 = live;
	cap = live + 10;
	EXPECT(pagefile_fallocate(a, 0, 16 * P, 30 * P) == -ENOSPC, "memory out");
	EXPECT(used == u0 && live == live0 && a->size == 16 * P, "memory out changed things: live %ld vs %ld used %lu", live, live0, used);
	/* the data pages fit but the index pages for a far page do not */
	cap = live + 3;
	EXPECT(pagefile_fallocate(a, 0, 1ULL << 30, 2 * P) == -ENOSPC, "index out");
	EXPECT(used == u0 && pagefile_alloc_bytes(a) == 16 * P && a->size == 16 * P, "index out changed things: used %lu", used);
	cap = 1L << 40;
	/* sparse: only the holes get pages */
	budget = 1ULL << 40;
	vfs_inode_t *c = mk();
	char x = 1;
	vfs_file_t f = { .inode = c, .pos = 0 };
	EXPECT(pagefile_write(&f, &x, 1) == 1, "w0");
	f.pos = 5000 * P;
	EXPECT(pagefile_write(&f, &x, 1) == 1, "w5000");
	EXPECT(pagefile_alloc_bytes(c) == 2 * P, "two pages");
	EXPECT(pagefile_fallocate(c, 0, 0, 6000 * P) == 0, "sparse");
	EXPECT(pagefile_alloc_bytes(c) == 6000 * P && c->size == 6000 * P, "sparse alloc %lu", pagefile_alloc_bytes(c));
	EXPECT(zero_page(c, 2999) && !zero_page(c, 0) && !zero_page(c, 5000), "sparse contents");
	EXPECT(pagefile_punch(c, 0, 6000 * P) == 0 && pagefile_alloc_bytes(c) == 0, "punch");
	/* keep size beyond EOF, then shrink-truncate frees the extra pages */
	EXPECT(pagefile_fallocate(c, 1, 10000 * P, 100 * P) == 0 && c->size == 6000 * P, "keep beyond");
	EXPECT(pagefile_alloc_bytes(c) == 100 * P, "kept pages");
	EXPECT(pagefile_truncate(c, 0) == 0 && pagefile_alloc_bytes(c) == 0, "truncate frees");
	/* grow of the file's tail: bytes past the old EOF in the last page read zero */
	EXPECT(pagefile_fallocate(c, 0, 0, 100) == 0 && c->size == 100, "tiny");
	pagefile_evict(c->priv);
	pagefile_evict(a->priv);
	pagefile_evict(b->priv);
	EXPECT(live == 0 && used == 0, "all gone: live %ld used %lu", live, used);
	free(a); free(b); free(c);
	printf(fails ?"pf: FAILED\n" : "pf: OK\n");
	return fails != 0;
}
