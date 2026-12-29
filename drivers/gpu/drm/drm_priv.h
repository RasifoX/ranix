/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ranix DRM: shared state of the core (drm_core.c), syncobjs (drm_syncobj.c), KMS
 * (drm_kms.c) and the /sys tree (drm_sysfs.c). card0 (226:0) and renderD128
 * (226:128) are the one with the screen; other cards only draw (drm_card_t). What a hardware driver fills in is drm_display_t (its name
 * and version, the screen) and drm_driver_t (its ioctls and hooks); what it calls
 * is under "core" below, and drm_fence.h for the end of its work.
 */
#ifndef RANIX_DRM_PRIV_H
#define RANIX_DRM_PRIV_H

#include <uapi/types.h>
#include <kernel/vfs.h>
#include <kernel/sync.h>
#include <kernel/fb.h>
#include <kernel/time.h>
#include <kernel/device.h>
#include <kernel/work.h>
#include "drm_uapi.h"
#include "drm_fence.h"

#define DRM_MAJOR        226
#define DRM_MINOR_RENDER 128

#define EPERM_   1
#define E2BIG_   7
#define ENOENT_  2
#define EINTR_   4
#define EIO_     5
#define EBADF_   9
#define EAGAIN_  11
#define ENOMEM_  12
#define EACCES_  13
#define EFAULT_  14
#define EBUSY_   16
#define EEXIST_  17
#define ENODEV_  19
#define EINVAL_  22
#define ENOSPC_  28
#define ERANGE_  34
#define ENOTTY_  25
#define ENOSYS_  38
#define ETIME_   62
#define EOPNOTSUPP_ 95

/* Work the GPU has with a buffer, until its fence is done. */
typedef struct { drm_fence_t *f; int write; } drm_use_t;

/* A buffer: whole pages, not contiguous. Every handle, framebuffer, dma-buf fd,
 * mapping and the cursor hold one reference; a page a program has mapped has one of
 * its own too. */
typedef struct drm_gem {
	uint32_t  refcount;     /* under drm_lock */
	uint32_t  npages;
	uint64_t  size;
	uint64_t *pages;        /* physical addresses */
	uint64_t  mmap_off;     /* fake offset on the card fd, 0 = none yet */
	uint32_t  name;         /* flink name, 0 = none */
	uint64_t  ggtt;         /* display (GGTT) address while bound, 0 = unbound */
	uint32_t  gpu_seqno;    /* last GPU request that used it (0 = never) */
	uint32_t  caching;      /* i915 SET_CACHING value, kept for GET_CACHING */
	uint32_t  ggtt_slots;
	uint64_t  modifier;     /* its layout, for a framebuffer that names none (I915_GEM_SET_TILING); 0: linear */
	uint32_t  stride;       /* and the row length that goes with it; a dumb buffer's; 0: not known */
	struct drm_card *card;  /* whose it is, NULL: the one with the screen */
	struct drm_import *import;  /* the pages are another card's object's, held by this */
	uint8_t   io;           /* the pages are a card's memory, not RAM: mapped write-combined, never imported */
	void     *priv;         /* the driver's own state for it, freed in its gem_free */
	drm_use_t *uses, use0[2];   /* under drm_lock: at most one per timeline (drm_gem_use) */
	uint32_t  nuses, cap_uses;
	struct drm_gem *next;   /* named objects: flink lookup */
} drm_gem_t;

typedef struct drm_syncobj drm_syncobj_t;   /* drm_syncobj.c */

struct drm_filep;

/* An event waiting for its vblank, then in the file's read queue. */
typedef struct drm_pending {
	struct drm_pending *next;
	struct drm_filep   *file;
	uint64_t target;        /* vblank sequence it fires at */
	int      kind;          /* DRM_EVENT_* : how to stamp it */
	uint32_t len;
	union {
		struct drm_event                base;
		struct drm_event_vblank         vbl;
		struct drm_event_crtc_sequence  seq;
	} ev;
} drm_pending_t;

typedef struct drm_filep {
	int             render;         /* opened through renderD128 */
	drm_gem_t     **handles;        /* handle h is handles[h-1] */
	uint32_t        nhandles;
	uint32_t        free_from;      /* no free handle slot below this one */
	drm_syncobj_t **syncobjs;
	uint32_t        nsyncobjs;
	drm_pending_t  *evq, *evq_tail; /* under drm_ev_lock */
	uint32_t        ev_space;
	wait_queue_t    wq;
	int             universal_planes, atomic, stereo, aspect;
	uint32_t        magic;
	struct drm_card *card;          /* NULL: the one with the screen */
	void           *driver_priv;    /* i915: contexts, address space */
} drm_filep_t;

typedef struct drm_fb {
	uint32_t   id;
	uint32_t   refcount;
	drm_filep_t *owner;
	drm_gem_t *obj;
	uint32_t   width, height, pitch, offset, format, cpp;
	uint64_t   modifier;
	const struct drm_tiling *tiling;   /* NULL: linear rows */
	struct drm_fb *next, *old_next;    /* all of them; those to let go of when the flip lands */
	uint32_t   old_refs;               /* how many references that is, 0: not among them */
} drm_fb_t;

/* A layout of pixels that is not rows: tiles of w bytes by h rows, stored one after
 * the other, a row of tiles at a time. Inside a tile, columns of col bytes, each
 * from top to bottom (col == w: plain rows). Intel's X is { .., 512, 8, 512 }. */
typedef struct drm_tiling { uint64_t modifier; uint16_t w, h, col; } drm_tiling_t;

#define F_RENDER 1   /* allowed on the render node */
#define F_MASTER 2   /* only the master of the card */
#define F_NOLOCK 4   /* handler takes drm_lock itself */
#define F_CARD   8   /* card node only (KMS, dumb) */
#define DRM_COMMAND_BASE 0x40
#define DRM_COMMAND_END  0xA0

typedef int (*drm_ioctl_fn)(drm_filep_t *, void *);
typedef struct { uint16_t size; uint8_t flags; drm_ioctl_fn fn; } drm_ioctl_desc_t;

typedef struct drm_card drm_card_t;
#define DRM_HEADS 16
/* a hardware driver on top of the core (i915/, virtio/). The hooks are optional. */
typedef struct {
	const drm_ioctl_desc_t *ioctls;            /* indexed by nr - DRM_COMMAND_BASE */
	uint32_t nioctls;
	void (*close)(drm_filep_t *fp);           /* under drm_lock, before handles are dropped */
	int  (*handle_open)(drm_filep_t *fp, uint32_t handle, drm_gem_t *o);    /* under drm_lock: this file can name o from now on (created, imported, opened by name); not 0: no handle */
	void (*handle_close)(drm_filep_t *fp, uint32_t handle, drm_gem_t *o);   /* under drm_lock */
	const drm_tiling_t *tilings;              /* the layouts its buffers can have besides rows (o->modifier); a display back end need not take them */
	uint32_t ntilings;
	/* A card that draws, and whose outputs nothing here lights: how many heads it has, and its outputs' DRM connector
	 * types (at most DRM_HEADS of each). KMS names them, none connected: a compositor draws only with a card whose KMS
	 * has a CRTC, an encoder and a connector (libdrm's drmIsKMS). 0 or -errno; without drm_lock */
	int  (*heads)(drm_card_t *c, uint32_t *crtcs, uint32_t *outputs, uint8_t *types);
	void (*gem_free)(drm_gem_t *o);           /* the last reference is gone: call drm_gem_free_pages(o) once the device lets go of the pages, now or later, from any context */
} drm_driver_t;
extern const drm_driver_t *drm_drv;           /* of the card with the screen */

/* A card that draws and has no screen of ours: cardN and renderD(128+N), without KMS.
 * Its pictures reach a screen as dma-bufs that the other card imports. */
struct drm_card {
	const drm_driver_t *drv;
	const char *name, *desc;                  /* DRM_IOCTL_VERSION */
	uint32_t version_major, version_minor, version_patch;
	uint8_t  bus, dev, fn;
	uint16_t mode;                            /* of its nodes */
	int    (*may_open)(void);                 /* asked at every open besides the mode, which udev or a hand changes */
	int      minor;                           /* N, from drm_card_add */
	drm_filep_t *master;
	device_t node[2];
	char     base[64], devname[2][24];
};
int drm_card_add(drm_card_t *c);              /* stays for good; 0 or -errno */

extern mutex_t     drm_lock;
extern spinlock_t  drm_ev_lock;
extern drm_filep_t *drm_master;
extern char        drm_driver_name[16];

/* core */
drm_gem_t *drm_gem_lookup(drm_filep_t *fp, uint32_t handle);
void       drm_gem_get(drm_gem_t *o);
void       drm_gem_put(drm_gem_t *o);
int        drm_gem_handle_new(drm_filep_t *fp, drm_gem_t *o, uint32_t *handle);
drm_gem_t *drm_gem_alloc(uint64_t size);
void       drm_gem_free_pages(drm_gem_t *o);     /* for a driver's gem_free; any context */
/* The GPU's use of an object, under drm_lock. Before submitting: reserve room for
 * one more, so that nothing can fail after; after it: use(). Everybody who has to
 * wait (WAIT, a dma-buf's poll and sync ioctls, KMS) asks fence(). write: as for an
 * access that writes, which waits for readers too. */
int          drm_gem_use_reserve(drm_gem_t *o);
void         drm_gem_use(drm_gem_t *o, drm_fence_t *f, int write);
int          drm_gem_fence(drm_gem_t *o, int write, drm_fence_t **out);   /* 0 and a reference, *out NULL: idle; -ENOMEM */
int          drm_gem_busy(drm_gem_t *o, int write);
int          drm_gem_wait(drm_gem_t *o, int write, uint64_t end_ns);   /* without drm_lock, o held by the caller; as drm_fence_wait */
void      *drm_gem_vaddr(drm_gem_t *o, uint64_t off, uint64_t *avail);
uint64_t   drm_gem_mmap_offset(drm_gem_t *o);
struct vfs_file *drm_gem_file(drm_gem_t *o, uint64_t ino, int mode);   /* one of its own that holds it, for a mapping; mode: the O_ACCMODE bits it is mapped with; NULL: no memory */
/* syncobjs, under drm_lock. point 0: the binary payload, else a timeline point. */
drm_syncobj_t *drm_syncobj_find(drm_filep_t *fp, uint32_t h);
int          drm_syncobj_attach(drm_syncobj_t *s, uint64_t point, drm_fence_t *f);   /* takes its own reference; -ENOMEM (never for point 0) */
drm_fence_t *drm_syncobj_fence(drm_syncobj_t *s, uint64_t point);   /* a reference, NULL: nothing submitted there yet */
void         drm_syncobj_file_close(drm_filep_t *fp);
int        drm_anon_fd(vfs_fops_t *fops, void *priv, uint64_t ino, int flags);   /* a new fd on a nameless inode, or -errno */
int        drm_slot_grow(void ***arr, uint32_t *n);   /* a handle table, doubled */
/* A program's memory, in a call that holds drm_lock: never copy_*_user there. fetch
 * gives the lock up meanwhile, so it comes before anything is looked up; give keeps
 * what is to be written until the call is over (a bad address makes it end in EFAULT). */
int        drm_fetch(void *to, uint64_t from, size_t n);         /* 0, -EFAULT */
int        drm_give(uint64_t to, const void *from, size_t n);    /* 0, -ENOMEM */
int        drm_event_space_take(drm_filep_t *fp, uint32_t len);
void       drm_event_deliver(drm_pending_t *p);    /* under drm_ev_lock */
void       drm_event_free_unqueued(drm_pending_t *p);
uint64_t   drm_now_ns(void);
void       drm_sleep_ms(uint32_t ms);          /* task context */
void       drm_cache_flush(void *p, uint64_t len);   /* write CPU cache lines back for a non-snooping reader */
void       drm_gem_flush(drm_gem_t *o, uint64_t off, uint64_t len);

/* The firmware's framebuffer, as the loader handed it over. */
typedef struct { uint32_t w, h, pitch; uint8_t *mem; uint64_t size; } drm_fw_fb_t;

/* A display back end (i915/intel_display.c). Without one, KMS copies client
 * buffers into the firmware framebuffer and keeps a 60 Hz software vblank. */
typedef struct {
	const char *name, *desc;                   /* "i915", for DRM_IOCTL_VERSION */
	const char *sysfs_driver;                  /* driver link under /sys/bus */
	uint32_t version_major, version_minor, version_patch;   /* Linux's for this driver: Mesa goes by them */
	uint32_t conn_type, enc_type;
	int  (*vblank)(uint32_t *count, uint64_t *since_ns);   /* 0: no hardware counter */
	void (*wait_vblank_start)(void);           /* bounded */
	int  (*flip)(const drm_fb_t *fb, int async);   /* 0: the plane shows fb from the next vblank; async: from now on, if it can.
	                                            * Not 0: it cannot show this one (its layout, say). fb's picture is finished, or in_order has it */
	void (*flip_firmware)(void);               /* plane back on the firmware buffer */
	int  (*flip_landed)(void);                 /* the last flip is done: what it took off the screen may be drawn into; any context */
	int  async_flip;                           /* it can flip outside vblank: DRM_CAP_ASYNC_PAGE_FLIP */
	int  no_beam;                              /* no refresh of its own: a flip is done when the device has taken it,
	                                            * and the driver says so with drm_kms_flip_landed() */
	const drm_timeline_t *in_order;            /* flips and fetches go through the queue of this work and never overtake
	                                            * it: no wait for its fences. NULL: a flip waits for all of them */
	void (*release)(drm_gem_t *o);             /* object going away */
	void (*tick)(void);                        /* every 1 ms, interrupt context */
	int  (*debug)(char *o, int max);
	int  (*selftest)(void);
	const drm_driver_t *(*driver)(void);       /* GEM/execbuffer ioctls, or NULL */

	/* Optional, for a back end that owns its scanout (virtio_gpu.c) and so
	 * needs no firmware framebuffer. Coordinates are pixels, x2/y2 exclusive. */
	int  (*modes)(uint32_t *wh, int max);      /* sizes it can show (w, h pairs), preferred first */
	int  (*set_mode)(uint32_t w, uint32_t h, drm_fw_fb_t *fb);   /* 0: switched; fb is the new copy target */
	void (*damage)(drm_gem_t *o, int x1, int y1, int x2, int y2);   /* o (NULL: the copy target) changed there */
	int  (*fetch)(drm_gem_t *o, uint32_t w, uint32_t h);   /* the picture of a buffer the device draws in its own memory, into o's pages; sleeps */
	int  (*cursor)(drm_gem_t *o, uint32_t w, uint32_t h, uint32_t pitch, int32_t x, int32_t y);
	                                           /* 0: the hardware shows it (o NULL: hides it) */
	void (*cursor_move)(int32_t x, int32_t y);
	int  (*console)(int x1, int y1, int x2, int y2);   /* the kernel's text is in the copy target and changed there: put
	                                            * that on the screen, whatever is on it. Never sleeps; not 0: no room, again later */
} drm_display_t;
const drm_display_t *drm_display(void);         /* NULL: firmware framebuffer only */
const drm_display_t *intel_display_probe(const drm_fw_fb_t *fb, struct drm_mode_modeinfo *mode,
                                         uint64_t *frame_ns, int *can_flip);
/* virtio-gpu (virtio/virtio_gpu.c): fills fb with its own copy target and mode
 * with the preferred size; also points drm_pci_* at the device. */
const drm_display_t *virtio_gpu_probe(drm_fw_fb_t *fb, struct drm_mode_modeinfo *mode,
                                      uint64_t *frame_ns, int *can_flip);

const drm_driver_t *ranix_i915_mock(void);      /* CONFIG_DRM_I915_MOCK: the i915 ioctls without a card */

/* KMS (drm_kms.c) */
int  drm_kms_init(void);
void drm_kms_start(void);                      /* after it, once drm_drv is set */
void drm_kms_file_close(drm_filep_t *fp);
void drm_kms_gem_release(drm_gem_t *o);
void drm_kms_tick(void);
void drm_kms_flip_landed(void);     /* from a back end with no_beam: look at flip_landed() again; any context, no lock held */
int  drm_kms_mode_size(uint32_t *w, uint32_t *h);
int  drm_kms_modes(uint32_t *wh, int max);      /* the connector's sizes, preferred first */
int  drm_kms_connector_status(void);
uint32_t drm_kms_dpms(void);
int  drm_kms_hwflip(int set);       /* 0 copy, 1 flip, 2 flip and wait for the picture even if the device keeps the order; < 0: query */
int  drm_kms_async(void);           /* DRM_CAP_ASYNC_PAGE_FLIP */
int  drm_kms_debug(char *o);        /* one line, < 400 bytes */
int  drm_kms_selftest(void);
int  drm_kms_layouts_selftest(void);

int drm_ioctl_syncobj_create(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_destroy(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_handle_to_fd(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_fd_to_handle(drm_filep_t *fp, void *d);     /* these three without drm_lock */
int drm_ioctl_syncobj_wait(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_timeline_wait(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_reset(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_signal(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_timeline_signal(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_query(drm_filep_t *fp, void *d);
int drm_ioctl_syncobj_transfer(drm_filep_t *fp, void *d);

int drm_ioctl_getresources(drm_filep_t *fp, void *d);
int drm_ioctl_getcrtc(drm_filep_t *fp, void *d);
int drm_ioctl_setcrtc(drm_filep_t *fp, void *d);
int drm_ioctl_cursor(drm_filep_t *fp, void *d);
int drm_ioctl_cursor2(drm_filep_t *fp, void *d);
int drm_ioctl_getgamma(drm_filep_t *fp, void *d);
int drm_ioctl_setgamma(drm_filep_t *fp, void *d);
int drm_ioctl_getencoder(drm_filep_t *fp, void *d);
int drm_ioctl_getconnector(drm_filep_t *fp, void *d);
int drm_ioctl_getproperty(drm_filep_t *fp, void *d);
int drm_ioctl_setproperty(drm_filep_t *fp, void *d);
int drm_ioctl_getpropblob(drm_filep_t *fp, void *d);
int drm_ioctl_createpropblob(drm_filep_t *fp, void *d);
int drm_ioctl_destroypropblob(drm_filep_t *fp, void *d);
int drm_ioctl_getfb(drm_filep_t *fp, void *d);
int drm_ioctl_getfb2(drm_filep_t *fp, void *d);
int drm_ioctl_addfb(drm_filep_t *fp, void *d);
int drm_ioctl_addfb2(drm_filep_t *fp, void *d);
int drm_ioctl_rmfb(drm_filep_t *fp, void *d);
int drm_ioctl_closefb(drm_filep_t *fp, void *d);
int drm_ioctl_page_flip(drm_filep_t *fp, void *d);
int drm_ioctl_dirtyfb(drm_filep_t *fp, void *d);
int drm_ioctl_getplaneresources(drm_filep_t *fp, void *d);
int drm_ioctl_getplane(drm_filep_t *fp, void *d);
int drm_ioctl_setplane(drm_filep_t *fp, void *d);
int drm_ioctl_obj_getproperties(drm_filep_t *fp, void *d);
int drm_ioctl_obj_setproperty(drm_filep_t *fp, void *d);
int drm_ioctl_wait_vblank(drm_filep_t *fp, void *d);       /* called without drm_lock */
int drm_ioctl_crtc_get_sequence(drm_filep_t *fp, void *d);
int drm_ioctl_crtc_queue_sequence(drm_filep_t *fp, void *d);

/* drm_sysfs_root ("dev/char" or "class/drm") is declared in kernel/vfs.h, the boot
 * framebuffer in kernel/fb.h, kernel_ticks and mono_ns in kernel/time.h */
int drm_is_ready(void);
int drm_renders(void);                    /* the card with the screen draws: it has a render node */

/* PCI function of the display, for sysfs and the busid */
extern int     drm_pci_found;
extern uint8_t drm_pci_bus, drm_pci_dev, drm_pci_fn;

#endif
