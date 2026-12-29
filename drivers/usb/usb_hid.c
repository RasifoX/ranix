/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * USB keyboards and mice (HID boot and report protocol), joysticks and gamepads
 * (HID report protocol, and Xbox 360 style XInput pads), fed from interrupt
 * endpoints that stay queued all the time. Each gets its own /dev/input/eventN
 * (drivers/input/input_dev.c), named as Linux's HID driver names it; keyboards
 * and mice also feed the console, event0 and /dev/input/mice (ps2.c), and a
 * joystick or gamepad also gets jsN, its reports read by drivers/input/hidjoy.c.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c (a textual include,
 * like kernel/sys/syscall_*.c), so it shares that file's static types and state
 * and is not built on its own.
 */

/* ---- HID: keyboards and mice ---- */


/* Boot keyboard reports: drivers/usb/hid_kbd.c, shared with UHCI. One whose descriptor
 * says more is read by that (hid_kbdmap.c). */
static void kbd_report(hid_ep_t *h, const uint8_t *r, uint32_t len)
{
	uint8_t now[32];
	if (h->by_map) {
		if (hid_kbdmap_report(&h->km, r, len, now)) hid_kbd_keys(h->idev, h->held, now);
	} else if (h->strict ? len == 8 && !r[1] : len >= 8) {
		hid_kbd_report(h->idev, h->prev, r);
	}
}

static int32_t get_bits(const uint8_t *r, uint32_t len, uint32_t off, uint32_t size)
{
	uint32_t v = 0;
	for (uint32_t i = 0; i < size && i < 32; i++) {
		uint32_t b = off + i;
		if (b / 8 < len && (r[b / 8] >> (b % 8) & 1)) v |= 1u << i;
	}
	if (size && size < 32 && (v >> (size - 1) & 1)) v |= ~0u << size;
	return (int32_t)v;
}

/* A tablet's report as Linux's hid-input passes it: ABS_X and ABS_Y as the
 * report holds them, the buttons, the wheel. The console's pointer and
 * /dev/input/mice do not follow it (Linux's mousedev would scale it to the
 * screen; Ranix's desk reads relative motion). */
static int32_t field(const uint8_t *r, uint32_t len, uint32_t off, uint32_t size, int32_t min)
{
	int32_t v = get_bits(r, len, off, size);
	if (min >= 0 && size && size < 32) v &= (int32_t)((1u << size) - 1);   /* unsigned */
	return v;
}

static void tablet_report(hid_ep_t *h, const uint8_t *r, uint32_t len, int b)
{
	mouse_map_t *m = &h->map;
	struct input_dev *d = h->idev;
	input_dev_report(d, EV_KEY, INPUT_BTN_LEFT, b & 1);
	input_dev_report(d, EV_KEY, INPUT_BTN_RIGHT, b >> 1 & 1);
	input_dev_report(d, EV_KEY, INPUT_BTN_MIDDLE, b >> 2 & 1);
	input_dev_report(d, EV_ABS, 0, field(r, len, m->x, m->xs, m->xmin));
	input_dev_report(d, EV_ABS, 1, field(r, len, m->y, m->ys, m->ymin));
	if (m->ws) input_dev_report(d, INPUT_EV_REL, INPUT_REL_WHEEL, get_bits(r, len, m->w, m->ws));
	input_dev_sync(d);
}

static void mouse_report(hid_ep_t *h, const uint8_t *r, uint32_t len)
{
	mouse_map_t *m = &h->map;
	if (h->shown < 4) {          /* what a new mouse says, and whether it is taken */
		h->shown++;
		kprintf(KERN_INFO "xhci: mouse report %u bytes %02x %02x %02x %02x %02x %02x %02x %02x%s\n",
		        len, len > 0 ? r[0] : 0, len > 1 ? r[1] : 0, len > 2 ? r[2] : 0, len > 3 ? r[3] : 0,
		        len > 4 ? r[4] : 0, len > 5 ? r[5] : 0, len > 6 ? r[6] : 0, len > 7 ? r[7] : 0,
		        m->id && (!len || r[0] != m->id) ? " (other report id)" : "");
	}
	if (m->id && (!len || r[0] != m->id)) {
		/* a boot mouse that stayed in boot protocol (SET_PROTOCOL ignored):
		 * buttons, dx, dy and maybe a wheel, no report id. Report id 0 is
		 * reserved, so a report that starts with 0 on an interface that
		 * numbers its reports is this one, not another id's (media keys). */
		if (h->proto == 2 && len >= 3 && len <= 4 && r[0] == 0 && ++h->boot_miss >= 2) {
			*m = (mouse_map_t){.nbtn = 3, .btn = 0, .x = 8, .xs = 8, .y = 16, .ys = 8,
			                   .w = len == 4 ? 24 : 0, .ws = len == 4 ? 8 : 0};
			kprintf(KERN_INFO "xhci: mouse sends boot reports, reading them so\n");
		} else {
			return;
		}
	}
	int b = 0;
	for (int i = 0; i < m->nbtn && i < 3; i++)
		b |= (get_bits(r, len, m->btn + (uint32_t)i, 1) & 1) << i;
	if (m->abs) {                /* a tablet: its own eventN only */
		h->buttons = (uint8_t)b;
		tablet_report(h, r, len, b);
		return;
	}
	int dx = get_bits(r, len, m->x, m->xs), dy = get_bits(r, len, m->y, m->ys);
	int w = m->ws ? get_bits(r, len, m->w, m->ws) : 0;
	h->buttons = (uint8_t)b;
	input_usb_mouse(h->idev, dx, -dy, w, b);
}

static const char *hid_kind_name(int kind)
{
	return kind == HID_KBD ? "keyboard" : kind == HID_HUB ? "hub" : kind == HID_JOY ? "joystick" :
	       kind == HID_XPAD ? "xinput pad" : kind == HID_GIP ? "xbox one pad" : "mouse";
}

/* ---- joysticks and gamepads ---- */

#define MAX_JOY 8
static hidjoy_t g_joy[MAX_JOY];
static uint8_t  g_joy_used[MAX_JOY];

/* A string descriptor in ASCII ('?' for the rest), "" when there is none. */
static void usb_string(usb_dev_t *d, uint8_t index, char *out, uint32_t max)
{
	out[0] = 0;
	if (!index || ctrl_xfer(d, 0x80, 6, 0x0300, 0, 4, 1) != 0) return;
	uint16_t lang = (uint16_t)(d->dma[2] | d->dma[3] << 8);
	if (ctrl_xfer(d, 0x80, 6, (uint16_t)(0x0300 | index), lang, 254, 1) != 0) return;
	uint32_t n = d->dma[0] > 254 ? 254 : d->dma[0], o = 0;
	for (uint32_t i = 2; i + 1 < n && o + 1 < max; i += 2)
		out[o++] = d->dma[i + 1] || d->dma[i] < 32 || d->dma[i] > 126 ? '?' : (char)d->dma[i];
	out[o] = 0;
}

/* Linux's HID name: the maker's string and the product's, or the one there is */
static void hid_name(usb_dev_t *d, char *out, uint32_t max, const char *none)
{
	char m[64], p[64];
	usb_string(d, d->imanufacturer, m, sizeof m);
	usb_string(d, d->iproduct, p, sizeof p);
	uint32_t n = 0;
	for (const char *s = m; *s && n + 1 < max; s++) out[n++] = *s;
	if (m[0] && p[0] && n + 1 < max) out[n++] = ' ';
	for (const char *s = p; *s && n + 1 < max; s++) out[n++] = *s;
	if (!n) for (const char *s = none; *s && n + 1 < max; s++) out[n++] = *s;
	out[n] = 0;
}

/* A keyboard's or a mouse's evdev node (h->map known for a mouse) */
static void kbd_mouse_node(usb_dev_t *d, hid_ep_t *h)
{
	static input_dev_info_t info;          /* the controller lock is held */
	memset(&info, 0, sizeof info);
	hid_name(d, info.name, sizeof info.name, h->kind == HID_KBD ? "USB Keyboard" : "USB Mouse");
	char *ph = info.phys;                  /* usb-xhci-<port>/input<interface> */
	const char *pre = "usb-xhci-";
	while (*pre) *ph++ = *pre++;
	if (d->port + 1 >= 10) *ph++ = (char)('0' + (d->port + 1) / 10);
	*ph++ = (char)('0' + (d->port + 1) % 10);
	pre = "/input";
	while (*pre) *ph++ = *pre++;
	*ph++ = (char)('0' + h->iface % 10);
	*ph = 0;
	info.bustype = INPUT_BUS_USB;
	info.vendor = d->vid;
	info.product = d->pid;
	info.version = d->bcd;
	if (h->kind == HID_MOUSE && h->map.abs) {      /* a tablet: hid-input's absolute pointer */
		for (unsigned k = 0; k < 3 && k < h->map.nbtn; k++) input_dev_setkey(&info, INPUT_BTN_LEFT + k);
		info.absbits = 3;
		info.absmin[0] = h->map.xmin; info.absmax[0] = h->map.xmax;
		info.absmin[1] = h->map.ymin; info.absmax[1] = h->map.ymax;
		if (h->map.ws) info.relbits = 1u << INPUT_REL_WHEEL;
		h->idev = input_dev_add(&info);
		return;
	}
	h->idev = h->kind == HID_KBD ? input_kbd_dev_add(&info) : input_mouse_dev_add(&info, h->map.ws != 0);
}

static void joy_emit(void *ctx, uint16_t type, uint16_t code, int32_t value)
{
	input_dev_report(ctx, type, code, value);
}

/* Its evdev node, once the report layout (h->joy) or the XInput kind is known. */
static int joy_node(usb_dev_t *d, hid_ep_t *h)
{
	static input_dev_info_t info;          /* 1.4 KB; the controller lock is held */
	hj_caps_t c;
	if (h->kind == HID_XPAD) hj_xpad_caps(&c);
	else if (h->kind == HID_GIP) hj_gip_caps(&c);
	else hj_caps(h->joy, &c);
	memset(&info, 0, sizeof info);
	hid_name(d, info.name, sizeof info.name, "USB gamepad");
	info.bustype = 0x03;                   /* BUS_USB */
	info.vendor = d->vid;
	info.product = d->pid;
	info.version = d->bcd;
	memcpy(info.keybits, c.keybits, sizeof c.keybits);
	info.absbits = c.absbits;
	memcpy(info.absmin, c.absmin, sizeof info.absmin);
	memcpy(info.absmax, c.absmax, sizeof info.absmax);
	info.joystick = 1;
	h->idev = input_dev_add(&info);
	if (!h->idev) return -1;
	kprintf(KERN_INFO "xhci: port %d %s \"%s\"\n", d->port + 1, hid_kind_name(h->kind), info.name);
	return 0;
}

/* The report descriptor in d->dma (len bytes): a joystick's? Then keep its layout
 * in a free slot and make h one. 1 if so. */
static int joy_take(usb_dev_t *d, hid_ep_t *h, uint32_t len)
{
	for (int i = 0; i < MAX_JOY; i++) {
		if (g_joy_used[i]) continue;
		if (!hj_parse(d->dma, len, &g_joy[i])) return 0;
		g_joy_used[i] = 1;
		h->joy = &g_joy[i];
		h->kind = HID_JOY;
		return 1;
	}
	return 0;
}

static void joy_release(hid_ep_t *h)
{
	input_dev_gone(h->idev);
	h->idev = 0;
	for (int i = 0; i < MAX_JOY; i++)
		if (h->joy == &g_joy[i]) g_joy_used[i] = 0;
	h->joy = 0;
}

static void hid_queue(usb_dev_t *d, hid_ep_t *h)
{
	ring_push(&h->ring, h->buf_phys, h->len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
	ring_doorbell(d->x, d->slot, h->dci);
}

static void hid_event(usb_dev_t *d, hid_ep_t *h, uint32_t status)
{
	uint32_t cc = TRB_GET_CC(status);
	if (cc != CC_SUCCESS && cc != CC_SHORT) {
		h->needs_reset = 1;            /* commands wait: this may be inside one */
		return;
	}
	h->resets = 0;
	uint32_t got = h->len - (status & 0xFFFFFF);
	if (got > h->len) got = 0;
	if (h->kind == HID_HUB) {
		uint32_t m = 0;
		for (uint32_t i = 0; i < got && i < 4; i++) m |= (uint32_t)h->buf[i] << (i * 8);
		__atomic_fetch_or(&d->hub_change, m, __ATOMIC_SEQ_CST);
	} else if (h->kind == HID_KBD) {
		kbd_report(h, h->buf, got);
	} else if (h->kind == HID_JOY || h->kind == HID_XPAD || h->kind == HID_GIP) {
		if (h->kind == HID_JOY) hj_report(h->joy, h->buf, got, joy_emit, h->idev);
		else if (h->kind == HID_XPAD) hj_xpad_report(h->buf, got, joy_emit, h->idev);
		else hj_gip_report(h->buf, got, joy_emit, h->idev);
		input_dev_sync(h->idev);
	} else {
		mouse_report(h, h->buf, got);
	}
	hid_queue(d, h);
}

static int32_t sext(uint32_t v, uint32_t bytes)
{
	if (bytes == 1) return (int8_t)v;
	if (bytes == 2) return (int16_t)v;
	return (int32_t)v;
}

/* A mouse's report descriptor: walk the items to where X, Y, the wheel and the buttons
 * sit. Only input fields under a Mouse application collection count. 1 when found. */
static int mouse_parse(const uint8_t *p, uint32_t n, mouse_map_t *m)
{
	uint32_t page = 0, rsize = 0, rcount = 0, id = 0, off[16] = {0}, lmin_raw = 0, lmax_raw = 0, lmin_sz = 0, lmax_sz = 0;
	uint32_t usage[8], nu = 0, umin = 0, umax = 0;
	int depth = 0, mouse_at = -1, have_x = 0;
	memset(m, 0, sizeof(*m));
	for (uint32_t i = 0; i < n; ) {
		uint8_t it = p[i++];
		if (it == 0xFE) {              /* long item */
			if (i + 1 >= n) break;
			i += 2u + p[i];
			continue;
		}
		uint32_t sz = (it & 3) == 3 ? 4 : (it & 3), v = 0;
		if (i + sz > n) break;
		for (uint32_t k = 0; k < sz; k++) v |= (uint32_t)p[i + k] << (k * 8);
		i += sz;
		uint8_t type = (it >> 2) & 3, tag = it >> 4;
		if (type == 1) {               /* global */
			if (tag == 0) page = v;
			else if (tag == 1) { lmin_raw = v; lmin_sz = sz; }
			else if (tag == 2) { lmax_raw = v; lmax_sz = sz; }
			else if (tag == 7) rsize = v;
			else if (tag == 8) id = v;
			else if (tag == 9) rcount = v;
		} else if (type == 2) {        /* local */
			if (tag == 0 && nu < 8) usage[nu++] = v;
			else if (tag == 1) umin = v;
			else if (tag == 2) umax = v;
		} else if (type == 0) {        /* main */
			if (tag == 10) {           /* collection */
				if (v == 1 && page == 1 && nu && usage[0] == 2 && mouse_at < 0)
					mouse_at = depth;
				depth++;
			} else if (tag == 12) {    /* end collection */
				depth--;
				if (depth == mouse_at) {
					if (have_x) return 1;
					mouse_at = -1;
				}
			} else if (tag == 8) {     /* input */
				uint32_t *o = &off[id & 15];
				uint32_t base = *o + (id ? 8 : 0);
				int cnst = v & 1, rel = (v >> 2) & 1;
				if (mouse_at >= 0 && !cnst) {
					if (page == 9 && !m->nbtn) {
						m->btn = (uint16_t)base;
						m->nbtn = (uint8_t)(rcount > 8 ? 8 : rcount);
						m->id = (uint8_t)id;
					} else if (page == 1) {
						/* logical minimum and maximum are signed items of their size */
						int32_t lo = sext(lmin_raw, lmin_sz), hi = sext(lmax_raw, lmax_sz);
						if (lo >= 0 && lmax_sz && hi < 0) hi = (int32_t)lmax_raw;   /* 0..0xFF written in one byte */
						for (uint32_t k = 0; k < rcount; k++) {
							uint32_t u = k < nu ? usage[k] :
							             (umin && umin + k <= umax ? umin + k : 0);
							uint32_t at = base + k * rsize;
							if (u == 0x38 && rel) { m->w = (uint16_t)at; m->ws = (uint8_t)rsize; continue; }
							if (u != 0x30 && u != 0x31) continue;
							if (u == 0x30) {
								m->x = (uint16_t)at; m->xs = (uint8_t)rsize; have_x = 1; m->id = (uint8_t)id;
								m->abs = (uint8_t)!rel; m->xmin = lo; m->xmax = hi;
							} else {
								m->y = (uint16_t)at; m->ys = (uint8_t)rsize; m->ymin = lo; m->ymax = hi;
							}
						}
					}
				}
				*o += rsize * rcount;
			}
			nu = 0; umin = umax = 0;
		}
	}
	return have_x;
}

/* The HID interfaces of a configuration, and an XInput pad's (vendor class 0xFF,
 * subclass 0x5D, protocol 1). Non-boot interfaces wait for a look at their report
 * descriptor: a mouse, a joystick or gamepad, or (most often) a keyboard's media
 * keys, which are left alone. An Xbox One or Series pad (GIP, vendor class 0xFF,
 * 0x47, 0xD0) also has an interrupt OUT endpoint, where it is told to start. */
static void hid_scan(usb_dev_t *d, const uint8_t *c, uint32_t total)
{
	hid_ep_t *h = 0;
	for (uint32_t i = 0; i + 2 <= total; ) {
		uint8_t blen = c[i], btype = c[i + 1];
		if (blen < 2 || blen > total - i) break;
		if (btype == 4 && blen >= 9) {
			h = 0;
			if (d->nhid >= MAX_HID) break;
			int xpad = c[i + 5] == 0xFF && c[i + 6] == 0x5D && c[i + 7] == 0x01;
			int gip = c[i + 5] == 0xFF && c[i + 6] == 0x47 && c[i + 7] == 0xD0;
			if ((c[i + 5] == 3 || xpad || gip) && c[i + 3] == 0) {
				h = &d->hid[d->nhid];
				memset(h, 0, sizeof(*h));
				h->iface = c[i + 2];
				h->proto = c[i + 7];
				h->kind = gip ? HID_GIP : xpad ? HID_XPAD :
				          h->proto == 1 && c[i + 5] == 3 ? HID_KBD : HID_MOUSE;
			}
		} else if (btype == 5 && blen >= 7 && h && (c[i + 3] & 3) == 3) {
			uint16_t mps = (uint16_t)(c[i + 4] | c[i + 5] << 8) & 0x7FF;
			if ((c[i + 2] & 0x80) && !h->addr) {
				h->addr = c[i + 2];
				h->mps = mps;
				h->interval = c[i + 6];
				if (h->mps) d->nhid++;
			} else if (!(c[i + 2] & 0x80) && h->kind == HID_GIP && !h->out_addr) {
				h->out_addr = c[i + 2];            /* a GIP pad is told to start here */
				h->out_mps = mps;
			}
			if (h->kind != HID_GIP) h = 0;
		}
		i += blen;
	}
}

static int setup_int_ep(usb_dev_t *d, hid_ep_t *h, uint32_t speed)
{
	int dci = (h->addr & 0x0F) * 2 + 1;
	if (ring_init(&h->ring) != 0) return -1;
	uint32_t iv = h->interval, e = 0;
	if (speed >= 3) {
		e = iv ? iv - 1 : 0;           /* already an exponent of 125 us */
		if (e > 15) e = 15;
	} else {
		iv = iv ? iv * 8 : 8;          /* ms, in 125 us */
		while ((2u << e) <= iv) e++;
		if (e < 3) e = 3;
		if (e > 10) e = 10;
	}
	uint32_t *ep = ctx_ep(d, dci);
	ep[0] = e << 16;
	ep[1] = (7u << 3) | (3u << 1) | ((uint32_t)h->mps << 16);   /* interrupt IN, CErr 3 */
	ep[2] = (uint32_t)(h->ring.phys | h->ring.cycle);
	ep[3] = (uint32_t)(h->ring.phys >> 32);
	ep[4] = (uint32_t)h->mps | ((uint32_t)h->mps << 16);        /* average, max ESIT */
	h->dci = (uint8_t)dci;
	return dci;
}

/* A GIP pad's interrupt OUT endpoint, on d->ep_out (a pad is no disk). */
static int setup_int_out(usb_dev_t *d, hid_ep_t *h, uint32_t speed)
{
	int dci = (h->out_addr & 0x0F) * 2;
	if (ring_init(&d->ep_out) != 0) return -1;
	uint32_t iv = h->interval, e = 0;
	if (speed >= 3) e = iv ? (iv - 1 > 15 ? 15 : iv - 1) : 0;
	else { iv = iv ? iv * 8 : 8; while ((2u << e) <= iv) e++; if (e < 3) e = 3; if (e > 10) e = 10; }
	uint32_t *ep = ctx_ep(d, dci);
	ep[0] = e << 16;
	ep[1] = (3u << 3) | (3u << 1) | ((uint32_t)h->out_mps << 16);   /* interrupt OUT, CErr 3 */
	ep[2] = (uint32_t)(d->ep_out.phys | d->ep_out.cycle);
	ep[3] = (uint32_t)(d->ep_out.phys >> 32);
	ep[4] = (uint32_t)h->out_mps | ((uint32_t)h->out_mps << 16);
	d->dci_out = dci;
	d->mps_out = h->out_mps;
	d->addr_out = h->out_addr;
	return dci;
}

/* "Power on" and the light: until then a GIP pad sends nothing. */
static void gip_start(usb_dev_t *d, hid_ep_t *h)
{
	for (int n = 0; ; n++) {
		uint8_t *b = d->dma + 3584;                    /* after the report buffers */
		uint32_t len = hj_gip_init(b, n, ++h->gip_seq), got = 0;
		if (!len) break;
		if (bulk_xfer_ms(d, 0, d->dma_phys + 3584, len, &got, 500) != XFER_OK)
			kprintf(KERN_WARN "xhci: port %d xbox one pad: start message %d not taken\n", d->port + 1, n);
	}
}

/* the lock lights on a keyboard: HID SET_REPORT, output report, one byte */
static void kbd_leds(usb_dev_t *d, hid_ep_t *h)
{
	uint16_t n = 0;
	if (h->by_map && !h->km.leds) return;
	if (h->by_map && h->km.led_id) d->dma[n++] = h->km.led_id;
	d->dma[n++] = input_kbd_leds();
	ctrl_xfer(d, 0x21, 0x09, (uint16_t)(0x0200 | (h->by_map ? h->km.led_id : 0)), h->iface, n, 0);
}

/* After SET_CONFIGURATION: name each interface, open its endpoint, start listening.
 * Returns how many are in use. */
static int hid_attach(usb_dev_t *d, uint32_t speed)
{
	xhci_t *x = d->x;
	int keep = 0;
	for (int i = 0; i < d->nhid; i++) {
		hid_ep_t src = d->hid[i], *h = &d->hid[keep];
		if (src.kind == HID_KBD) {
			/* The interfaces of gaming mice and keyboards say boot keyboard and send
			 * numbered reports whatever protocol is asked for (a Razer receiver,
			 * 1532:00b9: every key press came with Ctrl and Alt). So the descriptor
			 * is read here too; a plain keyboard's is the boot report itself. */
			memset(d->dma, 0, 1024);
			int got = ctrl_xfer(d, 0x81, 6, 0x2200, src.iface, 1024, 1) == 0;
			int keys = got && hid_kbdmap_parse(d->dma, 1024, &src.km);
			if (got && src.km.inputs && !keys) continue;     /* a keyboard without keys: volume, the maker's own */
			src.strict = (uint8_t)!keys;
			src.by_map = (uint8_t)(keys && !hid_kbdmap_is_boot(&src.km));
			if (src.by_map) kprintf(KERN_INFO "xhci: port %d keyboard iface %u read by its descriptor: %u fields%s\n", d->port + 1, src.iface, src.km.nf, src.km.numbered ? ", numbered reports" : "");
			ctrl_xfer(d, 0x21, 0x0B, src.by_map, src.iface, 0, 0);   /* report protocol, or boot */
			ctrl_xfer(d, 0x21, 0x0A, 0, src.iface, 0, 0);   /* report on change only */
			kbd_leds(d, &src);                               /* the locks as they stand */
		} else if (src.kind == HID_XPAD || src.kind == HID_GIP) {
			if (src.kind == HID_GIP && !src.out_addr) continue;
			if (joy_node(d, &src) != 0) continue;
		} else {
			/* the descriptor's length is in the HID descriptor, but 1024 is plenty
			 * and a short answer is fine */
			memset(d->dma, 0, 1024);
			int got = ctrl_xfer(d, 0x81, 6, 0x2200, src.iface, 1024, 1) == 0;
			int ok = got && mouse_parse(d->dma, 1024, &src.map);
			/* the report descriptor's layout holds in report protocol only: a
			 * boot-capable mouse left in boot protocol (firmware uses it) sends
			 * the 3-4 byte boot report instead, as an Acer Nitro's receiver
			 * (1ea7:0066) did. Ask for report protocol, as the spec's default. */
			if (ok && src.proto == 2)
				ctrl_xfer(d, 0x21, 0x0B, 1, src.iface, 0, 0);
			if (!ok && got && joy_take(d, &src, 1024)) {
				if (joy_node(d, &src) != 0) { joy_release(&src); continue; }
				ok = 1;
			}
			if (!ok) {
				/* boot protocol has no wheel, and a media interface has no X: only
				 * trust it on an interface that says it is a boot mouse */
				if (src.proto != 2 || src.mps < 3) continue;
				if (ctrl_xfer(d, 0x21, 0x0B, 0, src.iface, 0, 0) != 0) continue;
				src.map = (mouse_map_t){.nbtn = 3, .btn = 0, .x = 8, .xs = 8,
				                        .y = 16, .ys = 8};
			}
			ctrl_xfer(d, 0x21, 0x0A, 0, src.iface, 0, 0);
		}
		if (src.kind == HID_KBD || src.kind == HID_MOUSE) kbd_mouse_node(d, &src);
		src.buf = d->dma + 2048 + (uint32_t)keep * 512;
		src.buf_phys = d->dma_phys + 2048 + (uint32_t)keep * 512;
		src.len = src.mps > 512 ? 512 : src.mps;
		*h = src;
		keep++;
		kprintf(KERN_INFO "xhci: port %d %s\n", d->port + 1, hid_kind_name(h->kind));
		if (h->kind == HID_MOUSE)
			kprintf(KERN_INFO "xhci: port %d mouse iface %u proto %u mps %u id %u btn %u/%u x %u/%u y %u/%u w %u/%u\n",
			        d->port + 1, h->iface, h->proto, h->mps, h->map.id, h->map.btn, h->map.nbtn,
			        h->map.x, h->map.xs, h->map.y, h->map.ys, h->map.w, h->map.ws);
	}
	d->nhid = (uint8_t)keep;
	if (!keep) return 0;

	uint32_t *ic = ctx_ctrl(d), *sc = ctx_slot(d);
	int maxdci = 1;
	memset(ic, 0, x->ctxsize);
	ic[1] = 1u;
	for (int i = 0; i < keep; i++) {
		int dci = setup_int_ep(d, &d->hid[i], speed);
		if (dci < 0) return -1;
		ic[1] |= 1u << dci;
		if (dci > maxdci) maxdci = dci;
		if (d->hid[i].kind != HID_GIP) continue;
		dci = setup_int_out(d, &d->hid[i], speed);       /* one GIP pad per device */
		if (dci < 0) return -1;
		ic[1] |= 1u << dci;
		if (dci > maxdci) maxdci = dci;
	}
	sc[0] = (sc[0] & ~(0x1Fu << 27)) | ((uint32_t)maxdci << 27);
	if (cmd_exec(x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0)
	    != CC_SUCCESS) {
		kprintf(KERN_ERR "xhci: configure hid failed\n");
		return -1;
	}
	for (int i = 0; i < keep; i++) hid_queue(d, &d->hid[i]);
	for (int i = 0; i < keep; i++) if (d->hid[i].kind == HID_GIP) gip_start(d, &d->hid[i]);
	return keep;
}

/* An endpoint that failed and whose device is still here: clear the halt and go on. */
static void hid_recover(usb_dev_t *d, hid_ep_t *h)
{
	xhci_t *x = d->x;
	h->needs_reset = 0;
	if (++h->resets > 8) return;           /* it means it */
	uint32_t sl = (uint32_t)d->slot << 24, ep = (uint32_t)h->dci << 16;
	cmd_exec(x, 0, TRB_TYPE(TRB_RESET_EP) | sl | ep, 0);
	cmd_exec(x, (h->ring.phys + (uint64_t)h->ring.idx * sizeof(trb_t)) | h->ring.cycle,
	         TRB_TYPE(TRB_SET_TR_DEQ) | sl | ep, 0);
	x->n_recover++;
	hid_queue(d, h);
}
