/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/cmdline.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pages.h>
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

/* Per-page slab metadata, stored in chunk 0 of each slab page: 32 bytes at
 * most, the smallest chunk. A page keeps its own free chunks and is on its
 * class's list while it has any, so a chunk comes and goes, and an empty page
 * is given back, in the same few steps however much is free. */
typedef struct slab_page_hdr {
    uint32_t page_magic;
    uint8_t  class_idx;
    uint16_t free_count;   /* chunks on the free list below */
    slab_node_t *free;
    struct slab_page_hdr *next, *prev;   /* the class's pages with a free chunk */
} slab_page_hdr_t;
_Static_assert(sizeof(slab_page_hdr_t) <= 32, "a slab page's header must fit its smallest chunk");

#define NUM_CLASSES 7
static size_t size_classes[NUM_CLASSES] = { 32, 64, 128, 256, 512, 1024, 2048 };
/* Pages with a free chunk, the one to take from first. A page that comes to be
 * more than half free goes to the end, so that it empties while fuller ones are
 * filled up. */
static slab_page_hdr_t *avail_first[NUM_CLASSES], *avail_last[NUM_CLASSES];
static spinlock_t heap_lock = SPINLOCK_INIT;

static inline unsigned slab_total(uint32_t cls) { return (unsigned)(PAGE_SIZE / size_classes[cls]) - 1; }

/* Freed large blocks of the small orders wait here for the next request of the
 * same order instead of going back to the buddy allocator: a path buffer
 * (PATH_MAX, order 1) is taken and given back on every path walk. */
#define LARGE_CACHE_ORDERS 3
#define LARGE_CACHE_MAX    16
static void *large_cache[LARGE_CACHE_ORDERS][LARGE_CACHE_MAX];
static int large_cached[LARGE_CACHE_ORDERS];

/* One empty slab page per class stays: a class whose last object comes and goes
 * (one inode per walk) would otherwise take and give back a page each time */
static slab_page_hdr_t *empty_page[NUM_CLASSES];

static inline slab_page_hdr_t *page_hdr_of(void *ptr)
{
    return (slab_page_hdr_t *)((uint64_t)ptr & ~(uint64_t)(PAGE_SIZE - 1));
}

void heap_init(void) {
    for (int i = 0; i < NUM_CLASSES; i++)
        avail_first[i] = avail_last[i] = empty_page[i] = NULL;
}

/* heap_lock held for these two */
static void avail_link(slab_page_hdr_t *ph, uint32_t cls, int at_end)
{
    slab_page_hdr_t *before = at_end ? avail_last[cls] : NULL, *after = at_end ? NULL : avail_first[cls];
    ph->prev = before;
    ph->next = after;
    if (before) before->next = ph; else avail_first[cls] = ph;
    if (after) after->prev = ph; else avail_last[cls] = ph;
}

static void avail_unlink(slab_page_hdr_t *ph, uint32_t cls)
{
    if (ph->prev) ph->prev->next = ph->next; else avail_first[cls] = ph->next;
    if (ph->next) ph->next->prev = ph->prev; else avail_last[cls] = ph->prev;
}

/* Blocks given out and not yet freed, by class and by order, and the pages the
 * classes hold (heap_lock). */
static uint64_t slab_live[NUM_CLASSES], large_live[BUDDY_MAX_ORDER], slab_pages;

void heap_stat(struct heap_stat *s)
{
    *s = (struct heap_stat){ 0 };
    uint64_t f = spin_lock_irq(&heap_lock);
    for (int i = 0; i < NUM_CLASSES; i++) {
        s->blocks += slab_live[i];
        s->slab_bytes += slab_live[i] * size_classes[i];
    }
    s->bytes = s->slab_bytes;
    for (int o = 0; o < BUDDY_MAX_ORDER; o++) {
        s->blocks += large_live[o];
        s->bytes += large_live[o] * ((uint64_t)PAGE_SIZE << o);
    }
    s->slab_pages = slab_pages;
    spin_unlock_irq(&heap_lock, f);
}

/* What kmalloc(size) takes from the heap, as heap_stat counts it: its slab
 * class's chunk, or the large block's pages. */
size_t kmalloc_footprint(size_t size)
{
    size_t total = size + sizeof(heap_header_t);
    for (int i = 0; i < NUM_CLASSES; i++)
        if (total <= size_classes[i]) return size_classes[i];
    size_t b = PAGE_SIZE;
    while (b < total) b <<= 1;
    return b;
}

static void slab_link_check(slab_page_hdr_t *ph, slab_node_t *chunk, uint32_t cls);   /* below, by the free ring */

/* A new page for a class, every chunk on its free list, on no list itself yet.
 * Taken with no lock held. */
static slab_page_hdr_t *slab_page_new(uint32_t cls)
{
    cpu_context_t *cc = mm_reclaim_ready ? arch_get_cpu_ctx() : NULL;
    if (cc) cc->no_reclaim++;   /* kmalloc_raw reclaims and tries again */
    void *page_phys = pmm_alloc();
    if (cc) cc->no_reclaim--;
    if (!page_phys) return NULL;
    uint8_t *p = (uint8_t *)PHYS_TO_VIRT(page_phys);
    slab_page_hdr_t *phdr = (slab_page_hdr_t *)p;
    size_t chunk = size_classes[cls];
    slab_node_t *list = NULL;
    for (size_t j = PAGE_SIZE / chunk - 1; j >= 1; j--) {   /* the first chunk ends up first */
        slab_node_t *node = (slab_node_t *)(p + j * chunk);
        node->next = list;
        list = node;
    }
    phdr->page_magic = SLAB_PAGE_MAGIC;
    phdr->class_idx  = (uint8_t)cls;
    phdr->free_count = (uint16_t)slab_total(cls);
    phdr->free       = list;
    return phdr;
}

static void *kmalloc_raw_once(size_t size) {
    /* user-derived sizes reach here: the header add and the order loop below
     * must not wrap */
    if (size == 0 || size > ((size_t)PAGE_SIZE << BUDDY_MAX_ORDER)) return NULL;

    size_t total = size + sizeof(heap_header_t);

    /* Fast path: slab allocator for small objects */
    for (uint32_t i = 0; i < NUM_CLASSES; i++) {
        if (total > size_classes[i]) continue;
        uint64_t f = spin_lock_irq(&heap_lock);
        slab_page_hdr_t *phdr = avail_first[i];
        if (!phdr) {
            spin_unlock_irq(&heap_lock, f);
            phdr = slab_page_new(i);
            if (!phdr) return NULL;
            f = spin_lock_irq(&heap_lock);
            avail_link(phdr, i, 0);
            slab_pages++;
        }
        slab_node_t *node = phdr->free;
        slab_link_check(phdr, node, i);
        phdr->free = node->next;
        if (phdr == empty_page[i]) empty_page[i] = NULL;
        if (--phdr->free_count == 0) avail_unlink(phdr, i);
        slab_live[i]++;
        spin_unlock_irq(&heap_lock, f);
        heap_header_t *hdr = (heap_header_t *)node;
        hdr->magic = HEAP_MAGIC;
        hdr->class_idx = i;
        return (void *)(hdr + 1);
    }

    /* Slow path: buddy allocator for large objects */
    int ord = 0;
    while (((size_t)PAGE_SIZE << ord) < total) ord++;
    if (ord >= BUDDY_MAX_ORDER) return NULL;

    heap_header_t *hdr;
    uint64_t f = spin_lock_irq(&heap_lock);
    large_live[ord]++;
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
        if (!page_phys) {
            f = spin_lock_irq(&heap_lock);
            large_live[ord]--;
            spin_unlock_irq(&heap_lock, f);
            return NULL;
        }
        hdr = (heap_header_t *)PHYS_TO_VIRT(page_phys);
    }
    hdr->magic     = HEAP_LARGE;
    hdr->class_idx = (uint32_t)ord;
    return (void *)(hdr + 1);
}

/* When there was no page, give back clean cache out here and try again. fork's
 * structures come from here. */
static void *kmalloc_raw(size_t size) {
    void *p = kmalloc_raw_once(size);
    if (p || !mm_reclaim_ready) return p;
    /* no reclaim makes room for these, and the order below would wrap on a huge one */
    if (size == 0 || size > ((size_t)PAGE_SIZE << BUDDY_MAX_ORDER)) return NULL;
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
typedef struct { void *by[4]; uint64_t n, bytes; } kmt_site_t;
static kmt_site_t *kmt_site;      /* 192 KB, made by the first report; kmt_lock */
int kmt_report(char *buf, size_t sz)
{
    kmt_buf_t b = { buf, sz };
    if (!kmt_tab) { kb_s(&b, "kmtrack off (boot with ranix.kmtrack)\n"); return (int)(sz - b.rem); }
    uint64_t other = 0, nsite = 0;
    kmt_site_t *fresh = kmt_site ? NULL : pages_zalloc(KMT_SITES * sizeof(kmt_site_t));
    if (!kmt_site && !fresh) { kb_s(&b, "no memory for the summary\n"); return (int)(sz - b.rem); }
    uint64_t f = spin_lock_irq(&kmt_lock);
    if (!kmt_site) { kmt_site = fresh; fresh = NULL; }
    memset(kmt_site, 0, KMT_SITES * sizeof(kmt_site_t));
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
    pages_free(fresh, KMT_SITES * sizeof(kmt_site_t));   /* another report made it first */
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
EXPORT(kmalloc);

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

/* A free chunk's link, checked before it is followed (heap_lock held): it leads
 * to another chunk of the same page, or nowhere from the page's last free one.
 * Anything else means the chunk was written after its free; following it
 * faulted later, far from the culprit (a kfree in task_exit read a kernel stack
 * address), or went round for ever. Stop here and name the code that freed the
 * chunk: the writer holds a pointer to what that code freed. */
static void slab_link_check(slab_page_hdr_t *ph, slab_node_t *chunk, uint32_t cls)
{
	uint64_t v = (uint64_t)chunk->next, off = v - (uint64_t)ph;
	int ok = !v ? ph->free_count == 1
	            : ph->free_count > 1 && off < PAGE_SIZE && off >= size_classes[cls] &&
	              (off & (size_classes[cls] - 1)) == 0 && v != (uint64_t)chunk;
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
	kfree(p);   /* now the first free chunk of its page */
	slab_node_t *n = (slab_node_t *)((heap_header_t *)p - 1);
	n->next = n;
	void **got = NULL, **g;   /* its page need not be the first to be taken from */
	for (int i = 0; i < 4096 && (g = kmalloc(200)); i++) { *g = got; got = g; }
	while ((g = got)) { got = *g; kfree(g); }
	kfree(keep);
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
    slab_page_hdr_t *phdr = page_hdr_of(hdr);
    slab_node_t *node = (slab_node_t *)hdr;
    uint64_t f = spin_lock_irq(&heap_lock);
    uint32_t i = hdr->class_idx;   /* a large block's order, a small one's class */
    int large = hdr->magic == HEAP_LARGE && i < BUDDY_MAX_ORDER;
    if (!large && !(hdr->magic == HEAP_MAGIC && i < NUM_CLASSES && phdr->page_magic == SLAB_PAGE_MAGIC &&
                    phdr->class_idx == i && phdr->free_count < slab_total(i) && node != phdr->free)) {
        /* Most often a second free of a block that is still free: leaving it alone
         * costs nothing, and the machine goes on. Say who did both. */
        void *first = NULL;
        for (uint32_t k = 1; k <= FREE_RING && k <= free_at; k++)
            if (free_ring[(free_at - k) % FREE_RING].ptr == ptr) { first = free_ring[(free_at - k) % FREE_RING].by; break; }
        heap_bad_frees++;
        uint32_t magic = hdr->magic;
        spin_unlock_irq(&heap_lock, f);
        kprintf(KERN_ERR "mm: kfree bad ptr=%p magic=0x%x by %p, %p; freed before by %p\n", ptr,
                magic, ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1), first);
        return;
    }

    free_ring[free_at % FREE_RING].ptr = ptr;
    free_ring[free_at % FREE_RING].by = ARCH_RETURN_ADDRESS(0);
    if (free_trace_deep)
        caller_frames(__builtin_frame_address(0), &free_ring[free_at % FREE_RING].by1,
                      &free_ring[free_at % FREE_RING].by2);
    else
        free_ring[free_at % FREE_RING].by1 = free_ring[free_at % FREE_RING].by2 = NULL;
    free_at++;

    if (large) {
        hdr->magic = 0;                     /* a second kfree finds no block */
        large_live[i]--;
        if (i < LARGE_CACHE_ORDERS && large_cached[i] < LARGE_CACHE_MAX) {
            large_cache[i][large_cached[i]++] = hdr;
            spin_unlock_irq(&heap_lock, f);
        } else {
            /* out of heap_lock, as pmm_free below: the buddy stamps each page */
            spin_unlock_irq(&heap_lock, f);
            buddy_free(VIRT_TO_PHYS(hdr), (int)i);
        }
        return;
    }

    slab_live[i]--;
    node->next = phdr->free;
    phdr->free = node;
    unsigned n = ++phdr->free_count, all = slab_total(i);
    if (n == 1) {
        avail_link(phdr, i, 0);             /* it was full */
    } else if (n == all / 2 + 1 && phdr != avail_last[i]) {
        avail_unlink(phdr, i);
        avail_link(phdr, i, 1);
    }
    if (n == all) {
        if (empty_page[i]) {                /* one stays: this one goes back */
            avail_unlink(phdr, i);
            phdr->page_magic = 0;
            slab_pages--;
            spin_unlock_irq(&heap_lock, f);
            pmm_free((void *)VIRT_TO_PHYS((uint64_t)phdr));
            return;
        }
        empty_page[i] = phdr;
    }
    spin_unlock_irq(&heap_lock, f);
}
EXPORT(kfree);
