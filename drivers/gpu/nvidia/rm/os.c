/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The core's os-interface.h on Ranix: memory, time, locks, work, configuration
 * space, and who is asking. */
#include "glue.h"
#include <kernel/capabilities.h>
#include <kernel/csprng.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmap.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/smp.h>
#include <kernel/time.h>
#include <asm/io.h>
#include <asm/mmu.h>

NvU64  os_page_size     = PAGE_SIZE;
NvU64  os_max_page_size = PAGE_SIZE << (BUDDY_MAX_ORDER - 1);
NvU64  os_page_mask     = ~(NvU64)(PAGE_SIZE - 1);
NvU8   os_page_shift    = PAGE_SHIFT;
NvBool os_cc_enabled, os_cc_sev_snp_enabled, os_cc_sme_enabled, os_cc_snp_vtom_enabled;
NvBool os_cc_tdx_enabled, os_tdisp_enabled, os_dma_buf_enabled, os_imex_channel_is_supported;

/* ---- memory ---- */

/* above this in pages from anywhere: memory in one large piece is scarce */
#define ONE_PIECE_MAX (128 * 1024)

NV_STATUS os_alloc_mem(void **p, NvU64 size)
{
	if (!p) return NV_ERR_INVALID_ARGUMENT;
	*p = NULL;
	if (!size) return NV_ERR_INVALID_ARGUMENT;
	if (size > ONE_PIECE_MAX && may_sleep()) *p = vmap_alloc(size);
	else *p = kmalloc(size);
	return *p ? NV_OK : NV_ERR_NO_MEMORY;
}

void os_free_mem(void *p)
{
	if (vmap_is(p)) vmap_free(p);
	else kfree(p);
}

void *os_mem_copy(void *d, const void *s, NvU32 n) { return memcpy(d, s, n); }
void *os_mem_set(void *d, NvU8 c, NvU32 n) { return memset(d, c, n); }
NvS32 os_mem_cmp(const NvU8 *a, const NvU8 *b, NvU32 n) { return memcmp(a, b, n); }

/* the core checked nothing about the address */
NV_STATUS os_memcpy_from_user(void *d, const void *s, NvU32 n)
{
	return copy_from_user(d, s, n) ? NV_ERR_INVALID_ADDRESS : NV_OK;
}
NV_STATUS os_memcpy_to_user(void *d, const void *s, NvU32 n)
{
	return copy_to_user(d, s, n) ? NV_ERR_INVALID_ADDRESS : NV_OK;
}

NvU64 os_get_max_user_va(void) { return ARCH_USER_VA_END; }

void *os_map_kernel_space(NvU64 pa, NvU64 size, NvU32 mode)
{
	uint32_t f = VM_READ | VM_WRITE;
	if (!may_sleep()) return NULL;
	if (mode == NV_MEMORY_WRITECOMBINED) f |= VM_WC;
	else if (mode != NV_MEMORY_CACHED) f |= VM_NOCACHE;
	return vmap_phys(pa, size, f);
}
void os_unmap_kernel_space(void *va, NvU64 size) { (void)size; vunmap(va); }

void os_flush_cpu_write_combine_buffer(void) { __asm__ volatile("sfence" ::: "memory"); }
/* System memory is mapped write-back everywhere and the card is told to snoop
 * (gpu.c, no_snoop_off): there is nothing to flush. */
NV_STATUS os_flush_cpu_cache_all(void) { return NV_OK; }
NV_STATUS os_flush_user_cache(void) { return NV_OK; }

typedef struct {
	vm_space_t *vs;
	size_t      n;
	uint64_t    pa[];
} pinned_t;

static void unpin(pinned_t *p)
{
	for (size_t i = 0; i < p->n; i++) vm_unpin_user_page(p->vs, p->pa[i]);
	vm_destroy(p->vs);
	os_free_mem(p);
}

NV_STATUS os_lock_user_pages(void *va, NvU64 n, void **out, NvU32 flags)
{
	process_t *me = task_current();
	void *mem;
	if (!may_sleep() || !me->vm) return NV_ERR_NOT_SUPPORTED;
	if (!n || n > buddy_total_pages()) return NV_ERR_INVALID_ARGUMENT;
	NV_STATUS st = os_alloc_mem(&mem, sizeof(pinned_t) + n * sizeof(uint64_t));
	if (st != NV_OK) return st;
	pinned_t *p = mem;
	p->vs = vm_get(me->vm);
	for (p->n = 0; p->n < n; p->n++) {
		p->pa[p->n] = vm_pin_user_page((uint64_t)va + p->n * PAGE_SIZE, flags & 1);
		if (!p->pa[p->n]) { unpin(p); return NV_ERR_INVALID_ADDRESS; }
	}
	*out = p;
	return NV_OK;
}

NV_STATUS os_unlock_user_pages(NvU64 n, void *h, NvU32 flags)
{
	(void)n; (void)flags;
	unpin(h);
	return NV_OK;
}

NV_STATUS nv_register_user_pages(nv_state_t *nv, NvU64 n, NvU64 *pa, void *import, void **priv, NvBool plain)
{
	(void)nv; (void)import; (void)plain;
	pinned_t *p = *priv;
	nvk_mem_t *m = kmalloc(sizeof(*m));
	if (!m) return NV_ERR_NO_MEMORY;
	if (n > p->n) { kfree(m); return NV_ERR_INVALID_ARGUMENT; }
	m->refs = 1;
	m->n = n;
	m->user = p;
	m->pa = p->pa;
	memcpy(pa, p->pa, n * sizeof(*pa));
	*priv = m;
	return NV_OK;
}

void nv_unregister_user_pages(nv_state_t *nv, NvU64 n, void **import, void **priv)
{
	nvk_mem_t *m = *priv;
	(void)nv; (void)n;
	if (import) *import = NULL;
	*priv = m->user;
	kfree(m);
}

/* a program's mapping of a device: only this driver's own could be meant */
NV_STATUS os_lookup_user_io_memory(void *va, NvU64 n, NvU64 **pte)
{
	(void)va; (void)n; (void)pte;
	return NV_ERR_INVALID_ADDRESS;
}

/* pages the core tracks for GPU memory that is system memory too: none here */
NV_STATUS os_get_page(NvU64 pa) { (void)pa; return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_put_page(NvU64 pa) { (void)pa; return NV_ERR_NOT_SUPPORTED; }
NvU32 os_get_page_refcount(NvU64 pa) { (void)pa; return 0; }
NvU32 os_count_tail_pages(NvU64 pa) { (void)pa; return 0; }

/* ---- strings and the log ---- */

char *os_string_copy(char *d, const char *s) { return strcpy(d, s); }
NvU32 os_string_length(const char *s) { return (NvU32)strlen(s); }
NvS32 os_string_compare(const char *a, const char *b) { return strcmp(a, b); }

NvU32 os_strtoul(const char *s, char **end, NvU32 base)
{
	NvU32 v = 0;
	while (*s == ' ' || *s == '\t') s++;
	if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x') { s += 2; base = 16; }
	else if (base == 0) base = s[0] == '0' ? 8 : 10;
	for (;; s++) {
		NvU32 d = *s >= '0' && *s <= '9' ? (NvU32)(*s - '0')
		        : (*s | 32) >= 'a' && (*s | 32) <= 'z' ? (NvU32)((*s | 32) - 'a' + 10) : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	if (end) *end = (char *)s;
	return v;
}

/* The formats are the core's own literals, checked where it was compiled. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
NvS32 os_vsnprintf(char *b, NvU32 n, const char *fmt, va_list ap) { return kvsnprintf(b, n, fmt, ap); }
NvS32 os_snprintf(char *b, NvU32 n, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int r = kvsnprintf(b, n, fmt, ap);
	va_end(ap);
	return r;
}

/* The core builds a line from several calls; the log takes whole ones. */
static spinlock_t line_lock = SPINLOCK_INIT;
static char line[512];
static unsigned line_len;
NvU32 nvk_debug_level = NV_DBG_ERRORS;

static void line_out(void)
{
	line[line_len] = 0;
	if (line_len) kprintf(KERN_INFO "%s\n", line);
	line_len = 0;
}

int nv_vprintf(NvU32 level, const char *fmt, va_list ap)
{
	if (level < nvk_debug_level) return 0;
	uint64_t f = spin_lock_irq(&line_lock);
	int r = kvsnprintf(line + line_len, sizeof(line) - line_len, fmt, ap);
	unsigned end = line_len + (r > 0 ? (unsigned)r : 0);
	if (end >= sizeof(line)) end = sizeof(line) - 1;
	unsigned from = 0;
	for (unsigned i = line_len; i < end; i++) {
		if (line[i] != '\n') continue;
		line[i] = 0;
		if (i > from) kprintf(KERN_INFO "%s\n", line + from);
		from = i + 1;
	}
	line_len = end - from;
	for (unsigned i = 0; from && i < line_len; i++) line[i] = line[from + i];
	if (line_len > sizeof(line) - 128) line_out();
	spin_unlock_irq(&line_lock, f);
	return r;
}
int nv_printf(NvU32 level, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int r = nv_vprintf(level, fmt, ap);
	va_end(ap);
	return r;
}
int nv_dev_vprintf(nv_state_t *nv, NV_LOG_LEVEL level, const char *fmt, va_list ap)
{
	(void)nv; (void)level;
	return nv_vprintf(NV_DBG_ERRORS, fmt, ap);
}
NV_STATUS nv_log_error(nv_state_t *nv, NvU32 code, const char *fmt, va_list ap)
{
	nv_printf(NV_DBG_ERRORS, "NVRM: Xid (PCI:%04x:%02x:%02x): %u, ", nv->pci_info.domain,
	          nv->pci_info.bus, nv->pci_info.slot, code);
	nv_vprintf(NV_DBG_ERRORS, fmt, ap);
	nv_printf(NV_DBG_ERRORS, "\n");
	return NV_OK;
}
#pragma GCC diagnostic pop

void out_string(const char *s) { nv_printf(NV_DBG_ERRORS, "%s", s); }
void os_dbg_init(void) {}
void os_dbg_set_level(NvU32 level) { (void)level; }
void os_dbg_breakpoint(void)
{
	kprintf(KERN_ERR "NVRM: breakpoint from %p\n", __builtin_return_address(0));
}
void os_dump_stack(void)
{
	kprintf(KERN_ERR "NVRM: stack asked for by %p\n", __builtin_return_address(0));
}
void os_bug_check(NvU32 code, const char *s) { kprintf(KERN_ERR "NVRM: 0x%x\n", code); kpanic(s); }

/* ---- time ---- */

NV_STATUS os_get_system_time(NvU32 *sec, NvU32 *usec)
{
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	*sec = (NvU32)s;
	*usec = (NvU32)(ns / 1000);
	return NV_OK;
}
NvU64 os_get_monotonic_time_ns(void) { return mono_ns(); }
NvU64 os_get_monotonic_time_ns_hr(void) { return mono_ns(); }
NvU64 os_get_monotonic_tick_resolution_ns(void) { return 1; }

NV_STATUS os_delay_us(NvU32 us)
{
	uint64_t end = mono_ns() + (uint64_t)us * 1000;
	while (mono_ns() < end) cpu_relax();
	return NV_OK;
}
NV_STATUS os_delay(NvU32 ms) { ksleep_ms(ms); return NV_OK; }
NvU64 os_get_cpu_frequency(void)
{
	uint64_t t0 = mono_ns(), c0 = nv_rdtsc();
	while (mono_ns() - t0 < 1000000) cpu_relax();
	uint64_t c = nv_rdtsc() - c0;
	return c * 1000000000ULL / (mono_ns() - t0);
}
NV_STATUS os_schedule(void)
{
	if (!may_sleep()) return NV_ERR_ILLEGAL_ACTION;
	ksleep_ms(1);
	return NV_OK;
}

/* a one-shot timer of the core's */
struct nv_nano_timer {
	ktimer_t t;
	nv_state_t *nv;
	void *event;
};
static long nano_deep(long a, long b, long c)
{
	nv_nano_timer_t *n = (nv_nano_timer_t *)a;
	(void)b; (void)c;
	rm_run_nano_timer_callback(&nvk_sp, n->nv, n->event);
	return 0;
}
static void nano_fire(ktimer_t *t) { nvk_deep(nano_deep, (long)t, 0, 0); }
void nv_create_nano_timer(nv_state_t *nv, void *event, nv_nano_timer_t **out)
{
	nv_nano_timer_t *n = kmalloc(sizeof(*n));
	*out = n;
	if (!n) return;
	n->nv = nv;
	n->event = event;
	ktimer_setup(&n->t, nano_fire);
}
void nv_start_nano_timer(nv_state_t *nv, nv_nano_timer_t *n, NvU64 ns)
{
	(void)nv;
	ktimer_start(&n->t, mono_ns() + ns);
}
void nv_cancel_nano_timer(nv_state_t *nv, nv_nano_timer_t *n) { (void)nv; ktimer_stop_sync(&n->t); }
void nv_destroy_nano_timer(nv_state_t *nv, nv_nano_timer_t *n)
{
	if (!n) return;
	nv_cancel_nano_timer(nv, n);
	kfree(n);
}

/* ---- locks ---- */

void nvk_lock_init(nvk_lock_t *l, int count)
{
	memset(l, 0, sizeof(*l));
	wait_queue_init(&l->wait);
	l->count = count;
}
int nvk_lock_try(nvk_lock_t *l, int units)
{
	uint64_t f = spin_lock_irq(&l->lock);
	int got = l->count >= units && !(units == 1 && l->writers);
	if (got) l->count -= units;
	spin_unlock_irq(&l->lock, f);
	return got;
}
void nvk_lock_take(nvk_lock_t *l, int units)
{
	int waits = 0;
	for (;;) {
		uint64_t f = spin_lock_irq(&l->lock);
		if (l->count >= units && !(units == 1 && l->writers)) {
			l->count -= units;
			l->writers -= waits;
			spin_unlock_irq(&l->lock, f);
			return;
		}
		if (units > 1 && !waits) { waits = 1; l->writers++; }
		sleep_on_locked(&l->wait, &l->lock, f);
	}
}
void nvk_lock_give(nvk_lock_t *l, int units)
{
	uint64_t f = spin_lock_irq(&l->lock);
	l->count += units;
	spin_unlock_irq(&l->lock, f);
	wq_wake(&l->wait);
}

NV_STATUS os_alloc_spinlock(void **l)
{
	spinlock_t *s = kmalloc(sizeof(*s));
	*l = s;
	if (!s) return NV_ERR_NO_MEMORY;
	*s = (spinlock_t)SPINLOCK_INIT;
	return NV_OK;
}
void os_free_spinlock(void *l) { kfree(l); }
NvU64 os_acquire_spinlock(void *l) { return spin_lock_irq(l); }
void os_release_spinlock(void *l, NvU64 f) { spin_unlock_irq(l, f); }

static nvk_lock_t *lock_new(int count)
{
	nvk_lock_t *l = kmalloc(sizeof(*l));
	if (l) nvk_lock_init(l, count);
	return l;
}
static NV_STATUS take(nvk_lock_t *l, int units)
{
	if (!may_sleep()) return NV_ERR_INVALID_REQUEST;
	nvk_lock_take(l, units);
	return NV_OK;
}
static NV_STATUS try(nvk_lock_t *l, int units)
{
	return nvk_lock_try(l, units) ? NV_OK : NV_ERR_TIMEOUT_RETRY;
}

NV_STATUS os_alloc_mutex(void **m) { return (*m = lock_new(1)) ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_mutex(void *m) { kfree(m); }
NV_STATUS os_acquire_mutex(void *m) { return take(m, 1); }
NV_STATUS os_cond_acquire_mutex(void *m) { return try(m, 1); }
void os_release_mutex(void *m) { nvk_lock_give(m, 1); }

void *os_alloc_semaphore(NvU32 n) { return lock_new((int)n); }
void os_free_semaphore(void *s) { kfree(s); }
NV_STATUS os_acquire_semaphore(void *s) { return take(s, 1); }
NV_STATUS os_cond_acquire_semaphore(void *s) { return try(s, 1); }
NV_STATUS os_release_semaphore(void *s) { nvk_lock_give(s, 1); return NV_OK; }
NvBool os_semaphore_may_sleep(void) { return may_sleep() ? NV_TRUE : NV_FALSE; }

void *os_alloc_rwlock(void) { return lock_new(NVK_RW_UNITS); }
void os_free_rwlock(void *l) { kfree(l); }
NV_STATUS os_acquire_rwlock_read(void *l) { return take(l, 1); }
NV_STATUS os_acquire_rwlock_write(void *l) { return take(l, NVK_RW_UNITS); }
NV_STATUS os_cond_acquire_rwlock_read(void *l) { return try(l, 1); }
NV_STATUS os_cond_acquire_rwlock_write(void *l) { return try(l, NVK_RW_UNITS); }
void os_release_rwlock_read(void *l) { nvk_lock_give(l, 1); }
void os_release_rwlock_write(void *l) { nvk_lock_give(l, NVK_RW_UNITS); }

/* one wait, ended by one wake-up whether it came before or after */
struct os_wait_queue { nvk_lock_t l; };
NV_STATUS os_alloc_wait_queue(os_wait_queue **w)
{
	*w = kmalloc(sizeof(**w));
	if (!*w) return NV_ERR_NO_MEMORY;
	nvk_lock_init(&(*w)->l, 0);
	return NV_OK;
}
void os_free_wait_queue(os_wait_queue *w) { kfree(w); }
void os_wait_uninterruptible(os_wait_queue *w) { nvk_lock_take(&w->l, 1); }
void os_wait_interruptible(os_wait_queue *w)
{
	while (!nvk_lock_try(&w->l, 1)) {
		if (kloop_should_stop()) return;
		uint64_t f = spin_lock_irq(&w->l.lock);
		if (w->l.count) { spin_unlock_irq(&w->l.lock, f); continue; }
		sleep_on_locked(&w->l.wait, &w->l.lock, f);
	}
}
void os_wake_up(os_wait_queue *w) { nvk_lock_give(&w->l, 1); }

/* ---- work ---- */

struct os_work_queue nvk_queue;

typedef struct { work_t w; void *data; } item_t;
static long item_deep(long data, long b, long c)
{
	(void)b; (void)c;
	rm_execute_work_item(&nvk_sp, (void *)data);
	return 0;
}
static void item_run(work_t *w)
{
	item_t *it = (item_t *)w;
	void *data = it->data;
	kfree(it);
	nvk_deep(item_deep, (long)data, 0, 0);
}
NV_STATUS os_queue_work_item(struct os_work_queue *q, void *data)
{
	item_t *it = kmalloc(sizeof(*it));
	if (!it) return NV_ERR_NO_MEMORY;
	work_init(&it->w, item_run);
	it->data = data;
	work_queue(q ? &q->q : &nvk_queue.q, &it->w);
	return NV_OK;
}

typedef struct { work_t w; nvk_lock_t done; } mark_t;
static void mark_run(work_t *w) { nvk_lock_give(&((mark_t *)w)->done, 1); }
/* one thread serves a queue, first come first served: what was queued before the
 * mark is done when the mark is */
NV_STATUS os_flush_work_queue(struct os_work_queue *q, NvBool unload)
{
	if (!may_sleep()) return NV_ERR_ILLEGAL_ACTION;
	if (!q) q = &nvk_queue;
	mark_t *m = kmalloc(sizeof(*m));
	if (!m) return NV_ERR_NO_MEMORY;
	q->flushing = unload;
	work_init(&m->w, mark_run);
	nvk_lock_init(&m->done, 0);
	work_queue(&q->q, &m->w);
	nvk_lock_take(&m->done, 1);
	work_cancel_sync(&m->w);
	kfree(m);
	q->flushing = 0;
	return NV_OK;
}
NvBool os_is_queue_flush_ongoing(struct os_work_queue *q) { return (q ? q : &nvk_queue)->flushing; }

/* ---- configuration space ---- */

#define CFG(h) uint8_t b = (uint8_t)((uintptr_t)(h) >> 8), d = ((uintptr_t)(h) >> 3) & 31, fn = (uintptr_t)(h) & 7
#define CFG_HANDLE(b, d, f) ((void *)(uintptr_t)(0x10000u | (uint32_t)(b) << 8 | (uint32_t)(d) << 3 | (f)))

void *os_pci_init_handle(NvU32 domain, NvU8 bus, NvU8 slot, NvU8 fn, NvU16 *vendor, NvU16 *device)
{
	if (domain || pci_func_index(bus, slot, fn) < 0) return NULL;
	uint32_t id = pci_read32(bus, slot, fn, PCI_VENDOR_ID);
	if (vendor) *vendor = (NvU16)id;
	if (device) *device = (NvU16)(id >> 16);
	return CFG_HANDLE(bus, slot, fn);
}
/* the port pair reaches 256 bytes of it; the rest needs the memory window */
NV_STATUS os_pci_read_dword(void *h, NvU32 off, NvU32 *v)
{
	CFG(h);
	*v = ~0u;
	if (off > 252) return NV_ERR_NOT_SUPPORTED;
	*v = pci_read32(b, d, fn, (uint8_t)off);
	return NV_OK;
}
NV_STATUS os_pci_read_word(void *h, NvU32 off, NvU16 *v)
{
	CFG(h);
	*v = 0xFFFF;
	if (off > 254) return NV_ERR_NOT_SUPPORTED;
	*v = pci_read16(b, d, fn, (uint8_t)off);
	return NV_OK;
}
NV_STATUS os_pci_read_byte(void *h, NvU32 off, NvU8 *v)
{
	NvU16 w;
	NV_STATUS st = os_pci_read_word(h, off & ~1u, &w);
	*v = (NvU8)(w >> (off & 1) * 8);
	return st;
}
NV_STATUS os_pci_write_dword(void *h, NvU32 off, NvU32 v)
{
	CFG(h);
	if (off > 252) return NV_ERR_NOT_SUPPORTED;
	pci_write32(b, d, fn, (uint8_t)off, v);
	return NV_OK;
}
NV_STATUS os_pci_write_word(void *h, NvU32 off, NvU16 v)
{
	CFG(h);
	if (off > 254) return NV_ERR_NOT_SUPPORTED;
	pci_write16(b, d, fn, (uint8_t)off, v);
	return NV_OK;
}
NV_STATUS os_pci_write_byte(void *h, NvU32 off, NvU8 v)
{
	CFG(h);
	if (off > 255) return NV_ERR_NOT_SUPPORTED;
	pci_write8(b, d, fn, (uint8_t)off, v);
	return NV_OK;
}

NvU8  os_io_read_byte(NvU32 p)  { return inb((uint16_t)p); }
NvU16 os_io_read_word(NvU32 p)  { return inw((uint16_t)p); }
NvU32 os_io_read_dword(NvU32 p) { return inl((uint16_t)p); }
void os_io_write_byte(NvU32 p, NvU8 v)   { outb((uint16_t)p, v); }
void os_io_write_word(NvU32 p, NvU16 v)  { outw((uint16_t)p, v); }
void os_io_write_dword(NvU32 p, NvU32 v) { outl((uint16_t)p, v); }

/* ---- who, where ---- */

NvU32 os_get_cpu_count(void) { return (NvU32)smp_ncpus; }
NvU32 os_get_cpu_number(void) { return (NvU32)arch_get_cpu_ctx()->cpu_id; }
NvBool os_is_isr(void) { return in_irq_ctx() ? NV_TRUE : NV_FALSE; }

NvU32 os_get_current_process(void)
{
	process_t *t = task_current();
	return t ? (NvU32)t->tgid : 0;
}
void os_get_current_process_name(char *b, NvU32 n)
{
	process_t *t = task_current();
	ksnprintf(b, n, "%s", t ? t->name : "");
}
NV_STATUS os_get_current_thread(NvU64 *id)
{
	process_t *t = task_current();
	*id = in_irq_ctx() || !t ? 0 : (NvU64)t->pid;
	return NV_OK;
}
NvU32 os_get_current_process_flags(void)
{
	process_t *t = task_current();
	if (!t) return OS_CURRENT_PROCESS_FLAG_NONE;
	return (t->kthread ? OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD : 0) |
	       (t->exiting ? OS_CURRENT_PROCESS_FLAG_EXITING : 0);
}
NvBool os_is_administrator(void) { return capable_task(task_current(), CAP_SYS_ADMIN) ? NV_TRUE : NV_FALSE; }
NvBool os_check_access(RsAccessRight right)
{
	int cap = right == RS_ACCESS_PERFMON ? 38 /* CAP_PERFMON */ : right == RS_ACCESS_NICE ? 23 /* CAP_SYS_NICE */ : -1;
	return cap >= 0 && capable_task(task_current(), cap) ? NV_TRUE : NV_FALSE;
}
static nvk_as_t *as_list;
static spinlock_t as_lock;
void nvk_as_begin(nvk_as_t *a, uint32_t euid)
{
	uint64_t f = spin_lock_irq(&as_lock);
	a->task = task_current();
	a->euid = euid;
	a->next = as_list;
	as_list = a;
	spin_unlock_irq(&as_lock, f);
}
void nvk_as_end(nvk_as_t *a)
{
	uint64_t f = spin_lock_irq(&as_lock);
	nvk_as_t **at = &as_list;
	while (*at != a) at = &(*at)->next;
	*at = a->next;
	spin_unlock_irq(&as_lock, f);
}
NV_STATUS os_get_euid(NvU32 *uid)
{
	*uid = task_current()->euid;
	uint64_t f = spin_lock_irq(&as_lock);
	for (const nvk_as_t *a = as_list; a; a = a->next)
		if (a->task == task_current()) { *uid = a->euid; break; }
	spin_unlock_irq(&as_lock, f);
	return NV_OK;
}

/* The process as others may know it later: its number in the first namespace. */
void *os_get_pid_info(void) { return (void *)(uintptr_t)task_current()->tgid; }
void os_put_pid_info(void *p) { (void)p; }
NV_STATUS os_find_ns_pid(void *p, NvU32 *pid)
{
	if (!p || !pid) return NV_ERR_INVALID_ARGUMENT;
	*pid = (NvU32)(uintptr_t)p;
	return NV_OK;
}
NvBool os_is_init_ns(void) { return NV_TRUE; }

NV_STATUS os_get_version_info(os_version_info *v)
{
	memset(v, 0, sizeof(*v));
	v->os_major_version = 6;
	v->os_build_version_str = "ranix";
	v->os_build_date_plus_str = "";
	return NV_OK;
}
NV_STATUS os_get_is_openrm(NvBool *open) { *open = NV_TRUE; return NV_OK; }
NV_STATUS os_get_random_bytes(NvU8 *b, NvU16 n) { csprng_bytes(b, n); return NV_OK; }
NV_STATUS os_registry_init(void) { return NV_OK; }

/* ---- the card's memory while the machine sleeps ----
 * A card without power forgets it, and with it every picture and program on the card. The core
 * writes what is in use to a "file" before it goes and reads it back after. Here that is RAM,
 * all of it taken before anything is stopped: when there is not enough, the sleep is refused. */

typedef struct { NvU64 size; NvU32 n; uint64_t page[]; } kept_t;

NvBool os_supports_kernel_suspend_notifiers(void) { return NV_TRUE; }       /* the sleep tells us: gpu.c */

void os_close_file(void *file)
{
	kept_t *k = file;
	if (!k) return;
	for (NvU32 i = 0; i < k->n; i++) buddy_free(k->page[i], 0);
	os_free_mem(k);
}

NV_STATUS os_allocate_temporary_file(void **file, NvU64 size)
{
	const uint64_t spare = (256ull << 20) / PAGE_SIZE;         /* for what still runs until all is asleep */
	NvU64 n = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	void *mem;
	*file = NULL;
	if (n + spare > buddy_total_pages()) return NV_ERR_INSUFFICIENT_RESOURCES;
	if (!n || n > 1u << 26 || os_alloc_mem(&mem, sizeof(kept_t) + n * sizeof(uint64_t)) != NV_OK) return NV_ERR_INSUFFICIENT_RESOURCES;
	kept_t *k = mem;
	k->size = size;
	k->n = 0;
	while (k->n < n) {
		void *p = buddy_alloc(0);
		if (!p) break;
		k->page[k->n++] = (uint64_t)p;
	}
	if (k->n < n || buddy_free_pages() < spare) {
		kprintf(KERN_WARN "nvidia: %lu MB of the card's memory are in use, and there is no room for them: no sleep now\n", (unsigned long)(size >> 20));
		os_close_file(k);
		return NV_ERR_INSUFFICIENT_RESOURCES;
	}
	*file = k;
	return NV_OK;
}

static NV_STATUS kept_copy(kept_t *k, NvU8 *buf, NvU64 size, NvU64 at, int in)
{
	if (!k || at > k->size || size > k->size - at) return NV_ERR_OPERATING_SYSTEM;
	while (size) {
		NvU64 off = at % PAGE_SIZE, n = PAGE_SIZE - off < size ? PAGE_SIZE - off : size;
		NvU8 *p = (NvU8 *)PHYS_TO_VIRT(k->page[at / PAGE_SIZE]) + off;
		if (in) memcpy(p, buf, n); else memcpy(buf, p, n);
		buf += n; at += n; size -= n;
		cond_resched();
	}
	return NV_OK;
}
NV_STATUS os_write_file(void *file, NvU8 *buf, NvU64 size, NvU64 at) { return kept_copy(file, buf, size, at, 1); }
NV_STATUS os_read_file(void *file, NvU8 *buf, NvU64 size, NvU64 at) { return kept_copy(file, buf, size, at, 0); }
