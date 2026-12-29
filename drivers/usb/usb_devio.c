/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Every USB device as a file: /dev/bus/usb/BBB/DDD and /sys/bus/usb/devices, with the
 * numbers and structures of Linux's usbdevfs, by which libusb drives what no driver here
 * does: programmers, debug probes, phones, meters. A program claims an interface; one that
 * a driver has it cannot take, but it may ask a serial driver to let go.
 *
 * A URB on a bulk or interrupt endpoint is a chain of TRBs on that endpoint's own ring, any
 * number of them in flight; its end comes over the event ring (usbfs_event) and puts it in
 * the list of the file that sent it. A control transfer is done at once, in the call. There
 * are no isochronous transfers: no camera or sound card this way.
 *
 * Everything here is under usb_lock, but the list of finished URBs, which has the file's
 * own spinlock; user memory is touched only without usb_lock, for it may lie on a USB disk.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c.
 */

#define UF_MAJOR   189
#define UF_CHUNK   0x10000u                 /* one TRB's data: aligned, so it crosses no 64 KB line */
#define UF_ORDER   4
#define UF_URB_MAX (128 * UF_CHUNK)
#define UF_FILE_MAX (16u << 20)             /* in flight or not fetched, as Linux's usbfs_memory_mb */
#define UF_CTRL_MAX 4096u
#define TRB_TR_NOOP 8
#define CC_BABBLE   3
#define CC_STOPPED  26

typedef struct {
	uint8_t type, endpoint;
	int32_t status;
	uint32_t flags;
	uint64_t buffer;
	int32_t buffer_length, actual_length, start_frame, packets, error_count;
	uint32_t signr;
	uint64_t context;
} uf_urb_abi_t;
_Static_assert(sizeof(uf_urb_abi_t) == 56, "struct usbdevfs_urb");
typedef struct { uint8_t rtype, req; uint16_t val, idx, len; uint32_t ms; uint64_t data; } uf_ctrl_abi_t;
typedef struct { uint32_t ep, len, ms; uint64_t data; } uf_bulk_abi_t;
_Static_assert(sizeof(uf_ctrl_abi_t) == 24 && sizeof(uf_bulk_abi_t) == 24, "struct usbdevfs_ctrltransfer, bulktransfer");

enum { UT_ISO, UT_INTERRUPT, UT_CONTROL, UT_BULK };
#define UFL_SHORT_NOT_OK 0x01
#define UFL_ZERO_PACKET  0x40

typedef struct uf_file uf_file_t;
typedef struct uf_urb {
	struct uf_urb *next;
	uf_file_t *f;
	uint64_t  user;                    /* where the program's structure is */
	uf_urb_abi_t a;
	uint8_t   dci, in, zlp;
	volatile uint8_t done;
	uint32_t  len, moved;
	int       status;
	uint32_t  first, ntrb, ndata;      /* its TRBs on the ring; those with data */
	uint32_t  nchunk, charged;         /* bytes taken for it, of UF_FILE_MAX */
	uint64_t  chunk[];                 /* physical */
} uf_urb_t;

typedef struct {
	ring_t    ring;
	uint8_t   addr, type, iface, halted;
	uint16_t  mps;
	uint32_t  used;                    /* TRBs of the queue */
	uf_urb_t *head, *tail;
} uf_ep_t;

#define UF_IFACES 32
/* A device as programs see it; it outlives usb_dev_t for as long as somebody has it open */
struct uf_dev {
	device_t   dev;
	usb_dev_t *d;                      /* NULL once it is unplugged */
	char       base[128], node[32], text[3][128];
	uint8_t   *desc;                   /* the device's descriptor, then its configurations */
	uint32_t   desclen;
	uint16_t   bus, num;
	uint8_t    speed, cfg;
	uint8_t    alt[UF_IFACES];
	uf_file_t *owner[UF_IFACES];
	uf_file_t *files;
	uf_ep_t   *ep[32];                 /* by DCI */
	struct uf_iface { device_t dev; struct uf_dev *u; const uint8_t *desc; } *ifaces;
	int        nifaces;
};
struct uf_file {
	uf_file_t   *next;
	uf_dev_t    *u;
	wait_queue_t src;
	spinlock_t   lock;                 /* done */
	uf_urb_t    *done, *done_tail;
	volatile uint32_t memory;
};

static uf_dev_t *uf_devs[MAX_DEVS + 8];    /* by nothing: looked through for a number. usb_lock */

/* ---- descriptors ---- */

/* the configuration in use; *len its length */
static const uint8_t *uf_config(const uf_dev_t *u, uint32_t *len)
{
	for (uint32_t at = 18; at + 9 <= u->desclen; ) {
		const uint8_t *c = u->desc + at;
		uint32_t n = (uint32_t)(c[2] | c[3] << 8);
		if (n < 9 || n > u->desclen - at) break;
		if (c[5] == u->cfg) { *len = n; return c; }
		at += n;
	}
	*len = 0;
	return NULL;
}
/* the descriptor of interface i in setting alt, up to where the next interface begins */
static const uint8_t *uf_iface(const uf_dev_t *u, uint32_t i, int alt, uint32_t *len)
{
	uint32_t total;
	const uint8_t *c = uf_config(u, &total), *found = NULL;
	for (uint32_t at = 0; c && at + 2 <= total; at += c[at]) {
		if (c[at] < 2 || c[at] > total - at) break;
		if (c[at + 1] != 4 || c[at] < 9) continue;
		if (found) { *len = (uint32_t)(c + at - found); return found; }
		if (c[at + 2] == i && c[at + 3] == alt) { found = c + at; *len = total - at; }
	}
	return found;
}
/* the interface with endpoint addr in its present setting, or -1 */
static int uf_iface_of_ep(const uf_dev_t *u, uint8_t addr)
{
	for (uint32_t i = 0; i < UF_IFACES; i++) {
		uint32_t len = 0;
		const uint8_t *c = uf_iface(u, i, u->alt[i], &len);
		for (uint32_t at = 0; c && at + 2 <= len && c[at] >= 2; at += c[at])
			if (c[at + 1] == 5 && at + 7 <= len && c[at + 2] == addr) return (int)i;
	}
	return -1;
}

/* the driver here that has interface i, by the name of Linux's; NULL: none */
static const char *uf_driver(const usb_dev_t *d, uint32_t i)
{
	static const char *const serial[] = { "", "cdc_acm", "ch341", "cp210x", "ftdi_sio" };
	if (d->is_hub) return "hub";
	if (d->net) return "cdc_ether";
	if (d->is_disk) return d->iface == i ? "usb-storage" : NULL;
	if (d->ser) return d->ser->desc.data_iface == i || (d->ser->desc.kind == US_ACM && d->ser->desc.ctrl_iface == i) ? serial[d->ser->desc.kind] : NULL;
	for (int k = 0; k < d->nhid; k++) if (d->hid[k].iface == i) return d->hid[k].kind >= HID_XPAD ? "xpad" : "usbhid";
	return NULL;
}

/* ---- URBs ---- */

/* the pages of chunk i, as a power of two: all 64 KB but the last. A block that large is aligned to its size */
static int uf_order(uint32_t len, uint32_t i)
{
	uint32_t n = len - i * UF_CHUNK;
	int o = 0;
	while (o < UF_ORDER && n > 4096u << o) o++;
	return o;
}
static uint32_t uf_room(uint32_t len, uint32_t i) { return 4096u << uf_order(len, i); }
static void uf_urb_free(uf_urb_t *b)
{
	for (uint32_t i = 0; i < b->nchunk; i++) buddy_free(b->chunk[i], uf_order(b->len, i));
	if (b->f) __atomic_fetch_sub(&b->f->memory, b->charged, __ATOMIC_RELAXED);
	kfree(b);
}
static uf_urb_t *uf_urb_new(uf_file_t *f, uint32_t len)
{
	uint32_t n = (len + UF_CHUNK - 1) / UF_CHUNK;
	uf_urb_t *b = kmalloc(sizeof *b + n * sizeof b->chunk[0]);
	if (!b) return NULL;
	memset(b, 0, sizeof *b);
	b->len = len;
	b->f = f;
	b->charged = (uint32_t)sizeof *b + (n ? (n - 1) * UF_CHUNK + uf_room(len, n - 1) : 0);
	if (__atomic_add_fetch(&f->memory, b->charged, __ATOMIC_RELAXED) > UF_FILE_MAX) { uf_urb_free(b); return NULL; }
	for (; b->nchunk < n; b->nchunk++) {
		void *p = buddy_alloc(uf_order(len, b->nchunk));
		if (!p) { uf_urb_free(b); return NULL; }
		b->chunk[b->nchunk] = (uint64_t)p;
	}
	return b;
}
/* between its memory and the program's: 0 or -EFAULT */
static int uf_copy(uf_urb_t *b, uint64_t user, uint32_t n, int out)
{
	for (uint32_t at = 0; at < n; at += UF_CHUNK) {
		uint32_t k = n - at < UF_CHUNK ? n - at : UF_CHUNK;
		void *p = (void *)PHYS_TO_VIRT(b->chunk[at / UF_CHUNK]);
		if (out ? copy_to_user((void *)(uintptr_t)(user + at), p, k) : copy_from_user(p, (const void *)(uintptr_t)(user + at), k)) return -EFAULT;
	}
	return 0;
}

/* It is over; the controller has let go of its memory */
static void uf_finish(uf_urb_t *b, int status)
{
	uf_file_t *f = b->f;
	b->status = status;
	uint64_t fl = spin_lock_irq(&f->lock);
	b->next = NULL;
	if (b->user) {                          /* else a call waits for it */
		if (f->done) f->done_tail->next = b; else f->done = b;
		f->done_tail = b;
	}
	__atomic_store_n(&b->done, 1, __ATOMIC_RELEASE);
	spin_unlock_irq(&f->lock, fl);
	poll_src_wake(&f->src, POLLOUT_SET);
}

static void uf_unqueue(uf_ep_t *e, uf_urb_t *b)
{
	uf_urb_t *before = NULL;
	for (uf_urb_t *q = e->head; q; before = q, q = q->next) {
		if (q != b) continue;
		if (before) before->next = b->next; else e->head = b->next;
		if (e->tail == b) e->tail = before;
		e->used -= b->ntrb;
		return;
	}
}

static uint32_t uf_index(const uf_urb_t *b, uint32_t k) { return (b->first + k) % (RING_TRBS - 1); }
/* which of its TRBs is at bus address p, or -1 */
static int uf_which(const uf_ep_t *e, const uf_urb_t *b, uint64_t p)
{
	uint64_t off = p - e->ring.phys;
	if (off >= (RING_TRBS - 1) * sizeof(trb_t)) return -1;
	uint32_t k = ((uint32_t)(off / sizeof(trb_t)) + RING_TRBS - 1 - b->first) % (RING_TRBS - 1);
	return k < b->ntrb ? (int)k : -1;
}
/* what it carried when TRB k was left with rem bytes to go */
static uint32_t uf_moved(const uf_urb_t *b, uint32_t k, uint32_t rem)
{
	if (k >= b->ndata) return b->len;
	uint32_t before = k * UF_CHUNK, here = b->len - before < UF_CHUNK ? b->len - before : UF_CHUNK;
	return before + (rem < here ? here - rem : 0);
}

static void uf_ring(usb_dev_t *d, const uf_ep_t *e, uint32_t dci) { if (e->head) ring_doorbell(d->x, d->slot, dci); }

/* An event of an endpoint of ours. It may come inside any wait on the event ring, so no
 * command is given here. 1: taken */
static int usbfs_event(usb_dev_t *d, uint32_t dci, const event_t *ev)
{
	uf_ep_t *e = d->uf ? d->uf->ep[dci] : NULL;
	if (!e) return 0;
	uint32_t cc = TRB_GET_CC(ev->status), rem = ev->status & 0xFFFFFF;
	uf_urb_t *b = e->head;
	int k = -1;
	while (b && (k = uf_which(e, b, ev->ptr)) < 0) b = b->next;
	if (!b) return 1;                       /* the end of one that a short packet had ended */
	if (cc >= CC_STOPPED && cc <= CC_STOPPED + 2) {      /* uf_stop: how far it came. 27 has no length to tell */
		if (cc != CC_STOPPED + 1) b->moved = uf_moved(b, (uint32_t)k, rem);
		else if ((uint32_t)k < b->ndata) b->moved = (uint32_t)k * UF_CHUNK;
		return 1;
	}
	int status = cc == CC_SUCCESS || cc == CC_SHORT ? 0 : cc == CC_STALL ? -EPIPE : cc == CC_BABBLE ? -EOVERFLOW : -EPROTO;
	b->moved = uf_moved(b, (uint32_t)k, rem);
	if (!status && cc == CC_SUCCESS && (uint32_t)k + 1 < b->ntrb) return 1;
	if (cc == CC_SHORT && b->in && b->a.flags & UFL_SHORT_NOT_OK && b->moved < b->len) status = -EREMOTEIO;
	if (cc != CC_SUCCESS && cc != CC_SHORT) { e->halted = 1; uf_kick = 1; }
	uf_unqueue(e, b);
	uf_finish(b, status);
	return 1;
}

static void uf_push(usb_dev_t *d, uf_ep_t *e, uf_urb_t *b)
{
	ring_t *r = &e->ring;
	trb_t *first = &r->trb[r->idx];
	uint32_t left = b->len, n = 0;
	b->first = r->idx;
	b->ndata = b->nchunk ? b->nchunk : 1;
	b->ntrb = b->ndata + (b->zlp ? 1u : 0u);
	/* the first is handed over last: the controller never sees half a chain */
	do {
		uint32_t k = left < UF_CHUNK ? left : UF_CHUNK;
		left -= k;
		uint32_t tds = (left + e->mps - 1) / e->mps;
		ring_push(r, b->nchunk ? b->chunk[n] : 0, k | (tds > 31 ? 31 : tds) << 17,
		          TRB_TYPE(TRB_NORMAL) | (b->in ? TRB_ISP : 0) | (left ? TRB_CH : b->zlp ? 0 : TRB_IOC) | (n ? 0 : TRB_C));
		n++;
	} while (left);
	if (b->zlp) ring_push(r, 0, 0, TRB_TYPE(TRB_NORMAL) | TRB_IOC);      /* a packet of nothing: a TD of its own */
	b->next = NULL;
	if (e->head) e->tail->next = b; else e->head = b;
	e->tail = b;
	e->used += b->ntrb;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	first->control ^= TRB_C;
	if (!e->halted) ring_doorbell(d->x, d->slot, b->dci);
}

/* The endpoint goes on from TRB i: with the cycle bit that TRB has */
static int uf_go_from(usb_dev_t *d, uf_ep_t *e, uint32_t dci, uint32_t i, int free_one)
{
	uint32_t c = free_one ? e->ring.cycle : e->ring.trb[i].control & TRB_C;
	return cmd_exec(d->x, (e->ring.phys + (uint64_t)i * sizeof(trb_t)) | c, TRB_TYPE(TRB_SET_TR_DEQ) | (uint32_t)d->slot << 24 | dci << 16, 0) == CC_SUCCESS ? 0 : -EIO;
}

/* where the stopped endpoint stands */
static uint64_t uf_stands(const usb_dev_t *d, uint32_t dci)
{
	const volatile uint32_t *c = (const volatile uint32_t *)(d->dev_ctx + d->x->ctxsize * dci);
	return ((uint64_t)c[3] << 32 | c[2]) & ~0xFULL;
}

/* A stopped or just reset endpoint takes up its queue again. Where it stands may be inside
 * the first URB, which then goes on; anywhere else it is put at that one's beginning. */
static int uf_resume(usb_dev_t *d, uf_ep_t *e, uint32_t dci, int from_start)
{
	uint64_t at = uf_stands(d, dci);
	int r = 0;
	if (!e->head) r = uf_go_from(d, e, dci, e->ring.idx, 1);
	else if (from_start || uf_which(e, e->head, at) < 0) r = uf_go_from(d, e, dci, e->head->first, 0);
	uf_ring(d, e, dci);
	return r;
}

/* The queue written again behind what is on the ring, without what was taken out of it: the
 * endpoint is stopped and none of its URBs has begun */
static int uf_rewrite(usb_dev_t *d, uf_ep_t *e, uint32_t dci)
{
	uf_urb_t *b = e->head, *next;
	uint32_t at = e->ring.idx;
	e->head = e->tail = NULL;
	e->used = 0;
	e->halted = 1;                          /* no doorbell yet */
	for (; b; b = next) { next = b->next; uf_push(d, e, b); }
	e->halted = 0;
	int r = uf_go_from(d, e, dci, at, 0);
	uf_ring(d, e, dci);
	return r;
}

/* Until it is stopped, whatever state it was in. It may finish something, or halt, meanwhile */
static int uf_stop(usb_dev_t *d, uint32_t dci)
{
	uint32_t ids = (uint32_t)d->slot << 24 | dci << 16;
	for (int t = 0; t < 4; t++) {
		uint32_t st = ep_state(d, dci);
		if (st == EP_STOPPED || st == EP_ERROR) return 0;
		if (!st) return -EIO;
		int cc = cmd_exec(d->x, 0, TRB_TYPE(st == EP_HALTED ? TRB_RESET_EP : TRB_STOP_EP) | ids, 0);
		if (cc != CC_SUCCESS && cc != CC_CTX_STATE) return -EIO;
	}
	return -EIO;
}

/* after an error the queue behind the one that met it goes on, as on Linux */
static void uf_unhalt(usb_dev_t *d, uf_ep_t *e, uint32_t dci)
{
	if (!e->halted) return;
	e->halted = 0;
	if (!uf_stop(d, dci)) uf_resume(d, e, dci, 1);
}

/* Taken off the endpoint, whether it had begun or not. 0; -EINVAL: it had ended */
static int uf_cancel(usb_dev_t *d, uf_urb_t *b, int status)
{
	uint32_t dci = b->dci;
	uf_ep_t *e = d->uf->ep[dci];
	b->moved = 0;
	int stuck = uf_stop(d, dci);
	e->halted = 0;
	/* if it ended during the stop, another thread may have fetched and freed it: b is only a name now */
	uf_urb_t *q = e->head;
	while (q && q != b) q = q->next;
	if (!q) { if (!stuck) uf_resume(d, e, dci, 0); return -EINVAL; }
	if (stuck) b->nchunk = 0;               /* the controller does not say that it let go: its memory is not used again */
	int head = e->head == b;
	uf_unqueue(e, b);
	if (!head && !stuck && !e->head->moved && uf_which(e, e->head, uf_stands(d, b->dci)) <= 0) {
		uf_rewrite(d, e, b->dci);
		uf_finish(b, status);
		return 0;
	}
	/* the first one is under way and has to go on from where it is: what is taken out does nothing */
	if (!head) for (uint32_t k = 0; k < b->ntrb; k++) {
		uint32_t i = uf_index(b, k);
		trb_t *t = &e->ring.trb[i];
		t->control = (t->control & TRB_C) | TRB_TYPE(TRB_TR_NOOP);
		if (i == RING_TRBS - 2 && k + 1 < b->ntrb) e->ring.trb[RING_TRBS - 1].control &= ~TRB_CH;
	}
	if (!stuck) uf_resume(d, e, b->dci, 0);
	uf_finish(b, status);
	return 0;
}

/* ---- endpoints of an interface ---- */

static uint32_t uf_interval(uint32_t speed, uint32_t iv)
{
	uint32_t e = 0;
	if (speed >= 3) return iv ? iv > 16 ? 15 : iv - 1 : 0;       /* an exponent of 125 us already */
	iv = iv ? iv * 8 : 8;
	while ((2u << e) <= iv) e++;
	return e < 3 ? 3 : e > 10 ? 10 : e;
}

/* The endpoints of interface i off the controller (what was queued ends with status), then
 * those of setting alt on, unless it is negative. 0 or -errno */
static int uf_endpoints(usb_dev_t *d, uint32_t i, int alt, int status)
{
	uf_dev_t *u = d->uf;
	uint32_t *ic = ctx_ctrl(d), *sc = ctx_slot(d), drop = 0, add = 0, top = 0;
	uf_ep_t *old[32] = { 0 };
	for (uint32_t dci = 2; dci < 32; dci++) {
		uf_ep_t *e = u->ep[dci];
		if (!e || e->iface != i) continue;
		while (e->head) uf_cancel(d, e->head, status);       /* one fewer each time: cancelled, or it had just ended */
		drop |= 1u << dci;
		old[dci] = e;
	}
	uint32_t len = 0;
	const uint8_t *c = alt < 0 ? NULL : uf_iface(u, i, alt, &len);
	uf_ep_t *fresh[32] = { 0 };
	int r = 0;
	for (uint32_t at = 0; c && !r && at + 2 <= len && c[at] >= 2; at += c[at]) {
		if (c[at + 1] != 5 || at + 7 > len) continue;
		uint8_t addr = c[at + 2], type = c[at + 3] & 3, in = addr >> 7;
		uint16_t raw = (uint16_t)(c[at + 4] | c[at + 5] << 8), mps = raw & 0x7FF;
		uint32_t dci = (addr & 15u) * 2 + in, burst = 0, esit;
		if (dci < 2 || type < 2 || !mps || fresh[dci]) continue;       /* control, isochronous */
		if (u->ep[dci] && !old[dci]) { r = -EBUSY; break; }
		uf_ep_t *e = kmalloc(sizeof *e);
		if (!e) { r = -ENOMEM; break; }
		memset(e, 0, sizeof *e);
		if (ring_init(&e->ring)) { kfree(e); r = -ENOMEM; break; }
		fresh[dci] = e;
		e->addr = addr; e->type = type; e->iface = (uint8_t)i; e->mps = mps;
		uint32_t n = at + c[at];
		if (d->speed >= 4 && n + 6 <= len && c[n + 1] == 0x30) burst = c[n + 2] & 15;
		else if (d->speed == 3 && type == 3) burst = raw >> 11 & 3;
		esit = type == 3 ? mps * (burst + 1) : 0;
		uint32_t *ep = ctx_ep(d, (int)dci);
		memset(ep, 0, d->x->ctxsize);
		ep[0] = type == 3 ? uf_interval(d->speed, c[at + 6]) << 16 : 0;
		ep[1] = (uint32_t)(type + (in ? 4 : 0)) << 3 | 3u << 1 | burst << 8 | (uint32_t)mps << 16;
		ep[2] = (uint32_t)(e->ring.phys | e->ring.cycle);
		ep[3] = (uint32_t)(e->ring.phys >> 32);
		ep[4] = type == 3 ? esit | esit << 16 : 3072;
		add |= 1u << dci;
	}
	if (!r && (drop | add)) {
		memset(ic, 0, d->x->ctxsize);
		ic[0] = drop;
		ic[1] = add | 1u;
		uint32_t keep = sc[0];
		top = add ? 31u - (uint32_t)__builtin_clz(add) : 0;
		if (top > keep >> 27) sc[0] = (keep & 0x07FFFFFFu) | top << 27;
		int cc = cmd_exec(d->x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24, 0);
		if (cc != CC_SUCCESS) {
			sc[0] = keep;
			kprintf(KERN_WARN "usb %u-%u: the endpoints of interface %u: code %d\n", u->bus, u->num, i, cc);
			r = -ENOSPC;
		}
	}
	for (uint32_t dci = 2; dci < 32; dci++) {
		uf_ep_t *gone = r ? fresh[dci] : old[dci];
		if (!r && (old[dci] || fresh[dci])) u->ep[dci] = fresh[dci];
		if (gone) { dma_free(&gone->ring.phys); kfree(gone); }
	}
	return r;
}

/* A disk's recovery has reset the whole device: the endpoints of other interfaces are gone from
 * the controller, and with them what was on its way. They are made again. */
static void uf_restarted(usb_dev_t *d)
{
	uf_dev_t *u = d->uf;
	for (uint32_t dci = 2; u && dci < 32; dci++) {
		uf_ep_t *e = u->ep[dci];
		if (!e) continue;
		while (e->head) { uf_urb_t *b = e->head; b->moved = 0; uf_unqueue(e, b); uf_finish(b, -EPROTO); }
		dma_free(&e->ring.phys);
		kfree(e);
		u->ep[dci] = NULL;
	}
	for (uint32_t i = 0; u && i < UF_IFACES; i++) if (u->owner[i]) { u->alt[i] = 0; uf_endpoints(d, i, 0, -EPROTO); }
}

/* The device's side of the sequence is at its start again: so has the controller's to be */
static int uf_sequence(usb_dev_t *d, uf_ep_t *e, uint32_t dci)
{
	int r = uf_stop(d, dci);
	if (r) return r;
	e->halted = 0;
	uint32_t *ic = ctx_ctrl(d), *ep = ctx_ep(d, (int)dci), i = e->head ? e->head->first : e->ring.idx;
	uint64_t at = (e->ring.phys + (uint64_t)i * sizeof(trb_t)) | (e->head ? e->ring.trb[i].control & TRB_C : e->ring.cycle);
	ep[2] = (uint32_t)at;
	ep[3] = (uint32_t)(at >> 32);
	memset(ic, 0, d->x->ctxsize);
	ic[0] = 1u << dci;
	ic[1] = 1u << dci | 1u;
	if (cmd_exec(d->x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24, 0) != CC_SUCCESS) return -EIO;
	uf_ring(d, e, dci);
	return 0;
}

/* ---- control transfers ---- */

/* its data in d->dma, before and after: how many bytes came, or -errno */
static int uf_control(usb_dev_t *d, const uf_ctrl_abi_t *c)
{
	int in = c->rtype >> 7;
	if (ctrl_xfer(d, c->rtype, c->req, c->val, c->idx, c->len, in) == 0) return in ? (int)(c->len - d->ctrl_left) : c->len;
	return d->ctrl_code == CC_STALL ? -EPIPE : d->ctrl_code == 0 ? -ETIMEDOUT : d->ctrl_code == CC_BABBLE ? -EOVERFLOW : -EPROTO;
}

static int uf_claim(uf_file_t *f, uint32_t i)
{
	uf_dev_t *u = f->u;
	uint32_t len;
	if (i >= UF_IFACES || !uf_iface(u, i, 0, &len)) return -ENOENT;
	if (u->owner[i] == f) return 0;
	if (u->owner[i] || uf_driver(u->d, i)) return -EBUSY;
	int r = uf_endpoints(u->d, i, u->alt[i], -ENOENT);
	if (!r) u->owner[i] = f;
	return r;
}
static int uf_release(uf_file_t *f, uint32_t i)
{
	uf_dev_t *u = f->u;
	if (i >= UF_IFACES || u->owner[i] != f) return -EINVAL;
	if (u->d) {
		uf_endpoints(u->d, i, -1, -ENOENT);
		if (u->alt[i] && !ctrl_xfer(u->d, 0x01, 11, 0, (uint16_t)i, 0, 0)) u->alt[i] = 0;
	}
	u->owner[i] = NULL;
	return 0;
}

/* a request to an interface or an endpoint is for who has it: 0 or -errno */
static int uf_may_ask(uf_file_t *f, uint8_t rtype, uint16_t idx)
{
	int who = rtype & 0x1F, i;
	if ((rtype & 0x60) == 0x40) return 0;                          /* the vendor's own: nothing to check it by */
	idx &= 0xFF;
	if (who == 1) return uf_claim(f, idx);
	if (who != 2 || !(idx & 15)) return 0;
	i = uf_iface_of_ep(f->u, (uint8_t)idx);
	if (i < 0) i = uf_iface_of_ep(f->u, (uint8_t)(idx ^ 0x80));      /* some give the wrong direction */
	return i < 0 ? -ENOENT : uf_claim(f, (uint32_t)i);
}

static int uf_busy(const uf_dev_t *u, const uf_file_t *but)
{
	for (uint32_t i = 0; i < UF_IFACES; i++) if ((u->owner[i] && u->owner[i] != but) || uf_driver(u->d, i)) return 1;
	return 0;
}
static int uf_set_config(uf_file_t *f, int v)
{
	uf_dev_t *u = f->u;
	uint8_t was = u->cfg;
	uint32_t len;
	if (uf_busy(u, NULL)) return -EBUSY;
	if (v < 0) v = 0;
	if (v > 255) return -EINVAL;
	u->cfg = (uint8_t)v;
	if (v && !uf_config(u, &len)) { u->cfg = was; return -EINVAL; }
	if (ctrl_xfer(u->d, 0x00, 9, (uint16_t)v, 0, 0, 0)) { u->cfg = was; return -EPIPE; }
	memset(u->alt, 0, sizeof u->alt);
	u->d->cfgval = (uint8_t)v;
	return 0;
}

/* ---- a driver lets go, or takes it again: serial ports only ---- */

static int uf_disconnect(usb_dev_t *d, uint32_t i)
{
	if (!uf_driver(d, i)) return -ENODATA;
	if (!d->ser) return -EBUSY;
	int in = d->dci_in, out = d->dci_out;
	ser_unplug(d);
	ep_quiesce(d, (uint32_t)in, &d->ep_in);
	ep_quiesce(d, (uint32_t)out, &d->ep_out);
	uint32_t *ic = ctx_ctrl(d);
	memset(ic, 0, d->x->ctxsize);
	ic[0] = 1u << in | 1u << out;
	ic[1] = 1u;
	if (cmd_exec(d->x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24, 0) != CC_SUCCESS) return -EIO;
	dma_free(&d->ep_in.phys);
	dma_free(&d->ep_out.phys);
	memset(&d->ep_in, 0, sizeof d->ep_in);
	memset(&d->ep_out, 0, sizeof d->ep_out);
	d->dci_in = d->dci_out = 0;
	d->ser_reset = d->ser_resets = 0;
	return 0;
}
static int uf_connect(usb_dev_t *d)
{
	uf_dev_t *u = d->uf;
	us_desc_t m;
	uint32_t len;
	const uint8_t *c = uf_config(u, &len);
	if (uf_busy(u, NULL)) return -EBUSY;
	if (!c || us_match(d->vid, d->pid, c, len, &m) == US_NONE) return 0;       /* nobody here wants it */
	return serial_attach(d, &m, u->cfg) ? -EIO : 0;
}

/* The device as after plugging in, with its number, its settings and what is claimed */
static int uf_reset(uf_file_t *f)
{
	uf_dev_t *u = f->u;
	usb_dev_t *d = u->d;
	if (uf_busy(u, f)) return -EBUSY;
	for (uint32_t i = 0; i < UF_IFACES; i++) if (u->owner[i]) uf_endpoints(d, i, -1, -ENOENT);
	if (dev_readdress(d)) return -ENODEV;
	for (uint32_t i = 0; i < UF_IFACES; i++) {
		if (u->owner[i] != f) { u->alt[i] = 0; continue; }
		if (u->alt[i] && ctrl_xfer(d, 0x01, 11, u->alt[i], (uint16_t)i, 0, 0)) u->alt[i] = 0;
		int r = uf_endpoints(d, i, u->alt[i], -ENOENT);
		if (r) return r;
	}
	return 0;
}

/* ---- the file ---- */

static int uf_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	uf_file_t *p = kmalloc(sizeof *p);
	if (!p) return -ENOMEM;
	memset(p, 0, sizeof *p);
	poll_src_init(&p->src);
	p->lock = (spinlock_t)SPINLOCK_INIT;
	if (mutex_lock_killable(&usb_lock)) { kfree(p); return -EINTR; }
	for (uint32_t i = 0; i < sizeof uf_devs / sizeof uf_devs[0]; i++)
		if (uf_devs[i] && uf_devs[i]->d && uf_devs[i]->dev.devt == in->rdev) { p->u = uf_devs[i]; break; }
	if (p->u) {
		device_get(&p->u->dev);
		p->next = p->u->files;
		p->u->files = p;
	}
	mutex_unlock(&usb_lock);
	if (!p->u) { kfree(p); return -ENODEV; }
	f->priv = p;
	return 0;
}

static int uf_close(vfs_file_t *f)
{
	uf_file_t *p = f->priv;
	if (!p) return 0;
	uf_dev_t *u = p->u;
	mutex_lock(&usb_lock);
	for (uint32_t i = 0; i < UF_IFACES; i++) if (u->owner[i] == p) uf_release(p, i);
	for (uf_file_t **q = &u->files; *q; q = &(*q)->next) if (*q == p) { *q = p->next; break; }
	mutex_unlock(&usb_lock);
	for (uf_urb_t *b = p->done, *n; b; b = n) { n = b->next; uf_urb_free(b); }
	device_put(&u->dev);
	kfree(p);
	f->priv = NULL;
	return 0;
}

/* the descriptors, as they came from the device */
static ssize_t uf_read(vfs_file_t *f, void *buf, size_t len)
{
	uf_file_t *p = f->priv;
	if (!p->u->d) return -ENODEV;
	if (f->pos < 0) return -EINVAL;
	size_t n = f->pos < (off_t)p->u->desclen ? p->u->desclen - (size_t)f->pos : 0;
	if (n > len) n = len;
	if (n && fop_copy_to(buf, p->u->desc + f->pos, n)) return -EFAULT;
	f->pos += (off_t)n;
	return (ssize_t)n;
}

static int uf_poll(vfs_file_t *f)
{
	uf_file_t *p = f->priv;
	return (p->done ? POLLOUT_SET : 0) | (p->u->d ? 0 : POLLHUP | POLLERR);
}
static struct poll_src *uf_poll_src(vfs_file_t *f) { return &((uf_file_t *)f->priv)->src; }

static uf_urb_t *uf_take(uf_file_t *f)
{
	uint64_t fl = spin_lock_irq(&f->lock);
	uf_urb_t *b = f->done;
	if (b && !(f->done = b->next)) f->done_tail = NULL;
	spin_unlock_irq(&f->lock, fl);
	return b;
}

/* Who waits looks at the event ring itself for a moment: an answer is there in microseconds,
 * and the thread that would bring it comes once a tick */
static void uf_look(uf_dev_t *u, const uf_file_t *f, const uf_urb_t *b)
{
	for (uint64_t t0 = usb_now(); usb_since(t0) < 200000 && !(b ? b->done : f->done != NULL); ) {
		if (!mutex_trylock(&usb_lock)) return;
		event_t ev;
		if (u->d) while (evt_next(u->d->x, &ev, 0)) { }
		mutex_unlock(&usb_lock);
		cpu_relax();
	}
}

static int uf_reap(uf_file_t *f, uint64_t arg, int wait)
{
	uf_urb_t *b = uf_take(f);
	if (!b && wait) {
		uf_look(f->u, f, NULL);
		long r = poll_src_wait(&f->src, POLLOUT_SET, (b = uf_take(f)) != NULL || !f->u->d, POLL_FOREVER);
		if (r && !b) return (int)r;
	}
	if (!b) b = uf_take(f);
	if (!b) return f->u->d ? -EAGAIN : -ENODEV;
	int r = b->in && b->moved && b->a.type != UT_CONTROL ? uf_copy(b, b->a.buffer, b->moved, 1) : 0;
	if (b->in && b->moved && b->a.type == UT_CONTROL && copy_to_user((void *)(uintptr_t)(b->a.buffer + 8), (void *)PHYS_TO_VIRT(b->chunk[0]), b->moved)) r = -EFAULT;
	int32_t st = b->status, got = (int32_t)b->moved, none = 0;
	if (copy_to_user((void *)(uintptr_t)(b->user + __builtin_offsetof(uf_urb_abi_t, status)), &st, 4) ||
	    copy_to_user((void *)(uintptr_t)(b->user + __builtin_offsetof(uf_urb_abi_t, actual_length)), &got, 4) ||
	    copy_to_user((void *)(uintptr_t)(b->user + __builtin_offsetof(uf_urb_abi_t, error_count)), &none, 4) ||
	    copy_to_user((void *)(uintptr_t)arg, &b->user, 8)) r = -EFAULT;
	uf_urb_free(b);
	return r;
}

/* An endpoint this file may use now, or NULL with *e. usb_lock */
static uf_ep_t *uf_ep_for(uf_file_t *f, uint8_t addr, int *e)
{
	int i = uf_iface_of_ep(f->u, addr);
	*e = i < 0 ? -ENOENT : uf_claim(f, (uint32_t)i);
	if (*e) return NULL;
	uf_ep_t *p = f->u->ep[(addr & 15u) * 2 + (addr >> 7)];
	if (!p) *e = -EINVAL;                   /* isochronous */
	return p;
}

/* b is ready to go: onto its endpoint. 0, or -errno and it is still the caller's */
static int uf_send(uf_file_t *f, uf_urb_t *b, uint8_t addr, int type)
{
	int e;
	uf_ep_t *p = uf_ep_for(f, addr, &e);
	if (!p) return e;
	if (type == UT_INTERRUPT && p->type != 3) return -EINVAL;
	b->dci = (uint8_t)((addr & 15u) * 2 + (addr >> 7));
	b->zlp = !b->in && b->a.flags & UFL_ZERO_PACKET && b->len && b->len % p->mps == 0;
	uf_unhalt(f->u->d, p, b->dci);
	if (p->used + b->nchunk + 2 > RING_TRBS - 2) return -ENOMEM;
	uf_push(f->u->d, p, b);
	return 0;
}

static int uf_submit(uf_file_t *f, uint64_t arg)
{
	uf_urb_abi_t a;
	uint8_t setup[8];
	if (copy_from_user(&a, (void *)(uintptr_t)arg, sizeof a)) return -EFAULT;
	if (a.type == UT_ISO || a.type > UT_BULK || a.buffer_length < 0 || (uint32_t)a.buffer_length > UF_URB_MAX || (a.buffer_length && !a.buffer)) return -EINVAL;
	uint32_t len = (uint32_t)a.buffer_length;
	if (a.type == UT_CONTROL) {
		if (a.endpoint & 15 || len < 8 || len > UF_CTRL_MAX + 8) return -EINVAL;
		if (copy_from_user(setup, (void *)(uintptr_t)a.buffer, 8)) return -EFAULT;
		uint32_t n = (uint32_t)(setup[6] | setup[7] << 8);
		if (n > len - 8) return -EINVAL;
		len = n;
	}
	uf_urb_t *b = uf_urb_new(f, len);
	if (!b) return -ENOMEM;
	b->a = a;
	b->user = arg;
	b->in = a.type == UT_CONTROL ? setup[0] >> 7 && len : a.endpoint >> 7;
	int r = 0;
	if (!b->in && len) r = uf_copy(b, a.buffer + (a.type == UT_CONTROL ? 8 : 0), len, 0);
	else for (uint32_t i = 0; i < b->nchunk; i++) memset((void *)PHYS_TO_VIRT(b->chunk[i]), 0, uf_room(b->len, i));
	if (!r && mutex_lock_killable(&usb_lock)) r = -EINTR;
	if (r) { uf_urb_free(b); return r; }
	usb_dev_t *d = f->u->d;
	if (!d) r = -ENODEV;
	else if (a.type != UT_CONTROL) r = uf_send(f, b, a.endpoint, a.type);
	else {
		uf_ctrl_abi_t c = { .rtype = setup[0], .req = setup[1], .val = (uint16_t)(setup[2] | setup[3] << 8), .idx = (uint16_t)(setup[4] | setup[5] << 8), .len = (uint16_t)len };
		r = c.rtype == 0 && (c.req == 5 || c.req == 9) ? -EINVAL : uf_may_ask(f, c.rtype, c.idx);
		if (!r) {
			if (!b->in && len) memcpy(d->dma, (void *)PHYS_TO_VIRT(b->chunk[0]), len);
			int n = uf_control(d, &c);
			if (n > 0 && b->in) memcpy((void *)PHYS_TO_VIRT(b->chunk[0]), d->dma, (size_t)n);
			b->moved = n > 0 ? (uint32_t)n : 0;
			uf_finish(b, n < 0 ? n : 0);
		}
	}
	mutex_unlock(&usb_lock);
	if (r) uf_urb_free(b);
	return r;
}

static int uf_discard(uf_file_t *f, uint64_t user)
{
	uf_dev_t *u = f->u;
	for (uint32_t dci = 2; dci < 32; dci++)
		for (uf_urb_t *b = u->ep[dci] ? u->ep[dci]->head : NULL; b; b = b->next)
			if (b->f == f && b->user == user) return uf_cancel(u->d, b, -ENOENT);
	return -EINVAL;
}

static int uf_bulk(uf_file_t *f, uint64_t arg)
{
	uf_bulk_abi_t a;
	if (copy_from_user(&a, (void *)(uintptr_t)arg, sizeof a)) return -EFAULT;
	if (a.len > UF_URB_MAX || a.ep & ~0x8Fu) return -EINVAL;
	uf_urb_t *b = uf_urb_new(f, a.len);
	if (!b) return -ENOMEM;
	b->in = (uint8_t)(a.ep >> 7);
	int r = 0;
	if (!b->in) r = uf_copy(b, a.data, a.len, 0);
	else for (uint32_t i = 0; i < b->nchunk; i++) memset((void *)PHYS_TO_VIRT(b->chunk[i]), 0, uf_room(b->len, i));
	if (!r && mutex_lock_killable(&usb_lock)) r = -EINTR;
	if (r) { uf_urb_free(b); return r; }
	r = f->u->d ? uf_send(f, b, (uint8_t)a.ep, UT_BULK) : -ENODEV;
	mutex_unlock(&usb_lock);
	if (r) { uf_urb_free(b); return r; }
	uf_look(f->u, f, b);
	long w = poll_src_wait(&f->src, POLLOUT_SET, b->done, a.ms ? mono_ns() + a.ms * 1000000ULL : POLL_FOREVER);
	if (w) {
		mutex_lock(&usb_lock);
		if (!b->done && f->u->d) uf_cancel(f->u->d, b, (int)w);
		mutex_unlock(&usb_lock);
	}
	r = b->status ? b->status : (int)b->moved;
	if (r > 0 && b->in && uf_copy(b, a.data, b->moved, 1)) r = -EFAULT;
	uf_urb_free(b);
	return r;
}

static int uf_control_call(uf_file_t *f, uint64_t arg)
{
	uf_ctrl_abi_t c;
	if (copy_from_user(&c, (void *)(uintptr_t)arg, sizeof c)) return -EFAULT;
	if (c.len > UF_CTRL_MAX) return -EINVAL;
	if (c.rtype == 0 && (c.req == 5 || c.req == 9)) return -EINVAL;     /* its address is the kernel's; SETCONFIGURATION is there */
	uint8_t *p = c.len ? kmalloc(c.len) : NULL;
	if (c.len && !p) return -ENOMEM;
	int in = c.rtype >> 7, r = 0;
	if (!in && c.len && copy_from_user(p, (void *)(uintptr_t)c.data, c.len)) r = -EFAULT;
	if (!r && mutex_lock_killable(&usb_lock)) r = -EINTR;
	if (!r) {
		usb_dev_t *d = f->u->d;
		r = d ? uf_may_ask(f, c.rtype, c.idx) : -ENODEV;
		if (!r) {
			if (!in && c.len) memcpy(d->dma, p, c.len);
			r = uf_control(d, &c);
			if (in && r > 0) memcpy(p, d->dma, (size_t)r);
		}
		mutex_unlock(&usb_lock);
	}
	if (in && r > 0 && copy_to_user((void *)(uintptr_t)c.data, p, (size_t)r)) r = -EFAULT;
	kfree(p);
	return r;
}

#define UFC_CONTROL     0xC0185500u
#define UFC_BULK        0xC0185502u
#define UFC_RESETEP     0x80045503u
#define UFC_SETINTF     0x80085504u
#define UFC_SETCONFIG   0x80045505u
#define UFC_GETDRIVER   0x41045508u
#define UFC_SUBMIT      0x8038550Au
#define UFC_DISCARD     0x0000550Bu
#define UFC_REAP        0x4008550Cu
#define UFC_REAPNDELAY  0x4008550Du
#define UFC_CLAIM       0x8004550Fu
#define UFC_RELEASE     0x80045510u
#define UFC_CONNECTINFO 0x40085511u
#define UFC_IOCTL       0xC0105512u
#define UFC_RESET       0x00005514u
#define UFC_CLEAR_HALT  0x80045515u
#define UFC_DISCONNECT  0x5516u          /* inside UFC_IOCTL */
#define UFC_CONNECT     0x5517u
#define UFC_CAPS        0x8004551Au
#define UFC_DISCLAIM    0x8108551Bu
#define UFC_SPEED       0x0000551Fu
#define UF_CAPS         (0x01u | 0x04u | 0x10u)      /* zero packets, URBs of any size, reaping after the unplug */

static const uint8_t uf_speed[] = { 0, 2, 1, 3, 5, 6 };      /* xHCI's number to Linux's */

/* what needs the device, under usb_lock; a: the argument, copied */
static int uf_device_call(uf_file_t *f, uint32_t cmd, uint64_t arg, uint32_t *a, char *name)
{
	uf_dev_t *u = f->u;
	usb_dev_t *d = u->d;
	uint32_t len;
	int e;
	if (!d) return -ENODEV;
	switch (cmd) {
	case UFC_CLAIM:   return uf_claim(f, a[0]);
	case UFC_RELEASE: return uf_release(f, a[0]);
	case UFC_DISCARD: return uf_discard(f, arg);
	case UFC_RESET:   return uf_reset(f);
	case UFC_SETCONFIG: return uf_set_config(f, (int)a[0]);
	case UFC_GETDRIVER: {
		const char *s = a[0] < UF_IFACES ? uf_driver(d, a[0]) : NULL;
		if (!s && a[0] < UF_IFACES && u->owner[a[0]]) s = "usbfs";
		if (!s) return -ENODATA;
		ksnprintf(name, 64, "%s", s);
		return 0;
	}
	case UFC_SETINTF:
		if ((e = uf_claim(f, a[0]))) return e;
		if (a[1] > 255 || !uf_iface(u, a[0], (int)a[1], &len)) return -EINVAL;
		if ((e = uf_endpoints(d, a[0], -1, -ENOENT))) return e;
		if (!ctrl_xfer(d, 0x01, 11, (uint16_t)a[1], (uint16_t)a[0], 0, 0)) u->alt[a[0]] = (uint8_t)a[1];
		else if (a[1] != u->alt[a[0]]) e = -EPIPE;       /* a device with one setting may stall the request */
		len = (uint32_t)uf_endpoints(d, a[0], u->alt[a[0]], -ENOENT);
		return e ? e : (int)len;
	case UFC_RESETEP: case UFC_CLEAR_HALT: {
		uf_ep_t *p = uf_ep_for(f, (uint8_t)a[0], &e);
		if (!p) return e;
		if (cmd == UFC_CLEAR_HALT && ctrl_xfer(d, 0x02, 1, 0, p->addr, 0, 0)) return -EPIPE;
		return uf_sequence(d, p, (p->addr & 15u) * 2 + (p->addr >> 7));
	}
	case UFC_DISCONNECT: return a[0] < UF_IFACES && u->owner[a[0]] ? uf_release(u->owner[a[0]], a[0]) : uf_disconnect(d, a[0]);
	case UFC_CONNECT:    return uf_connect(d);
	case UFC_DISCLAIM: {
		const char *s = uf_driver(d, a[0]);
		if (s && ((a[1] & 1 && strcmp(name, s)) || (a[1] & 2 && !strcmp(name, s)))) return -EBUSY;
		if (s && (e = uf_disconnect(d, a[0]))) return e;
		return uf_claim(f, a[0]);
	}
	}
	return -ENOTTY;
}

static int uf_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	uf_file_t *f = file->priv;
	uint32_t a[4] = { 0 }, n = 0;
	char name[256] = "";
	if (!(file->flags & (O_WRONLY | O_RDWR))) return -EPERM;
	switch (cmd) {
	case UFC_CONTROL:    return uf_control_call(f, arg);
	case UFC_BULK:       return uf_bulk(f, arg);
	case UFC_SUBMIT:     return uf_submit(f, arg);
	case UFC_REAP:       return uf_reap(f, arg, 1);
	case UFC_REAPNDELAY: return uf_reap(f, arg, 0);
	case UFC_CAPS:       a[0] = UF_CAPS; return copy_to_user((void *)(uintptr_t)arg, a, 4) ? -EFAULT : 0;
	case UFC_SPEED:      return uf_speed[f->u->speed < sizeof uf_speed ? f->u->speed : 0];
	case UFC_CONNECTINFO: a[0] = f->u->num; a[1] = f->u->speed == 2; return copy_to_user((void *)(uintptr_t)arg, a, 8) ? -EFAULT : 0;
	case UFC_RESET: case UFC_DISCARD: break;
	case UFC_RESETEP: case UFC_CLEAR_HALT: case UFC_SETCONFIG: case UFC_CLAIM: case UFC_RELEASE: case UFC_GETDRIVER: n = 4; break;
	case UFC_SETINTF:  n = 8; break;
	case UFC_IOCTL:    n = 8; break;
	case UFC_DISCLAIM: n = 8; break;
	default: return -ENOTTY;
	}
	if (n && copy_from_user(a, (void *)(uintptr_t)arg, n)) return -EFAULT;
	if (cmd == UFC_IOCTL) {
		if (a[1] != UFC_DISCONNECT && a[1] != UFC_CONNECT) return -ENOTTY;
		cmd = a[1];
	}
	if (cmd == UFC_DISCLAIM) {
		if (copy_from_user(name, (void *)(uintptr_t)(arg + 8), sizeof name)) return -EFAULT;
		name[sizeof name - 1] = 0;
	}
	if (mutex_lock_killable(&usb_lock)) return -EINTR;
	int r = uf_device_call(f, cmd, arg, a, name);
	mutex_unlock(&usb_lock);
	if (!r && cmd == UFC_GETDRIVER && copy_to_user((void *)(uintptr_t)(arg + 4), name, 64)) r = -EFAULT;
	return r;
}

static vfs_fops_t uf_fops = {
	.open = uf_open, .close = uf_close, .read = uf_read, .poll = uf_poll, .poll_src = uf_poll_src, .ioctl = uf_ioctl,
};

/* ---- /sys/bus/usb/devices ---- */

static uf_dev_t *uf_of(device_t *d) { return (uf_dev_t *)d; }       /* its first member */
static uint32_t uf_le16(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8); }

enum { UA_DESC, UA_BUS, UA_NUM, UA_SPEED, UA_CFG, UA_VID, UA_PID, UA_BCD, UA_VER, UA_CLASS, UA_SUB, UA_PROTO, UA_NCFG, UA_NIF, UA_MPS0,
       UA_MAKER, UA_PRODUCT, UA_SERIAL, UA_ZERO, UA_PATH, UA_ATTR, UA_POWER, UA_REMOVABLE };
static int uf_show(device_t *dev, const dev_attr_t *a, char *buf, int cap);
#define UA(n, k) { .name = n, .mode = 0444, .cap = (k) == UA_DESC ? 32768 : 0, .show = uf_show, .which = k }
static const dev_attr_t uf_attrs[] = {
	UA("descriptors", UA_DESC), UA("busnum", UA_BUS), UA("devnum", UA_NUM), UA("speed", UA_SPEED), UA("bConfigurationValue", UA_CFG),
	UA("idVendor", UA_VID), UA("idProduct", UA_PID), UA("bcdDevice", UA_BCD), UA("version", UA_VER), UA("bDeviceClass", UA_CLASS),
	UA("bDeviceSubClass", UA_SUB), UA("bDeviceProtocol", UA_PROTO), UA("bNumConfigurations", UA_NCFG), UA("bNumInterfaces", UA_NIF),
	UA("bMaxPacketSize0", UA_MPS0), UA("manufacturer", UA_MAKER), UA("product", UA_PRODUCT), UA("serial", UA_SERIAL), UA("maxchild", UA_ZERO),
	UA("devpath", UA_PATH), UA("bmAttributes", UA_ATTR), UA("bMaxPower", UA_POWER), UA("removable", UA_REMOVABLE), { .name = NULL },
};
static int uf_show(device_t *dev, const dev_attr_t *a, char *buf, int cap)
{
	const uf_dev_t *u = uf_of(dev);
	const uint8_t *d = u->desc;
	static const char *const speed[] = { "0", "12", "1.5", "480", "5000", "10000" };
	uint32_t len;
	const uint8_t *c = uf_config(u, &len);
	size_t n = (size_t)cap;
	switch (a->which) {
	case UA_DESC: {
		uint32_t k = u->desclen < (uint32_t)cap ? u->desclen : (uint32_t)cap;
		memcpy(buf, d, k);
		return (int)k;
	}
	case UA_BUS:   return ksnprintf(buf, n, "%u\n", u->bus);
	case UA_NUM:   return ksnprintf(buf, n, "%u\n", u->num);
	case UA_SPEED: return ksnprintf(buf, n, "%s\n", speed[u->speed < 6 ? u->speed : 0]);
	case UA_CFG:   return u->cfg ? ksnprintf(buf, n, "%u\n", u->cfg) : ksnprintf(buf, n, "\n");
	case UA_VID:   return ksnprintf(buf, n, "%04x\n", uf_le16(d + 8));
	case UA_PID:   return ksnprintf(buf, n, "%04x\n", uf_le16(d + 10));
	case UA_BCD:   return ksnprintf(buf, n, "%04x\n", uf_le16(d + 12));
	case UA_VER:   return ksnprintf(buf, n, "%2x.%02x\n", d[3], d[2]);
	case UA_CLASS: return ksnprintf(buf, n, "%02x\n", d[4]);
	case UA_SUB:   return ksnprintf(buf, n, "%02x\n", d[5]);
	case UA_PROTO: return ksnprintf(buf, n, "%02x\n", d[6]);
	case UA_NCFG:  return ksnprintf(buf, n, "%u\n", d[17]);
	case UA_NIF:   return ksnprintf(buf, n, "%2u\n", c ? c[4] : 0);
	case UA_MPS0:  return ksnprintf(buf, n, "%u\n", u->speed >= 4 ? 1u << d[7] : d[7]);
	case UA_MAKER: case UA_PRODUCT: case UA_SERIAL: return ksnprintf(buf, n, "%s\n", u->text[a->which - UA_MAKER]);
	case UA_ZERO:  return ksnprintf(buf, n, "0\n");
	case UA_PATH:  { const char *s = strchr(u->dev.name, '-'); return ksnprintf(buf, n, "%s\n", s ? s + 1 : "0"); }
	case UA_ATTR:  return ksnprintf(buf, n, "%02x\n", c ? c[7] : 0);
	case UA_POWER: return ksnprintf(buf, n, "%umA\n", c ? c[8] * (u->speed >= 4 ? 8u : 2u) : 0);
	case UA_REMOVABLE: return ksnprintf(buf, n, "unknown\n");
	}
	return -EIO;
}
static const dev_attr_t *const uf_groups[] = { uf_attrs, NULL };

static int uf_uevent(device_t *dev, char *env, int cap)
{
	const uf_dev_t *u = uf_of(dev);
	const uint8_t *d = u->desc;
	return ksnprintf(env, (size_t)cap, "DRIVER=usb\nPRODUCT=%x/%x/%x\nTYPE=%u/%u/%u\nBUSNUM=%03u\nDEVNUM=%03u\n", uf_le16(d + 8), uf_le16(d + 10), uf_le16(d + 12),
	                 d[4], d[5], d[6], u->bus, u->num);
}

/* its interfaces, each a directory inside the device's */
enum { UI_NUM = 64, UI_ALT, UI_NEP, UI_CLASS, UI_SUB, UI_PROTO, UI_ALIAS };
static int ui_alias(const struct uf_iface *i, char *buf, size_t n)
{
	const uint8_t *d = i->u->desc, *c = i->desc;
	return ksnprintf(buf, n, "usb:v%04Xp%04Xd%04Xdc%02Xdsc%02Xdp%02Xic%02Xisc%02Xip%02Xin%02X\n", uf_le16(d + 8), uf_le16(d + 10), uf_le16(d + 12), d[4], d[5], d[6], c[5], c[6], c[7], c[2]);
}
static int ui_show(device_t *dev, const dev_attr_t *a, char *buf, int cap)
{
	const struct uf_iface *i = (const struct uf_iface *)dev;
	const uint8_t *c = i->desc;
	size_t n = (size_t)cap;
	switch (a->which) {
	case UI_NUM:   return ksnprintf(buf, n, "%02x\n", c[2]);
	case UI_ALT:   return ksnprintf(buf, n, "%2u\n", i->u->alt[c[2] % UF_IFACES]);
	case UI_NEP:   return ksnprintf(buf, n, "%02x\n", c[4]);
	case UI_CLASS: return ksnprintf(buf, n, "%02x\n", c[5]);
	case UI_SUB:   return ksnprintf(buf, n, "%02x\n", c[6]);
	case UI_PROTO: return ksnprintf(buf, n, "%02x\n", c[7]);
	case UI_ALIAS: return ui_alias(i, buf, n);
	}
	return -EIO;
}
#define UI(n, k) { .name = n, .mode = 0444, .show = ui_show, .which = k }
static const dev_attr_t ui_attrs[] = {
	UI("bInterfaceNumber", UI_NUM), UI("bAlternateSetting", UI_ALT), UI("bNumEndpoints", UI_NEP), UI("bInterfaceClass", UI_CLASS),
	UI("bInterfaceSubClass", UI_SUB), UI("bInterfaceProtocol", UI_PROTO), UI("modalias", UI_ALIAS), { .name = NULL },
};
static const dev_attr_t *const ui_groups[] = { ui_attrs, NULL };
static int ui_uevent(device_t *dev, char *env, int cap)
{
	const struct uf_iface *i = (const struct uf_iface *)dev;
	const uint8_t *d = i->u->desc, *c = i->desc;
	int n = ksnprintf(env, (size_t)cap, "PRODUCT=%x/%x/%x\nTYPE=%u/%u/%u\nINTERFACE=%u/%u/%u\nMODALIAS=", uf_le16(d + 8), uf_le16(d + 10), uf_le16(d + 12), d[4], d[5], d[6], c[5], c[6], c[7]);
	return n + ui_alias(i, env + n, (size_t)(cap - n));
}
static void ui_nothing(device_t *d) { (void)d; }                /* part of its device's memory, which it holds */

static void uf_dev_free(device_t *dev)
{
	uf_dev_t *u = uf_of(dev);
	kfree(u->ifaces);
	kfree(u->desc);
	kfree(u);
}

/* a string of the device as UTF-8, nothing below a space in it */
static void uf_string(usb_dev_t *d, uint8_t index, char *out, int cap)
{
	int o = 0;
	if (index && !ctrl_xfer(d, 0x80, 6, 0x0300, 0, 4, 1)) {
		uint16_t lang = (uint16_t)uf_le16(d->dma + 2);
		if (!ctrl_xfer(d, 0x80, 6, (uint16_t)(0x0300 | index), lang, 254, 1))
			for (uint32_t i = 2, n = d->dma[0]; i + 1 < n && i < 254 && o + 4 < cap; i += 2) {
				uint32_t c = uf_le16(d->dma + i);
				if (c >= 0xD800 && c < 0xE000) c = '?';
				if (c < 0x20 || c == 0x7F) c = ' ';
				if (c < 0x80) out[o++] = (char)c;
				else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
				else { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
			}
	}
	while (o && out[o - 1] == ' ') o--;
	out[o] = 0;
}

static uint8_t *uf_descriptors(usb_dev_t *d, uint32_t *len)
{
	if (ctrl_xfer(d, 0x80, 6, 0x0100, 0, 18, 1)) return NULL;
	uint32_t ncfg = d->dma[17] > 8 ? 8 : d->dma[17], at = 18;
	uint8_t *p = kmalloc(18 + ncfg * 4096);
	if (!p) return NULL;
	memcpy(p, d->dma, 18);
	for (uint32_t i = 0; i < ncfg; i++) {
		if (ctrl_xfer(d, 0x80, 6, (uint16_t)(0x0200 | i), 0, 9, 1)) break;
		uint32_t n = uf_le16(d->dma + 2);
		if (n < 9 || n > 4096 || ctrl_xfer(d, 0x80, 6, (uint16_t)(0x0200 | i), 0, (uint16_t)n, 1)) break;
		memcpy(p + at, d->dma, n);
		at += n;
	}
	*len = at;
	return p;
}

/* "1-4.2": the bus, the ports down to the device */
static int uf_name(const usb_dev_t *d, char *out, size_t cap)
{
	if (!d->parent) return ksnprintf(out, cap, "%u-%u", (unsigned)(d->x - g_hc) + 1, d->port + 1u);
	int n = uf_name(d->parent, out, cap);
	return n + ksnprintf(out + n, cap - (size_t)n, ".%u", d->hub_port);
}

static void uf_publish(usb_dev_t *d)
{
	static uint8_t last[MAX_HC];
	uint32_t len, slot = 0;
	uf_dev_t *u = kmalloc(sizeof *u);
	if (!u) return;
	memset(u, 0, sizeof *u);
	u->desc = uf_descriptors(d, &u->desclen);
	while (slot < sizeof uf_devs / sizeof uf_devs[0] && uf_devs[slot]) slot++;
	if (!u->desc || slot == sizeof uf_devs / sizeof uf_devs[0]) { kfree(u->desc); kfree(u); return; }
	uf_string(d, u->desc[14], u->text[0], sizeof u->text[0]);
	uf_string(d, u->desc[15], u->text[1], sizeof u->text[1]);
	uf_string(d, u->desc[16], u->text[2], sizeof u->text[2]);
	if (!d->serial[0]) string_serial(d, u->desc[16]);              /* to know it again after a reset */
	int h = (int)(d->x - g_hc);
	u->bus = (uint16_t)(h + 1);
	for (int again = 1; again; ) {                                 /* 1 is the root hub's, on Linux */
		last[h] = last[h] < 2 || last[h] >= 127 ? 2 : (uint8_t)(last[h] + 1);
		again = 0;
		for (uint32_t i = 0; i < sizeof uf_devs / sizeof uf_devs[0]; i++) again |= uf_devs[i] && uf_devs[i]->bus == u->bus && uf_devs[i]->num == last[h];
	}
	u->num = last[h];
	u->speed = d->speed;
	u->cfg = d->cfgval;
	device_init(&u->dev);
	uf_name(d, u->dev.name, sizeof u->dev.name);
	if (sysfs_pci_devpath(d->x->bdf, u->base, sizeof u->base) >= 0) u->dev.base = u->base;
	ksnprintf(u->node, sizeof u->node, "bus/usb/%03u/%03u", u->bus, u->num);
	u->dev.cls = "usb"; u->dev.on_bus = 1; u->dev.type = "usb_device"; u->dev.groups = uf_groups;
	u->dev.devt = device_mkdev(UF_MAJOR, (u->bus - 1u) * 128 + u->num - 1u);
	u->dev.devt_valid = 1; u->dev.devname = u->node; u->dev.devmode = 0664; u->dev.fops = &uf_fops;
	u->dev.uevent = uf_uevent; u->dev.release = uf_dev_free;
	u->d = d;
	d->uf = u;
	uf_devs[slot] = u;
	if (device_add(&u->dev)) { uf_devs[slot] = NULL; d->uf = NULL; device_put(&u->dev); return; }
	const uint8_t *c = uf_config(u, &len);
	u->ifaces = c && c[4] ? kmalloc(c[4] * sizeof *u->ifaces) : NULL;
	if (!u->ifaces) return;
	memset(u->ifaces, 0, c[4] * sizeof *u->ifaces);
	for (uint32_t i = 0; i < UF_IFACES && u->nifaces < c[4]; i++) {
		const uint8_t *p = uf_iface(u, i, 0, &len);
		if (!p) continue;
		struct uf_iface *q = &u->ifaces[u->nifaces];
		q->u = u; q->desc = p;
		device_init(&q->dev);
		ksnprintf(q->dev.name, sizeof q->dev.name, "%s:%u.%u", u->dev.name, u->cfg, i);
		q->dev.parent = &u->dev; q->dev.cls = "usb"; q->dev.on_bus = 1; q->dev.type = "usb_interface"; q->dev.groups = ui_groups;
		q->dev.uevent = ui_uevent; q->dev.release = ui_nothing;
		if (device_add(&q->dev)) break;
		u->nifaces++;
	}
}

/* the controller has given the device's slot up: nothing of it is used any more */
static void uf_gone(uf_dev_t *u)
{
	u->d = NULL;
	for (uint32_t dci = 0; dci < 32; dci++) {
		uf_ep_t *e = u->ep[dci];
		if (!e) continue;
		while (e->head) { uf_urb_t *b = e->head; b->moved = 0; uf_unqueue(e, b); uf_finish(b, -ENODEV); }
		dma_free(&e->ring.phys);
		kfree(e);
		u->ep[dci] = NULL;
	}
	for (uf_file_t *f = u->files; f; f = f->next) poll_src_gone(&f->src);
	for (uint32_t i = 0; i < sizeof uf_devs / sizeof uf_devs[0]; i++) if (uf_devs[i] == u) uf_devs[i] = NULL;
	/* an interface's last reference gives back its own on the device, not its memory */
	for (int i = u->nifaces; i--; ) { device_del(&u->ifaces[i].dev); device_put(&u->ifaces[i].dev); }
	device_del(&u->dev);
	device_put(&u->dev);
}

/* From the usbd thread: devices that came are shown, endpoints that met an error go on */
static void usbfs_service(void)
{
	for (int i = 0; i < MAX_DEVS; i++) {
		usb_dev_t *d = &g_devs[i];
		if (!d->used || d->gone || !d->slot) continue;
		if (!d->uf && !d->uf_tried) { d->uf_tried = 1; uf_publish(d); }
		for (uint32_t dci = 2; d->uf && dci < 32; dci++) if (d->uf->ep[dci]) uf_unhalt(d, d->uf->ep[dci], dci);
	}
}
