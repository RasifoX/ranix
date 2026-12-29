/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/pci.h>
#include <kernel/block.h>
#include <kernel/sync.h>
#include <kernel/hal.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pages.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hwdiag.h>
#include <asm/mmu.h>
#include <kernel/proc.h>
#include <kernel/board.h>
#include <kernel/fs/gpt.h>
#include <kernel/fs/mbr.h>
#include <kernel/time.h>
#include <kernel/input.h>
#include <kernel/input_dev.h>
#include <drivers/input/ps2.h>
#include <kernel/tick.h>
#include <kernel/init.h>
#include <kernel/fs/devfs.h>
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#include <kernel/cmdline.h>
#include <kernel/net/net.h>
#include <kernel/net/ipv6.h>

/*
 * xHCI host controller + USB enumeration + bulk-only mass-storage. Polling, no
 * interrupts: each ring is drained by spinning on the event ring. Works with QEMU's
 * qemu-xhci and is written to the spec for real controllers: BIOS handoff, scratchpad
 * pages, one slot per device on any root port. Every mass-storage LUN 0 becomes a
 * block_device ("usb0", "usb1") and GPT, ext2 or NTFS sit on top unchanged.
 *
 * Transport is Bulk-Only with a stall and reset path. A UAS-capable enclosure offers
 * BOT on alternate setting 0, which is what gets used; a device with no BOT interface
 * is reported and left alone. A read reports success only when the whole transfer
 * arrived: the bounce is reused, so a short read taken as good would return old data.
 *
 * Keyboards and mice are HID interrupt endpoints. Their transfers stay queued all the
 * time, so every wait on the event ring may meet their events: evt_next routes them
 * and the callers never see them. Between disk commands the "usbd" thread drains the
 * ring; the timer looks at the ring head once a tick, which costs one memory read, and
 * wakes it only when something is there. It also serves port changes: plugging and
 * unplugging. A hub is one more interrupt endpoint, whose report says which of its
 * ports changed; what hangs from it enumerates like anything else, with a route.
 *
 * Files, one job each: xhci.c (this one: controller bring-up, the usbd thread, the
 * tick, diagnostics), xhci_hw.h (registers), xhci_ring.c (rings, events, commands),
 * xhci_xfer.c (control and bulk transfers), usb_storage.c (mass storage), usb_hid.c
 * (keyboards and mice), usb_serial.c (serial ports: CDC-ACM, CH341, CP210x, FTDI;
 * the chip arithmetic is userial_proto.c), usb_net.c (network adapters: CDC-ECM,
 * RNDIS; usbnet_proto.c), usb_enum.c (enumeration, hubs),
 * usb_port.c (plug, unplug), usb_devio.c (every device as a file, for libusb).
 */

#if defined(__x86_64__)

#include <drivers/usb/hid_kbd.h>
#include <drivers/usb/hid_kbdmap.h>
#include <drivers/usb/usb_time.h>
#include <drivers/usb/usb_bot.h>
#include <kernel/termios_abi.h>   /* usb_serial_ioctl.c */
#include <kernel/tty/serial_line.h>
#include <kernel/poll.h>
#include <kernel/device.h>
#include <kernel/lib/kfmt.h>
#include "xhci_hw.h"
#include "userial_proto.h"
#include "usbnet_proto.h"
#include "../input/hidjoy.h"

typedef struct {
	trb_t   *trb;
	uint64_t phys;
	uint32_t idx;
	uint32_t cycle;
} ring_t;

typedef struct uf_dev uf_dev_t;
typedef struct {
	int       bdf;
	volatile uint8_t *cap;     /* MMIO base (ioremap'd) */
	volatile uint8_t *op;
	volatile uint8_t *rt;
	volatile uint32_t *db;     /* doorbell array */
	uint32_t maxslots;
	uint32_t ctxsize;          /* 32 or 64 (CSZ) */

	uint64_t *dcbaa;           /* device context base address array */
	uint64_t  dcbaa_phys;

	ring_t   cmd;

	volatile trb_t *erst_seg;  /* event ring segment (HC writes via DMA) */
	uint64_t  erst_seg_phys;
	uint64_t *erst;            /* event ring segment table (1 entry) */
	uint64_t  erst_phys;
	uint32_t  evt_idx;
	uint32_t  evt_cycle;

	/* (one lock for every controller, usb_lock: the class drivers take it
	 * without knowing which controller their device sits on) */

	uint32_t  nports;          /* /proc/hwdiag */
	uint32_t  npads;           /* scratchpad pages */
	volatile uint32_t n_recover;   /* endpoint resets after a failed transfer */

	volatile uint64_t port_pending;  /* bit i: port i reported a change */
	uint64_t  port_tried;      /* bit i: what is on port i has had its chance */
	struct { uint16_t vid, pid; uint8_t cls; } pinfo[MAX_PORTS];
} xhci_t;

#define HID_KBD   1
#define HID_MOUSE 2
#define HID_HUB   3
#define HID_JOY   4           /* a HID joystick or gamepad: /dev/input/eventN, jsN */
#define HID_XPAD  5           /* an Xbox 360 style (XInput) pad, vendor class */
#define HID_GIP   6           /* an Xbox One or Series pad (GIP), vendor class */

/* Where a mouse report keeps its fields, in bits. */
typedef struct {
	uint8_t  id;               /* report id, 0 for none */
	uint8_t  nbtn;
	uint16_t btn;
	uint16_t x, y, w;          /* offsets */
	uint8_t  xs, ys, ws;       /* sizes, ws 0 for no wheel */
	uint8_t  abs;              /* X and Y absolute: a tablet (QEMU's usb-tablet, a touchscreen pointer) */
	int32_t  xmin, xmax, ymin, ymax;   /* their logical ranges */
} mouse_map_t;

/* One interrupt IN endpoint of an interface. */
typedef struct {
	uint8_t  kind, proto;
	uint8_t  iface, addr, dci;
	uint8_t  interval;         /* bInterval */
	uint8_t  needs_reset, resets;
	uint16_t mps, len;
	ring_t   ring;
	uint8_t *buf;
	uint64_t buf_phys;
	mouse_map_t map;
	hidjoy_t *joy;             /* HID_JOY: where its values sit */
	struct input_dev *idev;    /* its evdev node: keyboards, mice, joysticks, pads */
	uint8_t  out_addr, gip_seq; /* HID_GIP: its interrupt OUT endpoint, message number */
	uint16_t out_mps;
	uint8_t  prev[8];          /* keyboard: last report */
	uint8_t  by_map, strict;   /* keyboard: read by km; no descriptor, only a clean boot report counts */
	uint8_t  held[32];         /* by_map: the usages held */
	struct hid_kbdmap km;
	uint8_t  buttons;
	uint8_t  shown;            /* mouse: first reports written to the log */
	uint8_t  boot_miss;        /* mouse: boot-sized reports not matching the report id */
} hid_ep_t;

/* A device being enumerated, and afterwards a disk, a keyboard, a mouse, a hub. */
typedef struct usb_dev {
	xhci_t   *x;
	uint8_t   slot;
	uint64_t  in_ctx_phys;     /* input context */
	uint8_t  *in_ctx;
	uint64_t  dev_ctx_phys;    /* device context */
	uint8_t  *dev_ctx;
	ring_t    ep0;             /* control endpoint ring */
	ring_t    ep_in;           /* bulk IN */
	ring_t    ep_out;          /* bulk OUT */
	int       dci_in, dci_out;
	uint8_t   addr_in, addr_out;
	uint16_t  mps_in, mps_out;
	uint8_t   iface, cfgval;

	uint8_t  *dma;             /* descriptors, CBW and CSW (4 KB) */
	uint64_t  dma_phys;
	uint8_t  *data;            /* SCSI data stage, DATA_BYTES contiguous */
	uint64_t  data_phys;

	usb_bot_t bot;             /* a disk: drivers/usb/usb_bot.c's view of it */
	char      serial[48];

	uint8_t   used, port;
	uint8_t   is_disk, gone;
	uint8_t   nhid;
	hid_ep_t  hid[MAX_HID];

	uint8_t   speed;
	uint8_t   lost_code;       /* how the last bulk transfer that failed ended, 0: no answer */
	struct usb_dev *parent;    /* the hub above, NULL on a root port */
	uint8_t   hub_port;        /* which of its ports */
	uint8_t   depth;           /* tiers below the root */
	uint32_t  route;
	uint8_t   tt_slot, tt_port;
	uint8_t   is_hub, hub_ports;
	struct userial *ser;       /* a serial port, NULL if not one */
	uint8_t   ser_reset, ser_resets;
	struct usbnet *net;        /* a network adapter, NULL if not one */
	uint8_t   net_reset, net_resets;
	uint16_t  vid, pid, bcd;   /* from the device descriptor */
	uint8_t   iproduct;        /* its product string's index */
	uint8_t   imanufacturer;   /* and its maker's */
	uint32_t  hub_tried;
	struct uf_dev *uf;         /* as programs see it: usb_devio.c */
	uint8_t   uf_tried;
	uint8_t   ctrl_code;       /* how the last control transfer that failed ended, 0: no answer */
	uint16_t  ctrl_left;       /* what the last one that did not fail lacked of its length */
	volatile uint32_t hub_change;
} usb_dev_t;


/* Every xHCI controller, each with ports and an event ring of its own (a Ryzen
 * laptop has several: on an Acer Nitro the keyboard receiver sat on the second,
 * which was never started). One lock serialises them all, as one did when there
 * was one controller: transfers, enumeration and the class drivers' calls. */
#define MAX_HC 8
static xhci_t     g_hc[MAX_HC];
static int        n_hc;
static mutex_t    usb_lock = MUTEX_INIT;
static usb_dev_t  g_devs[MAX_DEVS];
static process_t *volatile usbd_task;
static volatile int usbd_idle;
static volatile int uf_kick;                /* usb_devio.c: an endpoint stopped with an error, or a device to be shown */


static void hid_event(usb_dev_t *d, hid_ep_t *h, uint32_t status);
static void ser_rx_event(usb_dev_t *d, uint32_t status);


static void delay_ms(uint32_t ms)
{
	uint64_t t = usb_now();
	while (usb_since(t) < ms * USB_NS_PER_MS) cpu_relax();
}

static uint32_t rd32(volatile uint8_t *base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}
static void wr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}
static void wr64(volatile uint8_t *base, uint32_t off, uint64_t v)
{
	*(volatile uint32_t *)(base + off) = (uint32_t)v;
	*(volatile uint32_t *)(base + off + 4) = (uint32_t)(v >> 32);
}

static void *dma_page(uint64_t *phys)
{
	void *p = buddy_alloc(0);
	if (!p) return 0;
	memset((void *)PHYS_TO_VIRT((uint64_t)p), 0, 4096);
	*phys = (uint64_t)p;
	return (void *)PHYS_TO_VIRT((uint64_t)p);
}

static void dma_free(uint64_t *phys)
{
	if (*phys) buddy_free(*phys, 0);
	*phys = 0;
}

static int dev_restart(usb_dev_t *d);   /* usb_port.c */
static int dev_readdress(usb_dev_t *d);
static void uf_restarted(usb_dev_t *d);   /* usb_devio.c */

#include "xhci_fault.c"
#include "xhci_ring.c"
#include "xhci_xfer.c"
#include "usb_storage.c"
#include "usb_hid.c"
#include "usb_serial.c"
#include "usb_net.c"
#include "usb_enum.c"
#include "usb_devio.c"
#include "usb_port.c"

/* Firmware may be driving the controller for legacy keyboards. The handover is a
 * flag pair in an extended capability; a laptop BIOS will not let go without it. */
static void bios_handoff(xhci_t *x, uint32_t hcc1)
{
	uint32_t off = (hcc1 >> 16) << 2;
	for (int guard = 0; off && guard < 64; guard++) {
		uint32_t cap = rd32(x->cap, off);
		if ((cap & 0xFF) == 1) {
			wr32(x->cap, off, cap | (1u << 24));
			uint64_t t = usb_now();
			while (rd32(x->cap, off) & (1u << 16)) {
				if (usb_since(t) > 1000 * USB_NS_PER_MS) {
					kprintf(KERN_WARN "xhci: bios kept ownership, taking it\n");
					wr32(x->cap, off, (rd32(x->cap, off) & ~(1u << 16)) | (1u << 24));
					break;
				}
				cpu_relax();
			}
			/* no more SMIs from this controller */
			wr32(x->cap, off + 4, (rd32(x->cap, off + 4) & 0x000E1FEEu) | 0xE0000000u);
			return;
		}
		uint32_t next = (cap >> 8) & 0xFF;
		off = next ? off + (next << 2) : 0;
	}
}

/* A real controller keeps state in host pages it asks for; without them it faults on
 * the first command. QEMU asks for none. */
static int scratchpad_setup(xhci_t *x)
{
	uint32_t h2 = rd32(x->cap, CAP_HCSPARAMS2);
	uint32_t n = ((h2 >> 21) & 0x1F) << 5 | ((h2 >> 27) & 0x1F);
	if (!n) return 0;
	uint64_t arr_phys;
	uint64_t *arr = dma_page(&arr_phys);
	if (!arr || n > 512) return -1;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t ph;
		if (!dma_page(&ph)) return -1;
		arr[i] = ph;
	}
	x->dcbaa[0] = arr_phys;
	x->npads = n;
	kprintf(KERN_INFO "xhci: %u scratchpad pages\n", n);
	return 0;
}

static int wait_clear(xhci_t *x, uint32_t off, uint32_t mask, uint32_t ms)
{
	uint64_t t = usb_now();
	while (rd32(x->op, off) & mask) {
		if (usb_since(t) > ms * USB_NS_PER_MS) return -1;
		cpu_relax();
	}
	return 0;
}


static int ring_has_event(xhci_t *x)
{
	return (x->erst_seg[x->evt_idx].control & TRB_C) == x->evt_cycle;
}

static volatile int stopped;
static volatile uint32_t led_seen;   /* the lock-light change last shown (input_kbd_led_gen) */

static void usbd_thread(void)
{
	usbd_task = task_current();
	for (;;) {
		usbd_idle = 1;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		input_thread_first(1);          /* until what keyboards and mice sent is told */
		task_sleep_until(kernel_ticks + TIMER_HZ);
		if (stopped) continue;          /* xhci_stop: the controllers are at rest for good */
		usbd_idle = 0;

		input_thread_first(0);          /* waiting for a disk transfer is not reading a mouse */
		mutex_lock(&usb_lock);
		input_thread_first(1);
		event_t ev;
		for (int h = 0; h < n_hc; h++)
			while (evt_next(&g_hc[h], &ev, 0))
				;                          /* evt_next routed what mattered */
		input_thread_first(0);
		if (input_kbd_led_gen() != led_seen) {          /* a lock key, on any keyboard */
			led_seen = input_kbd_led_gen();
			for (int i = 0; i < MAX_DEVS; i++)
				for (int k = 0; g_devs[i].used && !g_devs[i].gone && k < g_devs[i].nhid; k++)
					if (g_devs[i].hid[k].kind == HID_KBD) kbd_leds(&g_devs[i], &g_devs[i].hid[k]);
		}
		un_register_pending();
		if (__atomic_exchange_n(&un_kick, 0, __ATOMIC_SEQ_CST)) un_service();
		if (__atomic_exchange_n(&ser_kick, 0, __ATOMIC_SEQ_CST)) ser_echo_out();
		for (int h = 0; h < n_hc; h++) {
			xhci_t *x = &g_hc[h];
			uint64_t ports = __atomic_exchange_n(&x->port_pending, 0, __ATOMIC_SEQ_CST);
			for (uint32_t i = 0; i < x->nports && i < MAX_PORTS; i++)
				if (ports >> i & 1) port_service(x, i);
		}
		for (int i = 0; i < MAX_DEVS; i++) {
			usb_dev_t *d = &g_devs[i];
			for (int k = 0; d->used && !d->gone && k < d->nhid; k++)
				if (d->hid[k].needs_reset) hid_recover(d, &d->hid[k]);
			if (d->used && !d->gone && d->ser && d->ser_reset) ser_recover(d);
			if (d->used && !d->gone && d->net && d->net_reset) un_recover(d);
			if (d->used && d->is_hub && d->hub_change) {
				uint32_t ch = __atomic_exchange_n(&d->hub_change, 0, __ATOMIC_SEQ_CST);
				for (uint32_t p = 1; p <= d->hub_ports; p++)
					if (ch >> p & 1) hub_port(d, p);
			}
		}
		uf_kick = 0;
		usbfs_service();
		mutex_unlock(&usb_lock);

		usb_bot_probe();   /* partitions of a disk just plugged in: reads take the lock again */

		hid_kbd_repeat_run();   /* a held key (drivers/usb/hid_kbd.c) */
	}
}

/* From the timer, once a tick: one read of the ring head. */
static void xhci_tick(void)
{
	if (!usbd_idle || !usbd_task) return;
	int ev = 0;
	for (int h = 0; h < n_hc && !ev; h++) ev = ring_has_event(&g_hc[h]);
	if (ev || un_kick || ser_kick || uf_kick || hid_kbd_repeat_due() || input_kbd_led_gen() != led_seen)
		task_wake(usbd_task);
}

/* Port state straight from PORTSC (xHCI 1.2, 5.4.8). Only read, so the
 * write-1-to-clear change bits stay as the controller set them. */
static void xhci_diag_one(hw_out_t *o, xhci_t *x, int h)
{
	uint32_t conn = 0, oca = 0, occ = 0;
	for (uint32_t i = 0; i < x->nports; i++) {
		uint32_t psc = rd32(x->op, OP_PORTS + i * 0x10);
		if (psc == 0xFFFFFFFFu) continue;
		conn += !!(psc & PORTSC_CCS);
		oca  += !!(psc & PORTSC_OCA);
		occ  += !!(psc & PORTSC_OCC);
	}
	char hcname[8] = "xhci0";
	hcname[4] = (char)('0' + h);
	hw_begin(o, "usb", hcname);
	hw_ks(o, "driver", "xhci");
	hw_kv(o, "ports", x->nports);
	hw_kv(o, "connected", conn);
	hw_kv(o, "overcurrent_now", oca);
	hw_kv(o, "overcurrent_seen", occ);
	hw_kv(o, "xfer_recoveries", x->n_recover);
	hw_end(o);
	for (uint32_t i = 0; i < x->nports; i++) {
		uint32_t psc = rd32(x->op, OP_PORTS + i * 0x10);
		if (psc == 0xFFFFFFFFu || !(psc & (PORTSC_CCS | PORTSC_OCA | PORTSC_OCC))) continue;
		/* the first controller's ports keep their old names: port3; the
		 * others say whose: hc1port3 */
		char name[16];
		uint32_t n = i + 1, k = 0;
		if (h) { name[k++] = 'h'; name[k++] = 'c'; name[k++] = (char)('0' + h); }
		name[k++] = 'p'; name[k++] = 'o'; name[k++] = 'r'; name[k++] = 't';
		if (n >= 100) name[k++] = (char)('0' + n / 100);
		if (n >= 10)  name[k++] = (char)('0' + (n / 10) % 10);
		name[k++] = (char)('0' + n % 10);
		name[k] = 0;
		hw_begin(o, "usb", name);
		hw_kv(o, "connected", !!(psc & PORTSC_CCS));
		hw_kv(o, "enabled", !!(psc & PORTSC_PED));
		hw_kv(o, "powered", !!(psc & PORTSC_PP));
		hw_kv(o, "speed_id", (psc >> 10) & 0xF);
		if (i < MAX_PORTS && x->pinfo[i].vid) {
			hw_kv(o, "vid", x->pinfo[i].vid);
			hw_kv(o, "pid", x->pinfo[i].pid);
			hw_kv(o, "class", x->pinfo[i].cls);
		}
		usb_dev_t *ud = dev_on_port(x, i);
		if (ud) {
			hw_kv(o, "disk", ud->is_disk);
			if (ud->ser) hw_ks(o, "serial", ud->ser->name);
			if (ud->net) hw_ks(o, "net", ud->net->nd.name);
			for (int k = 0; k < ud->nhid; k++)
				hw_ks(o, "hid", hid_kind_name(ud->hid[k].kind));
		}
		hw_kv(o, "overcurrent_now", !!(psc & PORTSC_OCA));
		hw_kv(o, "overcurrent_seen", !!(psc & PORTSC_OCC));
		hw_end(o);
	}
}

static void xhci_diag(hw_out_t *o)
{
	for (int h = 0; h < n_hc; h++) xhci_diag_one(o, &g_hc[h], h);
}

/* No transfer and no write to memory after this. */
static int hc_halt(xhci_t *x)
{
	if (rd32(x->op, OP_USBSTS) & USBSTS_HCH) return 0;
	wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~(USBCMD_RS | USBCMD_INTE));
	uint64_t t = usb_now();
	while (!(rd32(x->op, OP_USBSTS) & USBSTS_HCH)) {
		if (usb_since(t) > 100 * USB_NS_PER_MS) return -1;
		cpu_relax();
	}
	return 0;
}

/* Intel's controllers take a millisecond after HCRST before any register of theirs may be
 * touched; sooner, the system hangs once in a long while (Linux xhci_reset, FreeBSD waits
 * for all of them). */
static int hc_reset(xhci_t *x)
{
	if (hc_halt(x)) {               /* a running one must not be reset (5.4.1) */
		kprintf(KERN_ERR "xhci: controller does not halt\n");
		return -1;
	}
	wr32(x->op, OP_USBCMD, USBCMD_HCRST);
	delay_ms(1);
	if (wait_clear(x, OP_USBCMD, USBCMD_HCRST, 1000) == 0 && wait_clear(x, OP_USBSTS, USBSTS_CNR, 1000) == 0) return 0;
	kprintf(KERN_ERR "xhci: controller did not come out of reset\n");
	return -1;
}

/* a page for the controller, empty: kept from one start of it to the next */
static int hc_page(void **at, uint64_t *phys)
{
	if (*at) memset(*at, 0, 4096);
	else *at = dma_page(phys);
	return *at ? 0 : -1;
}

/* From whatever state it is in to one that runs, with nothing in its rings. */
static int hc_start(xhci_t *x)
{
	if (hc_reset(x)) return -1;

	/* DCBAA: the scratchpad's entry stays what it is */
	uint64_t pad = x->dcbaa ? x->dcbaa[0] : 0;
	if (hc_page((void **)&x->dcbaa, &x->dcbaa_phys)) return -1;
	x->dcbaa[0] = pad;
	for (uint32_t i = 0; pad && i < x->npads; i++) memset((void *)PHYS_TO_VIRT(((uint64_t *)PHYS_TO_VIRT(pad))[i]), 0, 4096);
	if (!pad && scratchpad_setup(x) != 0) return -1;
	wr32(x->op, OP_CONFIG, x->maxslots);
	wr64(x->op, OP_DCBAAP, x->dcbaa_phys);

	/* command ring */
	if (hc_page((void **)&x->cmd.trb, &x->cmd.phys)) return -1;
	ring_clear(&x->cmd);
	wr64(x->op, OP_CRCR, x->cmd.phys | 1);   /* RCS=1 */

	/* event ring: one segment + 1-entry ERST */
	if (hc_page((void **)&x->erst_seg, &x->erst_seg_phys) || hc_page((void **)&x->erst, &x->erst_phys)) return -1;
	x->evt_idx = 0;
	x->evt_cycle = 1;
	x->erst[0] = x->erst_seg_phys;
	x->erst[1] = EVT_TRBS;
	wr32(x->rt, RT_IR0 + IR_ERSTSZ, 1);
	wr64(x->rt, RT_IR0 + IR_ERDP, x->erst_seg_phys);
	wr64(x->rt, RT_IR0 + IR_ERSTBA, x->erst_phys);

	/* run */
	wr32(x->op, OP_USBCMD, USBCMD_RS);
	if (wait_clear(x, OP_USBSTS, USBSTS_HCH, 100)) {
		kprintf(KERN_ERR "xhci: controller did not start\n");
		hc_halt(x);
		return -1;
	}
	return 0;
}

/* It runs, but does it answer? A Kaby Lake's took every command of one start in silence. */
static int hc_answers(xhci_t *x)
{
	return !fault_start() && cmd_wait(x, 0, TRB_TYPE(TRB_NOOP_CMD), NULL, 1000) == CC_SUCCESS;
}

/* Bring one controller up and its connected ports with it. 0: running. */
static int xhci_init_one(xhci_t *x, uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
	x->bdf = bus << 8 | dev << 3 | fn;
	pci_write16(bus, dev, fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER);

	uint64_t bar = pci_read32(bus, dev, fn, PCI_BAR0) & ~0xFUL;
	uint64_t barhi = pci_read32(bus, dev, fn, PCI_BAR1);
	bar |= barhi << 32;
	if (!bar) return -1;

	x->cap = ioremap(bar, 0x10000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);

	uint32_t caplen = rd32(x->cap, CAP_CAPLENGTH) & 0xFF;
	x->op = x->cap + caplen;
	x->rt = x->cap + (rd32(x->cap, CAP_RTSOFF) & ~0x1Fu);
	x->db = (volatile uint32_t *)(x->cap + (rd32(x->cap, CAP_DBOFF) & ~0x3u));

	uint32_t hcs1 = rd32(x->cap, CAP_HCSPARAMS1);
	x->maxslots = hcs1 & 0xFF;
	uint32_t hcc1 = rd32(x->cap, CAP_HCCPARAMS1);
	x->ctxsize = (hcc1 & (1u << 2)) ? 64 : 32;

	bios_handoff(x, hcc1);

	int tries = 0;
	do {
		if (hc_start(x)) return -1;
		if (hc_answers(x)) break;
		kprintf(KERN_WARN "xhci: %02x:%02x.%u takes no command (status 0x%x), reset again\n", bus, dev, fn, rd32(x->op, OP_USBSTS));
	} while (++tries < 3);
	if (tries == 3) {
		kprintf(KERN_ERR "xhci: %02x:%02x.%u does not answer, not used\n", bus, dev, fn);
		hc_halt(x);
		return -1;
	}

	kprintf(KERN_INFO "xhci: hc up at %02x:%02x.%u, %u slots, ctx %u\n", bus, dev, fn, x->maxslots, x->ctxsize);

	uint32_t nports = (hcs1 >> 24) & 0xFF;
	x->nports = nports;
	for (uint32_t i = 0; i < nports; i++) {
		uint32_t psc = rd32(x->op, OP_PORTS + i * 0x10);
		if (!(psc & PORTSC_PP))
			wr32(x->op, OP_PORTS + i * 0x10, (psc & PORTSC_KEEP) | PORTSC_PP);
	}
	delay_ms(200);       /* USB 3 links train on their own after the reset */

	/* every connected port: a disk may sit behind a webcam in port order.
	 * At boot, before usbd: nothing else touches a controller yet. */
	for (uint32_t i = 0; i < nports; i++)
		if (rd32(x->op, OP_PORTS + i * 0x10) & PORTSC_CCS)
			port_bringup(x, i);
	return 0;
}

/* The system ends (a restart, a power-off, another kernel): the firmware, or who comes
 * next, finds every controller at rest. Interrupts may be off; it takes 0.1 s at most for
 * one that does not answer. */
void xhci_stop(void)
{
	stopped = 1;
	for (int h = 0; h < n_hc; h++)
		if (hc_halt(&g_hc[h])) kprintf(KERN_WARN "xhci: a controller does not stop\n");
}

void xhci_init(void)
{
	uint8_t bus, dev, fn;
	for (int k = 0; n_hc < MAX_HC && pci_find_class_nth(0x0C, 0x03, 0x30, k, &bus, &dev, &fn) == 0; k++) {
		xhci_t *x = &g_hc[n_hc];
		if (xhci_init_one(x, bus, dev, fn) == 0) { n_hc++; pci_set_driver(bus, dev, fn, "xhci_hcd"); }
		else memset(x, 0, sizeof(*x));
	}
	if (!n_hc) return;   /* no xHCI controller */
	hwdiag_register(xhci_diag);
	proc_create("usbd", usbd_thread);
	tick_register(xhci_tick);
}

#else
void xhci_init(void) {}
void xhci_stop(void) {}
#endif
