/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ports: bring up what is plugged into a root or hub port, notice it leave, and
 * serve port-change events.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c (a textual include,
 * like kernel/sys/syscall_*.c), so it shares that file's static types and state
 * and is not built on its own.
 */

/* Reset a root port (how: PORTSC_PR, or PORTSC_WPR for a USB 3 link that is stuck) and
 * give its state afterwards. */
static uint32_t root_port_reset(xhci_t *x, uint32_t i, uint32_t how)
{
	uint32_t reg = OP_PORTS + i * 0x10, psc = rd32(x->op, reg);
	uint32_t done = PORTSC_PRC | PORTSC_WRC;
	wr32(x->op, reg, (psc & PORTSC_KEEP) | done);
	wr32(x->op, reg, (psc & PORTSC_KEEP) | how);
	uint64_t pt = usb_now();
	for (;;) {
		psc = rd32(x->op, reg);
		if ((psc & (how == PORTSC_WPR ? PORTSC_WRC : PORTSC_PRC)) || usb_since(pt) > 500 * USB_NS_PER_MS) break;
		cpu_relax();
	}
	wr32(x->op, reg, (psc & PORTSC_KEEP) | done);
	delay_ms(20);
	return rd32(x->op, reg);
}

/* Reset what is on a port and let it enumerate. */
static void port_bringup(xhci_t *x, uint32_t i)
{
	uint32_t reg = OP_PORTS + i * 0x10;
	uint32_t psc = rd32(x->op, reg);
	wr32(x->op, reg, (psc & PORTSC_KEEP) | PORTSC_CSC);
	if (i < MAX_PORTS) x->port_tried |= 1ULL << i;

	psc = root_port_reset(x, i, PORTSC_PR);
	if (!(psc & PORTSC_PED)) return;       /* not enabled */

	if (enumerate(x, (int)i, 0, 0, (psc >> 10) & 0xF) != 0)
		kprintf(KERN_DEBUG "xhci: port %u left unused\n", i + 1);
}

static usb_dev_t *dev_on_port(xhci_t *x, uint32_t i)
{
	for (int k = 0; k < MAX_DEVS; k++)
		if (g_devs[k].used && !g_devs[k].gone && !g_devs[k].parent && g_devs[k].x == x && g_devs[k].port == i)
			return &g_devs[k];
	return 0;
}

static void dev_unplug(usb_dev_t *d)
{
	kprintf(KERN_INFO "xhci: port %d unplugged\n", d->port + 1);
	for (int k = 0; d->is_hub && k < MAX_DEVS; k++)
		if (g_devs[k].used && !g_devs[k].gone && g_devs[k].parent == d)
			dev_unplug(&g_devs[k]);
	for (int i = 0; i < d->nhid; i++) {
		hid_ep_t *h = &d->hid[i];
		if (h->kind == HID_KBD) {      /* nothing may stay held down */
			static const uint8_t none[32];
			if (h->by_map) hid_kbd_keys(h->idev, h->held, none);
			else hid_kbd_report(h->idev, h->prev, none);
			input_dev_gone(h->idev);
			h->idev = 0;
		} else if (h->kind == HID_JOY || h->kind == HID_XPAD || h->kind == HID_GIP) {
			joy_release(h);            /* its nodes hidden, readers told */
		} else {
			if (h->buttons) input_usb_mouse(h->idev, 0, 0, 0, 0);
			input_dev_gone(h->idev);
			h->idev = 0;
		}
	}
	if (d->ser) ser_unplug(d);         /* the name stays, hidden */
	if (d->net) un_unplug(d);          /* the interface stays, its carrier down */
	if (d->bot.disk) usb_bot_detach(&d->bot);   /* the name stays, reading nothing */
	uf_dev_t *u = d->uf;
	dev_release(d);
	if (u) uf_gone(u);
}

/* Port p of hub d: its status, the changes in the upper half; 0: no answer. */
static uint32_t hub_port_status(usb_dev_t *d, uint32_t p)
{
	if (ctrl_xfer(d, 0xA3, 0, 0, (uint16_t)p, 4, 1) != 0) return 0;
	return d->dma[0] | (uint32_t)d->dma[1] << 8 | (uint32_t)d->dma[2] << 16 | (uint32_t)d->dma[3] << 24;
}

/* Reset port p of hub d. Its status afterwards, or 0 when the hub does not answer. */
static uint32_t hub_port_reset(usb_dev_t *d, uint32_t p)
{
	uint32_t st;
	ctrl_xfer(d, 0x23, 3, 4, (uint16_t)p, 0, 0);     /* PORT_RESET */
	for (int t = 0; ; t++) {
		delay_ms(10);
		if (!(st = hub_port_status(d, p)) || t > 50) return 0;
		if (st >> 16 & 0x10) break;
	}
	ctrl_xfer(d, 0x23, 1, 20, (uint16_t)p, 0, 0);    /* C_PORT_RESET */
	return st;
}

/* The device on d's port after its reset: the one d was? A stick pulled, and another of
 * its make put in while a transfer to the first was waited for, must not get the
 * first one's writes. */
static int dev_same(usb_dev_t *d)
{
	if (ctrl_xfer(d, 0x80, 6, 0x0100, 0, 18, 1) != 0) return 0;
	const uint8_t *dd = d->dma;
	uint8_t serial_idx = dd[16];
	if ((dd[8] | dd[9] << 8) != d->vid || (dd[10] | dd[11] << 8) != d->pid ||
	    (dd[12] | dd[13] << 8) != d->bcd) return 0;
	char was[sizeof d->serial];
	memcpy(was, d->is_disk ? d->bot.serial : d->serial, sizeof was);
	memset(d->serial, 0, sizeof(d->serial));
	string_serial(d, serial_idx);
	return memcmp(d->serial, was, sizeof was) == 0;
}

/* A disk that no longer answers: its port reset, then address, configuration and
 * endpoints again. The device stays the one it was, with its slot, its rings and its
 * name: what is mounted from it goes on. 0, or -1 when it does not come back, or was
 * pulled meanwhile: then the port's change is left for usbd to see. */
static int dev_restart(usb_dev_t *d)
{
	if (d->gone) return -1;
	ep_quiesce(d, (uint32_t)d->dci_in, &d->ep_in);
	ep_quiesce(d, (uint32_t)d->dci_out, &d->ep_out);
	int r = dev_readdress(d) ? -1 : bulk_restart(d, BULK_BOTH);
	if (!r) uf_restarted(d);
	return r;
}

/* that, up to the configuration: no endpoint but the first one is there afterwards */
static int dev_readdress(usb_dev_t *d)
{
	xhci_t *x = d->x;
	uint32_t slot = (uint32_t)d->slot << 24, reg = OP_PORTS + d->port * 0x10;
	int warm = 0;
	if (d->gone) return -1;
	if (d->parent) {
		uint32_t st = hub_port_status(d->parent, d->hub_port);
		if ((st & 0x10001) != 1) return -1;      /* connected, and all the time */
		st = hub_port_reset(d->parent, d->hub_port);
		if ((st & 0x10003) != 3) return -1;
	} else {
		uint32_t psc = rd32(x->op, reg);
		if ((psc & (PORTSC_CCS | PORTSC_CSC)) != PORTSC_CCS) return -1;
		psc = root_port_reset(x, d->port, PORTSC_PR);
		if (psc & PORTSC_CSC) return -1;
		if (!(psc & PORTSC_PED) && d->speed >= 4) {
			warm = 1;                        /* this one may say "connected" anew */
			psc = root_port_reset(x, d->port, PORTSC_WPR);
		}
		if (!(psc & PORTSC_PED) || (psc >> 10 & 0xF) != d->speed) return -1;
	}
	int cc = cmd_exec(x, 0, TRB_TYPE(TRB_RESET_DEVICE) | slot, 0);
	/* refused in the Default state: an earlier try came only so far */
	if (cc != CC_SUCCESS && !(cc == CC_CTX_STATE && slot_state(d) == SLOT_DEFAULT)) return -1;

	uint32_t *ic = ctx_ctrl(d), *sc = ctx_slot(d), *ep0 = ctx_ep(d, 1);
	uint32_t entries = sc[0] & (0x1Fu << 27);
	uint64_t at = (d->ep0.phys + (uint64_t)d->ep0.idx * sizeof(trb_t)) | d->ep0.cycle;
	memset(ic, 0, x->ctxsize);
	ic[1] = 3;                                       /* the slot and EP0 */
	sc[0] = (sc[0] & ~(0x1Fu << 27)) | 1u << 27;
	ep0[2] = (uint32_t)at;
	ep0[3] = (uint32_t)(at >> 32);
	cc = cmd_exec(x, d->in_ctx_phys, TRB_TYPE(TRB_ADDRESS_DEVICE) | slot, 0);
	sc[0] = (sc[0] & ~(0x1Fu << 27)) | entries;
	if (cc != CC_SUCCESS) return -1;
	delay_ms(10);
	/* a warm reset hides a swap, and without a serial number nothing else tells */
	if (warm && !(d->is_disk ? d->bot.serial[0] : d->serial[0])) return -1;
	if (!dev_same(d) || ctrl_xfer(d, 0x00, 9, d->cfgval, 0, 0, 0) != 0) return -1;
	if (warm) wr32(x->op, reg, (rd32(x->op, reg) & PORTSC_KEEP) | PORTSC_CSC);
	return 0;
}

/* One port of a hub, after its status endpoint named it. */
static void hub_port(usb_dev_t *d, uint32_t p)
{
	uint8_t bit = 0;
	if (ctrl_xfer(d, 0xA3, 0, 0, (uint16_t)p, 4, 1) != 0) return;
	uint32_t st = d->dma[0] | (uint32_t)d->dma[1] << 8;
	uint32_t ch = d->dma[2] | (uint32_t)d->dma[3] << 8;
	for (bit = 0; bit < 5; bit++)
		if (ch >> bit & 1) ctrl_xfer(d, 0x23, 1, (uint16_t)(16 + bit), (uint16_t)p, 0, 0);

	usb_dev_t *c = 0;
	for (int k = 0; k < MAX_DEVS; k++)
		if (g_devs[k].used && !g_devs[k].gone && g_devs[k].parent == d && g_devs[k].hub_port == p)
			c = &g_devs[k];
	if (c && (!(st & 1) || (ch & 1))) {
		dev_unplug(c);
		c = 0;
		d->hub_tried &= ~(1u << p);
	}
	if (!(st & 1)) {
		d->hub_tried &= ~(1u << p);
		return;
	}
	if (c || (d->hub_tried >> p & 1)) return;
	d->hub_tried |= 1u << p;
	delay_ms(100);

	st = hub_port_reset(d, p);
	if (!(st & 2)) return;
	uint32_t speed = d->speed >= 4 ? 4 : st & 0x200 ? 2 : st & 0x400 ? 3 : 1;
	delay_ms(20);
	if (enumerate(d->x, d->port, d, (int)p, speed) != 0)
		kprintf(KERN_DEBUG "xhci: hub port %u left unused\n", p);
}

static void port_service(xhci_t *x, uint32_t i)
{
	uint32_t reg = OP_PORTS + i * 0x10;
	uint32_t psc = rd32(x->op, reg);
	uint32_t changed = psc & PORTSC_CHANGES;
	if (changed) wr32(x->op, reg, (psc & PORTSC_KEEP) | changed);
	usb_dev_t *d = dev_on_port(x, i);
	if (d && (!(psc & PORTSC_CCS) || (changed & PORTSC_CSC))) {
		dev_unplug(d);
		d = 0;
		x->port_tried &= ~(1ULL << i);
	}
	if (!(psc & PORTSC_CCS)) {
		x->port_tried &= ~(1ULL << i);
		x->pinfo[i].vid = x->pinfo[i].pid = 0;
		return;
	}
	if (d || (x->port_tried >> i & 1)) return;
	delay_ms(100);                         /* contacts settle */
	if (rd32(x->op, reg) & PORTSC_CCS) port_bringup(x, i);
}
