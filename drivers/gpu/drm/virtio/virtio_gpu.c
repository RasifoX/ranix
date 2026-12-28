/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ranix: the virtio-gpu display back end for KMS.
 *
 * What it does, in plain words: in a virtual machine (QEMU "-device
 * virtio-gpu-pci" or "-vga virtio") the screen is a picture the host keeps.
 * The guest tells the host, through a queue of small commands, "here is a
 * picture (a resource) made of these guest pages", "copy these rectangles of
 * the pages into the picture" and "show this picture on screen 0". This file
 * turns KMS's needs into those commands:
 *
 *   - KMS copy target: a RAM buffer of the current mode (the "shadow"), as a
 *     resource. Whatever KMS copies into it is sent to the host (damage).
 *   - flip: a client's dumb buffer becomes a resource the first time it is
 *     flipped (its own pages, no copy in the guest); each flip sends the pixels
 *     (TRANSFER_TO_HOST_2D), points the screen at it (SET_SCANOUT) and asks for
 *     a repaint (RESOURCE_FLUSH). A 3D buffer (vgpu_3d.c) is a resource already
 *     and its picture is at the host: nothing is sent. A flip has landed when the
 *     one before it is shown (its flush answered): there is no refresh to wait
 *     for, and the next picture can be drawn while this one is on its way.
 *   - modes: the host's preferred size (GET_DISPLAY_INFO, re-read when the host
 *     window changes) and common sizes; switching makes a new shadow.
 *   - cursor: a 64x64 resource shown by the host on the cursor queue
 *     (UPDATE_CURSOR, MOVE_CURSOR), so moving it costs no repaint.
 *
 * Commands and their answers: vgpu_queue.c. Spec: OASIS virtio 1.3, 5.7.
 */
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/kout.h>
#include <kernel/hal.h>
#include <kernel/cmdline.h>
#include <kernel/sync.h>
#include <kernel/tty/fb_tty.h>
#include <asm/mmu.h>
#include "vgpu.h"

#ifdef __x86_64__

#define V                    vgpu
#define EVENT_DISPLAY        1           /* config.events_read: display info changed */
#define VIRTIO_GPU_DEVICE    16
#define MAX_BYTES (16u << 20)            /* largest shadow: one 16 MiB buddy block (2560x1600) */

/* ── the host's screen ────────────────────────────────────────── */

static info_t *info_page;                /* the answer to a GET_DISPLAY_INFO nobody waits for */
static volatile uint32_t info_asked;

static void read_info(const info_t *in)
{
	if (in->h.type != RESP_OK_DISPLAY_INFO || !in->pm[0].enabled) return;
	if (in->pm[0].r.w && in->pm[0].r.h && in->pm[0].r.w <= 8192 && in->pm[0].r.h <= 8192) {
		V.pref_w = in->pm[0].r.w;
		V.pref_h = in->pm[0].r.h;
	}
}

static void info_done(vcmd_t *c)
{
	read_info((info_t *)c->resp);
	info_asked = 0;
}

/* ── commands ─────────────────────────────────────────────────── */

/* one without a payload whose answer only counts when it is an error */
static int cmd(const void *req, uint32_t len, int now)
{
	vcmd_t *c = vgpu_get(now);
	if (!c) return -EIO_;
	memcpy(c->req, req, len);
	return vgpu_send(c, len, NULL);
}

/* and one to wait for */
static int cmd_sync(const void *req, uint32_t len, void *resp, uint32_t resp_len)
{
	vcmd_t *c = vgpu_get(0);
	if (!c) return -EIO_;
	memcpy(c->req, req, len);
	return vgpu_call(c, len, resp, resp_len);
}

/* a cursor command; moves may be dropped when the queue is full, the rest wait */
static void cursor_cmd(const cursor_t *c, int must)
{
	for (int tries = 0; ; tries++) {
		uint64_t f = spin_lock_irq(&V.lock);
		for (int i = 0; i < NCUR; i++) {
			if (V.cbusy[i]) continue;
			memcpy(V.cbuf + 64 * i, c, sizeof(*c));
			V.curq.desc[i] = (virtq_desc_t){ V.cbuf_phys + 64 * (uint64_t)i, sizeof(*c), 0, 0 };
			V.cbusy[i] = 1;
			virtq_add(&V.curq, (uint16_t)i);
			spin_unlock_irq(&V.lock, f);
			vgpu_ring_cursor();
			return;
		}
		spin_unlock_irq(&V.lock, f);
		vgpu_reap();
		if (!must || tries == 1000) return;
		if (tries) drm_sleep_ms(1);      /* the tick empties the queue */
	}
}

/* ── resources ────────────────────────────────────────────────── */

/* Numbers in use at the host, a bit each. The next free one after the last given
 * out, so that a number comes back as late as possible. */
#define NIDS (32768u << 3)
static uint64_t  *id_map;
static uint32_t   id_last;
static spinlock_t id_lock = SPINLOCK_INIT;

static int ids_init(void)
{
	void *p = buddy_alloc(3);
	if (!p) return -1;
	id_map = (uint64_t *)PHYS_TO_VIRT(p);
	memset(id_map, 0, NIDS / 8);
	id_map[0] = 1;                       /* 0 means none */
	return 0;
}

uint32_t vgpu_id(void)
{
	uint32_t got = 0;
	uint64_t f = spin_lock_irq(&id_lock);
	for (uint32_t n = 0, i = (id_last + 1) % NIDS; n < NIDS && !got; ) {
		if (!(i & 63) && !~id_map[i / 64]) { i = (i + 64) % NIDS; n += 64; continue; }
		if (!(id_map[i / 64] >> (i & 63) & 1)) got = i;
		i = (i + 1) % NIDS;
		n++;
	}
	if (got) { id_map[got / 64] |= 1ULL << (got & 63); id_last = got; }
	spin_unlock_irq(&id_lock, f);
	return got;
}

void vgpu_id_free(uint32_t id)
{
	uint64_t f = spin_lock_irq(&id_lock);
	if (id && id < NIDS) id_map[id / 64] &= ~(1ULL << (id & 63));
	spin_unlock_irq(&id_lock, f);
}

static int create(uint32_t id, uint32_t fmt, uint32_t w, uint32_t h)
{
	create_t c = { H(RESOURCE_CREATE_2D), id, fmt, w, h };
	return cmd_sync(&c, sizeof(c), NULL, 0);
}

static void destroy(uint32_t id)         /* and sleep until the host has let go of the pages */
{
	res_cmd_t u = { H(RESOURCE_UNREF), id, 0 };
	if (cmd_sync(&u, sizeof(u), NULL, 0) != -ETIME_) vgpu_id_free(id);
}

/* Give the host the guest pages behind a resource: contiguous runs as one
 * entry each. pages == NULL: one run at phys. */
int vgpu_attach_backing(uint32_t id, const uint64_t *pages, uint32_t npages, uint64_t phys, uint64_t bytes)
{
	const uint32_t per = 4096 / sizeof(entry_t);
	vcmd_t *c = vgpu_get(0);
	if (!c) return -EIO_;
	entry_t *e = NULL;
	uint32_t n = 0;
	for (uint32_t i = 0; pages ? i < npages : !n; ) {
		entry_t run = { pages ? pages[i] : phys, pages ? 4096 : (uint32_t)bytes, 0 };
		for (i++; pages && i < npages && pages[i] == run.addr + run.len && run.len < (1u << 30); i++) run.len += 4096;
		if (n % per == 0 && (n == MAX_BACKING || !(e = vgpu_page(c, 4096)))) { vgpu_put(c); return -ENOMEM_; }
		e[n++ % per] = run;
	}
	if (n % per) c->tab[c->ntab - 1].len = n % per * (uint32_t)sizeof(entry_t);
	*(attach_t *)c->req = (attach_t){ H(ATTACH_BACKING), id, n };
	return vgpu_send(c, sizeof(attach_t), NULL);
}

static int scanout(uint32_t id, int now)
{
	set_scanout_t s = { H(SET_SCANOUT), { 0, 0, V.w, V.h }, 0, id };
	V.scan_id = id;
	return cmd(&s, sizeof(s), now);
}

/* send rectangle r of resource id (rows `pitch` bytes apart) */
static void transfer(uint32_t id, uint32_t pitch, rect_t r)
{
	xfer_t t = { H(TRANSFER_TO_HOST_2D), r, (uint64_t)r.y * pitch + (uint64_t)r.x * 4, id, 0 };
	cmd(&t, sizeof(t), 0);
}

static void repaint(uint32_t id, rect_t r)
{
	flush_t fl = { H(RESOURCE_FLUSH), r, id, 0 };
	cmd(&fl, sizeof(fl), 0);
	vgpu_ring();
}

/* the shadow: KMS's copy target for w x h, as a resource */
static int shadow_new(uint32_t w, uint32_t h)
{
	uint64_t bytes = (uint64_t)w * h * 4;
	if (!w || !h || bytes > MAX_BYTES) return -1;
	int ord = 0;
	while ((4096ULL << ord) < bytes) ord++;
	void *p = buddy_alloc(ord);
	if (!p) return -1;
	uint32_t id = vgpu_id();
	if (!id || create(id, FMT_B8G8R8X8, w, h) || vgpu_attach_backing(id, NULL, 0, (uint64_t)p, bytes)) {
		if (id) destroy(id);
		buddy_free((uint64_t)p, ord);
		return -1;
	}
	V.shadow_id = id;
	V.shadow_phys = (uint64_t)p;
	V.shadow_order = ord;
	V.shadow = (uint8_t *)PHYS_TO_VIRT(p);
	V.shadow_pitch = w * 4;
	memset(V.shadow, 0, bytes);
	V.w = w; V.h = h;
	return 0;
}

int vgpu_dumb(drm_gem_t *o, uint32_t w, uint32_t h)
{
	if (!w || !h || w > 16384 || h > 16384 || (uint64_t)w * h * 4 > o->size) return -EINVAL_;
	vbo_t *b = kmalloc(sizeof(*b));
	if (!b) return -ENOMEM_;
	*b = (vbo_t){ .id = vgpu_id(), .target = 2, .w = w, .h = h, .depth = 1, .layers = 1 };
	create_t c = { H(RESOURCE_CREATE_2D), b->id, FMT_B8G8R8X8, w, h };
	/* in 3D the answer would come after all that is being drawn: not waited for, as in RESOURCE_CREATE */
	int made = b->id && (V.virgl ? cmd(&c, sizeof(c), 0) : cmd_sync(&c, sizeof(c), NULL, 0)) == 0;
	if (made && vgpu_attach_backing(b->id, o->pages, o->npages, 0, 0) == 0) { o->priv = b; V.nres++; return 0; }
	if (made) destroy(b->id);
	else vgpu_id_free(b->id);
	kfree(b);
	return -ENOMEM_;
}

/* a dumb buffer for the screen: w pixels a row, at least h rows. NULL: KMS copies it. */
static vbo_t *dumb_shown(drm_gem_t *o, uint32_t w, uint32_t h)
{
	vbo_t *b = o->priv;
	if (b && b->w == w && b->h >= h) return b;
	if (V.virgl) return NULL;                /* made with the buffer, and programs know its number */
	if (b) {                                 /* another row length: make it again */
		if (V.scan_id == b->id) scanout(V.shadow_id, 0);
		destroy(b->id);
		V.nres--;
		kfree(b);
		o->priv = NULL;
	}
	return vgpu_dumb(o, w, h) ? NULL : o->priv;
}

static void pages_back(vcmd_t *c)
{
	vgpu_id_free(((res_cmd_t *)c->req)->res);
	drm_gem_free_pages(c->arg);
}

/* the last reference is gone: the pages go back when the host has let go of them */
void vgpu_gem_free(drm_gem_t *o)
{
	vbo_t *b = o->priv;
	if (!b) { drm_gem_free_pages(o); return; }
	V.nres--;
	vcmd_t *c = vgpu_get(0);
	if (!c) {                                /* it does not answer, and may still write to them */
		kprintf(KERN_ERR "virtio_gpu: a buffer of %u pages is not given back\n", o->npages);
		return;
	}
	*(res_cmd_t *)c->req = (res_cmd_t){ H(RESOURCE_UNREF), b->id, 0 };
	c->done = pages_back;
	c->arg = o;
	kfree(b);
	o->priv = NULL;
	vgpu_send(c, sizeof(res_cmd_t), NULL);   /* the next command, or the tick, calls the host */
}

/* ── drm_display_t ────────────────────────────────────────────── */

/* the flush that ends a flip was answered: the picture is on the screen */
static void flip_done(vcmd_t *c)
{
	vgpu_expect(-1);
	V.flip_shown = (uint32_t)(uintptr_t)c->arg;
	drm_kms_flip_landed();
}

static int show(uint32_t id, int now)
{
	if (V.scan_id != id && scanout(id, now)) return -1;
	vcmd_t *c = vgpu_get(now);
	if (!c) return -1;
	*(flush_t *)c->req = (flush_t){ H(RESOURCE_FLUSH), { 0, 0, V.w, V.h }, id, 0 };
	c->done = flip_done;
	c->arg = (void *)(uintptr_t)++V.flip_sent;
	vgpu_expect(1);
	if (vgpu_send(c, sizeof(flush_t), NULL)) { V.flip_sent--; vgpu_expect(-1); return -1; }
	vgpu_ring();
	V.flips++;
	return 0;
}

static int flip(const drm_fb_t *fb, int async)
{
	(void)async;                             /* nothing to wait for anyway; Linux's driver does not take the flag */
	drm_gem_t *o = fb->obj;
	uint32_t pitch = fb->pitch;
	vbo_t *b = o->priv;
	if (b && b->is3d) {                      /* the host has the picture */
		if (b->w < V.w || b->h < V.h) return -1;
		return show(b->id, 0);
	}
	if (pitch & 3 || (uint64_t)pitch * V.h > o->size) return -1;
	b = dumb_shown(o, pitch / 4, V.h);
	if (!b) return -1;
	transfer(b->id, pitch, (rect_t){ 0, 0, V.w, V.h });
	return show(b->id, 0);
}

static void flip_firmware(void) { show(V.shadow_id, 1); }     /* a closing program's too: no sleep for a free command */

/* In 3D one picture may be on its way while the next is drawn: the queue keeps the
 * order, so what a program draws into the buffer it gets back comes after the flip
 * that took that buffer off the screen. Waiting for the host's answer instead would
 * let the guest and the graphics card work only in turns. */
static int flip_landed(void) { return V.flip_sent - V.flip_shown <= (V.virgl ? 1u : 0u); }

static void release(drm_gem_t *o)
{
	vbo_t *b = o->priv;
	if (b && V.scan_id == b->id) scanout(V.shadow_id, 0);
}

static void damage(drm_gem_t *o, int x1, int y1, int x2, int y2)
{
	uint32_t id = V.shadow_id, pitch = V.shadow_pitch, w = V.w, h = V.h;
	vbo_t *b = o ? o->priv : NULL;
	if (o) {
		if (!b) return;                          /* never flipped: not on screen */
		id = b->id; pitch = b->w * 4; w = b->w; h = b->h;
	}
	if (x1 < 0) x1 = 0;
	if (y1 < 0) y1 = 0;
	if (x2 > (int)w) x2 = (int)w;
	if (y2 > (int)h) y2 = (int)h;
	if (x1 >= x2 || y1 >= y2) return;
	if (!V.scan_id && !o) scanout(V.shadow_id, 0);   /* the first picture */
	rect_t r = { (uint32_t)x1, (uint32_t)y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) };
	if (b && V.scan_id != b->id && V.console_took && fb_tty_get_graphics()) scanout(b->id, 0);   /* its terminal is in front again */
	if (!b || !b->is3d) transfer(id, pitch, r);
	repaint(id, r);
	V.damages++;
}

/* The kernel's text console, in the shadow. A panic comes here too: commands are
 * taken from those kept for who cannot sleep, and the host is called at once. */
static int console(int x1, int y1, int x2, int y2)
{
	rect_t r = { (uint32_t)x1, (uint32_t)y1, (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) };
	xfer_t t = { H(TRANSFER_TO_HOST_2D), r, (uint64_t)r.y * V.shadow_pitch + (uint64_t)r.x * 4, V.shadow_id, 0 };
	flush_t fl = { H(RESOURCE_FLUSH), r, V.shadow_id, 0 };
	if (V.cur_on) {
		cursor_t none = { H(UPDATE_CURSOR), 0, 0, 0, 0, 0, 0, 0, 0 };
		cursor_cmd(&none, 0);
		V.cur_on = 0;
	}
	vgpu_reap();
	if (V.scan_id != V.shadow_id) {
		uint32_t was = V.scan_id;
		if (scanout(V.shadow_id, 1)) { V.scan_id = was; vgpu_ring_now(); return -1; }
		V.console_took = 1;
	}
	int full = cmd(&t, sizeof(t), 1) || cmd(&fl, sizeof(fl), 1);
	vgpu_ring_now();
	return full ? -1 : 0;
}

static int set_mode(uint32_t w, uint32_t h, drm_fw_fb_t *fb)
{
	uint32_t old_id = V.shadow_id, ow = V.w, oh = V.h;
	uint64_t old_phys = V.shadow_phys;
	int old_ord = V.shadow_order;
	if (shadow_new(w, h)) return -1;
	set_scanout_t s = { H(SET_SCANOUT), { 0, 0, w, h }, 0, V.shadow_id };
	if (cmd_sync(&s, sizeof(s), NULL, 0)) {      /* the host refused: keep the old mode */
		destroy(V.shadow_id);
		buddy_free(V.shadow_phys, V.shadow_order);
		V.shadow_id = old_id; V.shadow_phys = old_phys; V.shadow_order = old_ord;
		V.shadow = (uint8_t *)PHYS_TO_VIRT(old_phys); V.shadow_pitch = ow * 4; V.w = ow; V.h = oh;
		return -1;
	}
	V.scan_id = V.shadow_id;
	rect_t all = { 0, 0, w, h };
	transfer(V.shadow_id, V.shadow_pitch, all);
	repaint(V.shadow_id, all);
	destroy(old_id);
	buddy_free(old_phys, old_ord);
	*fb = (drm_fw_fb_t){ w, h, V.shadow_pitch, V.shadow, (uint64_t)w * h * 4 };
	return 0;
}

static const uint16_t std_modes[][2] = {
	{ 2560, 1600 }, { 2560, 1440 }, { 1920, 1200 }, { 1920, 1080 }, { 1680, 1050 }, { 1600, 900 },
	{ 1440, 900 }, { 1366, 768 }, { 1280, 1024 }, { 1280, 800 }, { 1280, 720 }, { 1024, 768 },
	{ 800, 600 }, { 640, 480 },
};

static int fits(uint32_t w, uint32_t h) { return w && h && (uint64_t)w * h * 4 <= MAX_BYTES; }

static int add_mode(uint32_t *wh, int n, uint32_t w, uint32_t h)
{
	for (int i = 0; i < n; i++) if (wh[2 * i] == w && wh[2 * i + 1] == h) return n;
	wh[2 * n] = w; wh[2 * n + 1] = h;
	return n + 1;
}

/* preferred (the host's size) first, then the current one, then common sizes */
static int modes(uint32_t *wh, int max)
{
	int n = 0;
	if (fits(V.pref_w, V.pref_h)) n = add_mode(wh, n, V.pref_w, V.pref_h);
	if (n < max) n = add_mode(wh, n, V.w, V.h);
	for (unsigned i = 0; i < sizeof(std_modes) / sizeof(std_modes[0]) && n < max; i++)
		n = add_mode(wh, n, std_modes[i][0], std_modes[i][1]);
	return n;
}

static int cursor(drm_gem_t *o, uint32_t w, uint32_t h, uint32_t pitch, int32_t x, int32_t y)
{
	cursor_t c = { H(UPDATE_CURSOR), 0, (uint32_t)x, (uint32_t)y, 0, 0, 0, 0, 0 };
	if (!o || w > 64 || h > 64 || !V.cur_id) {
		if (V.cur_on) { cursor_cmd(&c, 1); V.cur_on = 0; }   /* resource 0: hidden */
		return o ? -1 : 0;                       /* too big: KMS draws it */
	}
	vbo_t *b = o->priv;
	if (b && b->is3d && b->w == 64 && b->h == 64) {
		vgpu_ring();                             /* what draws it is with the host before the cursor queue names it */
		c.res = b->id;
	} else {
		if (vgpu_fetch(o, w, h)) return -1;
		memset(V.cur_mem, 0, 64 * 64 * 4);
		for (uint32_t row = 0; row < h; row++)
			for (uint32_t col = 0; col < w; col++) {
				uint32_t *s = drm_gem_vaddr(o, (uint64_t)row * pitch + (uint64_t)col * 4, NULL);
				((uint32_t *)V.cur_mem)[row * 64 + col] = s ? *s : 0;
			}
		xfer_t t = { H(TRANSFER_TO_HOST_2D), { 0, 0, 64, 64 }, 0, V.cur_id, 0 };
		if (cmd_sync(&t, sizeof(t), NULL, 0)) return -1;     /* the image is in before the cursor queue uses it */
		c.res = V.cur_id;
	}
	cursor_cmd(&c, 1);
	V.cur_on = 1;
	return 0;
}

static void cursor_move(int32_t x, int32_t y)
{
	if (!V.cur_on) return;
	cursor_t c = { H(MOVE_CURSOR), 0, (uint32_t)x, (uint32_t)y, 0, 0, 0, 0, 0 };
	cursor_cmd(&c, 0);
}

/* 1 ms tick, interrupt context; every 100 ms see if the host's size changed */
static void tick(void)
{
	vgpu_tick();
	if (++V.ticks % 100) return;
	volatile uint32_t *cfg = (volatile uint32_t *)V.vp.device;
	if (!(cfg[0] & EVENT_DISPLAY) || info_asked) return;
	vcmd_t *c = vgpu_get(1);
	if (!c) return;                              /* a full queue tries again next time */
	*(hdr_t *)c->req = H(GET_DISPLAY_INFO);
	c->resp = &info_page->h;
	c->resp_len = sizeof(info_t);
	c->done = info_done;
	info_asked = 1;
	cfg[1] = EVENT_DISPLAY;                      /* events_clear, before the question: a later change sets it again */
	if (vgpu_send(c, sizeof(hdr_t), NULL)) info_asked = 0;
	vgpu_ring();
}

static int debug(char *o, int max)
{
	kout_t k;
	kout_init(&k, o, (size_t)max);
	kout_s(&k, "virtio-gpu mode="); kout_u(&k, V.w); kout_c(&k, 'x'); kout_u(&k, V.h);
	kout_s(&k, " pref="); kout_u(&k, V.pref_w); kout_c(&k, 'x'); kout_u(&k, V.pref_h);
	kout_s(&k, " screen="); kout_u(&k, V.scan_id);
	kout_s(&k, V.scan_id == V.shadow_id ? "(shadow)" : V.scan_id ? "(client)" : "(none)");
	kout_s(&k, " res="); kout_u(&k, V.nres);
	kout_s(&k, " flips="); kout_u(&k, V.flips);
	kout_s(&k, " damages="); kout_u(&k, V.damages);
	kout_s(&k, " cursor="); kout_s(&k, V.cur_on ? "hw" : "off");
	kout_s(&k, " err="); kout_u(&k, V.errors);
	if (V.last_err) { kout_c(&k, '('); kout_x(&k, V.last_err); kout_s(&k, " for "); kout_x(&k, V.last_err_cmd); kout_c(&k, ')'); }
	if (!V.virgl) return (int)k.len;
	kout_s(&k, " 3d=virgl sent="); kout_u(&k, V.sent);
	kout_s(&k, " rings="); kout_u(&k, V.rings);
	kout_s(&k, " by_thread="); kout_u(&k, V.handed);
	kout_s(&k, " ring_us="); kout_u(&k, V.rings ? V.ring_ns / V.rings / 1000 : 0); kout_c(&k, '/'); kout_u(&k, V.ring_max / 1000);
	kout_s(&k, " irqs="); kout_u(&k, V.irqs);
	kout_s(&k, " fences="); kout_u(&k, V.tl.done); kout_c(&k, '/'); kout_u(&k, V.tl.last);
	return (int)k.len;
}

static const drm_driver_t plain_driver = { .gem_free = vgpu_gem_free };       /* no 3D: no calls of its own */
static const drm_driver_t *driver(void) { return V.virgl ? &vgpu_driver : &plain_driver; }

static drm_display_t virtio_display = {
	.name = "virtio_gpu", .desc = "virtio GPU (Ranix, 2D)", .sysfs_driver = "pci/drivers/virtio-pci",
	.version_major = 1, .version_minor = 1,
	.conn_type = DRM_MODE_CONNECTOR_VIRTUAL, .enc_type = DRM_MODE_ENCODER_VIRTUAL,
	.in_order = &vgpu.tl,
	.flip = flip, .flip_firmware = flip_firmware, .flip_landed = flip_landed,
	.release = release, .tick = tick, .debug = debug, .driver = driver,
	.modes = modes, .set_mode = set_mode, .damage = damage, .fetch = vgpu_fetch,
	.cursor = cursor, .cursor_move = cursor_move, .console = console,
};

/* ── probe ────────────────────────────────────────────────────── */

const drm_display_t *virtio_gpu_probe(drm_fw_fb_t *fb, struct drm_mode_modeinfo *mode,
                                      uint64_t *frame_ns, int *can_flip)
{
	(void)frame_ns;                              /* no beam: KMS keeps its 60 Hz clock between flips */
	if (virtio_pci_find(VIRTIO_GPU_DEVICE, &V.vp)) return NULL;
	char opt[8];
	const char *v = cmdline_get("virtio_gpu.virgl", opt, sizeof(opt));
	uint64_t want = v && (!strcmp(v, "off") || !strcmp(v, "0")) ? 0 : VGPU_F_VIRGL;
	int e = virtio_pci_start(&V.vp, want | VIRTIO_F_INDIRECT_DESC);
	V.virgl = !e && (V.vp.features & VGPU_F_VIRGL);
	if (e || vgpu_queues()) {
		kprintf(KERN_ERR "virtio_gpu: device did not start\n");
		virtio_pci_fail(&V.vp);
		return NULL;
	}
	virtio_pci_ready(&V.vp);
	void *ip = ids_init() ? NULL : buddy_alloc(0);
	if (!ip) { virtio_pci_fail(&V.vp); return NULL; }
	info_page = (info_t *)PHYS_TO_VIRT(ip);
	info_t in;
	hdr_t q = H(GET_DISPLAY_INFO);
	if (cmd_sync(&q, sizeof(q), &in, sizeof(in)) == 0) read_info(&in);
	if (!fits(V.pref_w, V.pref_h)) { V.pref_w = 1024; V.pref_h = 768; }
	if (shadow_new(V.pref_w, V.pref_h)) {
		kprintf(KERN_ERR "virtio_gpu: no memory for a %ux%u screen\n", V.pref_w, V.pref_h);
		virtio_pci_fail(&V.vp);
		return NULL;
	}
	/* the cursor resource: 64x64, what the host's cursor takes */
	void *cp = buddy_alloc(2);
	if (cp) {
		V.cur_phys = (uint64_t)cp;
		V.cur_mem = (uint8_t *)PHYS_TO_VIRT(cp);
		memset(V.cur_mem, 0, 64 * 64 * 4);
		V.cur_id = vgpu_id();
		if (create(V.cur_id, FMT_B8G8R8A8, 64, 64) || vgpu_attach_backing(V.cur_id, NULL, 0, V.cur_phys, 64 * 64 * 4)) V.cur_id = 0;
	}
	if (V.virgl) {
		vgpu_3d_probe();
		virtio_display.desc = "virtio GPU";
		virtio_display.version_major = 0;    /* that of Linux's driver, whose calls these are: Mesa asks */
		virtio_display.no_beam = 1;          /* a frame takes what it takes to draw; the 2D display keeps to KMS's 60 Hz clock */
	}
	/* screen 0 stays as it is (with -vga virtio: the firmware console) until
	 * KMS first puts something up */
	drm_pci_found = 1;
	drm_pci_bus = V.vp.bus; drm_pci_dev = V.vp.dev; drm_pci_fn = V.vp.fn;
	*fb = (drm_fw_fb_t){ V.w, V.h, V.shadow_pitch, V.shadow, (uint64_t)V.w * V.h * 4 };
	mode->hdisplay = (uint16_t)V.w;
	mode->vdisplay = (uint16_t)V.h;
	*can_flip = 1;
	kprintf(KERN_INFO "virtio_gpu: %02x:%02x.%u, screen %ux%u, cursor %s%s\n",
	        V.vp.bus, V.vp.dev, V.vp.fn, V.w, V.h, V.cur_id ? "on the cursor queue" : "drawn by KMS",
	        !V.virgl ? "" : V.vp.irq ? ", 3D (virgl), MSI-X" : ", 3D (virgl), no interrupt: answers are taken in the 1 ms tick");
	return &virtio_display;
}

#else

const drm_display_t *virtio_gpu_probe(drm_fw_fb_t *fb, struct drm_mode_modeinfo *mode,
                                      uint64_t *frame_ns, int *can_flip)
{
	(void)fb; (void)mode; (void)frame_ns; (void)can_flip;
	return NULL;
}

#endif
