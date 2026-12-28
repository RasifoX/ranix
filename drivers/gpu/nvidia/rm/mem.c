/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Memory the core has a handle on, the addresses a card reaches it by, and its
 * mappings in the kernel and in programs. System memory is mapped write-back
 * everywhere, whatever the core asks: the card snoops the caches (gpu.c), and one
 * page with two memory types is an error on x86. Only registers and the card's own
 * memory are uncached or write-combining. */
#include "glue.h"
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmap.h>
#include <asm/mmu.h>

static nvk_mem_t *mem_new(size_t n)
{
	void *pa;
	nvk_mem_t *m = kmalloc(sizeof(*m));
	if (!m) return NULL;
	if (os_alloc_mem(&pa, n * sizeof(uint64_t)) != NV_OK) { kfree(m); return NULL; }
	m->pa = pa;
	m->n = n;
	m->refs = 1;
	return m;
}

void nvk_mem_put(nvk_mem_t *m)
{
	if (!m || __atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL)) return;
	if (m->owned)      /* a page a program or a device still holds stays till they let go */
		for (size_t i = 0; i < m->n; i += 1UL << m->order)
			if (m->pa[i]) pmm_free_block(m->pa[i], m->order);
	os_free_mem(m->pa);
	kfree(m);
}

static int order_of(size_t pages)
{
	int o = 0;
	while ((1UL << o) < pages) o++;
	return o;
}

NV_STATUS nv_alloc_pages(nv_state_t *nv, NvU32 n, NvU64 page_size, NvBool contig, NvU32 cache,
                         NvBool zeroed, NvBool unencrypted, NvS32 node, NvU64 *pte, void **priv)
{
	(void)zeroed; (void)unencrypted; (void)node;     /* always zeroed: the pages may reach a program */
	int order = order_of(contig ? n : page_size > PAGE_SIZE ? page_size / PAGE_SIZE : 1);
	size_t step = 1UL << order;
	*priv = NULL;
	if (!n || order >= BUDDY_MAX_ORDER) return NV_ERR_INVALID_ARGUMENT;
	if (n > buddy_total_pages()) return NV_ERR_NO_MEMORY;
	size_t all = (n + step - 1) & ~(step - 1);
	nvk_mem_t *m = mem_new(all);
	if (!m) return NV_ERR_NO_MEMORY;
	m->cache = cache;
	m->owned = 1;
	m->order = (uint8_t)order;
	for (size_t i = 0; i < all; i += step) {
		uint64_t pa = (uint64_t)buddy_alloc(order);
		if (pa && nv && nv->force_dma32_alloc && pa + step * PAGE_SIZE > 1UL << 32) {
			buddy_free(pa, order);
			pa = 0;
		}
		if (!pa) { nvk_mem_put(m); return NV_ERR_NO_MEMORY; }
		memset((void *)PHYS_TO_VIRT(pa), 0, step * PAGE_SIZE);
		for (size_t j = 0; j < step; j++) m->pa[i + j] = pa + j * PAGE_SIZE;
	}
	for (size_t i = 0; i < (contig ? 1 : n); i++) pte[i] = m->pa[i];
	*priv = m;
	return NV_OK;
}

NV_STATUS nv_free_pages(nv_state_t *nv, NvU32 n, NvBool contig, NvU32 cache, void *priv)
{
	(void)nv; (void)n; (void)contig; (void)cache;
	nvk_mem_put(priv);
	return NV_OK;
}
void nv_inc_alloc_refcount(void *priv) { __atomic_add_fetch(&((nvk_mem_t *)priv)->refs, 1, __ATOMIC_ACQ_REL); }
void nv_dec_alloc_refcount(nv_state_t *nv, void *priv) { (void)nv; nvk_mem_put(priv); }

/* memory that is there already: RAM set aside, or another device's registers */
static NV_STATUS mem_at(const NvU64 *pa, size_t n, int each, NvU32 cache, void **priv)
{
	nvk_mem_t *m = n ? mem_new(n) : NULL;
	if (!m) return n ? NV_ERR_NO_MEMORY : NV_ERR_INVALID_ARGUMENT;
	for (size_t i = 0; i < n; i++) m->pa[i] = each ? pa[i] : pa[0] + i * PAGE_SIZE;
	m->cache = cache;
	m->io = !paddr_to_page(m->pa[0]);
	for (size_t i = 1; i < n; i++)            /* RAM is counted, registers are not: never both */
		if ((!paddr_to_page(m->pa[i])) != m->io) { nvk_mem_put(m); return NV_ERR_INVALID_ARGUMENT; }
	*priv = m;
	return NV_OK;
}
NV_STATUS nv_register_phys_pages(nv_state_t *nv, NvU64 *pa, NvU64 n, NvU32 cache, void **priv)
{
	(void)nv;
	return mem_at(pa, n, 1, cache, priv);
}
void nv_unregister_phys_pages(nv_state_t *nv, void *priv) { (void)nv; nvk_mem_put(priv); }
NV_STATUS nv_register_peer_io_mem(nv_state_t *nv, NvU64 *pa, NvU64 n, void **priv)
{
	(void)nv;
	return mem_at(pa, n, 0, NV_MEMORY_UNCACHED, priv);
}
void nv_unregister_peer_io_mem(nv_state_t *nv, void *priv) { (void)nv; nvk_mem_put(priv); }

NV_STATUS nv_get_num_phys_pages(void *priv, NvU32 *n)
{
	*n = (NvU32)((nvk_mem_t *)priv)->n;
	return NV_OK;
}

/* ---- in the kernel ---- */

static uint32_t cache_flags(NvU32 cache)
{
	return cache == NV_MEMORY_WRITECOMBINED ? VM_WC : cache == NV_MEMORY_CACHED ? 0 : VM_NOCACHE;
}

void *nv_alloc_kernel_mapping(nv_state_t *nv, void *priv, NvU64 page, NvU32 off, NvU64 size, void **cookie)
{
	nvk_mem_t *m = priv;
	size_t n = (off + size + PAGE_SIZE - 1) / PAGE_SIZE;
	(void)nv;
	*cookie = NULL;
	if (page >= m->n || n > m->n - page || !n) return NULL;
	if (!m->io) {
		size_t i = 1;
		while (i < n && m->pa[page + i] == m->pa[page] + i * PAGE_SIZE) i++;
		if (i == n) return (char *)PHYS_TO_VIRT(m->pa[page]) + off;
	}
	if (!may_sleep()) return NULL;
	char *va = vmap_pages(m->pa + page, n, VM_READ | VM_WRITE | (m->io ? cache_flags(m->cache) : 0));
	*cookie = va;
	return va ? va + off : NULL;
}
void nv_free_kernel_mapping(nv_state_t *nv, void *priv, void *va, void *cookie)
{
	(void)nv; (void)priv; (void)va;
	vunmap(cookie);
}

/* ---- for the card ---- */

/* With no IOMMU between them a card's addresses are the machine's. */
NV_STATUS nv_dma_map_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, NvBool contig, NvBool ro, void **priv)
{
	(void)d; (void)n; (void)va; (void)contig; (void)ro; (void)priv;
	return NV_OK;
}
NV_STATUS nv_dma_unmap_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, void **priv)
{
	(void)d; (void)n; (void)va; (void)priv;
	return NV_OK;
}
NV_STATUS nv_dma_map_mmio(nv_dma_device_t *d, NvU64 n, NvU64 *va)
{
	(void)d; (void)n; (void)va;
	return NV_OK;
}
void nv_dma_unmap_mmio(nv_dma_device_t *d, NvU64 n, NvU64 va) { (void)d; (void)n; (void)va; }
void nv_dma_cache_invalidate(nv_dma_device_t *d, void *priv) { (void)d; (void)priv; }
NvBool nv_requires_dma_remap(nv_state_t *nv) { (void)nv; return NV_FALSE; }
void nv_set_dma_address_size(nv_state_t *nv, NvU32 bits) { nv->dma_mask = (1UL << bits) - 1; }

/* ---- in programs ---- */

/* The core allows one mapping at a time on an open file (an ioctl fills in what),
 * and mmap makes it. Each is a file of its own that holds what it maps. */
typedef struct {
	vfs_file_t *dev;        /* the open file, for ranges of the card's: system memory needs none, and
	                         * the file may be what keeps the program's own pages, and so this mapping */
	nvk_mem_t  *mem;        /* system memory, from page first */
	NvU64       first;
	MemoryRange *r;         /* or ranges of the card's */
	NvU64       nr;
	uint64_t    size;
	int         ro;
	int         gone;       /* the card's memory was freed: no page any more */
	vfs_file_t *own;        /* the file of its own */
	struct nvk_live_file live;
} map_t;

/* The card's memory is reached through windows that the core hands out, and gives to
 * the next buffer when one is freed. A program can free a buffer it still has mapped,
 * so what is mapped, and what an open file names for the next mmap, is on a list:
 * before a window goes, the pages leave every program, and the next touch is SIGBUS.
 * A window that two buffers share goes with the last. */
static struct nvk_live_file *live_files, *live_maps;
static spinlock_t live_lock;
#define LIVE_OF(p, type) ((type *)((char *)(p) - offsetof(type, live)))

static void live_link(struct nvk_live_file **list, struct nvk_live_file *l)
{
	l->next = *list;
	l->prev = list;
	if (l->next) l->next->prev = &l->next;
	*list = l;
}
static void live_unlink(struct nvk_live_file *l)
{
	if (!l->prev) return;
	*l->prev = l->next;
	if (l->next) l->next->prev = l->prev;
	l->prev = NULL;
}
void nvk_live_add(void *nvk_file)
{
	nvk_file_t *f = nvk_file;
	uint64_t fl = spin_lock_irq(&live_lock);
	live_link(&live_files, &f->live);
	spin_unlock_irq(&live_lock, fl);
}
void nvk_live_del(void *nvk_file)
{
	nvk_file_t *f = nvk_file;
	uint64_t fl = spin_lock_irq(&live_lock);
	live_unlink(&f->live);
	spin_unlock_irq(&live_lock, fl);
}
static int touches(const MemoryRange *r, NvU64 n, NvU64 start, NvU64 size)
{
	for (NvU64 i = 0; i < n; i++)
		if (r[i].start < start + size && start < r[i].start + r[i].size) return 1;
	return 0;
}
static map_t *live_next(NvU64 start, NvU64 size)
{
	for (struct nvk_live_file *l = live_maps; l; l = l->next) {
		map_t *m = LIVE_OF(l, map_t);
		if (!m->gone && touches(m->r, m->nr, start, size)) return m;
	}
	return NULL;
}
/* the core, with its locks held, before the window is anybody else's */
void nv_window_gone(NvU64 start, NvU64 size)
{
	map_t *m;
	uint64_t fl = spin_lock_irq(&live_lock);
	for (struct nvk_live_file *l = live_files; l; l = l->next) {
		nvk_file_t *f = LIVE_OF(l, nvk_file_t);
		const MemoryArea *a = &f->maps->context.memArea;
		if (touches(a->pRanges, a->numRanges, start, size)) f->gone = 1;
	}
	while ((m = live_next(start, size))) {
		vfs_file_t *own = m->own;
		volatile uint32_t *refs = (volatile uint32_t *)&own->refcount;
		uint32_t n = __atomic_load_n(refs, __ATOMIC_RELAXED);
		__atomic_store_n(&m->gone, 1, __ATOMIC_SEQ_CST);        /* first: a fault under way sees it, or is seen */
		/* the last fput leaves 0, or FILE_GONE for a file a descriptor has shown (remap_file_pages) */
		while ((int32_t)n > 0 && !__atomic_compare_exchange_n(refs, &n, n + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) ;
		if ((int32_t)n <= 0) continue;                          /* mapped nowhere, on its way out */
		spin_unlock_irq(&live_lock, fl);
		vm_unmap_file_beyond(own->inode, 0);
		/* this thread is in the core: what ends here closes later (map_close too) */
		nvk_fput(own);
		fl = spin_lock_irq(&live_lock);
	}
	spin_unlock_irq(&live_lock, fl);
}
/* The core has set up a card's windows; whole: one over all its memory, never taken back.
 * One such card is enough to keep them all closed, for good. */
static uint64_t apart[NVK_MAX_GPUS];
static int one_whole;
int nvk_windows_apart(uint64_t fb)
{
	for (int i = 0; i < NVK_MAX_GPUS && !one_whole; i++) if (fb && apart[i] == fb) return 1;
	return 0;
}
void nv_window_kind(NvU64 fb, NvBool whole)
{
	if (whole) one_whole = 1;
	else for (int i = 0; i < NVK_MAX_GPUS && apart[i] != fb; i++) if (!apart[i]) { apart[i] = fb; break; }
	if (whole) kprintf(KERN_ERR "nvidia: one window over the card's whole memory: a mapping outlives the memory it shows\n");
}

static uint64_t map_page(vfs_file_t *f, off_t off, int sw)
{
	const map_t *m = f->inode->priv;
	uint64_t at = (uint64_t)off;
	(void)sw;
	if (off < 0 || at >= m->size || __atomic_load_n(&m->gone, __ATOMIC_SEQ_CST)) return 0;
	if (m->mem) {
		uint64_t pa = m->mem->pa[m->first + at / PAGE_SIZE];
		if (!m->mem->io) pmm_hold((void *)pa);     /* the mapping's */
		return pa;
	}
	for (NvU64 i = 0; i < m->nr; at -= m->r[i++].size)
		if (at < m->r[i].size) return m->r[i].start + at;
	return 0;
}

static int map_check(vfs_file_t *f, uint64_t off, uint64_t len, int rd, int wr)
{
	const map_t *m = f->inode->priv;
	(void)rd; (void)wr;
	if (off) return -EINVAL;
	if (m->mem ? len > m->size : len != m->size) return -ENXIO;
	return m->ro ? VFS_MAP_NOWRITE : 0;
}

static int map_close(vfs_file_t *f)
{
	map_t *m = f->inode->priv;
	uint64_t fl = spin_lock_irq(&live_lock);
	live_unlink(&m->live);
	spin_unlock_irq(&live_lock, fl);
	f->inode->priv = NULL;
	nvk_mem_put(m->mem);
	kfree(m->r);
	if (m->dev) nvk_fput(m->dev);    /* a space that a walk was the last to hold ends inside the core */
	kfree(m);
	return 0;
}

#define MAP_FOPS .mmap_page = map_page, .mmap_check = map_check, .close = map_close
static vfs_fops_t ram_fops = { MAP_FOPS };
static vfs_fops_t uc_fops  = { MAP_FOPS, .mmap_keep_pages = 1, .mmap_uncached = 1 };
static vfs_fops_t wc_fops  = { MAP_FOPS, .mmap_keep_pages = 1, .mmap_wc = 1 };

vfs_file_t *nvk_mmap_file(vfs_file_t *f, uint64_t off, int *err)
{
	nvk_file_t *nf = f->priv;
	map_t *m = kmalloc(sizeof(*m));
	vfs_inode_t *in = kmalloc(sizeof(*in));
	vfs_file_t *own = kmalloc(sizeof(*own));
	const char *name = f->lpath ? f->lpath : f->path;
	char *path = kmalloc(strlen(name) + 1);
	vfs_fops_t *ops = &ram_fops;
	*err = -ENOMEM;
	if (!m || !in || !own || !path) goto no;
	*err = -EINVAL;
	if (off) goto no;

	nvk_lock_take(&nf->va_lock, 1);
	const nv_alloc_mapping_context_t *c = nf->maps ? &nf->maps->context : NULL;
	if (c && nf->gpu == &nvk_ctl) {
		nvk_mem_t *mem = nf->held;       /* c->alloc may be gone */
		/* a program registered pages of its own: they go when it takes them back */
		if (mem && c->page_index < mem->n) {
			nv_inc_alloc_refcount(mem);
			m->mem = mem;
			m->first = c->page_index;
			m->size = (mem->n - c->page_index) * PAGE_SIZE;
			if (mem->io) ops = mem->cache == NV_MEMORY_WRITECOMBINED ? &wc_fops : &uc_fops;
			*err = 0;
		}
	} else if (c && nf->gpu != &nvk_ctl && c->memArea.numRanges && c->memArea.numRanges < 65536) {
		size_t bytes = c->memArea.numRanges * sizeof(MemoryRange);
		m->r = kmalloc(bytes);
		if (m->r) {
			memcpy(m->r, c->memArea.pRanges, bytes);
			m->nr = c->memArea.numRanges;
			m->size = memareaSize(c->memArea);
			ops = c->caching == NV_MEMORY_UNCACHED ? &uc_fops : &wc_fops;
			*err = 0;
			for (NvU64 i = 0; i < m->nr; i++)
				if ((m->r[i].start | m->r[i].size) & (PAGE_SIZE - 1)) *err = -EINVAL;
		} else {
			*err = -ENOMEM;
		}
	}
	if (c) m->ro = !(c->prot & NV_PROTECT_WRITEABLE);
	nvk_lock_give(&nf->va_lock, 1);
	if (*err) goto no;

	*in = (vfs_inode_t){ .ino = f->inode->ino, .mode = S_IFCHR | 0600, .rdev = f->inode->rdev,
	                     .nlink = 1, .refcount = 1, .fops = ops, .priv = m };
	own->inode = in;
	own->refcount = 1;
	own->flags = O_RDWR;
	own->sdev = f->sdev;
	strcpy(path, name);
	own->lpath = path;                      /* the name in /proc/PID/maps */
	m->own = own;
	if (!m->mem) {
		uint64_t fl = spin_lock_irq(&live_lock);
		if (nf->gone) *err = -EINVAL;   /* freed since the ioctl */
		else live_link(&live_maps, &m->live);
		spin_unlock_irq(&live_lock, fl);
		if (*err) goto no;
	}
	if (!m->mem) {
		__atomic_add_fetch((volatile uint32_t *)&f->refcount, 1, __ATOMIC_ACQ_REL);
		m->dev = f;
	}
	return own;
no:
	if (m) { nvk_mem_put(m->mem); kfree(m->r); }
	kfree(m); kfree(in); kfree(own); kfree(path);
	return NULL;
}

/* on Linux a list of struct page; render.c reads this one */
NV_STATUS nv_get_phys_pages(void *priv, void *pages, NvU32 *n)
{
	const nvk_mem_t *m = priv;
	if (!n || !pages || m->io || m->user) return NV_ERR_INVALID_ARGUMENT;
	if (*n > m->n) *n = (NvU32)m->n;
	memcpy(pages, m->pa, *n * sizeof(*m->pa));
	return NV_OK;
}

/* the address the core tells a program for a buffer: names it, is not used */
NV_STATUS nv_alloc_user_mapping(nv_state_t *nv, void *priv, NvU64 page, NvU32 off, NvU64 size,
                                NvU32 prot, NvU64 *addr, void **cookie)
{
	nvk_mem_t *m = priv;
	(void)nv; (void)size; (void)prot; (void)cookie;
	if (page >= m->n) return NV_ERR_INVALID_ARGUMENT;
	*addr = m->pa[page] + off;
	return NV_OK;
}
void nv_free_user_mapping(nv_state_t *nv, void *priv, NvU64 addr, void *cookie)
{
	(void)nv; (void)priv; (void)addr; (void)cookie;
}
