/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The cards: found, started at the first open, their interrupts, their firmware
 * files; and /dev/nvidiactl, /dev/nvidia0... that NVIDIA's libraries talk to. */
/* first: nv.h reads it too */
#define NV_FIRMWARE_FOR_NAME(n) "/lib/firmware/nvidia/" NV_VERSION_STRING "/" n ".bin"
#include <nv-firmware.h>
#include "glue.h"
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/fb.h>
#include <kernel/fs/devfs.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmap.h>
#include <kernel/module.h>
#include <kernel/pci.h>
#include <kernel/poll.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <drivers/gpu/nvidia/nv_rm.h>

#define NV_DEFINE_REGISTRY_KEY_TABLE
#include <nv-reg.h>
#include <nv-ioctl.h>
#include <nv-ioctl-numbers.h>

#define PCI_VENDOR_NVIDIA 0x10DE

nvidia_stack_t nvk_sp;
nvk_gpu_t nvk_ctl;
nvk_gpu_t *nvk_gpus[NVK_MAX_GPUS];
workq_t nvk_loader;
static nvk_lock_t ready;            /* free once the core is up and the cards are known */
static int core_up;

/* a card has no other memory than its own bars' */
struct nv_dma_device { nvk_gpu_t *gpu; };
static struct nv_dma_device dma_devs[NVK_MAX_GPUS];

nv_state_t *nv_get_ctl_state(void) { return &nvk_ctl.nv; }
nvk_gpu_t *nvk_gpu_by_id(NvU32 id)
{
	for (int i = 0; i < NVK_MAX_GPUS; i++)
		if (nvk_gpus[i] && nvk_gpus[i]->nv.gpu_id == id) return nvk_gpus[i];
	return NULL;
}
nv_state_t *nv_get_adapter_state(NvU32 domain, NvU8 bus, NvU8 slot)
{
	for (int i = 0; i < NVK_MAX_GPUS; i++)
		if (nvk_gpus[i] && !domain && nvk_gpus[i]->bus == bus && nvk_gpus[i]->dev == slot) return &nvk_gpus[i]->nv;
	return NULL;
}
NvU32 nv_get_dev_minor(nv_state_t *nv) { return (NvU32)NVK_GPU(nv)->minor; }
NvBool nv_is_gpu_accessible(nv_state_t *nv) { (void)nv; return NV_TRUE; }
NvBool nv_match_gpu_os_info(nv_state_t *nv, void *info) { return nv->os_state == info; }

/* ---- interrupts ---- */

static long irq_deep(long a, long b, long c)
{
	nvk_gpu_t *g = (nvk_gpu_t *)a;
	(void)b; (void)c;
	NvU32 faults = 0, bh = 0;
	g->irqs++;
	rm_gpu_handle_mmu_faults(&nvk_sp, &g->nv, &faults);
	rm_isr(&nvk_sp, &g->nv, &bh);
	if (bh) work_queue(&g->bh, &g->bh_locked);
	else if (faults) work_queue(&g->bh, &g->bh_unlocked);
	return 0;
}
static void gpu_irq(nvk_gpu_t *g) { nvk_deep(irq_deep, (long)g, 0, 0); }
/* a handler gets no argument */
#define IRQ_OF(n) static void irq_##n(void) { gpu_irq(nvk_gpus[n]); }
IRQ_OF(0) IRQ_OF(1) IRQ_OF(2) IRQ_OF(3) IRQ_OF(4) IRQ_OF(5) IRQ_OF(6) IRQ_OF(7)
static const irq_handler_t irqs[NVK_MAX_GPUS] = { irq_0, irq_1, irq_2, irq_3, irq_4, irq_5, irq_6, irq_7 };

#define GPU_OF(w, field) ((nvk_gpu_t *)((char *)(w) - __builtin_offsetof(nvk_gpu_t, field)))
static long bh_deep(long nv, long locked, long c)
{
	(void)c;
	if (locked) rm_isr_bh(&nvk_sp, (nv_state_t *)nv);
	else rm_isr_bh_unlocked(&nvk_sp, (nv_state_t *)nv);
	return 0;
}
static void bh_locked(work_t *w)   { nvk_deep(bh_deep, (long)&GPU_OF(w, bh_locked)->nv, 1, 0); }
static void bh_unlocked(work_t *w) { nvk_deep(bh_deep, (long)&GPU_OF(w, bh_unlocked)->nv, 0, 0); }

/* once a second while the core wants it */
static long rc_deep(long nv, long b, long c) { (void)b; (void)c; return rm_run_rc_callback(&nvk_sp, (nv_state_t *)nv) == NV_OK; }
static void rc_fire(ktimer_t *t)
{
	nvk_gpu_t *g = GPU_OF(t, rc_timer);
	if (g->nv.rc_timer_enabled && nvk_deep(rc_deep, (long)&g->nv, 0, 0))
		ktimer_start(t, mono_ns() + 1000000000ULL);
}
int nv_start_rc_timer(nv_state_t *nv)
{
	if (nv->rc_timer_enabled) return -1;
	nv->rc_timer_enabled = 1;
	ktimer_start(&NVK_GPU(nv)->rc_timer, mono_ns() + 1000000000ULL);
	return 0;
}
int nv_stop_rc_timer(nv_state_t *nv)
{
	if (!nv->rc_timer_enabled) return -1;
	nv->rc_timer_enabled = 0;
	ktimer_stop_sync(&NVK_GPU(nv)->rc_timer);
	return 0;
}

/* ---- firmware ---- */

/* The files are NVIDIA's, installed by who runs the machine. A thread of the
 * kernel's reads them: a program's own root or mounts must not say which file the
 * card is given. */
typedef struct {
	work_t      w;
	const char *path;
	void       *buf;
	size_t      size;
	nvk_lock_t  done;
} load_t;

static void load_run(work_t *w)
{
	load_t *l = (load_t *)w;
	vfs_stat_t st;
	vfs_kernel_walk();
	if (vfs_stat(l->path, &st) == 0 && S_ISREG(st.mode) && st.size > 0 && st.size < 1L << 28) {
		size_t want = (size_t)st.size, got = 0;
		int fd = vfs_open(l->path, O_RDONLY, 0);
		l->buf = fd >= 0 ? vmap_alloc(want) : NULL;
		while (l->buf && got < want) {
			ssize_t n = vfs_kread_fd(fd, (char *)l->buf + got, want - got);
			if (n <= 0) break;
			got += (size_t)n;
		}
		if (fd >= 0) vfs_close(fd);
		if (l->buf && got != want) { vmap_free(l->buf); l->buf = NULL; }
		l->size = want;
	}
	vfs_kernel_walked();
	nvk_lock_give(&l->done, 1);
}

const void *nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type, nv_firmware_chip_family_t chip,
                            const void **buf, NvU32 *size)
{
	(void)nv;
	load_t *l = kmalloc(sizeof(*l));
	if (!l) return NULL;
	work_init(&l->w, load_run);
	nvk_lock_init(&l->done, 0);
	l->path = nv_firmware_for_chip_family(type, chip);
	work_queue(&nvk_loader, &l->w);
	nvk_lock_take(&l->done, 1);
	work_cancel_sync(&l->w);
	void *b = l->buf;
	if (b) {
		*buf = b;
		*size = (NvU32)l->size;
	} else {
		kprintf(KERN_WARN "nvidia: %s: not there or not readable; install the firmware of driver %s\n",
		        l->path, NV_VERSION_STRING);
	}
	kfree(l);
	return b;
}
void nv_put_firmware(const void *h) { vmap_free((void *)(uintptr_t)h); }

/* ---- a card's start and stop ---- */

static int gpu_start(nvk_gpu_t *g)
{
	nv_state_t *nv = &g->nv;
	if (g->irq < 0) {
		kprintf(KERN_ERR "nvidia: %02x:%02x.%u: no message interrupt\n", g->bus, g->dev, g->fn);
		return -EIO;
	}
	if (rm_ref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_COARSE) != NV_OK) return -EIO;
	nv->flags |= NV_FLAG_USES_MSI;
	if (!rm_init_adapter(&nvk_sp, nv)) {
		kprintf(KERN_ERR "nvidia: %02x:%02x.%u: the card did not start (%u interrupts so far)\n", g->bus, g->dev, g->fn, g->irqs);
		nv->flags &= ~NV_FLAG_USES_MSI;
		rm_unref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_COARSE);
		return -EIO;
	}
	rm_get_gpu_uuid_raw(&nvk_sp, nv);
	nv->flags |= NV_FLAG_INITIALIZED;
	rm_request_dnotifier_state(&nvk_sp, nv);
	rm_unref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_FINE);
	return 0;
}

static void gpu_stop(nvk_gpu_t *g)
{
	nv_state_t *nv = &g->nv;
	rm_ref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_FINE);
	rm_disable_adapter(&nvk_sp, nv);
	work_cancel_sync(&g->bh_locked);
	work_cancel_sync(&g->bh_unlocked);
	os_flush_work_queue(&g->queue, NV_TRUE);
	rm_shutdown_adapter(&nvk_sp, nv);
	nv->flags &= ~(NV_FLAG_INITIALIZED | NV_FLAG_USES_MSI);
	rm_unref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_COARSE);
}

int nvk_gpu_get(nvk_gpu_t *g)
{
	nvk_lock_take(&g->lock, 1);
	int r = g->users ? 0 : gpu_start(g);
	if (!r) g->users++;
	nvk_lock_give(&g->lock, 1);
	return r;
}
void nvk_gpu_put(nvk_gpu_t *g)
{
	nvk_lock_take(&g->lock, 1);
	if (!--g->users) gpu_stop(g);
	nvk_lock_give(&g->lock, 1);
}

/* ---- a sleep ----
 * The order of NVIDIA's own module (nv.c: nv_preempt_user_channels, nvidia_suspend): no
 * program inside, its channels stopped, the display part, the core, and then the card can
 * go to D3 (kernel/pci_sleep.c). A card that nobody has open has nothing running. */

static nvk_lock_t entry;            /* a program's call has one unit, the sleep all of them */
static int asleep;                  /* cards suspended: the first takes the lock, the last gives it back */

long nvk_enter(nvk_call_t fn, long a, long b, long c)
{
	nvk_lock_take(&entry, 1);
	long r = nvk_deep(fn, a, b, c);
	nvk_lock_give(&entry, 1);
	return r;
}

static long sleep_deep(long a, long b, long c)
{
	nvk_gpu_t *g = (nvk_gpu_t *)a;
	nv_state_t *nv = &g->nv;
	(void)b; (void)c;
	nvk_lock_take(&g->lock, 1);
	NV_STATUS st = NV_OK;
	if (nv->flags & NV_FLAG_INITIALIZED && !g->where.lost) {
		rm_ref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_FINE);
		st = rm_stop_user_channels(&nvk_sp, nv);
		if (st != NV_OK) kprintf(KERN_WARN "nvidia: channels did not stop (0x%x)\n", st);
		nvk_modeset_sleep(nv->gpu_id);
		os_flush_work_queue(&g->queue, NV_TRUE);
		st = rm_power_management(&nvk_sp, nv, NV_PM_ACTION_STANDBY);
		work_cancel_sync(&g->bh_locked);
		work_cancel_sync(&g->bh_unlocked);
		nv->flags |= NV_FLAG_SUSPENDED;
		g->slept = 1;
	}
	nvk_lock_give(&g->lock, 1);
	return st;
}

static long wake_deep(long a, long b, long c)
{
	nvk_gpu_t *g = (nvk_gpu_t *)a;
	nv_state_t *nv = &g->nv;
	(void)b; (void)c;
	if (!g->slept) return 0;
	g->slept = 0;
	nvk_lock_take(&g->lock, 1);
	NV_STATUS st = rm_power_management(&nvk_sp, nv, NV_PM_ACTION_RESUME);
	if (st == NV_OK) {
		nv->flags &= ~NV_FLAG_SUSPENDED;
	} else {
		kprintf(KERN_ERR "nvidia: %02x:%02x.%u: the card did not wake (0x%x)\n", g->bus, g->dev, g->fn, st);
	}
	if (st == NV_OK) nvk_modeset_wake(nv->gpu_id);
	if (st == NV_OK) st = rm_restart_user_channels(&nvk_sp, nv);
	rm_unref_dynamic_power(&nvk_sp, nv, NV_DYNAMIC_PM_FINE);
	nvk_lock_give(&g->lock, 1);
	return st;
}

static void gpu_resume(void *priv, int kind)
{
	(void)kind;
	nvk_gpu_t *g = priv;
	if (!g->where.lost) nvk_deep(wake_deep, (long)g, 0, 0);
	else if (g->slept) kprintf(KERN_ERR "nvidia: %02x:%02x.%u: the card is lost until the next start\n", g->bus, g->dev, g->fn);
	if (--asleep) return;
	nvk_modeset_hold(0);
	nvk_lock_give(&entry, NVK_RW_UNITS);
}

static int gpu_suspend(void *priv, int kind)
{
	nvk_gpu_t *g = priv;
	(void)kind;
	if (!asleep++) { nvk_lock_take(&entry, NVK_RW_UNITS); nvk_modeset_hold(1); }
	long st = nvk_deep(sleep_deep, (long)g, 0, 0);
	if (!st) return 0;
	kprintf(KERN_ERR "nvidia: %02x:%02x.%u: the card does not go to sleep (0x%lx)\n", g->bus, g->dev, g->fn, st);
	gpu_resume(g, kind);
	return -EBUSY;
}

/* ---- events ---- */

#define EVENTS_MAX 4096                  /* in one file; a program that never reads them stops there */

void nv_post_event(nv_event_t *ev, NvHandle handle, NvU32 index, NvU32 info32, NvU16 info16, NvBool data)
{
	nvk_file_t *f = (nvk_file_t *)ev->nvfp;
	nvk_event_t *e = data ? kmalloc(sizeof(*e)) : NULL;
	if (data && !e) return;
	uint64_t fl = spin_lock_irq(&f->lock);
	if (e && f->waiting == EVENTS_MAX) {     /* nobody takes them: this one is lost */
		spin_unlock_irq(&f->lock, fl);
		kfree(e);
		return;
	}
	if (e) {
		e->ev = *ev;
		e->ev.hObject = handle;
		e->ev.index = index;
		e->ev.info32 = info32;
		e->ev.info16 = info16;
		if (f->last) f->last->next = e; else f->first = e;
		f->last = e;
		f->waiting++;
	} else {
		f->pending = 1;
	}
	spin_unlock_irq(&f->lock, fl);
	poll_src_wake(&f->wait, POLLIN | POLLPRI);
}

NvS32 nv_get_event(nv_file_private_t *nvfp, nv_event_t *ev, NvU32 *more)
{
	nvk_file_t *f = (nvk_file_t *)nvfp;
	uint64_t fl = spin_lock_irq(&f->lock);
	nvk_event_t *e = f->first;
	if (e) {
		f->first = e->next;
		f->waiting--;
		if (!f->first) f->last = NULL;
		*more = f->first != NULL;
	}
	spin_unlock_irq(&f->lock, fl);
	if (!e) return NV_ERR_GENERIC;
	*ev = e->ev;
	kfree(e);
	return NV_OK;
}

/* ---- open files ---- */

static vfs_fops_t nvk_fops;

typedef struct { work_t w; vfs_file_t *f; } put_t;
static workq_t closes = WORKQ_INIT(closes);

static void put_run(work_t *w)
{
	fput(((put_t *)w)->f);
	kfree(w);
}

/* A close takes the core's locks, and the caller holds them. */
void nvk_fput(vfs_file_t *f)
{
	volatile uint32_t *refs = (volatile uint32_t *)&f->refcount;
	uint32_t n = __atomic_load_n(refs, __ATOMIC_RELAXED);
	while (n > 1)
		if (__atomic_compare_exchange_n(refs, &n, n - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
	put_t *p;
	while (!(p = kmalloc(sizeof(*p)))) ksleep_ms(10);
	work_init(&p->w, put_run);
	p->f = f;
	work_queue(&closes, &p->w);
}

nv_file_private_t *nv_get_file_private(NvS32 fd, void **os_private)
{
	vfs_file_t *f = fget_locked(task_current()->fds, fd);
	if (!f) return NULL;
	if (f->inode->fops != &nvk_fops) { nvk_fput(f); return NULL; }
	*os_private = f;
	return &((nvk_file_t *)f->priv)->nvfp;
}
void nv_put_file_private(void *os_private) { nvk_fput(os_private); }
nv_state_t *nv_get_state_ptr_from_nvfp(nv_file_private_t *nvfp)
{
	return nvfp && ((nvk_file_t *)nvfp)->gpu ? &((nvk_file_t *)nvfp)->gpu->nv : NULL;
}

nv_alloc_mapping_list_node_t **nv_acquire_file_va(nv_file_private_t *nvfp, NvBool write)
{
	nvk_file_t *f = (nvk_file_t *)nvfp;
	nvk_lock_take(&f->va_lock, write ? NVK_RW_UNITS : 1);
	return &f->maps;
}
void nv_release_file_va(nv_file_private_t *nvfp, NvBool write)
{
	nvk_file_t *f = (nvk_file_t *)nvfp;
	/* The core has just said what the next mmap maps, and has the memory still. It says
	 * so once for a file; at a later release the memory may be gone. */
	if (write && f->maps && !f->seen) {
		nvk_mem_t *m = f->gpu == &nvk_ctl ? f->maps->context.alloc : NULL;
		f->seen = 1;
		if (f->gpu != &nvk_ctl) nvk_live_add(f);
		if (m && !m->user) {
			nv_inc_alloc_refcount(m);
			f->held = m;
		}
	}
	nvk_lock_give(&f->va_lock, write ? NVK_RW_UNITS : 1);
}

void nv_acquire_mmap_lock(nv_state_t *nv) { nvk_lock_take(&NVK_GPU(nv)->mmap_lock, 1); }
void nv_release_mmap_lock(nv_state_t *nv) { nvk_lock_give(&NVK_GPU(nv)->mmap_lock, 1); }
NvBool nv_get_all_mappings_revoked_locked(nv_state_t *nv) { return NVK_GPU(nv)->revoked ? NV_TRUE : NV_FALSE; }
void nv_set_safe_to_mmap_locked(nv_state_t *nv, NvBool safe) { NVK_GPU(nv)->safe_to_mmap = safe; }

/* until the core runs and the cards are known; 0: it did not start */
int nvk_wait_core(void)
{
	nvk_lock_take(&ready, 1);
	nvk_lock_give(&ready, 1);
	return core_up;
}

static long open_deep(long a, long b, long c)
{
	vfs_file_t *file = (vfs_file_t *)b;
	unsigned minor = (unsigned)(((vfs_inode_t *)a)->rdev & 0xff);
	(void)c;
	int runs = nvk_wait_core();
	nvk_gpu_t *g = minor == NVK_CTL_MINOR ? &nvk_ctl : minor < NVK_MAX_GPUS ? nvk_gpus[minor] : NULL;
	if (!runs || !g || g->minor < 0) return -ENODEV;
	nvk_file_t *f = kmalloc(sizeof(*f));
	if (!f) return -ENOMEM;
	wait_queue_init(&f->wait);
	nvk_lock_init(&f->va_lock, NVK_RW_UNITS);
	f->gpu = g;
	f->euid = task_current()->euid;
	if (g == &nvk_ctl) {
		nvk_lock_take(&g->lock, 1);
		g->users++;
		g->nv.flags |= NV_FLAG_INITIALIZED | NV_FLAG_CONTROL;
		nvk_lock_give(&g->lock, 1);
	} else {
		int r = nvk_gpu_get(g);
		if (r) { kfree(f); return r; }
	}
	file->priv = f;
	return 0;
}

static int users;                        /* users=1: the files' owner and mode decide */
static int apart;                        /* ... and every card is up with windows that go away */
int nvk_may_open(void)
{
	return os_is_administrator() || (users && nvk_wait_core() && apart);
}
static int nvk_open(vfs_inode_t *in, vfs_file_t *file, int flags)
{
	if (!nvk_may_open()) return -EACCES;
	return (int)nvk_enter(open_deep, (long)in, (long)file, flags);
}

static long close_deep(long a, long b, long c)
{
	vfs_file_t *file = (vfs_file_t *)a;
	nvk_file_t *f = file->priv;
	(void)b; (void)c;
	if (!f) return 0;
	nvk_gpu_t *g = f->gpu;
	nvk_as_t as;
	nvk_as_begin(&as, f->euid);
	rm_cleanup_file_private(&nvk_sp, &g->nv, &f->nvfp);
	nvk_as_end(&as);
	for (size_t i = 0; i < f->nattached; i++) {
		nvk_gpu_t *a = f->attached[i] ? nvk_gpu_by_id(f->attached[i]) : NULL;
		if (!a) continue;
		rm_set_external_kernel_client_count(&nvk_sp, &a->nv, NV_FALSE);
		nvk_gpu_put(a);
	}
	kfree(f->attached);
	if (g == &nvk_ctl) {
		nvk_lock_take(&g->lock, 1);
		if (!--g->users) g->nv.flags &= ~NV_FLAG_INITIALIZED;
		nvk_lock_give(&g->lock, 1);
	} else {
		nvk_gpu_put(g);
	}
	/* an event on its way still has the file */
	while (__atomic_load_n(&f->nvfp.event_posting_refcount, __ATOMIC_ACQUIRE)) ksleep_ms(1);
	for (nvk_event_t *e = f->first, *n; e; e = n) { n = e->next; kfree(e); }
	nvk_live_del(f);
	for (nv_alloc_mapping_list_node_t *m = f->maps, *n; m; m = n) {
		n = m->pNext;
		if (m->context.memArea.pRanges) os_free_mem(m->context.memArea.pRanges);
		os_free_mem(m);
	}
	nvk_mem_put(f->held);
	file->priv = NULL;
	kfree(f);
	return 0;
}
static int nvk_close(vfs_file_t *file) { return (int)nvk_enter(close_deep, (long)file, 0, 0); }

/* An event without data is told once: who asked has it, which is what the
 * libraries count on (they have no call to take it). */
static int nvk_poll(vfs_file_t *file)
{
	nvk_file_t *f = file->priv;
	uint64_t fl = spin_lock_irq(&f->lock);
	int r = f->first || f->pending ? POLLIN | POLLPRI : 0;
	f->pending = 0;
	spin_unlock_irq(&f->lock, fl);
	return r;
}
static struct poll_src *nvk_poll_src(vfs_file_t *file) { return &((nvk_file_t *)file->priv)->wait; }

/* ---- ioctl ---- */

static int card_info(nv_ioctl_card_info_t *ci, size_t room)
{
	size_t n = 0;
	for (int i = 0; i < NVK_MAX_GPUS; i++) {
		nvk_gpu_t *g = nvk_gpus[i];
		if (!g || g->minor < 0) continue;
		if (n == room) return -EINVAL;
		ci[n].valid = NV_TRUE;
		ci[n].pci_info = g->nv.pci_info;
		ci[n].gpu_id = g->nv.gpu_id;
		ci[n].interrupt_line = (NvU16)g->nv.interrupt_line;
		ci[n].reg_address = g->nv.regs->cpu_address;
		ci[n].reg_size = g->nv.regs->size;
		ci[n].fb_address = g->nv.fb->cpu_address;
		ci[n].fb_size = g->nv.fb->size;
		ci[n].minor_number = (NvU32)g->minor;
		n++;
	}
	return 0;
}

static int attach(nvk_file_t *f, const NvU32 *ids, size_t n)
{
	if (f->gpu != &nvk_ctl || f->nattached || !n) return -EINVAL;
	NvU32 *own = kmalloc(n * sizeof(*own));
	if (!own) return -ENOMEM;
	size_t i;
	int r = 0;
	for (i = 0; i < n && !r; i++) {
		if (!ids[i]) continue;
		nvk_gpu_t *g = nvk_gpu_by_id(ids[i]);
		r = g ? nvk_gpu_get(g) : -ENODEV;
		if (r) break;
		rm_set_external_kernel_client_count(&nvk_sp, &g->nv, NV_TRUE);
		own[i] = ids[i];
	}
	nvk_lock_take(&f->va_lock, NVK_RW_UNITS);    /* two threads at once: one of them wins */
	if (!r && f->nattached) r = -EINVAL;
	if (!r) { f->attached = own; f->nattached = n; }
	nvk_lock_give(&f->va_lock, NVK_RW_UNITS);
	if (!r) return 0;
	while (i--) {
		nvk_gpu_t *g = own[i] ? nvk_gpu_by_id(own[i]) : NULL;
		if (!g) continue;
		rm_set_external_kernel_client_count(&nvk_sp, &g->nv, NV_FALSE);
		nvk_gpu_put(g);
	}
	kfree(own);
	return r;
}

#define ARG_MAX_SIZE 16384     /* the core's own bound for a call's structure */
static long ioctl_deep(long a_file, long a_cmd, long a_arg)
{
	vfs_file_t *file = (vfs_file_t *)a_file;
	uint32_t cmd = (uint32_t)a_cmd;
	uint64_t uarg = (uint64_t)a_arg;
	nvk_file_t *f = file->priv;
	NvU32 nr = cmd & 0xff, size = (cmd >> 16) & 0x3fff;
	if (nr == NV_ESC_IOCTL_XFER_CMD) {       /* a structure too large for the number */
		nv_ioctl_xfer_t x;
		if (size != sizeof(x)) return -EINVAL;
		if (copy_from_user(&x, (void *)uarg, sizeof(x))) return -EFAULT;
		nr = x.cmd;
		size = x.size;
		uarg = (uint64_t)x.ptr;
		if (size > ARG_MAX_SIZE) return -EINVAL;
	}
	void *a = kmalloc(size ? size : 1);
	if (!a) return -ENOMEM;
	int r = -EINVAL;
	if (copy_from_user(a, (void *)uarg, size)) { kfree(a); return -EFAULT; }
	switch (nr) {
	case NV_ESC_CARD_INFO:
		memset(a, 0, size);
		r = card_info(a, size / sizeof(nv_ioctl_card_info_t));
		break;
	case NV_ESC_CHECK_VERSION_STR:
		r = rm_perform_version_check(&nvk_sp, a, size) == NV_OK ? 0 : -EINVAL;
		break;
	case NV_ESC_ATTACH_GPUS_TO_FD:
		r = attach(f, a, size / sizeof(NvU32));
		break;
	case NV_ESC_SYS_PARAMS:
		if (size != sizeof(nv_ioctl_sys_params_t)) break;
		((nv_ioctl_sys_params_t *)a)->memblock_size = 0;      /* no memory is added at run time */
		r = 0;
		break;
	case NV_ESC_WAIT_OPEN_COMPLETE:                               /* open waits itself */
		if (size != sizeof(nv_ioctl_wait_open_complete_t)) break;
		*(nv_ioctl_wait_open_complete_t *)a = (nv_ioctl_wait_open_complete_t){ 0, NV_OK };
		r = 0;
		break;
	case NV_ESC_EXPORT_TO_DMABUF_FD:
	case NV_ESC_QUERY_DEVICE_INTR:
		break;
	default:
		if (rm_validate_ioctls(&nvk_sp, nr, size) == NV_OK)
			r = rm_ioctl(&nvk_sp, &f->gpu->nv, &f->nvfp, nr, a, size) == NV_OK ? 0 : -EINVAL;
	}
	nv_printf(NV_DBG_INFO, "nvidia: ioctl %u, %u bytes: %d\n", nr, size, r);
	/* what went wrong is in the structure */
	if (copy_to_user((void *)uarg, a, size)) r = -EFAULT;
	kfree(a);
	return r;
}

static int nvk_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t uarg)
{
	return (int)nvk_enter(ioctl_deep, (long)file, (long)cmd, (long)uarg);
}

static vfs_fops_t nvk_fops = {
	.open      = nvk_open,
	.close     = nvk_close,
	.ioctl     = nvk_ioctl,
	.poll      = nvk_poll,
	.poll_src  = nvk_poll_src,
	.mmap_file = nvk_mmap_file,
};

/* ---- finding the cards ---- */

#define PM_CTRL       4         /* from the capability: the power state */
#define PCIE_DEVCTL   8
#define NO_SNOOP_EN   (1u << 11)

/* The card may mark accesses as not looking in the caches. Off: every one does,
 * and system memory needs no other mapping than write-back. */
static void no_snoop_off(const nvk_gpu_t *g)
{
	uint8_t c = pci_find_cap(g->bus, g->dev, g->fn, PCI_CAP_PCIE);
	if (!c) return;
	uint16_t v = pci_read16(g->bus, g->dev, g->fn, (uint8_t)(c + PCIE_DEVCTL));
	pci_write16(g->bus, g->dev, g->fn, (uint8_t)(c + PCIE_DEVCTL), (uint16_t)(v & ~NO_SNOOP_EN));
}

static void power_on(const nvk_gpu_t *g)
{
	uint8_t c = pci_find_cap(g->bus, g->dev, g->fn, PCI_CAP_PM);
	if (!c) return;
	uint16_t v = pci_read16(g->bus, g->dev, g->fn, (uint8_t)(c + PM_CTRL));
	if (!(v & 3)) return;
	pci_write16(g->bus, g->dev, g->fn, (uint8_t)(c + PM_CTRL), (uint16_t)(v & ~3u));
	ksleep_ms(10);
}

static void gpu_state_init(nvk_gpu_t *g)
{
	nvk_lock_init(&g->lock, 1);
	nvk_lock_init(&g->mmap_lock, 1);
	g->safe_to_mmap = 1;
	g->irq = -1;
	workq_init(&g->queue.q);
	workq_init(&g->bh);
	work_init(&g->bh_locked, bh_locked);
	work_init(&g->bh_unlocked, bh_unlocked);
	ktimer_setup(&g->rc_timer, rc_fire);
	g->nv.os_state = g;
	g->nv.cpu_numa_node_id = -1;
}

static int gpu_bars(nvk_gpu_t *g, int fi)
{
	int n = 0;
	for (int r = 0; r < 6 && n < NV_GPU_NUM_BARS; r++) {
		uint64_t start, size;
		uint32_t flags;
		if (pci_func_resource(fi, r, &start, &size, &flags) || !size || !(flags & PCI_RES_MEM)) continue;
		g->nv.bars[n].offset = (NvU32)(PCI_BAR0 + 4 * r);
		g->nv.bars[n].cpu_address = start;
		g->nv.bars[n].size = size;
		n++;
	}
	g->nv.regs = &g->nv.bars[NV_GPU_BAR_INDEX_REGS];
	g->nv.fb = &g->nv.bars[NV_GPU_BAR_INDEX_FB];
	return n >= 2 && g->nv.regs->cpu_address ? 0 : -1;
}

static void gpu_probe(int fi, int slot)
{
	uint8_t bus, dev, fn;
	uint32_t id, cls;
	if (pci_func_at(fi, &bus, &dev, &fn, &id, &cls)) return;
	if ((id & 0xffff) != PCI_VENDOR_NVIDIA || cls >> 24 != 3) return;
	NvU16 device = (NvU16)(id >> 16);
	uint32_t sub = pci_read32(bus, dev, fn, 0x2C);
	if (pci_func_driver(fi)) return;
	if (!rm_wait_for_bar_firewall(&nvk_sp, 0, bus, dev, fn, device, (NvU16)(sub >> 16))) return;
	if (!rm_is_supported_pci_device((NvU8)(cls >> 24), (NvU8)(cls >> 16), PCI_VENDOR_NVIDIA, device,
	                                (NvU16)sub, (NvU16)(sub >> 16), NV_FALSE)) return;
	nvk_gpu_t *g = kmalloc(sizeof(*g));
	if (!g) return;
	gpu_state_init(g);
	nv_state_t *nv = &g->nv;
	g->bus = bus; g->dev = dev; g->fn = fn;
	g->minor = -1;
	power_on(g);
	uint16_t c = pci_read16(bus, dev, fn, PCI_COMMAND);
	pci_write16(bus, dev, fn, PCI_COMMAND, (uint16_t)(c | PCI_CMD_MEM));
	no_snoop_off(g);
	nv->pci_info = (nv_pci_info_t){ .bus = bus, .slot = dev, .function = fn,
	                                .vendor_id = PCI_VENDOR_NVIDIA, .device_id = device };
	nv->subsystem_vendor = (NvU16)sub;
	nv->subsystem_id = (NvU16)(sub >> 16);
	nv->handle = os_pci_init_handle(0, bus, dev, fn, NULL, NULL);
	dma_devs[slot].gpu = g;
	nv->dma_dev = &dma_devs[slot];
	nv->dma_mask = ~0ULL;
	nv->queue = &g->queue;
	strcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??");
	if (gpu_bars(g, fi)) {
		kprintf(KERN_WARN "nvidia: %02x:%02x.%u: no memory regions\n", bus, dev, fn);
		goto no;
	}
	if (!rm_init_event_locks(&nvk_sp, nv)) goto no;
	if (rm_is_supported_device(&nvk_sp, nv) != NV_OK || !rm_init_private_state(&nvk_sp, nv)) {
		rm_destroy_event_locks(&nvk_sp, nv);
		goto no;
	}
	pci_write16(bus, dev, fn, PCI_COMMAND, (uint16_t)(c | PCI_CMD_MEM | PCI_CMD_MASTER));
	workq_start(&g->queue.q, "nv_queue", 1);
	workq_start(&g->bh, "nv_irq", 1);
	nvk_gpus[slot] = g;                      /* its interrupt may come from here on */
	g->irq = pci_msi_attach(bus, dev, fn, irqs[slot], "nvidia");
	nv->interrupt_line = g->irq > 0 ? (NvU32)g->irq : 0;
	rm_init_dynamic_power_management(&nvk_sp, nv, NV_FALSE);
	rm_get_gpu_uuid_raw(&nvk_sp, nv);
	rm_set_rm_firmware_requested(&nvk_sp, nv);
	g->minor = slot;
	rm_notify_gpu_addition(&nvk_sp, nv);
	rm_enable_dynamic_power_management(&nvk_sp, nv);
	pci_set_driver(bus, dev, fn, "nvidia");
	g->where = (pci_sleep_t){ .bus = bus, .dev = dev, .fn = fn };
	g->pm = (pm_ops_t){ .name = "nvidia", .priv = g, .dev_suspend = gpu_suspend, .dev_resume = gpu_resume, .powers_off = 1, .pci = &g->where };
	/* a screen the firmware lit from this card's memory goes dark without it, and nothing here lights it again */
	int lit = 0;
	for (int i = 0; i < NV_GPU_NUM_BARS; i++) lit |= nv->bars[i].size && global_fb_phys >= nv->bars[i].cpu_address && global_fb_phys < nv->bars[i].cpu_address + nv->bars[i].size;
	if (lit) kprintf(KERN_INFO "nvidia: %02x:%02x.%u: the screen is on this card: it stays awake in a sleep\n", bus, dev, fn);
	else pm_register(&g->pm);
	kprintf(KERN_INFO "nvidia: %02x:%02x.%u [10de:%04x]: /dev/nvidia%d, registers 0x%lx, memory window 0x%lx (%lu MB)\n",
	        bus, dev, fn, device, slot, (unsigned long)nv->regs->cpu_address,
	        (unsigned long)nv->fb->cpu_address, (unsigned long)(nv->fb->size >> 20));
	return;
no:
	pci_write16(bus, dev, fn, PCI_COMMAND, c);
	kfree(g);
}

/* An option: NAME=VALUE as insmod gave it, or else nvidia.NAME=VALUE on the kernel's
 * command line. 1 with its value in val. */
static const char *module_args = "";
static int option(const char *name, char *val, size_t size)
{
	size_t l = strlen(name);
	for (const char *p = module_args; *p; ) {
		while (*p == ' ') p++;
		if (!strncmp(p, name, l) && (p[l] == '=' || p[l] == ' ' || !p[l])) {
			size_t n = 0;
			for (p += l + (p[l] == '='); *p && *p != ' ' && n + 1 < size; p++) val[n++] = *p;
			val[n] = 0;
			return 1;
		}
		while (*p && *p != ' ') p++;
	}
	char key[80];
	ksnprintf(key, sizeof(key), "nvidia.%s", name);
	return cmdline_get(key, val, size) || cmdline_has(key);
}

/* the options NVIDIA's own module takes */
static void options(void)
{
	for (nv_parm_t *p = nv_parms; p->name; p++) {
		char val[24] = "";
		if (option(p->name, val, sizeof(val)) && val[0]) *p->data = os_strtoul(val, NULL, 0);
		rm_write_registry_dword(&nvk_sp, NULL, p->name, *p->data);
	}
	/* no window over all of the card's memory: it would never be taken back (mem.c) */
	rm_write_registry_dword(&nvk_sp, NULL, "RMForceStaticBar1", 0);
}

static long bring_up_deep(long a, long b, long c)
{
	(void)a; (void)b; (void)c;
	char lvl[8] = "";
	if (option("users", lvl, sizeof(lvl))) users = lvl[0] == '1' && !lvl[1];
	lvl[0] = 0;
	if (option("debug", lvl, sizeof(lvl)) && lvl[0]) nvk_debug_level = os_strtoul(lvl, NULL, 0);
	workq_start(&nvk_queue.q, "nv_core", 1);
	workq_start(&nvk_loader, "nv_loader", 1);
	workq_start(&closes, "nv_close", 1);
	if (rm_init_rm(&nvk_sp) && rm_init_event_locks(&nvk_sp, &nvk_ctl.nv)) {
		options();
		core_up = 1;
		int slot = 0;
		for (int i = 0; i < pci_func_count() && slot < NVK_MAX_GPUS; i++) {
			gpu_probe(i, slot);
			if (nvk_gpus[slot]) slot++;
		}
		kprintf(KERN_INFO "nvidia: open kernel modules' core %s, %d GPU%s\n", NV_VERSION_STRING, slot, slot == 1 ? "" : "s");
	} else {
		kprintf(KERN_ERR "nvidia: the core did not start\n");
	}
	if (core_up) nvk_modeset_start();
	if (core_up && users) {
		/* the cards start now and stay on: only then is it known how their windows are */
		int up = 0, good = 0;
		for (int i = 0; i < NVK_MAX_GPUS; i++) {
			nvk_gpu_t *g = nvk_gpus[i];
			if (!g || g->minor < 0) continue;
			up++;
			good += !nvk_gpu_get(g) && nvk_windows_apart(g->nv.fb->cpu_address);
		}
		apart = up && good == up;
		kprintf(KERN_INFO "nvidia: users=1: %s\n", apart ? "whoever the files let in can use the card"
		        : "refused, for root only: the card did not start, or its windows are not apart");
	}
	nvk_lock_give(&ready, 1);
	return 0;
}
static void bring_up(void *arg) { (void)arg; nvk_deep(bring_up_deep, 0, 0, 0); }

static int nv_start(void)
{
	static char names[NVK_MAX_GPUS][12];     /* devfs keeps them by address */
	char v[4];
	int cards = 0;
	for (int i = 0; i < pci_func_count(); i++) {
		uint8_t b, d, fn;
		uint32_t id, cls;
		if (!pci_func_at(i, &b, &d, &fn, &id, &cls) && (id & 0xffff) == PCI_VENDOR_NVIDIA && cls >> 24 == 3 &&
		    !pci_func_driver(i)) cards++;
	}
	if (!cards && !option("always", v, sizeof(v))) return -ENODEV;
	if (nvk_stacks_init()) return -ENOMEM;
	nvk_lock_init(&entry, NVK_RW_UNITS);
	nvk_lock_init(&ready, 0);
	gpu_state_init(&nvk_ctl);
	nvk_ctl.minor = NVK_CTL_MINOR;
	workq_init(&nvk_queue.q);
	workq_init(&nvk_loader);
	if (kthread_run("nvidia", bring_up, NULL) < 0) {
		kprintf(KERN_ERR "nvidia: no thread\n");
		return -ENOMEM;
	}
	/* from here on nothing fails; a program that opens one waits for the thread */
	devfs_register_device("nvidiactl", S_IFCHR | 0600, NVK_MAJOR << 8 | NVK_CTL_MINOR, &nvk_fops);
	nvk_modeset_device();
	for (int i = 0; i < cards && i < NVK_MAX_GPUS; i++) {
		ksnprintf(names[i], sizeof(names[i]), "nvidia%d", i);
		devfs_register_device(names[i], S_IFCHR | 0600, (dev_t)(NVK_MAJOR << 8 | i), &nvk_fops);
	}
	return 0;
}

#ifdef MODULE_BUILD_ID
/* No exit: programs map the card's memory, and the core has threads and timers. */
static int module_start(const char *args)
{
	char *own = kmalloc(strlen(args) + 1);
	if (!own) return -ENOMEM;
	strcpy(own, args);
	module_args = own;                       /* read by the thread, too */
	int r = nv_start();
	if (r) kfree(own);
	return r;
}
MODULE("nvidia", "MIT and EUPL-1.2", module_start, NULL);
#else
void nv_rm_init(void) { nv_start(); }
#endif
