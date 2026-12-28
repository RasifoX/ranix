/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * virtio-gpu, what its three files share: the wire format (virtio 1.3, 5.7), the
 * command queue (vgpu_queue.c), the screen (virtio_gpu.c) and 3D (vgpu_3d.c).
 */
#ifndef RANIX_VGPU_H
#define RANIX_VGPU_H

#include <drivers/virtio/virtio_pci.h>
#include "../drm_priv.h"

/* ── wire format ──────────────────────────────────────────────── */

#define VGPU_F_VIRGL         (1ULL << 0)   /* 3D: OpenGL command streams for virglrenderer */

#define GET_DISPLAY_INFO     0x0100
#define RESOURCE_CREATE_2D   0x0101
#define RESOURCE_UNREF       0x0102
#define SET_SCANOUT          0x0103
#define RESOURCE_FLUSH       0x0104
#define TRANSFER_TO_HOST_2D  0x0105
#define ATTACH_BACKING       0x0106
#define GET_CAPSET_INFO      0x0108
#define GET_CAPSET           0x0109
#define CTX_CREATE           0x0200
#define CTX_DESTROY          0x0201
#define CTX_ATTACH_RESOURCE  0x0202
#define CTX_DETACH_RESOURCE  0x0203
#define RESOURCE_CREATE_3D   0x0204
#define TRANSFER_TO_HOST_3D  0x0205
#define TRANSFER_FROM_HOST_3D 0x0206
#define SUBMIT_3D            0x0207
#define UPDATE_CURSOR        0x0300
#define MOVE_CURSOR          0x0301
#define RESP_OK_NODATA       0x1100
#define RESP_OK_DISPLAY_INFO 0x1101
#define RESP_OK_CAPSET_INFO  0x1102
#define RESP_OK_CAPSET       0x1103
#define RESP_ERR             0x1200        /* 0x12xx: errors */

#define VGPU_FLAG_FENCE      1             /* hdr.flags: answer when the work has ended, not when it was read */
#define FMT_B8G8R8A8         1             /* DRM ARGB8888 on little endian */
#define FMT_B8G8R8X8         2             /* DRM XRGB8888 */
#define MAX_BACKING          16384         /* runs of pages the host takes for one resource (QEMU's limit) */

typedef struct { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; } hdr_t;
typedef struct { uint32_t x, y, w, h; } rect_t;
typedef struct { uint32_t x, y, z, w, h, d; } box_t;
typedef struct { hdr_t h; rect_t r; uint32_t scanout, res; } set_scanout_t;
typedef struct { hdr_t h; rect_t r; uint32_t res, pad; } flush_t;
typedef struct { hdr_t h; rect_t r; uint64_t offset; uint32_t res, pad; } xfer_t;
typedef struct { hdr_t h; uint32_t res, fmt, w, h2; } create_t;
typedef struct { hdr_t h; uint32_t res, pad; } res_cmd_t;             /* UNREF, CTX_ATTACH, CTX_DETACH */
typedef struct { hdr_t h; uint32_t res, n; } attach_t;                /* + n entries */
typedef struct { uint64_t addr; uint32_t len, pad; } entry_t;
typedef struct { hdr_t h; uint32_t scanout, x, y, pad; uint32_t res, hot_x, hot_y, pad2; } cursor_t;
typedef struct { hdr_t h; struct { rect_t r; uint32_t enabled, flags; } pm[16]; } info_t;
typedef struct { hdr_t h; uint32_t index, pad; } capset_info_t;
typedef struct { hdr_t h; uint32_t id, version, size, pad; } capset_info_resp_t;
typedef struct { hdr_t h; uint32_t id, version; } capset_t;
typedef struct { hdr_t h; uint32_t nlen, init; char name[64]; } ctx_create_t;
typedef struct { hdr_t h; uint32_t res, target, fmt, bind, w, h2, depth, layers, last_level, samples, flags, pad; } create3d_t;
typedef struct { hdr_t h; box_t b; uint64_t offset; uint32_t res, level, stride, layer_stride; } xfer3d_t;
typedef struct { hdr_t h; uint32_t size, pad; } submit_t;             /* + size bytes */
_Static_assert(sizeof(hdr_t) == 24 && sizeof(xfer_t) == 56 && sizeof(cursor_t) == 56 && sizeof(info_t) == 408 &&
               sizeof(capset_info_resp_t) == 40 && sizeof(ctx_create_t) == 96 && sizeof(create3d_t) == 72 &&
               sizeof(xfer3d_t) == 72 && sizeof(submit_t) == 32, "virtio-gpu wire sizes");

static inline hdr_t H(uint32_t type) { return (hdr_t){ .type = type }; }

/* ── the command queue (vgpu_queue.c) ─────────────────────────── */

#define VCMD_REQ   128                     /* the largest request without its payload */
#define VCMD_SEGS  16                      /* pieces of a command that need no table of their own */
#define VCMD_MAX_PAYLOAD ((256 - 2) * 4096u)   /* a page of descriptors, one page of payload each */

/* One command, from vgpu_get() until the host has answered. The queue frees it. */
typedef struct vcmd {
	struct vcmd *next;                 /* free, or being finished */
	uint8_t     *req;                  /* VCMD_REQ bytes, zeroed */
	hdr_t       *resp;                 /* the answer; elsewhere with vgpu_answer_at() */
	uint64_t     dma;                  /* physical address of its block: request, answer, table */
	virtq_desc_t *tab;                 /* request, payload pages, answer */
	uint64_t     tab_dma;
	uint32_t     ntab, req_len, resp_len;
	uint64_t     big_tab;              /* a table page, for a long payload */
	uint16_t     head, ndesc;
	uint8_t      now;                  /* its sender cannot sleep */
	drm_fence_t *fence;                /* ends with it */
	void       (*done)(struct vcmd *c);   /* the answer is in c->resp; any context, no lock held; before the payload is freed */
	void        *arg;                  /* for done */
} vcmd_t;

/* A free command: sleeps until there is one; now: NULL instead of sleeping (a few are kept for that).
 * Who has one goes on to send it: no waiting for a program's memory or for drm_lock on the way. */
vcmd_t *vgpu_get(int now);
void    vgpu_put(vcmd_t *c);                               /* one that was not sent after all */
void   *vgpu_page(vcmd_t *c, uint32_t len);                /* one more payload page, len bytes of it used; NULL: no memory, or too long */
/* a payload read from a program, before a command is taken for it */
typedef struct { uint32_t n; uint64_t table; virtq_desc_t few[VCMD_SEGS - 2]; } vpayload_t;   /* n pages, listed in few or in a page of their own */
int     vgpu_payload_read(vpayload_t *p, uint64_t src, uint32_t len);   /* -ENOMEM (or too long), -EFAULT; vgpu_payload_free in any case */
void    vgpu_payload_add(vcmd_t *c, vpayload_t *p);        /* c's from now on; c has no other */
void    vgpu_payload_free(vpayload_t *p);                  /* what was not added */
/* Give it to the host: queued in this order, the host is called by vgpu_ring().
 * f, if any, takes its place on the timeline and ends when the host's work has.
 * Cannot fail for one that vgpu_get(0) gave; one from vgpu_get(1) may find the
 * ring full: -EBUSY, and c is gone. */
int     vgpu_send(vcmd_t *c, uint32_t req_len, drm_fence_t *f);
void    vgpu_ring(void);
void    vgpu_ring_cursor(void);
void    vgpu_ring_now(void);                               /* from here, not by the thread: a panic's too */
int     vgpu_call(vcmd_t *c, uint32_t req_len, void *resp, uint32_t resp_len);   /* send, sleep for the answer (copied to resp, up to 4096 bytes); 0 or -errno */
drm_fence_t *vgpu_fence(void);                             /* a new one for vgpu_send, NULL: no memory */
void    vgpu_reap(void);                                   /* take what the host has finished; any context */
void    vgpu_tick(void);
void    vgpu_expect(int n);                                /* +1: an answer someone hears about through its done; -1: it came */
int     vgpu_queues(void);                                 /* at probe */

/* ── state ────────────────────────────────────────────────────── */

#define NCUR      8                        /* cursor commands in flight */
#define NCAPSETS  8

/* what the host knows of a buffer; o->priv */
typedef struct {
	uint32_t id;                       /* the host's resource */
	int      is3d;                     /* made by VIRTGPU_RESOURCE_CREATE: the picture is the host's, its pages a copy for transfers */
	uint32_t target, w, h, depth, layers, last_level;
} vbo_t;

typedef struct {
	virtio_pci_t vp;
	virtq_t      ctrl, curq;
	spinlock_t   lock;                 /* rings, commands and the counters below; taken in interrupts */
	drm_timeline_t tl;                 /* fenced commands: the host ends them in order */
	uint64_t     want;                 /* somebody waits for the timeline up to here */
	uint32_t     expected;             /* vgpu_expect */
	uint32_t     errors, last_err, last_err_cmd;
	uint64_t     irqs, sent;
	uint64_t     rings, handed, ring_ns, ring_max;   /* calls of the host, those by the thread, their time */
	int          virgl;                /* 3D agreed on. Without it: the 2D display only, no calls of the card's own, no interrupt, no thread */
	uint32_t     nres;                 /* buffers the host knows; under drm_lock */
	uint32_t     ncapsets, capset_ids; /* ids as a bit mask */
	struct { uint32_t id, version, size; uint8_t *data; } capset[NCAPSETS];

	uint32_t pref_w, pref_h;           /* the host's size for screen 0 */
	uint32_t w, h;                     /* current mode */
	uint32_t shadow_id, shadow_pitch;
	uint8_t *shadow;
	uint64_t shadow_phys;
	int      shadow_order;
	uint32_t scan_id;                  /* resource on screen 0, 0 = none yet */
	int      console_took;             /* the text console put the shadow there over a program's buffer once */
	volatile uint32_t flip_sent, flip_shown;   /* flips given to the host, and shown by it */
	uint32_t cur_id;                   /* 64x64 cursor resource */
	uint8_t *cur_mem;
	uint64_t cur_phys;
	int      cur_on;
	uint8_t *cbuf;                     /* NCUR * 64 cursor commands */
	uint64_t cbuf_phys;
	uint8_t  cbusy[NCUR];
	uint32_t ticks;
	uint64_t flips, damages;
} vgpu_t;
extern vgpu_t vgpu;

/* ── resources (virtio_gpu.c) and 3D (vgpu_3d.c) ──────────────── */

uint32_t vgpu_id(void);                                    /* a number for a resource or a context at the host; 0: none left */
void vgpu_id_free(uint32_t id);                            /* once the host has forgotten it; any context; 0 is fine */
/* A dumb buffer, which the host does not know yet, as a picture of its: w pixels a row,
 * h rows. -EINVAL_: not in this shape. Without 3D only KMS needs it, when it is shown. */
int      vgpu_dumb(drm_gem_t *o, uint32_t w, uint32_t h);
int  vgpu_attach_backing(uint32_t id, const uint64_t *pages, uint32_t npages, uint64_t phys, uint64_t bytes);   /* queued; -ENOMEM */
void vgpu_gem_free(drm_gem_t *o);                          /* drm_driver_t.gem_free */
void vgpu_3d_probe(void);
int  vgpu_fetch(drm_gem_t *o, uint32_t w, uint32_t h);     /* a 3D buffer's picture into its pages; sleeps */
extern const drm_driver_t vgpu_driver;

#endif
