/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/dri/cardN and renderDN of an NVIDIA GPU: the ioctls by which NVIDIA's OpenGL
 * and Vulkan give a buffer of theirs a DRM handle, and so a dma-buf that an X server
 * or a compositor shows. The numbers and structures are those of NVIDIA's nvidia-drm
 * (nv_drm_common_ioctl.h); the memory is that of its modeset core, through the
 * functions the core has for nvidia-drm (nvkms-kapi.h). No screen of the card's is
 * offered here: KMS on it is /dev/nvidia-modeset's.
 */
#include "glue.h"
#include "fence.h"
#include <gpu/drm/drm_priv.h>
#include <kernel/export.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/pmm.h>
#include <kernel/proc.h>

#include <nvkms-kapi.h>

NvBool nvKmsKapiGetFunctionsTableInternal(struct NvKmsKapiFunctionsTable *t);

typedef struct {
	drm_card_t card;                /* first: a file's card is this */
	nvk_gpu_t *gpu;
	mutex_t    lock;                /* the start */
	struct NvKmsKapiDevice *dev;    /* from the first call that needs it */
	struct NvKmsKapiDeviceResourcesInfo info;
} render_t;

static struct NvKmsKapiFunctionsTable kms = { .versionString = NV_VERSION_STRING };

typedef struct { uint64_t mem_size, params, params_size; uint32_t handle, pad; } import_t;
typedef struct { uint32_t gpu_id, mig_device, primary, supports_alloc, page_kind, kind_generation, sector_layout, sync_fd, semsurf; } info_t;
typedef struct { uint32_t handle, pad; uint64_t params, params_size; } export_t;
typedef struct { uint32_t handle, pad; uint64_t offset; } offset_t;
typedef struct { uint32_t handle; uint8_t block_linear, compressible; uint16_t pad0; uint64_t size; uint32_t flags, pad1; } alloc_t;
typedef struct { uint32_t handle, type; } identify_t;
typedef struct { uint64_t id; } unique_t;
enum { NO_SCANOUT = 1 };
enum { TYPE_NVKMS, TYPE_DMABUF, TYPE_UNKNOWN = 0x7fffffff };

static void event(const struct NvKmsKapiEvent *e) { (void)e; }   /* about screens */

static long start_deep(long a, long b, long c)
{
	render_t *r = (render_t *)a;
	struct NvKmsKapiAllocateDeviceParams p = { .gpuId = r->gpu->nv.gpu_id, .migDevice = NO_MIG_DEVICE,
	                                           .privateData = r, .eventCallback = event };
	(void)b; (void)c;
	struct NvKmsKapiDevice *d = kms.allocateDevice(&p);
	if (!d) return -ENODEV;
	if (!kms.getDeviceResourcesInfo(d, &r->info)) { kms.freeDevice(d); return -ENODEV; }
	__atomic_store_n(&r->dev, d, __ATOMIC_RELEASE);
	return 0;
}

/* 0, or why the card cannot be used */
static int started(render_t *r)
{
	if (__atomic_load_n(&r->dev, __ATOMIC_ACQUIRE)) return 0;
	if (mutex_lock_killable(&r->lock)) return -EINTR;
	int e = r->dev ? 0 : (int)nvk_enter(start_deep, (long)r, 0, 0);
	mutex_unlock(&r->lock);
	return e;
}

/* ---- buffers ---- */

static long free_deep(long a, long b, long c)
{
	(void)c;
	kms.freeMemory((struct NvKmsKapiDevice *)a, (struct NvKmsKapiMemory *)b);
	return 0;
}

/* A buffer goes while drm_lock is held, which every card's screen waits for: the core
 * is told on a thread of this file's, in the order they went. */
typedef struct { work_t w; struct NvKmsKapiDevice *dev; struct NvKmsKapiMemory *m; nvk_sem_t *sem; } buffer_t;   /* sem: a semaphore's handle, no buffer */
static workq_t frees = WORKQ_INIT(frees);

static void buffer_free(work_t *w)
{
	buffer_t *b = (buffer_t *)w;
	nvk_enter(free_deep, (long)b->dev, (long)b->m, 0);
	kfree(b);
}

typedef struct { work_t w; nvk_lock_t done; } flush_t;
static void flush_run(work_t *w) { nvk_lock_give(&((flush_t *)w)->done, 1); }

/* what was let go of before is the card's again */
static void frees_wait(void)
{
	flush_t f;
	work_init(&f.w, flush_run);
	nvk_lock_init(&f.done, 0);
	work_queue(&frees, &f.w);
	nvk_lock_take(&f.done, 1);
	work_cancel_sync(&f.w);
}

static struct NvKmsKapiMemory *mem_of(const drm_gem_t *o) { return ((buffer_t *)o->priv)->m; }

static void gem_free(drm_gem_t *o)
{
	if (!o->import && o->priv && ((buffer_t *)o->priv)->sem) {
		nvk_sem_close(((buffer_t *)o->priv)->sem);
		kfree(o->priv);
		kfree(o->pages);
		kfree(o);
		return;
	}
	if (o->import || !o->priv) { drm_gem_free_pages(o); return; }
	work_queue(&frees, &((buffer_t *)o->priv)->w);
	kfree(o->pages);
	kfree(o);
}

/* the pages behind m: RAM as the core has it, or the card's memory once it has given it an address */
static long pages_deep(long a, long b, long c)
{
	drm_gem_t *o = (drm_gem_t *)a;
	const struct NvKmsKapiDevice *d = (const struct NvKmsKapiDevice *)b;
	struct NvKmsKapiMemory *m = (struct NvKmsKapiMemory *)c;
	NvU64 *list;
	NvU32 n;
	if (kms.isVidmem(m)) { o->io = 1; return 0; }
	if (!kms.getMemoryPages(d, m, &list, &n)) return -ENOMEM;
	int ok = n == o->npages;
	for (NvU32 i = 0; ok && i < n; i++) o->pages[i] = list[i];
	kms.freeMemoryPages(list);
	return ok ? 0 : -EINVAL;
}

static int gem_new(drm_filep_t *fp, struct NvKmsKapiMemory *m, uint64_t size, uint32_t *handle)
{
	render_t *r = (render_t *)fp->card;
	drm_gem_t *o = NULL;
	buffer_t *b = NULL;
	int e = -EINVAL;
	if (!size || size & (PAGE_SIZE - 1) || size >> 44) goto no;
	e = -ENOMEM;
	b = kmalloc(sizeof(*b));
	o = kmalloc(sizeof(*o));
	if (!o || !b) { kfree(o); o = NULL; goto no; }
	memset(o, 0, sizeof(*o));
	o->npages = (uint32_t)(size / PAGE_SIZE);
	o->pages = kmalloc(o->npages * sizeof(*o->pages));
	if (!o->pages) goto no;
	memset(o->pages, 0, o->npages * sizeof(*o->pages));
	o->size = size;
	o->refcount = 1;
	o->card = fp->card;
	o->uses = o->use0;
	o->cap_uses = sizeof(o->use0) / sizeof(o->use0[0]);
	e = (int)nvk_enter(pages_deep, (long)o, (long)r->dev, (long)m);
	if (e) goto no;
	work_init(&b->w, buffer_free);
	b->dev = r->dev;
	b->m = m;
	b->sem = NULL;
	o->priv = b;
	mutex_lock(&drm_lock);
	e = drm_gem_handle_new(fp, o, handle);
	drm_gem_put(o);                         /* the handle holds it now */
	mutex_unlock(&drm_lock);
	return e;
no:
	nvk_enter(free_deep, (long)r->dev, (long)m, 0);
	if (o) kfree(o->pages);
	kfree(o);
	kfree(b);
	return e;
}

static long import_deep(long a, long b, long c)
{
	const import_t *p = (const import_t *)b;
	(void)c;
	return (long)kms.importMemory((struct NvKmsKapiDevice *)a, p->mem_size, p->params, p->params_size);
}
static int do_import(drm_filep_t *fp, void *d)
{
	render_t *r = (render_t *)fp->card;
	import_t *p = d;
	int e = started(r);
	if (e) return e;
	struct NvKmsKapiMemory *m = (struct NvKmsKapiMemory *)nvk_enter(import_deep, (long)r->dev, (long)p, 0);
	return m ? gem_new(fp, m, p->mem_size, &p->handle) : -EINVAL;
}

static long alloc_deep(long a, long b, long c)
{
	render_t *r = (render_t *)a;
	alloc_t *p = (alloc_t *)b;
	(void)c;
	struct NvKmsKapiAllocateMemoryParams q = {
		.layout = p->block_linear ? NvKmsSurfaceMemoryLayoutBlockLinear : NvKmsSurfaceMemoryLayoutPitch,
		.type = p->flags & NO_SCANOUT ? NVKMS_KAPI_ALLOCATION_TYPE_OFFSCREEN : NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT,
		.size = p->size, .useVideoMemory = r->info.caps.hasVideoMemory != 0, .compressible = &p->compressible,
	};
	struct NvKmsKapiMemory *m = kms.allocateMemory(r->dev, &q);
	if (!m && p->flags & NO_SCANOUT) {
		q.useVideoMemory = NV_FALSE;
		m = kms.allocateMemory(r->dev, &q);
	}
	return (long)m;
}
static int do_alloc(drm_filep_t *fp, void *d)
{
	render_t *r = (render_t *)fp->card;
	alloc_t *p = d;
	if (p->pad0 || p->pad1) return -EINVAL;
	int e = started(r);
	if (e) return e;
	struct NvKmsKapiMemory *m = (struct NvKmsKapiMemory *)nvk_enter(alloc_deep, (long)r, (long)p, 0);
	if (!m) {
		frees_wait();
		m = (struct NvKmsKapiMemory *)nvk_enter(alloc_deep, (long)r, (long)p, 0);
	}
	return m ? gem_new(fp, m, p->size, &p->handle) : -EINVAL;
}

typedef struct { const render_t *r; const drm_gem_t *o; const export_t *p; } exporting_t;
static long export_deep(long a, long b, long c)
{
	const exporting_t *x = (const exporting_t *)a;
	(void)b; (void)c;
	return kms.exportMemory(x->r->dev, mem_of(x->o), x->p->params, x->p->params_size) ? 0 : -EINVAL;
}
static int do_export(drm_filep_t *fp, void *d)
{
	const export_t *p = d;
	if (p->pad) return -EINVAL;
	mutex_lock(&drm_lock);
	drm_gem_t *o = drm_gem_lookup(fp, p->handle);
	if (o && (!o->priv || !mem_of(o))) o = NULL;             /* another card's, a dumb buffer, a semaphore: no memory of the core's */
	drm_gem_get(o);
	mutex_unlock(&drm_lock);
	if (!o) return -EINVAL;
	exporting_t x = { (render_t *)fp->card, o, p };
	int e = (int)nvk_enter(export_deep, (long)&x, 0, 0);
	mutex_lock(&drm_lock);
	drm_gem_put(o);
	mutex_unlock(&drm_lock);
	return e;
}

static long window_deep(long a, long b, long c)
{
	void *at = NULL;
	(void)c;
	const struct NvKmsKapiMemory *m = (const struct NvKmsKapiMemory *)b;
	if (!kms.isContiguous(m) && !((const render_t *)a)->info.caps.contiguousPhysicalMappings) return 0;
	return kms.mapMemory(((const render_t *)a)->dev, m, NVKMS_KAPI_MAPPING_TYPE_USER, &at) ? (long)at : 0;
}
static int do_offset(drm_filep_t *fp, void *d)
{
	offset_t *p = d;
	render_t *r = (render_t *)fp->card;
	int e = 0;
	mutex_lock(&drm_lock);
	drm_gem_t *o = drm_gem_lookup(fp, p->handle);
	if (o && o->priv && !o->import && !mem_of(o)) o = NULL;
	drm_gem_get(o);
	mutex_unlock(&drm_lock);
	if (!o) return -EINVAL;
	/* Its window in the card's memory, until the buffer goes. Nobody reads the pages of
	 * such a buffer before it has an offset. */
	mutex_lock(&r->lock);
	if (o->io && !o->import && !o->pages[0]) {
		uint64_t at = (uint64_t)nvk_enter(window_deep, (long)r, (long)mem_of(o), 0);
		if (!at) {              /* closed buffers may have the room still */
			frees_wait();
			at = (uint64_t)nvk_enter(window_deep, (long)r, (long)mem_of(o), 0);
		}
		const nv_aperture_t *all = r->gpu->nv.fb;
		uint64_t size = (uint64_t)o->npages * PAGE_SIZE;
		if (!at || at & (PAGE_SIZE - 1) || at < all->cpu_address || size > all->size ||
		    at - all->cpu_address > all->size - size) e = -ENOMEM;
		else for (uint32_t i = o->npages; i--; ) o->pages[i] = at + (uint64_t)i * PAGE_SIZE;
	}
	mutex_unlock(&r->lock);
	mutex_lock(&drm_lock);
	if (!e) p->offset = drm_gem_mmap_offset(o);
	drm_gem_put(o);
	mutex_unlock(&drm_lock);
	return e;
}

/* ---- fences: fence.c ---- */

typedef struct { uint32_t sem, timeout_ms; uint64_t value; int32_t fd; uint32_t pad; } fence_new_t;
typedef struct { uint32_t sem; int32_t fd; uint64_t from, to; } fence_wait_t;
typedef struct { uint32_t handle, sem, timeout_ms, shared; uint64_t value; } fence_attach_t;
typedef struct { uint32_t sem, syncobj; uint64_t value, point; } fence_point_t;
typedef struct { uint32_t syncobj; int32_t fd; uint64_t point; } point_fd_t;

static int do_sem(drm_filep_t *fp, void *d)
{
	render_t *r = (render_t *)fp->card;
	nvk_sem_new_t *p = d;
	int e = started(r);
	if (e) return e;
	uint64_t stride = r->info.caps.semsurf.stride;
	if (!stride) return -EOPNOTSUPP;
	nvk_sem_t *s = nvk_sem_new(&kms, r->dev, stride, r->info.caps.semsurf.maxSubmittedOffset, p);
	if (!s) return -EINVAL;
	drm_gem_t *o = kmalloc(sizeof(*o));
	buffer_t *b = kmalloc(sizeof(*b));
	if (!o || !b) { kfree(o); kfree(b); nvk_sem_close(s); return -ENOMEM; }
	memset(o, 0, sizeof(*o));
	memset(b, 0, sizeof(*b));
	b->sem = s;
	o->refcount = 1;
	o->card = fp->card;
	o->uses = o->use0;
	o->cap_uses = sizeof(o->use0) / sizeof(o->use0[0]);
	o->priv = b;
	mutex_lock(&drm_lock);
	e = drm_gem_handle_new(fp, o, &p->handle);
	drm_gem_put(o);
	mutex_unlock(&drm_lock);
	return e;
}
/* the semaphore behind a handle, held; NULL: none. Under drm_lock */
static nvk_sem_t *sem_of(drm_filep_t *fp, uint32_t handle)
{
	const drm_gem_t *o = drm_gem_lookup(fp, handle);
	nvk_sem_t *s = o && !o->import && o->priv ? ((buffer_t *)o->priv)->sem : NULL;
	if (s) nvk_sem_get(s);
	return s;
}
static nvk_sem_t *sem_find(drm_filep_t *fp, uint32_t handle)
{
	mutex_lock(&drm_lock);
	nvk_sem_t *s = sem_of(fp, handle);
	mutex_unlock(&drm_lock);
	return s;
}
static int do_fence(drm_filep_t *fp, void *d)
{
	fence_new_t *p = d;
	nvk_sem_t *s = p->pad ? NULL : sem_find(fp, p->sem);
	if (!s) return -EINVAL;
	drm_fence_t *f = nvk_sem_point(s, p->value, p->timeout_ms);
	nvk_sem_put(s);
	if (!f) return -ENOMEM;
	int fd = drm_fence_fd(f);
	drm_fence_put(f);
	if (fd < 0) return fd;
	p->fd = fd;
	return 0;
}
static int do_fence_wait(drm_filep_t *fp, void *d)
{
	const fence_wait_t *p = d;
	if (p->from >= p->to) return -EINVAL;
	nvk_sem_t *s = sem_find(fp, p->sem);
	drm_fence_t *f = s ? drm_fence_from_fd(p->fd) : NULL;
	int e = f ? nvk_sem_after(s, f, p->from, p->to) : -EINVAL;
	if (f) drm_fence_put(f);
	if (s) nvk_sem_put(s);
	return e;
}
static int do_fence_attach(drm_filep_t *fp, void *d)
{
	const fence_attach_t *p = d;
	mutex_lock(&drm_lock);
	drm_gem_t *o = drm_gem_lookup(fp, p->handle);
	nvk_sem_t *s = o ? sem_of(fp, p->sem) : NULL;
	int e = s ? drm_gem_use_reserve(o) : -EINVAL;
	drm_fence_t *f = e ? NULL : nvk_sem_point(s, p->value, p->timeout_ms);
	if (f) drm_gem_use(o, f, !p->shared);
	mutex_unlock(&drm_lock);
	if (s) nvk_sem_put(s);
	if (!f) return e ? e : -ENOMEM;
	drm_fence_put(f);
	return 0;
}
static int do_fence_point(drm_filep_t *fp, void *d)
{
	const fence_point_t *p = d;
	nvk_sem_t *s = sem_find(fp, p->sem);
	drm_fence_t *f = s ? nvk_sem_point(s, p->value, 0) : NULL;
	if (s) nvk_sem_put(s);
	if (!f) return s ? -ENOMEM : -EINVAL;
	mutex_lock(&drm_lock);
	drm_syncobj_t *y = drm_syncobj_find(fp, p->syncobj);
	int e = y ? drm_syncobj_attach(y, p->point, f) : -ENOENT;
	mutex_unlock(&drm_lock);
	drm_fence_put(f);
	return e;
}
static int do_point_fd(drm_filep_t *fp, void *d)
{
	point_fd_t *p = d;
	mutex_lock(&drm_lock);
	drm_syncobj_t *y = drm_syncobj_find(fp, p->syncobj);
	drm_fence_t *f = y ? drm_syncobj_fence(y, p->point) : NULL;
	mutex_unlock(&drm_lock);
	if (!f) return y ? -EINVAL : -ENOENT;
	int fd = drm_fence_fd(f);
	drm_fence_put(f);
	if (fd < 0) return fd;
	p->fd = fd;
	return 0;
}

/* ---- questions ---- */

static int do_info(drm_filep_t *fp, void *d)
{
	render_t *r = (render_t *)fp->card;
	int e = started(r);
	if (e) return e;
	*(info_t *)d = (info_t){
		.gpu_id = r->gpu->nv.gpu_id, .mig_device = NO_MIG_DEVICE, .primary = (uint32_t)fp->card->minor,
		.supports_alloc = 1, .page_kind = r->info.caps.genericPageKind,
		.kind_generation = r->info.caps.genericPageKind == 6 ? 2 : 0, .sector_layout = 1,
		.sync_fd = r->info.caps.semsurf.stride != 0, .semsurf = r->info.caps.semsurf.stride != 0,
	};
	return 0;
}
static int do_identify(drm_filep_t *fp, void *d)
{
	identify_t *p = d;
	const drm_gem_t *o = drm_gem_lookup(fp, p->handle);
	p->type = !o ? TYPE_UNKNOWN : o->import ? TYPE_DMABUF : o->priv && mem_of(o) ? TYPE_NVKMS : TYPE_UNKNOWN;
	return 0;
}
static int do_unique(drm_filep_t *fp, void *d)
{
	static uint64_t last;
	if (!fp->driver_priv) fp->driver_priv = (void *)(uintptr_t)++last;   /* a number, no address */
	((unique_t *)d)->id = (uint64_t)(uintptr_t)fp->driver_priv;
	return 0;
}
static int do_dmabuf(drm_filep_t *fp, void *d) { (void)d; return started((render_t *)fp->card); }

/* The card's own heads and connectors, as the core has them. Where none is wired out (a laptop whose
 * every output is the other card's) one of no kind stands for the way over that card. */
static long types_deep(long a, long b, long c)
{
	const render_t *r = (const render_t *)a;
	uint8_t *types = (uint8_t *)b;
	for (NvU32 i = 0; i < (NvU32)c; i++) {
		struct NvKmsKapiConnectorInfo info;
		memset(&info, 0, sizeof(info));
		types[i] = DRM_MODE_CONNECTOR_Unknown;
		if (!kms.getConnectorInfo(r->dev, r->info.connectorHandles[i], &info)) continue;
		switch (info.type) {
		case NVKMS_CONNECTOR_TYPE_DP:    types[i] = DRM_MODE_CONNECTOR_DisplayPort; break;
		case NVKMS_CONNECTOR_TYPE_HDMI:  types[i] = DRM_MODE_CONNECTOR_HDMIA; break;
		case NVKMS_CONNECTOR_TYPE_USBC:  types[i] = DRM_MODE_CONNECTOR_USB; break;
		case NVKMS_CONNECTOR_TYPE_DVI_I: types[i] = DRM_MODE_CONNECTOR_DVII; break;
		case NVKMS_CONNECTOR_TYPE_DVI_D: types[i] = DRM_MODE_CONNECTOR_DVID; break;
		case NVKMS_CONNECTOR_TYPE_VGA:   types[i] = DRM_MODE_CONNECTOR_VGA; break;
		case NVKMS_CONNECTOR_TYPE_LVDS:  types[i] = DRM_MODE_CONNECTOR_LVDS; break;
		default: break;
		}
	}
	return 0;
}
static int heads(drm_card_t *card, uint32_t *crtcs, uint32_t *outputs, uint8_t *types)
{
	render_t *r = (render_t *)card;
	int e = started(r);
	if (e) return e;
	*crtcs = r->info.numHeads < 1 ? 1 : r->info.numHeads > DRM_HEADS ? DRM_HEADS : r->info.numHeads;
	*outputs = r->info.numConnectors > DRM_HEADS ? DRM_HEADS : r->info.numConnectors;
	if (*outputs) return (int)nvk_enter(types_deep, (long)r, (long)types, (long)*outputs);
	*outputs = 1;
	types[0] = DRM_MODE_CONNECTOR_VIRTUAL;
	return 0;
}

/* What is missing here answers EINVAL, as from an older nvidia-drm: the fences before semaphore surfaces, screens, a program's own memory. */
#define D(st, fl, f) { sizeof(st), F_RENDER | (fl), f }
static const drm_ioctl_desc_t ioctls[] = {
	[0x01] = D(import_t, F_NOLOCK, do_import),
	[0x03] = D(info_t, F_NOLOCK, do_info),
	[0x09] = D(export_t, F_NOLOCK, do_export),
	[0x0a] = D(offset_t, F_NOLOCK, do_offset),
	[0x0b] = D(alloc_t, F_NOLOCK, do_alloc),
	[0x0e] = D(identify_t, 0, do_identify),
	[0x0f] = { 0, F_RENDER | F_NOLOCK, do_dmabuf },
	[0x14] = D(nvk_sem_new_t, F_NOLOCK, do_sem),
	[0x15] = D(fence_new_t, F_NOLOCK, do_fence),
	[0x16] = D(fence_wait_t, F_NOLOCK, do_fence_wait),
	[0x17] = D(fence_attach_t, F_NOLOCK, do_fence_attach),
	[0x18] = D(unique_t, 0, do_unique),
	[0x1d] = D(fence_point_t, F_NOLOCK, do_fence_point),
	[0x1e] = D(point_fd_t, F_NOLOCK, do_point_fd),
};
static const drm_driver_t driver = { .ioctls = ioctls, .nioctls = sizeof(ioctls) / sizeof(ioctls[0]), .heads = heads, .gem_free = gem_free };

/* the modeset core is up */
void nvk_render_start(void)
{
	if (!nvKmsKapiGetFunctionsTableInternal(&kms)) { kprintf(KERN_ERR "nvidia-drm: not this version of the core\n"); return; }
	workq_start(&frees, "nv_free", 1);
	nvk_sem_start();
	for (int i = 0; i < NVK_MAX_GPUS; i++) {
		nvk_gpu_t *g = nvk_gpus[i];
		render_t *r = g && g->minor >= 0 ? kmalloc(sizeof(*r)) : NULL;
		if (!r) continue;
		memset(r, 0, sizeof(*r));
		r->lock = (mutex_t)MUTEX_INIT;
		r->gpu = g;
		r->card = (drm_card_t){ .drv = &driver, .name = "nvidia-drm", .desc = "NVIDIA DRM driver", .bus = g->bus, .dev = g->dev,
		                        .fn = g->fn, .mode = 0600, .may_open = nvk_may_open };
		unsigned v[3] = { 0 };
		const char *s = NV_VERSION_STRING;
		for (int k = 0; *s && k < 3; s++) { if (*s == '.') k++; else v[k] = v[k] * 10 + (unsigned)(*s - '0'); }
		r->card.version_major = v[0];
		r->card.version_minor = v[1];
		r->card.version_patch = v[2];
		if (drm_card_add(&r->card)) kprintf(KERN_ERR "nvidia-drm: no node for %02x:%02x.%x\n", g->bus, g->dev, g->fn);
	}
}
