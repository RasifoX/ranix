/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * USB mass storage on xHCI: the bulk endpoints and what drivers/usb/usb_bot.c
 * (the protocol, the block device, the names, shared with UHCI) asks of a
 * controller.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c (a textual include,
 * like kernel/sys/syscall_*.c), so it shares that file's static types and state
 * and is not built on its own.
 */

/* ---- enumeration ---- */

/* set up an endpoint context for a bulk endpoint. ep_addr is the USB endpoint
 * address (bit7=dir). returns the DCI. */
static int setup_bulk_ep(usb_dev_t *d, uint8_t ep_addr, uint16_t mps, uint8_t burst, ring_t *r)
{
	int num = ep_addr & 0x0F;
	int in = (ep_addr & 0x80) ? 1 : 0;
	int dci = num * 2 + in;
	if (ring_init(r) != 0) return -1;
	uint32_t *ep = ctx_ep(d, dci);
	uint32_t ep_type = in ? 6 : 2;        /* bulk IN=6, bulk OUT=2 */
	ep[0] = 0;
	ep[1] = (ep_type << 3) | (3u << 1) |  /* CErr=3 */
	        ((uint32_t)burst << 8) | ((uint32_t)mps << 16);   /* MaxBurst, MaxPacket */
	ep[2] = (uint32_t)(r->phys | r->cycle);   /* TR dequeue ptr lo + DCS */
	ep[3] = (uint32_t)(r->phys >> 32);
	ep[4] = 3072;                         /* average TRB length for bandwidth estimates */
	return dci;
}

static void string_serial(usb_dev_t *d, uint8_t index)
{
	if (!index) return;
	/* first language id, then the string in it; ASCII is what a serial holds */
	if (ctrl_xfer(d, 0x80, 6, 0x0300, 0, 4, 1) != 0) return;
	uint16_t lang = (uint16_t)(d->dma[2] | d->dma[3] << 8);
	if (ctrl_xfer(d, 0x80, 6, (uint16_t)(0x0300 | index), lang, 254, 1) != 0) return;
	uint32_t n = d->dma[0];
	char s[47];
	uint32_t o = 0;
	if (n > 254) n = 254;
	for (uint32_t i = 2; i + 1 < n && o < sizeof(s); i += 2)
		s[o++] = d->dma[i + 1] ? '_' : (char)d->dma[i];
	block_copy_serial(d->serial, sizeof(d->serial), s, o);
}

/* ---- what usb_bot.c asks of the controller ---- */

static int xhci_bot_bulk(usb_bot_t *b, int in, uint64_t phys, uint32_t len, uint32_t *got)
{
	/* the first time a transfer is lost it is given up sooner: more often it is lost
	 * than the stick busy, and a busy one gets the longer wait on the next try */
	uint32_t ms = b->wait_ms ? b->wait_ms : b->failed ? XFER_MS : XFER_FIRST_MS;
	static const uint16_t mbit[] = { 0, 12, 1, 480, 5000, 10000 };
	usb_dev_t *d = b->hc;
	int rc = bulk_xfer_ms(d, in, phys, len, got, ms);
	b->lost_code = d->lost_code;
	b->mbit = d->speed < sizeof(mbit) / sizeof(mbit[0]) ? mbit[d->speed] : 0;
	return rc == XFER_OK ? USB_BOT_XFER_OK : rc == XFER_STALL ? USB_BOT_XFER_STALL : USB_BOT_XFER_ERROR;
}

static void xhci_bot_recover(usb_bot_t *b, int in, int stalled)
{
	ep_recover(b->hc, in, stalled);
}

static int xhci_bot_reset(usb_bot_t *b)
{
	usb_dev_t *d = b->hc;
	d->x->n_recover++;
	ep_quiesce(d, (uint32_t)d->dci_in, &d->ep_in);
	ep_quiesce(d, (uint32_t)d->dci_out, &d->ep_out);
	if (ctrl_xfer(d, 0x21, 0xFF, 0, d->iface, 0, 0) != 0 ||
	    ctrl_xfer(d, 0x02, 1, 0, d->addr_in, 0, 0) != 0 ||
	    ctrl_xfer(d, 0x02, 1, 0, d->addr_out, 0, 0) != 0) return -1;
	return bulk_restart(d, BULK_BOTH);
}

/* The port reset and the device where it was: addressed, configured, same disk. */
static int xhci_bot_restart(usb_bot_t *b)
{
	return dev_restart(b->hc);
}

static void xhci_bot_lock(void)   { mutex_lock(&usb_lock); }
static void xhci_bot_unlock(void) { mutex_unlock(&usb_lock); }

static const usb_bot_ops_t xhci_bot_ops = {
	.bulk = xhci_bot_bulk, .recover = xhci_bot_recover, .reset = xhci_bot_reset,
	.restart = xhci_bot_restart,
	.lock = xhci_bot_lock, .unlock = xhci_bot_unlock, .name = "xhci",
};

/* Bring the configured device up as a disk. 0, or -1 with the device left unused. */
static int scsi_attach(usb_dev_t *d)
{
	usb_bot_t *b = &d->bot;
	b->ops = &xhci_bot_ops;
	b->hc = d;
	b->cmd = d->dma;
	b->cmd_phys = d->dma_phys;
	b->data = d->data;
	b->data_phys = d->data_phys;
	b->data_max = DATA_BYTES;
	b->tag = 0;
	b->failed = b->given_up = b->dead = 0;
	memcpy(b->serial, d->serial, sizeof(b->serial));
	return usb_bot_attach(b);
}
