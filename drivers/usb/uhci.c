/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * UHCI (Intel's USB 1.1 host controller: ICH, PIIX, and VIA's) for keyboards
 * and mice in boot protocol, the devices an old PC needs to be used at all.
 * The register and descriptor layouts are the UHCI 1.1 specification's; the
 * order of the bring-up (legacy-support SMIs off, global and HC reset, frame
 * list, run) follows what Linux's uhci-hcd and FreeBSD's uhci(4) do.
 *
 * Schedule: every frame points at one anchor QH; each interrupt endpoint has
 * its own QH after it, holding one TD that the poll thread re-arms; the
 * control QH comes last. Control transfers are synchronous, one at a time,
 * from the thread (or boot) that enumerates. No interrupts: the thread looks
 * at the TDs every few milliseconds, which a keyboard (bInterval 10 ms and
 * more) does not notice.
 *
 * Mass storage: a bulk QH after the control QH, one transfer at a time, its TDs
 * on a page of their own; the protocol and the disk are drivers/usb/usb_bot.c's,
 * shared with xHCI. One lock (uhci_lock) holds every control and bulk transfer:
 * a disk is read from any process.
 *
 * Not yet: hubs and devices in report protocol only. They are named in the
 * log and on /proc/hwdiag and left alone.
 */
#include <uapi/types.h>
#include <kernel/input.h>
#include <kernel/pci.h>
#include <kernel/kprintf.h>
#include <kernel/hwdiag.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/vm.h>
#include <asm/io.h>
#include <asm/arch.h>
#include <asm/mmu.h>
#include <drivers/input/ps2.h>
#include <kernel/input_dev.h>
#include <drivers/usb/usb_time.h>
#include <drivers/usb/hid_kbd.h>
#include <drivers/usb/uhci.h>
#include <drivers/usb/usb_bot.h>
#include <kernel/sync.h>
#include <kernel/hal.h>

/* registers, from the I/O BAR (BAR4) */
#define R_CMD     0x00
#define R_STS     0x02
#define R_INTR    0x04
#define R_FRNUM   0x06
#define R_FLBASE  0x08
#define R_SOF     0x0C
#define R_PORT    0x10             /* + 2 per port */
#define CMD_RS    0x0001
#define CMD_HCRST 0x0002
#define CMD_GRST  0x0004
#define CMD_CF    0x0040
#define CMD_MAXP  0x0080
#define STS_HCH   0x0020
#define STS_HSE   0x0008          /* host system error: a PCI fault (DMA, master abort) */
#define STS_HCPE  0x0010          /* host controller process error: a bad schedule */
#define P_CCS     0x0001
#define P_CSC     0x0002
#define P_PE      0x0004
#define P_PEC     0x0008
#define P_LSDA    0x0100
#define P_PR      0x0200
#define P_RWC     (P_CSC | P_PEC)
#define PCI_LEGSUP 0xC0
#define LEGSUP_RWC 0x8F00          /* clear the BIOS's trap status, no SMIs */

/* link pointers */
#define L_T   1u
#define L_Q   2u
#define L_VF  4u
/* TD control and status */
#define TD_ACTIVE  (1u << 23)
#define TD_STALL   (1u << 22)
#define TD_ERRMASK (0x7Eu << 16)   /* stalled, buffer, babble, NAK, CRC/timeout, bitstuff */
#define TD_NAK     (1u << 19)
#define TD_LS      (1u << 26)
#define TD_SPD     (1u << 29)
#define TD_CERR3   (3u << 27)
#define PID_SETUP  0x2D
#define PID_IN     0x69
#define PID_OUT    0xE1

typedef struct { volatile uint32_t link, cs, token, buf; } __attribute__((aligned(16))) td_t;
typedef struct { volatile uint32_t head, elem, pad[2]; } __attribute__((aligned(16))) qh_t;

#define MAX_HC   4
#define MAX_PORTS 7                /* the root hub's limit (Linux UHCI_RH_MAXCHILD) */
#define CTD_MAX  64                /* control TDs: setup, data, status */
#define MAX_EP   8
#define BTD_MAX  256               /* a page of bulk TDs: 16 KB at 64-byte packets */
#define MAX_MSC  4
#define MSC_DATA_ORDER 2           /* 16 KB data stage, contiguous below 4 GB */

struct uhci_hc;
typedef struct {
	struct uhci_hc *hc;
	uint8_t  used, port, addr, ep, ls, mps, kind, toggle, iface, mps0;
	qh_t    *qh;  uint32_t qh_phys;
	td_t    *td;  uint32_t td_phys;
	uint8_t *buf; uint32_t buf_phys;
	uint8_t  prev[8];
	struct input_dev *idev;          /* its eventN */
	uint32_t reports, errors;
	uint8_t  raw[8][8], rawlen[8];   /* the last reports as they came, for /proc/hwdiag */
	uint8_t  rawpos;
} uhci_ep_t;

typedef struct uhci_hc {
	uint16_t io;
	uint8_t  bus, dev, fn, idx;
	uint32_t *frames;  uint32_t frames_phys;
	uint8_t  *pool;    uint32_t pool_phys;      /* QHs and TDs */
	uint8_t  *dbuf;    uint32_t dbuf_phys;      /* control data, interrupt buffers */
	qh_t     *anchor, *ctrl, *bulk;
	td_t     *ctd;
	td_t     *btd;   uint32_t btd_phys;      /* bulk TDs, a page: BTD_MAX */
	uint8_t   next_addr;
	struct { uint8_t present, ls, addr, kind; uint16_t vid, pid; uint8_t cls; } port[MAX_PORTS];
	uint8_t   nports;                         /* counted at start, not assumed */
} uhci_hc_t;

#define KIND_KBD   1
#define KIND_MOUSE 2
#define KIND_HUB   3
#define KIND_DISK  4
#define KIND_OTHER 5

static uhci_hc_t g_hc[MAX_HC];
/* Waits for the controller give the CPU away once the scheduler runs the poll
 * thread: a bulk transfer takes milliseconds (frames), and a process reading a
 * disk spun in the kernel until the soft-lockup detector spoke. During boot's
 * enumeration there is nothing to give it to. */
static volatile int may_yield;

static void uhci_wait_step(void)
{
	if (may_yield) arch_yield();
	else cpu_relax();
}
static int       n_hc;
static uhci_ep_t g_ep[MAX_EP];


static void uhci_delay_ms(uint32_t ms)
{
	uint64_t t = usb_now();
	while (usb_since(t) < ms * USB_NS_PER_MS) cpu_relax();
}

/* a zeroed page the controller can reach: UHCI addresses 32 bits */
static void *dma32_page(uint32_t *phys)
{
	void *p = buddy_alloc(0);
	if (!p) return 0;
	uint64_t pa = (uint64_t)p;
	if (pa >> 32) { buddy_free(pa, 0); return 0; }
	void *v = (void *)PHYS_TO_VIRT(pa);
	memset(v, 0, 4096);
	*phys = (uint32_t)pa;
	return v;
}

static uint32_t pool_phys(uhci_hc_t *h, const volatile void *p)
{
	return h->pool_phys + (uint32_t)((const uint8_t *)p - h->pool);
}

/* ---- control transfers ---- */

static void td_fill(td_t *t, uint32_t link, int ls, uint8_t pid, uint8_t addr, uint8_t ep,
                    int toggle, uint32_t len, uint32_t buf, uint32_t extra)
{
	t->link  = link;
	t->cs    = TD_ACTIVE | TD_CERR3 | (ls ? TD_LS : 0) | extra;
	t->token = pid | (uint32_t)addr << 8 | (uint32_t)ep << 15 | (uint32_t)(toggle & 1) << 19 |
	           ((len ? len - 1 : 0x7FF) & 0x7FF) << 21;
	t->buf   = buf;
}

/* One control transfer to addr; data (len bytes) goes through h->dbuf + 64.
 * Returns the data bytes moved, or -1. A short IN data stage jumps to the
 * status stage, as Linux's uhci_fixup_short_transfer does. */
static int ctrl_xfer(uhci_hc_t *h, uint8_t addr, int ls, uint8_t mps, const uint8_t setup[8],
                     uint16_t len)
{
	int in = setup[0] & 0x80;
	if (!mps) mps = 8;
	int ndata = (len + mps - 1) / mps;
	if (ndata + 2 > CTD_MAX) return -1;
	memcpy(h->dbuf, setup, 8);
	td_t *t = h->ctd;
	uint32_t data = h->dbuf_phys + 64;
	int n = 0;
	td_fill(&t[n], 0, ls, PID_SETUP, addr, 0, 0, 8, h->dbuf_phys, 0);
	n++;
	for (int i = 0; i < ndata; i++, n++) {
		uint32_t l = len - (uint32_t)i * mps < mps ? len - (uint32_t)i * mps : mps;
		td_fill(&t[n], 0, ls, in ? PID_IN : PID_OUT, addr, 0, (i + 1) & 1, l,
		        data + (uint32_t)i * mps, in ? TD_SPD : 0);
	}
	/* status stage: the other way from the data, IN when there is no data */
	td_fill(&t[n], L_T, ls, in && len ? PID_OUT : PID_IN, addr, 0, 1, 0, 0, 0);
	for (int i = 0; i < n; i++) t[i].link = pool_phys(h, &t[i + 1]) | L_VF;
	int status = n;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	h->ctrl->elem = pool_phys(h, &t[0]);

	uint64_t start = usb_now();
	int rc = -1;
	for (;;) {
		if (!(t[status].cs & TD_ACTIVE)) { rc = (t[status].cs & TD_ERRMASK & ~TD_NAK) ? -1 : 0; break; }
		int moved_on = 0;
		for (int i = 0; i < status; i++) {
			uint32_t cs = t[i].cs;
			if (cs & TD_ACTIVE) break;
			if (cs & TD_ERRMASK & ~TD_NAK) { moved_on = -1; break; }
			uint32_t got = (cs + 1) & 0x7FF, want = ((t[i].token >> 21) + 1) & 0x7FF;
			if (i > 0 && in && got < want && h->ctrl->elem != pool_phys(h, &t[status])) {
				h->ctrl->elem = pool_phys(h, &t[status]);   /* short: on to the status stage */
				moved_on = 1;
				break;
			}
		}
		if (moved_on < 0) break;
		if (usb_since(start) > 500 * USB_NS_PER_MS) break;
		uhci_wait_step();
	}
	h->ctrl->elem = L_T;
	if (rc < 0) return -1;
	int moved = 0;
	for (int i = 1; i < status; i++) {
		if (t[i].cs & TD_ACTIVE) break;
		moved += (int)((t[i].cs + 1) & 0x7FF);
	}
	return moved;
}

static int ctrl_req(uhci_hc_t *h, uint8_t addr, int ls, uint8_t mps, uint8_t rt, uint8_t req,
                    uint16_t val, uint16_t idx, uint16_t len)
{
	uint8_t s[8] = { rt, req, (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)idx,
	                 (uint8_t)(idx >> 8), (uint8_t)len, (uint8_t)(len >> 8) };
	return ctrl_xfer(h, addr, ls, mps, s, len);
}

/* ---- the schedule: anchor -> interrupt QHs -> control QH ---- */

static void relink(uhci_hc_t *h)
{
	uint32_t next = pool_phys(h, h->ctrl) | L_Q;
	for (int i = MAX_EP - 1; i >= 0; i--) {
		uhci_ep_t *e = &g_ep[i];
		if (!e->used || e->hc != h) continue;
		e->qh->head = next;
		next = e->qh_phys | L_Q;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	h->anchor->head = next;
}

static void ep_arm(uhci_ep_t *e)
{
	td_fill(e->td, L_T, e->ls, PID_IN, e->addr, e->ep, e->toggle, e->mps, e->buf_phys, 0);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	e->qh->elem = e->td_phys;
}

/* the lock lights on a keyboard: HID SET_REPORT, output report, one byte */
static void kbd_leds(uhci_ep_t *e)
{
	e->hc->dbuf[64] = input_kbd_leds();
	ctrl_req(e->hc, e->addr, e->ls, e->mps0, 0x21, 0x09, 0x0200, e->iface, 1);
}

static int ep_add(uhci_hc_t *h, int port, uint8_t addr, int ls, uint8_t kind, uint8_t iface,
                  uint8_t epaddr, uint16_t mps, uint8_t mps0)
{
	for (int i = 0; i < MAX_EP; i++) {
		uhci_ep_t *e = &g_ep[i];
		if (e->used) continue;
		memset(e, 0, sizeof(*e));
		e->hc = h; e->port = (uint8_t)port; e->addr = addr; e->ls = (uint8_t)ls;
		e->kind = kind; e->iface = iface; e->ep = epaddr & 0x0F; e->mps0 = mps0;
		e->mps = (uint8_t)(mps > 64 ? 64 : mps ? mps : 8);
		/* each endpoint: one QH, one TD and a 64-byte buffer of its own */
		e->qh = (qh_t *)(h->pool + 2048 + i * 64);
		e->td = (td_t *)(h->pool + 2048 + i * 64 + 32);
		e->qh_phys = pool_phys(h, e->qh);
		e->td_phys = pool_phys(h, e->td);
		e->buf = h->dbuf + 2048 + i * 64;
		e->buf_phys = h->dbuf_phys + 2048 + (uint32_t)i * 64;
		e->qh->elem = L_T;
		e->used = 1;
		ep_arm(e);
		relink(h);
		if (kind == KIND_KBD) kbd_leds(e);      /* show the locks as they stand */
		static input_dev_info_t info;
		memset(&info, 0, sizeof info);
		strcpy(info.name, kind == KIND_KBD ? "USB Keyboard" : "USB Mouse");
		strcpy(info.phys, "usb-uhci-0/input0");
		info.phys[9] = (char)('0' + port % 10);
		info.phys[16] = (char)('0' + iface % 10);
		info.bustype = INPUT_BUS_USB;
		info.vendor = h->port[port].vid;
		info.product = h->port[port].pid;
		e->idev = kind == KIND_KBD ? input_kbd_dev_add(&info) : input_mouse_dev_add(&info, e->mps >= 4);
		return 0;
	}
	return -1;
}

static void msc_drop(uhci_hc_t *h, int port);

static void port_drop(uhci_hc_t *h, int port)
{
	for (int i = 0; i < MAX_EP; i++)
		if (g_ep[i].used && g_ep[i].hc == h && g_ep[i].port == port) {
			g_ep[i].qh->elem = L_T;
			g_ep[i].used = 0;
			if (g_ep[i].kind == KIND_KBD) {      /* nothing may stay held down */
				static const uint8_t none[8];
				hid_kbd_report(g_ep[i].idev, g_ep[i].prev, none);
			} else if (g_ep[i].kind == KIND_MOUSE) {
				input_usb_mouse(g_ep[i].idev, 0, 0, 0, 0);
			}
			input_dev_gone(g_ep[i].idev);
			g_ep[i].idev = 0;
		}
	relink(h);
	msc_drop(h, port);
	memset(&h->port[port], 0, sizeof(h->port[port]));
}

/* ---- mass storage: bulk transfers for drivers/usb/usb_bot.c ---- */

typedef struct {
	uhci_hc_t *hc;
	uint8_t  used, port, addr, iface, mps0, ep_in, ep_out, tog_in, tog_out;
	uint16_t mps_in, mps_out;
	usb_bot_t bot;
	uint8_t *cmd;  uint32_t cmd_phys;      /* CBW and CSW: a page */
	uint8_t *data; uint32_t data_phys;     /* the data stage */
} uhci_msc_t;

static uhci_msc_t g_msc[MAX_MSC];
static mutex_t uhci_lock = MUTEX_INIT;

static void uhci_bot_lock(void)   { mutex_lock(&uhci_lock); }
static void uhci_bot_unlock(void) { mutex_unlock(&uhci_lock); }

/* What a finished chain did: bytes moved, packets that went through (each
 * flips the toggle), and whether it stalled or failed. */
static int bulk_result(td_t *t, int n, int in, uint32_t *got, int *done)
{
	*got = 0;
	*done = 0;
	for (int i = 0; i < n; i++) {
		uint32_t cs = t[i].cs;
		if (cs & TD_ACTIVE) return USB_BOT_XFER_ERROR;
		if (cs & TD_STALL) return USB_BOT_XFER_STALL;
		if (cs & TD_ERRMASK & ~TD_NAK) return USB_BOT_XFER_ERROR;
		uint32_t moved = (cs + 1) & 0x7FF, want = ((t[i].token >> 21) + 1) & 0x7FF;
		*got += moved;
		(*done)++;
		if (in && moved < want) break;                 /* short packet: the transfer ends */
	}
	return USB_BOT_XFER_OK;
}

static int uhci_bot_bulk(usb_bot_t *b, int in, uint64_t phys, uint32_t len, uint32_t *got)
{
	uhci_msc_t *m = b->hc;
	uhci_hc_t *h = m->hc;
	uint16_t mps = in ? m->mps_in : m->mps_out;
	uint8_t ep = (uint8_t)((in ? m->ep_in : m->ep_out) & 0x0F), *tog = in ? &m->tog_in : &m->tog_out;
	int n = len ? (int)((len + mps - 1) / mps) : 1;
	if (n > BTD_MAX) return USB_BOT_XFER_ERROR;
	td_t *t = h->btd;
	for (int i = 0; i < n; i++) {
		uint32_t off = (uint32_t)i * mps, l = len - off < mps ? len - off : mps;
		td_fill(&t[i], L_T, 0, in ? PID_IN : PID_OUT, m->addr, ep, (*tog + i) & 1, l,
		        (uint32_t)phys + off, in ? TD_SPD : 0);
		if (i) t[i - 1].link = (h->btd_phys + (uint32_t)i * sizeof(td_t)) | L_VF;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	h->bulk->elem = h->btd_phys;
	uint64_t start = usb_now();
	for (;;) {                                          /* the last TD, a short one, or an error */
		int i = 0;
		while (i < n && !(t[i].cs & TD_ACTIVE)) {
			uint32_t cs = t[i].cs;
			if ((cs & TD_ERRMASK & ~TD_NAK) ||
			    (in && ((cs + 1) & 0x7FF) < (((t[i].token >> 21) + 1) & 0x7FF))) { i = n; break; }
			i++;
		}
		if (i >= n) break;
		if (usb_since(start) > (b->wait_ms ? b->wait_ms : b->failed ? 30000 : 5000) * USB_NS_PER_MS) break;   /* a stick may take its time */
		uhci_wait_step();
	}
	h->bulk->elem = L_T;
	int done;
	int rc = bulk_result(t, n, in, got, &done);
	b->mbit = 12;
	b->lost_code = rc == USB_BOT_XFER_ERROR ? (t[done].cs & TD_ERRMASK & ~TD_NAK) >> 16 : 0;   /* the TD's error bits */
	*tog = (uint8_t)((*tog + done) & 1);
	return rc;
}

static void uhci_bot_clear(uhci_msc_t *m, int in)
{
	ctrl_req(m->hc, m->addr, 0, m->mps0, 0x02, 1, 0, in ? m->ep_in : m->ep_out, 0);   /* CLEAR_FEATURE halt */
	if (in) m->tog_in = 0; else m->tog_out = 0;
}

static void uhci_bot_recover(usb_bot_t *b, int in, int stalled)
{
	(void)stalled;
	uhci_bot_clear(b->hc, in);
}

static int uhci_bot_reset(usb_bot_t *b)
{
	uhci_msc_t *m = b->hc;
	ctrl_req(m->hc, m->addr, 0, m->mps0, 0x21, 0xFF, 0, m->iface, 0);   /* Bulk-Only Mass Storage Reset */
	uhci_bot_clear(m, 1);
	uhci_bot_clear(m, 0);
	return 0;
}

static const usb_bot_ops_t uhci_bot_ops = {
	.bulk = uhci_bot_bulk, .recover = uhci_bot_recover, .reset = uhci_bot_reset,
	.lock = uhci_bot_lock, .unlock = uhci_bot_unlock, .name = "uhci",
};

/* a configured Bulk-Only device on a root port becomes a disk */
static int msc_attach(uhci_hc_t *h, int port, uint8_t addr, uint8_t mps0, const usb_bot_desc_t *d)
{
	uhci_msc_t *m = NULL;
	for (int i = 0; i < MAX_MSC && !m; i++) if (!g_msc[i].used) m = &g_msc[i];
	if (!m) return -1;
	if (!m->cmd && !(m->cmd = dma32_page(&m->cmd_phys))) return -1;
	if (!m->data) {
		void *p = buddy_alloc(MSC_DATA_ORDER);
		if (!p) return -1;
		if ((uint64_t)p >> 32) { buddy_free((uint64_t)p, MSC_DATA_ORDER); return -1; }
		m->data_phys = (uint32_t)(uint64_t)p;
		m->data = (uint8_t *)PHYS_TO_VIRT((uint64_t)p);
	}
	m->hc = h; m->port = (uint8_t)port; m->addr = addr; m->mps0 = mps0;
	m->iface = d->iface; m->ep_in = d->ep_in; m->ep_out = d->ep_out;
	m->mps_in = d->mps_in > 64 ? 64 : d->mps_in; m->mps_out = d->mps_out > 64 ? 64 : d->mps_out;
	m->tog_in = m->tog_out = 0;
	usb_bot_t *b = &m->bot;
	memset(b, 0, sizeof(*b));
	b->ops = &uhci_bot_ops;
	b->hc = m;
	b->cmd = m->cmd;   b->cmd_phys = m->cmd_phys;
	b->data = m->data; b->data_phys = m->data_phys;
	b->data_max = 4096u << MSC_DATA_ORDER;
	m->used = 1;
	int r = usb_bot_attach(b);
	if (r != 0) m->used = 0;
	return r;
}

static void msc_drop(uhci_hc_t *h, int port)
{
	for (int i = 0; i < MAX_MSC; i++)
		if (g_msc[i].used && g_msc[i].hc == h && g_msc[i].port == port) {
			usb_bot_detach(&g_msc[i].bot);
			g_msc[i].used = 0;                 /* its buffers stay for the next */
		}
}

/* ---- enumeration ---- */

static const char *kind_name(int k)
{
	return k == KIND_KBD ? "keyboard" : k == KIND_MOUSE ? "mouse" : k == KIND_HUB ? "hub" :
	       k == KIND_DISK ? "disk" : k ? "other" : "none";
}

/* The configuration's first boot keyboard or mouse interface and its interrupt
 * IN endpoint. 0 and *kind for what else it is when there is none. */
static int find_boot_hid(const uint8_t *c, int total, uint8_t *kind, uint8_t *iface,
                         uint8_t *epaddr, uint16_t *mps)
{
	int in_hid = 0;
	for (int o = 0; o + 2 <= total && c[o] >= 2; o += c[o]) {
		if (c[o + 1] == 4 && o + 9 <= total) {               /* interface */
			uint8_t cls = c[o + 5], sub = c[o + 6], proto = c[o + 7];
			in_hid = cls == 3 && sub == 1 && (proto == 1 || proto == 2);
			if (in_hid) { *kind = proto == 1 ? KIND_KBD : KIND_MOUSE; *iface = c[o + 2]; }
			else if (!*kind) *kind = cls == 9 ? KIND_HUB : cls == 8 ? KIND_DISK : KIND_OTHER;
		} else if (c[o + 1] == 5 && in_hid && o + 7 <= total &&
		           (c[o + 2] & 0x80) && (c[o + 3] & 3) == 3) {  /* interrupt IN */
			*epaddr = c[o + 2];
			*mps = (uint16_t)(c[o + 4] | c[o + 5] << 8);
			return 1;
		}
	}
	return 0;
}

static void port_reset(uhci_hc_t *h, int port)
{
	uint16_t r = (uint16_t)(h->io + R_PORT + port * 2);
	outw(r, (uint16_t)((inw(r) & ~P_RWC) | P_PR));
	uhci_delay_ms(50);                                   /* USB 2.0 7.1.7.5: 50 ms at the root */
	outw(r, (uint16_t)(inw(r) & ~(P_RWC | P_PR)));
	uhci_delay_ms(1);
	for (int i = 0; i < 10 && !(inw(r) & P_PE); i++) {
		outw(r, (uint16_t)((inw(r) & ~P_RWC) | P_PE));
		uhci_delay_ms(10);
	}
	outw(r, (uint16_t)(inw(r) | P_RWC));                 /* clear the change bits */
}

static void port_enumerate(uhci_hc_t *h, int port)
{
	uint16_t r = (uint16_t)(h->io + R_PORT + port * 2);
	port_reset(h, port);
	uint16_t sc = inw(r);
	if (!(sc & P_CCS) || !(sc & P_PE)) return;
	int ls = !!(sc & P_LSDA);
	uint8_t *d = h->dbuf + 64;
	uhci_delay_ms(10);
	if (ctrl_req(h, 0, ls, 8, 0x80, 6, 0x0100, 0, 8) < 8) {
		kprintf(KERN_INFO "uhci%u: port %d: no answer to GET_DESCRIPTOR\n", h->idx, port + 1);
		return;
	}
	uint8_t mps0 = d[7] ? d[7] : 8;
	uint8_t addr = h->next_addr++;
	if (h->next_addr > 127) h->next_addr = 1;
	if (ctrl_req(h, 0, ls, mps0, 0x00, 5, addr, 0, 0) < 0) return;
	uhci_delay_ms(10);                                   /* SET_ADDRESS recovery: 2 ms */
	if (ctrl_req(h, addr, ls, mps0, 0x80, 6, 0x0100, 0, 18) < 18) return;
	h->port[port].vid = (uint16_t)(d[8] | d[9] << 8);
	h->port[port].pid = (uint16_t)(d[10] | d[11] << 8);
	h->port[port].cls = d[4];
	if (ctrl_req(h, addr, ls, mps0, 0x80, 6, 0x0200, 0, 9) < 9) return;
	int total = d[2] | d[3] << 8;
	uint8_t cfgval = d[5];
	if (total > 1024) total = 1024;
	if (ctrl_req(h, addr, ls, mps0, 0x80, 6, 0x0200, 0, (uint16_t)total) < total) return;

	uint8_t kind = 0, iface = 0, epaddr = 0;
	uint16_t mps = 8;
	int hid = find_boot_hid(d, total, &kind, &iface, &epaddr, &mps);
	h->port[port].present = 1;
	h->port[port].ls = (uint8_t)ls;
	h->port[port].addr = addr;
	h->port[port].kind = kind;
	usb_bot_desc_t msc;
	usb_bot_find(d, (uint32_t)total, &msc);
	int driven = hid || (msc.found && !ls);
	kprintf(KERN_INFO "uhci%u: port %d: %04x:%04x %s-speed %s%s\n", h->idx, port + 1,
	        h->port[port].vid, h->port[port].pid, ls ? "low" : "full", kind_name(kind),
	        driven ? "" : " (not driven by uhci yet)");
	if (!hid && driven) {                                  /* a disk */
		if (ctrl_req(h, addr, 0, mps0, 0x00, 9, cfgval, 0, 0) < 0) return;      /* SET_CONFIGURATION */
		int r = msc_attach(h, port, addr, mps0, &msc);
		if (r != 0 && r != USB_BOT_NO_MEDIUM)
			kprintf(KERN_WARN "uhci%u: port %d: the disk did not come up\n", h->idx, port + 1);
		return;
	}
	if (!hid) return;
	if (ctrl_req(h, addr, ls, mps0, 0x00, 9, cfgval, 0, 0) < 0) return;          /* SET_CONFIGURATION */
	ctrl_req(h, addr, ls, mps0, 0x21, 0x0B, 0, iface, 0);                       /* SET_PROTOCOL boot */
	if (kind == KIND_KBD) ctrl_req(h, addr, ls, mps0, 0x21, 0x0A, 0, iface, 0); /* SET_IDLE */
	if (ep_add(h, port, addr, ls, kind, iface, epaddr, mps, mps0) != 0)
		kprintf(KERN_WARN "uhci%u: port %d: no endpoint slot left\n", h->idx, port + 1);
}

/* ---- reports ---- */

static void ep_report(uhci_ep_t *e, uint32_t len)
{
	e->reports++;
	if (len) {                                   /* kept as it came, before any reading */
		uint8_t k = e->rawpos++ & 7;
		e->rawlen[k] = (uint8_t)(len > 8 ? 8 : len);
		memcpy(e->raw[k], e->buf, e->rawlen[k]);
	}
	if (e->kind == KIND_KBD) {
		if (len >= 8) hid_kbd_report(e->idev, e->prev, e->buf);
	} else if (len >= 3) {
		int dx = (int8_t)e->buf[1], dy = (int8_t)e->buf[2];
		int w = len >= 4 ? (int8_t)e->buf[3] : 0;
		input_usb_mouse(e->idev, dx, -dy, w, e->buf[0] & 7);
	}
}

static void ep_poll(uhci_ep_t *e)
{
	uint32_t cs = e->td->cs;
	if (cs & TD_ACTIVE) return;
	if (cs & TD_ERRMASK & ~TD_NAK) {
		e->errors++;                       /* a stall or a lost packet: same toggle again */
	} else {
		ep_report(e, (cs + 1) & 0x7FF);
		e->toggle ^= 1;
	}
	ep_arm(e);
}

/* ---- the controller ---- */

static int hc_start(uhci_hc_t *h)
{
	pci_write16(h->bus, h->dev, h->fn, PCI_LEGSUP, LEGSUP_RWC);
	outw((uint16_t)(h->io + R_CMD), CMD_GRST);
	uhci_delay_ms(50);
	outw((uint16_t)(h->io + R_CMD), 0);
	uhci_delay_ms(10);
	outw((uint16_t)(h->io + R_CMD), CMD_HCRST);
	for (int i = 0; i < 100 && (inw((uint16_t)(h->io + R_CMD)) & CMD_HCRST); i++) uhci_delay_ms(1);
	if (inw((uint16_t)(h->io + R_CMD)) & CMD_HCRST) return -1;

	if (!(h->frames = dma32_page(&h->frames_phys)) || !(h->pool = dma32_page(&h->pool_phys)) ||
	    !(h->dbuf = dma32_page(&h->dbuf_phys)))
		return -2;
	h->anchor = (qh_t *)h->pool;
	h->ctrl   = (qh_t *)(h->pool + 32);
	h->ctd    = (td_t *)(h->pool + 64);                  /* CTD_MAX x 16 bytes, to 1088 */
	h->bulk   = (qh_t *)(h->pool + 1088);                /* after the control TDs */
	if (!(h->btd = dma32_page(&h->btd_phys))) return -2;
	h->bulk->head = L_T;
	h->bulk->elem = L_T;
	h->ctrl->head = pool_phys(h, h->bulk) | L_Q;        /* control, then bulk, each frame */
	h->ctrl->elem = L_T;
	h->anchor->elem = L_T;
	h->anchor->head = pool_phys(h, h->ctrl) | L_Q;
	for (int i = 0; i < 1024; i++) h->frames[i] = h->pool_phys | L_Q;
	h->next_addr = 1;

	/* how many root ports: each reads bit 7 as 1, the first that does not (or
	 * floats to 0xFFFF) is past the end, as Linux's uhci_count_ports; two when
	 * the count makes no sense, the number every UHCI has */
	int np = 0;
	while (np < MAX_PORTS) {
		uint16_t sc = inw((uint16_t)(h->io + R_PORT + np * 2));
		if (!(sc & 0x0080) || sc == 0xFFFF) break;
		np++;
	}
	h->nports = (uint8_t)(np < 2 ? 2 : np);

	outw((uint16_t)(h->io + R_INTR), 0);                 /* polled */
	outw((uint16_t)(h->io + R_FRNUM), 0);
	outl((uint16_t)(h->io + R_FLBASE), h->frames_phys);
	outb((uint16_t)(h->io + R_SOF), 64);
	outw((uint16_t)(h->io + R_STS), 0xFFFF);
	outw((uint16_t)(h->io + R_CMD), CMD_RS | CMD_CF | CMD_MAXP);
	uhci_delay_ms(2);
	return (inw((uint16_t)(h->io + R_STS)) & STS_HCH) ? -3 : 0;
}

static void hc_ports(uhci_hc_t *h, int boot)
{
	for (int p = 0; p < h->nports; p++) {
		uint16_t r = (uint16_t)(h->io + R_PORT + p * 2);
		uint16_t sc = inw(r);
		if (sc == 0xFFFF || !(sc & 0x0080)) continue;  /* bit 7 reads 1 on a real port */
		if (!boot && !(sc & P_CSC)) continue;
		outw(r, (uint16_t)(sc | P_RWC));
		if (h->port[p].present || !(sc & P_CCS)) port_drop(h, p);
		if (sc & P_CCS) port_enumerate(h, p);
	}
}

static void uhci_thread(void)
{
	may_yield = 1;
	uint32_t n = 0, led_seen = input_kbd_led_gen();
	for (;;) {
		input_thread_first(1);
		task_sleep_until(kernel_ticks + 4 * TIMER_HZ / 1000 + 1);
		for (int i = 0; i < MAX_EP; i++)
			if (g_ep[i].used) ep_poll(&g_ep[i]);
		input_thread_first(0);
		if (input_kbd_led_gen() != led_seen) {           /* a lock key, on any keyboard */
			led_seen = input_kbd_led_gen();
			mutex_lock(&uhci_lock);
			for (int i = 0; i < MAX_EP; i++)
				if (g_ep[i].used && g_ep[i].kind == KIND_KBD) kbd_leds(&g_ep[i]);
			mutex_unlock(&uhci_lock);
		}
		hid_kbd_repeat_run();
		if (++n % 64 == 0) {                              /* plugged or pulled: about 4 times a second */
			mutex_lock(&uhci_lock);
			for (int h = 0; h < n_hc; h++) hc_ports(&g_hc[h], 0);
			mutex_unlock(&uhci_lock);
			usb_bot_probe();                              /* partitions of a disk just attached */
		}
	}
}

static void uhci_diag(hw_out_t *o)
{
	for (int h = 0; h < n_hc; h++) {
		uhci_hc_t *c = &g_hc[h];
		for (int p = 0; p < c->nports; p++) {
			char name[16] = "uhci0port1";
			name[4] = (char)('0' + h);
			name[9] = (char)('1' + p);
			uint16_t sc = inw((uint16_t)(c->io + R_PORT + p * 2));
			hw_begin(o, "usb", name);
			hw_kv(o, "connected", !!(sc & P_CCS));
			hw_kv(o, "enabled", !!(sc & P_PE));
			hw_kv(o, "low_speed", !!(sc & P_LSDA));
			hw_ks(o, "hid", kind_name(c->port[p].kind));
			uint32_t reps = 0, errs = 0;
			for (int i = 0; i < MAX_EP; i++)
				if (g_ep[i].used && g_ep[i].hc == c && g_ep[i].port == p) {
					reps += g_ep[i].reports;
					errs += g_ep[i].errors;
				}
			hw_kv(o, "reports", reps);
			hw_kv(o, "errors", errs);
			for (int i = 0; i < MAX_EP; i++)
				if (g_ep[i].used && g_ep[i].hc == c && g_ep[i].port == p) {
					hw_kv(o, "td_cs", g_ep[i].td->cs);
					hw_kv(o, "qh_elem", g_ep[i].qh->elem);
					static const char hx[] = "0123456789abcdef";
					char last[8 * 18 + 1];
					int n = 0;
					for (int r = 0; r < 8; r++) {      /* oldest first */
						uhci_ep_t *e = &g_ep[i];
						uint8_t k = (uint8_t)((e->rawpos + r) & 7);
						if (!e->rawlen[k]) continue;
						if (n) last[n++] = '/';
						for (int b = 0; b < e->rawlen[k]; b++) {
							last[n++] = hx[e->raw[k][b] >> 4];
							last[n++] = hx[e->raw[k][b] & 15];
						}
					}
					last[n] = '\0';
					hw_ks(o, "last", n ? last : "-");
					break;
				}
			hw_kv(o, "frame", inw((uint16_t)(c->io + R_FRNUM)));
			hw_kv(o, "status", inw((uint16_t)(c->io + R_STS)));
			hw_end(o);
		}
	}
}

void uhci_init(void)
{
	uint8_t bus, dev, fn;
	for (int k = 0; n_hc < MAX_HC && pci_find_class_nth(0x0C, 0x03, 0x00, k, &bus, &dev, &fn) == 0; k++) {
		uhci_hc_t *h = &g_hc[n_hc];
		memset(h, 0, sizeof(*h));
		h->bus = bus; h->dev = dev; h->fn = fn; h->idx = (uint8_t)n_hc;
		uint32_t bar = pci_read32(bus, dev, fn, 0x20);
		if (!(bar & 1)) continue;                         /* UHCI's registers are I/O ports */
		h->io = (uint16_t)(bar & 0xFFE0);
		pci_write16(bus, dev, fn, PCI_COMMAND, (uint16_t)(pci_read16(bus, dev, fn, PCI_COMMAND) | 0x5));
		int why = hc_start(h);
		if (why != 0) {
			/* which step, and what the controller said: a tester's screen is all
			 * there is of a board we do not have (P55: every UHCI "did not start") */
			uint16_t cmd = inw((uint16_t)(h->io + R_CMD)), sts = inw((uint16_t)(h->io + R_STS));
			kprintf(KERN_ERR "uhci: %02x:%02x.%u [%04x:%04x] did not start: %s (cmd %04x sts %04x%s%s, pci status %04x, legsup %04x)\n",
			        bus, dev, fn, pci_read16(bus, dev, fn, 0x00), pci_read16(bus, dev, fn, 0x02),
			        why == -1 ? "reset bit stuck" : why == -2 ? "no DMA memory below 4 GB" : "halted at run",
			        cmd, sts, (sts & STS_HSE) ? " host-system-error" : "", (sts & STS_HCPE) ? " process-error" : "",
			        pci_read16(bus, dev, fn, 0x06), pci_read16(bus, dev, fn, PCI_LEGSUP));
			continue;
		}
		kprintf(KERN_INFO "uhci%u: %02x:%02x.%u at io 0x%x, %u ports\n", h->idx, bus, dev, fn, h->io, h->nports);
		n_hc++;
		pci_set_driver(bus, dev, fn, "uhci_hcd");
		uhci_delay_ms(100);                               /* devices settle after the reset */
		hc_ports(h, 1);
	}
	if (!n_hc) return;
	hwdiag_register(uhci_diag);
	proc_create("uhcid", uhci_thread);
}
