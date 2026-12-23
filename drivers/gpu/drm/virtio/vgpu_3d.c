/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * virtio-gpu: 3D (virgl).
 *
 * A program's Mesa turns OpenGL into a stream of commands that the host's GPU
 * runs. The kernel does not read the stream, it moves it (EXECBUFFER), and it moves
 * pixels and vertices between a buffer's pages and the host's copy of the buffer
 * (TRANSFER_*). Two things keep programs apart: every open file that draws has a
 * context at the host, and a stream can only name buffers that were attached to
 * its context, which happens when the file gets a handle to them.
 *
 * Nothing here waits for the host, except WAIT and an in-fence from elsewhere: a
 * command goes into the queue, its fence onto the buffers it touches, and the call
 * returns. What the host refuses shows up as a failed fence.
 *
 * What a program sends is checked here as far as it concerns this kernel (lengths,
 * handles, a transfer's place in the buffer); the host checks it again.
 *
 * Interface: Linux's virtgpu_drm.h. Without 3D at the host (QEMU's plain
 * virtio-gpu), or with virtio_gpu.virgl=off, none of this is offered and Mesa draws
 * in software.
 */
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <asm/mmu.h>
#include "vgpu.h"

#ifdef __x86_64__

#define V vgpu

typedef struct { uint64_t offset; uint32_t handle, pad; } vg_map_t;
typedef struct { uint32_t flags, size; uint64_t command, bo_handles; uint32_t num_bo_handles; int32_t fence_fd; uint32_t ring_idx, pad; } vg_exec_t;
typedef struct { uint64_t param, value; } vg_getparam_t;
typedef struct {
	uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags;
	uint32_t bo_handle, res_handle, size, stride;
} vg_create_t;
typedef struct { uint32_t bo_handle, res_handle, size, blob_mem; } vg_info_t;
typedef struct { uint32_t bo_handle; box_t box; uint32_t level, offset, stride, layer_stride; } vg_xfer_t;
typedef struct { uint32_t handle, flags; } vg_wait_t;
typedef struct { uint32_t id, version; uint64_t addr; uint32_t size, pad; } vg_caps_t;
_Static_assert(sizeof(vg_map_t) == 16 && sizeof(vg_exec_t) == 40 && sizeof(vg_create_t) == 56 && sizeof(vg_info_t) == 16 &&
               sizeof(vg_xfer_t) == 44 && sizeof(vg_wait_t) == 8 && sizeof(vg_caps_t) == 24, "virtgpu uAPI sizes");

#define EXEC_FENCE_IN    1
#define EXEC_FENCE_OUT   2
#define WAIT_NOWAIT      1
#define WAIT_MAX_NS      15000000000ULL    /* as Linux: then EBUSY */
#define PARAM_3D         1
#define PARAM_CAPS_FIX   2
#define PARAM_BLOB       3
#define PARAM_HOST_VISIBLE 4
#define PARAM_CROSS_DEVICE 5
#define PARAM_CTX_INIT   6
#define PARAM_CAPSET_IDS 7
#define TEXTURE_3D       3                 /* the target whose layers shrink with the level */
#define MAX_HANDLES      65536             /* in one submission; as many as a file can have */

/* ── contexts ─────────────────────────────────────────────────── */

typedef struct { uint32_t id; } vctx_t;    /* fp->driver_priv */

static int res_cmd(uint32_t type, uint32_t ctx, uint32_t res)
{
	vcmd_t *c = vgpu_get(0);
	if (!c) return -EIO_;
	*(res_cmd_t *)c->req = (res_cmd_t){ { .type = type, .ctx = ctx }, res, 0 };
	return vgpu_send(c, sizeof(res_cmd_t), NULL);
}

/* this file's context, made on first use; NULL: no memory. Under drm_lock. */
static vctx_t *context(drm_filep_t *fp)
{
	vctx_t *x = fp->driver_priv;
	if (x) return x;
	uint32_t id = vgpu_id();
	x = id ? kmalloc(sizeof(*x)) : NULL;
	vcmd_t *c = x ? vgpu_get(0) : NULL;
	if (!c) { vgpu_id_free(id); kfree(x); return NULL; }
	x->id = id;
	ctx_create_t *r = (ctx_create_t *)c->req;
	r->h = (hdr_t){ .type = CTX_CREATE, .ctx = id };
	const char *name = task_current()->name;
	uint32_t n = 0;
	while (n < 15 && name[n]) { r->name[n] = name[n]; n++; }
	r->nlen = n;
	vgpu_send(c, sizeof(*r), NULL);
	fp->driver_priv = x;
	for (uint32_t i = 0; i < fp->nhandles; i++) {      /* what it could name before it drew */
		vbo_t *b = fp->handles[i] ? fp->handles[i]->priv : NULL;
		if (b) res_cmd(CTX_ATTACH_RESOURCE, id, b->id);
	}
	return x;
}

static void id_back(vcmd_t *c) { vgpu_id_free((uint32_t)(uintptr_t)c->arg); }

static void file_close(drm_filep_t *fp)
{
	vctx_t *x = fp->driver_priv;
	if (!x) return;
	fp->driver_priv = NULL;                /* the host detaches its buffers itself */
	vcmd_t *c = vgpu_get(0);
	if (c) {
		*(hdr_t *)c->req = (hdr_t){ .type = CTX_DESTROY, .ctx = x->id };
		c->done = id_back;
		c->arg = (void *)(uintptr_t)x->id;
		vgpu_send(c, sizeof(hdr_t), NULL);
		vgpu_ring();
	}
	kfree(x);
}

/* Programs name buffers to the host by number, in streams the kernel does not read, and
 * one number the context has not been given ends all its drawing. So a buffer is the
 * host's from its first handle on, keeps its number, and every handle binds it to the
 * context of the file. */
static int handle_open(drm_filep_t *fp, uint32_t h, drm_gem_t *o)
{
	(void)h;
	if (!o->priv && o->stride) {           /* a dumb buffer, just made */
		int e = vgpu_dumb(o, o->stride / 4, (uint32_t)(o->size / o->stride));
		if (e == -ENOMEM_) return e;       /* -EINVAL_, 64 bits a pixel and very wide: never the host's */
	}
	vctx_t *x = fp->driver_priv;
	vbo_t *b = o->priv;
	return x && b ? res_cmd(CTX_ATTACH_RESOURCE, x->id, b->id) : 0;
}

static void handle_close(drm_filep_t *fp, uint32_t h, drm_gem_t *o)
{
	vctx_t *x = fp->driver_priv;
	vbo_t *b = o->priv;
	if (!x || !b) return;
	if (o->name)                           /* opened by name: this file may have it twice */
		for (uint32_t i = 0; i < fp->nhandles; i++) if (fp->handles[i] == o && i + 1 != h) return;
	res_cmd(CTX_DETACH_RESOURCE, x->id, b->id);
}

/* ── buffers ──────────────────────────────────────────────────── */

static int ioc_create(drm_filep_t *fp, void *d)
{
	vg_create_t *a = d;
	if (!context(fp)) return -ENOMEM_;
	drm_gem_t *o = drm_gem_alloc(a->size ? ((uint64_t)a->size + 4095) & ~4095ULL : 4096);
	if (!o) return -ENOMEM_;
	vbo_t *b = kmalloc(sizeof(*b));
	vcmd_t *c = b ? vgpu_get(0) : NULL;
	uint32_t id = c ? vgpu_id() : 0, h;
	if (!id) {
		if (c) vgpu_put(c);
		kfree(b);
		drm_gem_put(o);
		return -ENOMEM_;
	}
	*b = (vbo_t){ .id = id, .is3d = 1, .target = a->target, .w = a->width, .h = a->height, .depth = a->depth,
	              .layers = a->array_size, .last_level = a->last_level };
	*(create3d_t *)c->req = (create3d_t){ { .type = RESOURCE_CREATE_3D }, id, a->target, a->format, a->bind,
	              a->width, a->height, a->depth, a->array_size, a->last_level, a->nr_samples, a->flags, 0 };
	vgpu_send(c, sizeof(create3d_t), NULL);
	o->priv = b;                           /* from here on it goes back through vgpu_gem_free */
	V.nres++;
	int e = vgpu_attach_backing(id, o->pages, o->npages, 0, 0);
	if (!e) e = drm_gem_handle_new(fp, o, &h);
	drm_gem_put(o);
	if (e) return e;
	a->bo_handle = h;
	a->res_handle = id;
	return 0;
}

static int ioc_map(drm_filep_t *fp, void *d)
{
	vg_map_t *a = d;
	drm_gem_t *o = drm_gem_lookup(fp, a->handle);
	if (!o) return -ENOENT_;
	a->offset = drm_gem_mmap_offset(o);
	return 0;
}

static int ioc_info(drm_filep_t *fp, void *d)
{
	vg_info_t *a = d;
	drm_gem_t *o = drm_gem_lookup(fp, a->bo_handle);
	if (!o) return -ENOENT_;
	vbo_t *b = o->priv;
	if (!b) return -EINVAL_;
	a->res_handle = b->id;
	a->size = (uint32_t)o->size;
	a->blob_mem = 0;
	return 0;
}

static uint32_t minify(uint32_t v, uint32_t level) { v = level < 32 ? v >> level : 0; return v ? v : 1; }

/* is the box inside that level of the buffer */
static int box_ok(const vbo_t *b, const box_t *x, uint32_t level)
{
	return level <= b->last_level &&
	       (uint64_t)x->x + x->w <= minify(b->w, level) && (uint64_t)x->y + x->h <= minify(b->h, level) &&
	       (uint64_t)x->z + x->d <= (b->target == TEXTURE_3D ? minify(b->depth, level) : b->layers);
}

static int transfer(drm_filep_t *fp, const vg_xfer_t *a, uint32_t type)
{
	drm_gem_t *o = drm_gem_lookup(fp, a->bo_handle);
	if (!o) return -ENOENT_;
	vbo_t *b = o->priv;
	if (!b || a->stride || a->layer_stride || a->offset >= o->size || !box_ok(b, &a->box, a->level)) return -EINVAL_;
	vctx_t *x = context(fp);
	if (!x || drm_gem_use_reserve(o)) return -ENOMEM_;
	drm_fence_t *f = vgpu_fence();
	vcmd_t *c = f ? vgpu_get(0) : NULL;
	if (!c) { drm_fence_put(f); return -ENOMEM_; }
	*(xfer3d_t *)c->req = (xfer3d_t){ { .type = type, .ctx = x->id }, a->box, a->offset, b->id, a->level, 0, 0 };
	vgpu_send(c, sizeof(xfer3d_t), f);
	drm_gem_use(o, f, 1);
	drm_fence_put(f);
	vgpu_ring();
	return 0;
}

static int ioc_to_host(drm_filep_t *fp, void *d)   { return transfer(fp, d, TRANSFER_TO_HOST_3D); }
static int ioc_from_host(drm_filep_t *fp, void *d) { return transfer(fp, d, TRANSFER_FROM_HOST_3D); }

int vgpu_fetch(drm_gem_t *o, uint32_t w, uint32_t h)
{
	vbo_t *b = o->priv;
	box_t all = { 0, 0, 0, w, h, 1 };
	if (!b || !b->is3d) return 0;          /* its pages are the picture */
	if (!box_ok(b, &all, 0)) return -EINVAL_;
	vcmd_t *c = vgpu_get(0);
	if (!c) return -EIO_;
	*(xfer3d_t *)c->req = (xfer3d_t){ { .type = TRANSFER_FROM_HOST_3D }, all, 0, b->id, 0, 0, 0 };
	return vgpu_call(c, sizeof(xfer3d_t), NULL, 0);
}

/* without drm_lock: it sleeps */
static int ioc_wait(drm_filep_t *fp, void *d)
{
	vg_wait_t *a = d;
	drm_fence_t *f = NULL;
	if (mutex_lock_killable(&drm_lock)) return -EINTR_;
	drm_gem_t *o = drm_gem_lookup(fp, a->handle);
	int e = o ? drm_gem_fence(o, 1, &f) : -ENOENT_;
	mutex_unlock(&drm_lock);
	if (e || !f) return e;
	if (a->flags & WAIT_NOWAIT) {
		if (!drm_fence_done(f)) vgpu_reap();       /* nobody waits, so no interrupt told us yet */
		e = drm_fence_done(f) ? 0 : -EBUSY_;
	} else {
		e = drm_fence_wait(f, drm_now_ns() + WAIT_MAX_NS);
		if (e == -ETIME_) e = -EBUSY_;
	}
	drm_fence_put(f);
	return e;
}

/* ── a command stream ─────────────────────────────────────────── */

/* under drm_lock: the buffers it names, and room for its fence on each */
static int claim(drm_filep_t *fp, const uint32_t *hs, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		drm_gem_t *o = drm_gem_lookup(fp, hs[i]);
		if (!o) return -ENOENT_;
		if (drm_gem_use_reserve(o)) return -ENOMEM_;
	}
	return 0;
}

/* without drm_lock: it copies from the program and may sleep for a fence */
static int ioc_exec(drm_filep_t *fp, void *d)
{
	vg_exec_t *a = d;
	if ((a->flags & ~(uint32_t)(EXEC_FENCE_IN | EXEC_FENCE_OUT)) || a->num_bo_handles > MAX_HANDLES || a->size > VCMD_MAX_PAYLOAD) return -EINVAL_;
	if (a->flags & EXEC_FENCE_IN) {
		drm_fence_t *in = drm_fence_from_fd(a->fence_fd);
		if (!in) return -EINVAL_;
		int w = drm_fence_on(in, V.tl.ctx) ? 0 : drm_fence_wait(in, DRM_FENCE_FOREVER);     /* ours: the queue keeps the order */
		drm_fence_put(in);
		if (w) return w;
	}
	uint32_t few[64], n = a->num_bo_handles, *hs = n > 64 ? kmalloc(n * sizeof(*hs)) : few;
	drm_fence_t *f = vgpu_fence();
	vpayload_t stream = { .n = 0 };
	vcmd_t *c = NULL;
	int e = -ENOMEM_, fd = -1;
	if (!hs || !f) goto out;
	e = -EFAULT_;
	if (n && copy_from_user(hs, (void *)(uintptr_t)a->bo_handles, n * sizeof(*hs))) goto out;
	e = vgpu_payload_read(&stream, a->command, a->size);
	if (e) goto out;
	if (mutex_lock_killable(&drm_lock)) { e = -EINTR_; goto out; }
	vctx_t *x = context(fp);
	e = x ? claim(fp, hs, n) : -ENOMEM_;
	if (!e && !(c = vgpu_get(0))) e = -EIO_;
	if (!e && (a->flags & EXEC_FENCE_OUT)) {
		fd = drm_fence_fd(f);
		if (fd < 0) { e = fd; vgpu_put(c); }
	}
	if (!e) {
		*(submit_t *)c->req = (submit_t){ { .type = SUBMIT_3D, .ctx = x->id }, a->size, 0 };
		vgpu_payload_add(c, &stream);
		vgpu_send(c, sizeof(submit_t), f);
		/* the stream does not say what it writes: all of them, as far as we know */
		for (uint32_t i = 0; i < n; i++) drm_gem_use(drm_gem_lookup(fp, hs[i]), f, 1);
	}
	mutex_unlock(&drm_lock);
	if (!e) vgpu_ring();
	if (!e && fd >= 0) a->fence_fd = fd;
out:
	vgpu_payload_free(&stream);
	drm_fence_put(f);
	if (hs != few) kfree(hs);
	return e;
}

/* ── what the host can do ─────────────────────────────────────── */

/* Mesa asks for them when a program starts; the host's answers do not change. Once, under drm_lock. */
static void capsets_load(void)
{
	static int loaded;
	if (loaded) return;
	loaded = 1;
	for (uint32_t i = 0; i < V.ncapsets; i++) {
		vcmd_t *c = vgpu_get(0);
		capset_info_resp_t in;
		if (!c) return;
		*(capset_info_t *)c->req = (capset_info_t){ H(GET_CAPSET_INFO), i, 0 };
		if (vgpu_call(c, sizeof(capset_info_t), &in, sizeof(in)) || !in.size || in.size > 4096 - sizeof(hdr_t)) continue;
		uint8_t *data = kmalloc(sizeof(hdr_t) + in.size);
		c = data ? vgpu_get(0) : NULL;
		if (!c) { kfree(data); return; }
		*(capset_t *)c->req = (capset_t){ H(GET_CAPSET), in.id, in.version };
		if (vgpu_call(c, sizeof(capset_t), data, (uint32_t)sizeof(hdr_t) + in.size)) { kfree(data); continue; }
		V.capset[i].id = in.id;
		V.capset[i].version = in.version;
		V.capset[i].size = in.size;
		V.capset[i].data = data + sizeof(hdr_t);
		if (in.id < 32) V.capset_ids |= 1u << in.id;
	}
}

static int ioc_getparam(drm_filep_t *fp, void *d)
{
	(void)fp;
	vg_getparam_t *a = d;
	uint32_t v = 0;
	switch (a->param) {
	case PARAM_3D:       v = 1; break;
	case PARAM_CAPS_FIX: v = 1; break;                 /* GET_CAPS copies no more than was asked for */
	case PARAM_BLOB: case PARAM_HOST_VISIBLE: case PARAM_CROSS_DEVICE: case PARAM_CTX_INIT: break;
	case PARAM_CAPSET_IDS: capsets_load(); v = V.capset_ids; break;
	default: return -EINVAL_;
	}
	return drm_give(a->value, &v, sizeof(v));          /* an int, whatever the header says */
}

static int ioc_get_caps(drm_filep_t *fp, void *d)
{
	(void)fp;
	vg_caps_t *a = d;
	if (!V.ncapsets) return -ENOSYS_;
	if (!a->size) return -EINVAL_;
	capsets_load();
	for (uint32_t i = 0; i < V.ncapsets; i++) {
		if (!V.capset[i].data || V.capset[i].id != a->id || a->version > V.capset[i].version) continue;
		return drm_give(a->addr, V.capset[i].data, a->size < V.capset[i].size ? a->size : V.capset[i].size);
	}
	return -EINVAL_;
}

/* ── the driver ───────────────────────────────────────────────── */

#define D(nr, st, fl, f) [nr] = { sizeof(st), F_RENDER | (fl), f }
static const drm_ioctl_desc_t ioctls[] = {
	D(0x1, vg_map_t,      0,        ioc_map),
	D(0x2, vg_exec_t,     F_NOLOCK, ioc_exec),
	D(0x3, vg_getparam_t, 0,        ioc_getparam),
	D(0x4, vg_create_t,   0,        ioc_create),
	D(0x5, vg_info_t,     0,        ioc_info),
	D(0x6, vg_xfer_t,     0,        ioc_from_host),
	D(0x7, vg_xfer_t,     0,        ioc_to_host),
	D(0x8, vg_wait_t,     F_NOLOCK, ioc_wait),
	D(0x9, vg_caps_t,     0,        ioc_get_caps),
	/* 0xa RESOURCE_CREATE_BLOB, 0xb CONTEXT_INIT: features we do not take; EINVAL, as Linux without them */
};

const drm_driver_t vgpu_driver = {
	.ioctls = ioctls, .nioctls = sizeof(ioctls) / sizeof(ioctls[0]),
	.close = file_close, .handle_open = handle_open, .handle_close = handle_close, .gem_free = vgpu_gem_free,
};

void vgpu_3d_probe(void)
{
	uint32_t n = ((volatile uint32_t *)V.vp.device)[3];       /* config: num_capsets */
	V.ncapsets = n < NCAPSETS ? n : NCAPSETS;
}

#endif
