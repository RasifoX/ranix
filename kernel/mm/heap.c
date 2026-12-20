/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/cmdline.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/sync.h>
#include <asm/mmu.h>

#define HEAP_MAGIC      0x48454150
#define HEAP_LARGE      0x4C415247
#define SLAB_PAGE_MAGIC 0x534C4142

typedef struct slab_node {
    struct slab_node *next;
} slab_node_t;

typedef struct {
    uint32_t magic;
    uint32_t class_idx;
} heap_header_t;

/* Per-page slab metadata, stored in chunk 0 of each slab page. */
typedef struct {
    uint32_t page_magic;
    uint32_t class_idx;
    uint32_t free_count;   /* chunks currently on the free list */
    uint32_t total_count;  /* usable chunks per page (= N-1 slots) */
} slab_page_hdr_t;

#define NUM_CLASSES 7
static size_t size_classes[NUM_CLASSES] = { 32, 64, 128, 256, 512, 1024, 2048 };
static slab_node_t *free_lists[NUM_CLASSES];
static spinlock_t heap_lock = SPINLOCK_INIT;

/* Freed large blocks of the small orders wait here for the next request of the
 * same order instead of going back to the buddy allocator: a path buffer
 * (PATH_MAX, order 1) is taken and given back on every path walk. */
#define LARGE_CACHE_ORDERS 3
#define LARGE_CACHE_MAX    16
static void *large_cache[LARGE_CACHE_ORDERS][LARGE_CACHE_MAX];
static int large_cached[LARGE_CACHE_ORDERS];

/* One empty slab page per class stays: a class whose last object comes and goes
 * (one inode per walk) would otherwise take and give back a page each time */
static void *spare_page[NUM_CLASSES];

static inline slab_page_hdr_t *page_hdr_of(void *ptr)
{
    return (slab_page_hdr_t *)((uint64_t)ptr & ~(uint64_t)(PAGE_SIZE - 1));
}

void heap_init(void) {
    for (int i = 0; i < NUM_CLASSES; i++)
        free_lists[i] = NULL;
}

/* Blocks given out and not yet freed, and their bytes as the allocator counts
 * them (the class's chunk, the large block's pages): /proc/vmstat kmalloc_live
 * and kmalloc_live_bytes (Ranix), what a leak test watches go back to where it
 * started. */
int64_t heap_live_blocks, heap_live_bytes;

static inline void heap_live_add(int64_t blocks, int64_t bytes)
{
    __atomic_add_fetch(&heap_live_blocks, blocks, __ATOMIC_RELAXED);
    __atomic_add_fetch(&heap_live_bytes, bytes, __ATOMIC_RELAXED);
}

/* What kmalloc(size) takes from the heap, as heap_live_bytes counts it: its
 * slab class's chunk, or the large block's pages. */
size_t kmalloc_footprint(size_t size)
{
    size_t total = size + sizeof(heap_header_t);
    for (int i = 0; i < NUM_CLASSES; i++)
        if (total <= size_classes[i]) return size_classes[i];
    size_t b = PAGE_SIZE;
    while (b < total) b <<= 1;
    return b;
}

static void slab_link_check(slab_node_t *chunk, uint32_t cls);   /* below, by the free ring */
static void slab_list_cycle_check(uint32_t cls);
/* the lowest and highest slab page made (heap_lock): a free chunk's link must
 * fall between them before its page header is read */
static uint64_t slab_lo = ~0ULL, slab_hi;

static void *kmalloc_raw_once(size_t size) {
    /* user-derived sizes reach here: the header add and the order loop below
     * must not wrap */
    if (size == 0 || size > ((size_t)PAGE_SIZE << BUDDY_MAX_ORDER)) return NULL;

    size_t total = size + sizeof(heap_header_t);

    uint64_t f = spin_lock_irq(&heap_lock);

    /* Fast path: slab allocator for small objects */
    for (int i = 0; i < NUM_CLASSES; i++) {
        if (total > size_classes[i]) continue;

        if (free_lists[i]) {
            slab_node_t *node = free_lists[i];
            slab_link_check(node, (uint32_t)i);
            free_lists[i] = node->next;

            slab_page_hdr_t *phdr = page_hdr_of(node);
            if (phdr->page_magic == SLAB_PAGE_MAGIC)
                phdr->free_count--;

            spin_unlock_irq(&heap_lock, f);
            heap_header_t *hdr = (heap_header_t *)node;
            hdr->magic = HEAP_MAGIC;
            hdr->class_idx = (uint32_t)i;
            heap_live_add(1, size_classes[i]);
            return (void *)(hdr + 1);
        }

        /* Allocate a new page; chunk 0 is the page header */
        cpu_context_t *cc = mm_reclaim_ready ? arch_get_cpu_ctx() : NULL;
        if (cc) cc->no_reclaim++;   /* heap_lock held: a reclaim's kfree would wait on it */
        void *page_phys = pmm_alloc();
        if (cc) cc->no_reclaim--;
        if (!page_phys) { spin_unlock_irq(&heap_lock, f); return NULL; }

        size_t chunk  = size_classes[i];
        size_t count  = PAGE_SIZE / chunk;   /* total slots */
        size_t usable = count - 1;           /* slots 1..N-1 are user data */

        uint8_t *p = (uint8_t *)PHYS_TO_VIRT(page_phys);

        slab_page_hdr_t *phdr = (slab_page_hdr_t *)p;
        if ((uint64_t)phdr < slab_lo) slab_lo = (uint64_t)phdr;
        if ((uint64_t)phdr + PAGE_SIZE > slab_hi) slab_hi = (uint64_t)phdr + PAGE_SIZE;
        phdr->page_magic  = SLAB_PAGE_MAGIC;
        phdr->class_idx   = (uint32_t)i;
        phdr->total_count = (uint32_t)usable;
        phdr->free_count  = (uint32_t)(usable - 1); /* 1 slot goes to caller */

        /* slot 1 → caller */
        heap_header_t *hdr = (heap_header_t *)(p + chunk);
        hdr->magic     = HEAP_MAGIC;
        hdr->class_idx = (uint32_t)i;

        /* slots 2..N-1 → free list */
        for (size_t j = 2; j < count; j++) {
            slab_node_t *node = (slab_node_t *)(p + j * chunk);
            node->next = free_lists[i];
            free_lists[i] = node;
        }

        spin_unlock_irq(&heap_lock, f);
        heap_live_add(1, chunk);
        return (void *)(hdr + 1);
    }

    /* Slow path: buddy allocator for large objects */
    int ord = 0;
    while (((size_t)PAGE_SIZE << ord) < total) ord++;
    if (ord >= BUDDY_MAX_ORDER) { spin_unlock_irq(&heap_lock, f); return NULL; }

    heap_header_t *hdr;
    if (ord < LARGE_CACHE_ORDERS && large_cached[ord]) {
        hdr = large_cache[ord][--large_cached[ord]];
        spin_unlock_irq(&heap_lock, f);
    } else {
        /* heap_lock guards the cache only: the buddy has its own lock, and a
         * block's pages are touched taking it, which must not stretch this
         * lock's hold with the block's size (12-20 loaded TCG boots) */
        spin_unlock_irq(&heap_lock, f);
        cpu_context_t *cc = mm_reclaim_ready ? arch_get_cpu_ctx() : NULL;
        if (cc) cc->no_reclaim++;   /* as before: kmalloc_raw reclaims and retries */
        void *page_phys = buddy_alloc(ord);
        if (cc) cc->no_reclaim--;
        if (!page_phys) return NULL;
        hdr = (heap_header_t *)PHYS_TO_VIRT(page_phys);
    }
    hdr->magic     = HEAP_LARGE;
    hdr->class_idx = (uint32_t)ord;
    heap_live_add(1, (size_t)PAGE_SIZE << ord);
    return (void *)(hdr + 1);
}

/* The heap allocates its pages under heap_lock, where no reclaim may run (its
 * kfree would wait on that lock): when that failed, give back clean cache out
 * here, with no lock held, and try once more. fork's structures come from here. */
static void *kmalloc_raw(size_t size) {
    void *p = kmalloc_raw_once(size);
    if (p || !mm_reclaim_ready) return p;
    cpu_context_t *c = arch_get_cpu_ctx();
    if (!c || c->no_reclaim) return NULL;
    int ord = 0;
    while (((size_t)PAGE_SIZE << ord) < size + 64) ord++;
    for (int round = 0; round < 8 && !p; round++) {
        c->no_reclaim++;
        uint64_t got = mm_direct_reclaim(ord < 8 ? 256 : 1ULL << ord);
        c->no_reclaim--;
        if (!got) break;
        __atomic_add_fetch(&buddy_direct_reclaims, 1, __ATOMIC_RELAXED);
        p = kmalloc_raw_once(size);
    }
    return p;
}

/* ── live-block tracker (ranix.kmtrack) ──────────────────────────────────
 * Off unless the kernel is booted with ranix.kmtrack: then every live block is
 * kept in a table with its size and the two code addresses that asked for it,
 * and /proc/kmalloc_sites sums the live blocks by those addresses. A leak shows
 * as one site whose count only grows (kmemleak's question, answered by counts:
 * run the load, drop caches, read twice). Open addressing, linear probing,
 * deletion by backward shift; its own lock, never taken under heap_lock. */
typedef struct { void *ptr; void *by[4]; uint64_t size; } kmt_ent_t;   /* 48 bytes */
static kmt_ent_t *kmt_tab;
static uint64_t   kmt_mask, kmt_used, kmt_dropped;
static spinlock_t kmt_lock = SPINLOCK_INIT;

static inline uint64_t kmt_hash(const void *p) { return ((uint64_t)p >> 4) * 0x9E3779B97F4A7C15ULL; }

/* the four return addresses above kmalloc: who asked, and the path to it */
static void kmt_callers(void *by[4])
{
    uintptr_t f = (uintptr_t)__builtin_frame_address(0), ret;
    by[0] = by[1] = by[2] = by[3] = NULL;
    for (int step = 1; step <= 5 && arch_frame_step(&f, &ret); step++)
        if (step >= 2) by[step - 2] = (void *)ret;
}

static void kmt_add(void *p, size_t size)
{
    void *by[4];
    kmt_callers(by);
    uint64_t f = spin_lock_irq(&kmt_lock);
    if (kmt_used * 4 >= (kmt_mask + 1) * 3) { kmt_dropped++; spin_unlock_irq(&kmt_lock, f); return; }
    uint64_t i = (kmt_hash(p) >> 20) & kmt_mask;
    while (kmt_tab[i].ptr) i = (i + 1) & kmt_mask;
    kmt_tab[i] = (kmt_ent_t){ p, { by[0], by[1], by[2], by[3] }, size };
    kmt_used++;
    spin_unlock_irq(&kmt_lock, f);
}

static void kmt_del(void *p)
{
    uint64_t f = spin_lock_irq(&kmt_lock);
    uint64_t i = (kmt_hash(p) >> 20) & kmt_mask;
    while (kmt_tab[i].ptr && kmt_tab[i].ptr != p) i = (i + 1) & kmt_mask;
    if (kmt_tab[i].ptr == p) {
        kmt_used--;
        /* backward shift: pull later entries of the run into the gap */
        for (uint64_t j = i;;) {
            kmt_tab[i].ptr = NULL;
            for (;;) {
                j = (j + 1) & kmt_mask;
                if (!kmt_tab[j].ptr) { spin_unlock_irq(&kmt_lock, f); return; }
                uint64_t h = (kmt_hash(kmt_tab[j].ptr) >> 20) & kmt_mask;
                /* entry j may move to i if its home h is not in (i, j] cyclically */
                if (i <= j ? (h <= i || h > j) : (h <= i && h > j)) break;
            }
            kmt_tab[i] = kmt_tab[j];
            i = j;
        }
    }
    spin_unlock_irq(&kmt_lock, f);
}

static void kmt_init(void)
{
    if (!cmdline_has("ranix.kmtrack")) return;
    for (int ord = BUDDY_MAX_ORDER - 1; ord >= 8; ord--) {
        void *phys = buddy_alloc(ord);
        if (!phys) continue;
        kmt_tab = (kmt_ent_t *)PHYS_TO_VIRT(phys);
        memset(kmt_tab, 0, (size_t)PAGE_SIZE << ord);
        uint64_t n = 1; while (n * 2 * sizeof(kmt_ent_t) <= ((uint64_t)PAGE_SIZE << ord)) n *= 2;
        kmt_mask = n - 1;
        kprintf(KERN_INFO "heap: kmtrack on, %llu slots (%llu KB)\n", (unsigned long long)n,
                (unsigned long long)((PAGE_SIZE << ord) / 1024));
        return;
    }
    kprintf(KERN_WARN "heap: kmtrack asked for, no memory for its table\n");
}

/* /proc/kmalloc_sites: live blocks summed by their four callers, the
 * largest counts first. Sites past the summary table's size go to "other". */
#define KMT_SITES 4096
typedef struct { char *p; size_t rem; } kmt_buf_t;   /* the kernel has no snprintf */
static void kb_s(kmt_buf_t *b, const char *s) { while (*s && b->rem > 1) { *b->p++ = *s++; b->rem--; } }
static void kb_u(kmt_buf_t *b, uint64_t v, int width)
{
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = n; i < width; i++) kb_s(b, " ");
    while (n) { char c[2] = { t[--n], 0 }; kb_s(b, c); }
}
static void kb_x(kmt_buf_t *b, uint64_t v)
{
    char t[20]; int n = 0;
    do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    kb_s(b, "0x");
    while (n) { char c[2] = { t[--n], 0 }; kb_s(b, c); }
}
static void kb_sym(kmt_buf_t *b, void *a)
{
    uint64_t off = 0;
    const char *nm = a ? ksym_lookup((uint64_t)a, &off) : NULL;
    if (nm) { kb_s(b, nm); kb_s(b, "+"); kb_x(b, off); }
    else kb_x(b, (uint64_t)a);
}
static struct { void *by[4]; uint64_t n, bytes; } kmt_site[KMT_SITES];
int kmt_report(char *buf, size_t sz)
{
    kmt_buf_t b = { buf, sz };
    if (!kmt_tab) { kb_s(&b, "kmtrack off (boot with ranix.kmtrack)\n"); return (int)(sz - b.rem); }
    uint64_t other = 0, nsite = 0;
    uint64_t f = spin_lock_irq(&kmt_lock);
    memset(kmt_site, 0, sizeof kmt_site);
    for (uint64_t i = 0; i <= kmt_mask; i++) {
        kmt_ent_t *e = &kmt_tab[i];
        if (!e->ptr) continue;
        uint64_t h = (((uint64_t)e->by[0] ^ ((uint64_t)e->by[1] << 1) ^ ((uint64_t)e->by[2] << 2) ^ ((uint64_t)e->by[3] << 3))
                      * 0x9E3779B97F4A7C15ULL >> 40) % KMT_SITES, k;
        for (k = 0; k < KMT_SITES; k++, h = (h + 1) % KMT_SITES)
            if (!kmt_site[h].n || !memcmp(kmt_site[h].by, e->by, sizeof e->by)) break;
        if (k == KMT_SITES) { other++; continue; }
        if (!kmt_site[h].n) { memcpy(kmt_site[h].by, e->by, sizeof e->by); nsite++; }
        kmt_site[h].n++;
        kmt_site[h].bytes += e->size;
    }
    uint64_t used = kmt_used, dropped = kmt_dropped;
    spin_unlock_irq(&kmt_lock, f);
    kb_s(&b, "live "); kb_u(&b, used, 0); kb_s(&b, " sites "); kb_u(&b, nsite, 0);
    kb_s(&b, " other "); kb_u(&b, other, 0); kb_s(&b, " dropped "); kb_u(&b, dropped, 0); kb_s(&b, "\n");
    for (int line = 0; line < 60 && b.rem > 200; line++) {     /* the 60 largest, by count */
        int best = -1;
        for (int s = 0; s < KMT_SITES; s++)
            if (kmt_site[s].n && (best < 0 || kmt_site[s].n > kmt_site[best].n)) best = s;
        if (best < 0) break;
        kb_u(&b, kmt_site[best].n, 8); kb_s(&b, " "); kb_u(&b, kmt_site[best].bytes, 10); kb_s(&b, "  ");
        for (int k = 0; k < 4; k++) { if (k) kb_s(&b, " <- "); kb_sym(&b, kmt_site[best].by[k]); }
        kb_s(&b, "\n");
        kmt_site[best].n = 0;
    }
    return (int)(sz - b.rem);
}

/* Zeroed, always. Structures here reach user space field by field, and freed
 * blocks hold the last owner's data: a field a path forgets is a leak or a wild
 * pointer. One memset closes that whole class. */
void *kmalloc(size_t size) {
    void *p = kmalloc_raw(size);
    if (p) memset(p, 0, size);
    if (p && kmt_tab) kmt_add(p, size);
    return p;
}

/* Not zeroed, past an empty string at its start: for a buffer its owner fills
 * before it reads it, a path being built, and never copies to user space whole
 * (kmalloc's reason to zero). Freed with kfree. */
void *kmalloc_buf(size_t size) {
    char *p = kmalloc_raw(size);
    if (p) p[0] = '\0';
    if (p && kmt_tab) kmt_add(p, size);
    return p;
}

/* The last frees and who made them: a block freed twice names its first freer.
 * The caller is always kept; its two callers above (a walk of the frame chain,
 * under heap_lock) only on kernels booted with ranix.test_hooks or
 * ranix.kfree_trace: that walk was ~9% of an open and close of /proc/self/stat
 * on Casper (3880 -> 3530 ns), the one measure still slower than Linux. */
#define FREE_RING 512
static struct { void *ptr, *by, *by1, *by2; } free_ring[FREE_RING];
static uint32_t free_at;
static int free_trace_deep;

static void heap_say_sym(const char *pre, void *p)
{
	uint64_t off = 0;
	const char *nm = p ? ksym_lookup((uint64_t)p, &off) : NULL;
	if (nm) kprintf(KERN_ERR "%s%s+0x%lx", pre, nm, (unsigned long)off);
	else    kprintf(KERN_ERR "%s%p", pre, p);
}

/* A free chunk's link, checked before it is followed (heap_lock held). A link
 * that is not a chunk of the same class means the chunk was written after its
 * free; following it faulted later, far from the culprit (a kfree in task_exit
 * read a kernel stack address). Stop here and name the code that freed the
 * chunk: the writer holds a pointer to what that code freed. */
static void slab_link_check(slab_node_t *chunk, uint32_t cls)
{
	uint64_t v = (uint64_t)chunk->next;
	if (!v) return;
	/* a link to itself passes every range check but loops the list for ever: a
	 * structure that starts with a list head made the freed chunk point at itself */
	int ok = (v & 7) == 0 && v >= slab_lo && v < slab_hi && v != (uint64_t)chunk;
	if (ok) {
		slab_page_hdr_t *ph = page_hdr_of((void *)v);
		ok = ph->page_magic == SLAB_PAGE_MAGIC && ph->class_idx == cls;
	}
	if (ok) return;
	void *by[3] = {0};
	for (uint32_t k = 1; k <= FREE_RING && k <= free_at; k++) {
		uint32_t i = (free_at - k) % FREE_RING;
		if (free_ring[i].ptr == (void *)((heap_header_t *)chunk + 1)) {
			by[0] = free_ring[i].by; by[1] = free_ring[i].by1; by[2] = free_ring[i].by2;
			break;
		}
	}
	kprintf(KERN_ERR "heap: free chunk %p (class %u, %u bytes) links to %p: written after its free, which was by",
	        (void *)chunk, cls, (unsigned)size_classes[cls], (void *)v);
	heap_say_sym(" ", by[0]); heap_say_sym(" <- ", by[1]); heap_say_sym(" <- ", by[2]);
	kprintf(KERN_ERR "\n");
	kpanic("heap: a free chunk was written after its free");
}

/* Test kernels only (PR_RANIX_TEST_HOOK 32): a chunk freed and then written as a
 * list head made empty (pointing at itself), as a use after free does. The next
 * allocation of its class must stop and say so. */
void heap_test_selflink(void)
{
	void *keep = kmalloc(200), *p = kmalloc(200);   /* keep holds the page */
	if (!keep || !p) { kfree(keep); kfree(p); return; }
	kfree(p);   /* now the head of its class's free list */
	slab_node_t *n = (slab_node_t *)((heap_header_t *)p - 1);
	n->next = n;
	kfree(kmalloc(200));
	kfree(keep);
}

/* Brent's cycle search over one class's free list (heap_lock held): a chunk
 * written after its free can link back into the list, and the page-return walk
 * in kfree then never ends with interrupts off, wedging every CPU that waits for
 * this one (12-20 Casper: a cross-CPU watchdog panic with no culprit named).
 * Found, the chunk where the loop closes is reported like any bad link. */
static void slab_list_cycle_check(uint32_t cls)
{
	slab_node_t *slow = free_lists[cls], *fast = slow;
	uint64_t power = 1, lam = 1;
	if (!fast) return;
	for (fast = fast->next; fast; fast = fast->next) {
		if (fast == slow) break;
		if (lam == power) { slow = fast; power <<= 1; lam = 0; }
		lam++;
	}
	if (!fast) return;
	/* slow is on the loop: find the chunk whose link closes it */
	slab_node_t *c = slow;
	while (c->next != slow) c = c->next;
	void *by[3] = {0};
	for (uint32_t k = 1; k <= FREE_RING && k <= free_at; k++) {
		uint32_t j = (free_at - k) % FREE_RING;
		if (free_ring[j].ptr == (void *)((heap_header_t *)slow + 1)) {
			by[0] = free_ring[j].by; by[1] = free_ring[j].by1; by[2] = free_ring[j].by2;
			break;
		}
	}
	kprintf(KERN_ERR "heap: free list of class %u (%u bytes) loops: %p links back to %p, freed by",
	        cls, (unsigned)size_classes[cls], (void *)c, (void *)slow);
	heap_say_sym(" ", by[0]); heap_say_sym(" <- ", by[1]); heap_say_sym(" <- ", by[2]);
	kprintf(KERN_ERR "\n");
	kpanic("heap: a free chunk was written after its free");
}

void heap_trace_init(void)
{
    free_trace_deep = cmdline_has("ranix.test_hooks") || cmdline_has("ranix.kfree_trace");
    kmt_init();
}
uint64_t heap_bad_frees;   /* /proc/vmstat kfree_bad: the suite fails on any */

/* The callers one and two frames above kfree's caller, through the frame
 * pointers, each step checked (a short stack, an IRQ's, ends early): NULL where
 * the chain stops. __builtin_return_address(n > 0) would follow it blindly. */
static void caller_frames(void *fp, void **by1, void **by2)
{
    *by1 = *by2 = NULL;
    /* through arch_frame_step: walked here as 64-bit words, mips32 made a frame
     * pointer of two words and loaded from an odd address (an address-error
     * panic in kfree, from the modem's rescue channel) */
    uintptr_t f = (uintptr_t)fp, ret;                   /* kfree's frame */
    /* step k leaves the return address the k-th frame up holds: the two
     * recorded are those of the 3rd and 4th, as before */
    for (int step = 1; step <= 4 && arch_frame_step(&f, &ret); step++) {
        if (step == 3) *by1 = (void *)ret;
        if (step == 4) *by2 = (void *)ret;
    }
}

/* Whether ptr is a live block of this heap (its header says so). */
int kmem_is_block(const void *ptr)
{
    if (!ptr) return 0;
    const heap_header_t *hdr = (const heap_header_t *)ptr - 1;
    return hdr->magic == HEAP_LARGE || hdr->magic == HEAP_MAGIC;
}

/* The last recorded free of ptr: who called kfree, and their two callers. 0 if
 * the ring no longer holds one. For reports on a pointer used after its free. */
int kmem_last_free(const void *ptr, void *by[3])
{
    uint64_t f = spin_lock_irq(&heap_lock);
    int found = 0;
    for (uint32_t k = 1; k <= FREE_RING && k <= free_at; k++) {
        uint32_t i = (free_at - k) % FREE_RING;
        if (free_ring[i].ptr == ptr) {
            by[0] = free_ring[i].by; by[1] = free_ring[i].by1; by[2] = free_ring[i].by2;
            found = 1;
            break;
        }
    }
    spin_unlock_irq(&heap_lock, f);
    return found;
}

void kfree(void *ptr) {
    if (!ptr) return;
    if (kmt_tab) kmt_del(ptr);

    heap_header_t *hdr = (heap_header_t *)ptr - 1;
    uint64_t f = spin_lock_irq(&heap_lock);
    if (hdr->magic == HEAP_LARGE || hdr->magic == HEAP_MAGIC) {
        free_ring[free_at % FREE_RING].ptr = ptr;
        free_ring[free_at % FREE_RING].by = ARCH_RETURN_ADDRESS(0);
        if (free_trace_deep)
            caller_frames(__builtin_frame_address(0), &free_ring[free_at % FREE_RING].by1,
                          &free_ring[free_at % FREE_RING].by2);
        else
            free_ring[free_at % FREE_RING].by1 = free_ring[free_at % FREE_RING].by2 = NULL;
        free_at++;
    }

    if (hdr->magic == HEAP_LARGE) {
        uint32_t ord = hdr->class_idx;
        hdr->magic = 0;                     /* a second kfree finds no block */
        heap_live_add(-1, -(int64_t)((size_t)PAGE_SIZE << ord));
        if (ord < LARGE_CACHE_ORDERS && large_cached[ord] < LARGE_CACHE_MAX) {
            large_cache[ord][large_cached[ord]++] = hdr;
            spin_unlock_irq(&heap_lock, f);
        } else {
            /* out of heap_lock, as pmm_free below: the buddy stamps each page */
            spin_unlock_irq(&heap_lock, f);
            buddy_free(VIRT_TO_PHYS(hdr), ord);
        }
        return;
    } else if (hdr->magic == HEAP_MAGIC) {
        uint32_t i = hdr->class_idx;
        if (i >= NUM_CLASSES) {
            kpanic("kfree: invalid SLAB class index");
        }
        heap_live_add(-1, -(int64_t)size_classes[i]);

        /* Return chunk to free list */
        slab_node_t *node = (slab_node_t *)hdr;
        if (node == free_lists[i]) {   /* freed twice in a row: its header already held the link */
            spin_unlock_irq(&heap_lock, f);
            kprintf(KERN_ERR "mm: kfree of a free chunk %p by %p, %p\n", ptr, ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1));
            return;
        }
        node->next = free_lists[i];
        free_lists[i] = node;

        /* Update per-page free count */
        slab_page_hdr_t *phdr = page_hdr_of(hdr);
        if (phdr->page_magic == SLAB_PAGE_MAGIC && phdr->class_idx == i) {
            phdr->free_count++;

            if (phdr->free_count == phdr->total_count) {
                /* All usable chunks are free. One such page per class stays,
                 * chunks and all, unless the one kept is itself empty. */
                slab_page_hdr_t *sp = spare_page[i];
                if (!sp || sp == phdr || sp->free_count != sp->total_count) {
                    spare_page[i] = phdr;
                    spin_unlock_irq(&heap_lock, f);
                    return;
                }
                /* Return page to PMM.
                 * Walk free list and remove every chunk belonging to this page. */
                uint64_t page_base = (uint64_t)phdr;
                slab_list_cycle_check(i);
                slab_node_t **prev = &free_lists[i];
                while (*prev) {
                    slab_link_check(*prev, i);
                    uint64_t addr = (uint64_t)*prev;
                    if ((addr & ~(uint64_t)(PAGE_SIZE - 1)) == page_base)
                        *prev = (*prev)->next;
                    else
                        prev = &(*prev)->next;
                }
                spin_unlock_irq(&heap_lock, f);
                pmm_free((void *)VIRT_TO_PHYS(page_base));
                return;
            }
        }
    } else {
        /* Most often a second free of a block that is still free: leaving it alone
         * costs nothing, and the machine goes on. Say who did both. */
        void *first = NULL;
        for (uint32_t k = 1; k <= FREE_RING && k <= free_at; k++)
            if (free_ring[(free_at - k) % FREE_RING].ptr == ptr) { first = free_ring[(free_at - k) % FREE_RING].by; break; }
        heap_bad_frees++;
        spin_unlock_irq(&heap_lock, f);
        kprintf(KERN_ERR "mm: kfree bad ptr=%p magic=0x%x by %p, %p; freed before by %p\n", ptr,
                hdr->magic, ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1), first);
        return;
    }

    spin_unlock_irq(&heap_lock, f);
}
