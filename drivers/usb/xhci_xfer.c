/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Transfers: control transfers on EP0, bulk transfers, and recovery of a halted
 * endpoint.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c (a textual include,
 * like kernel/sys/syscall_*.c), so it shares that file's static types and state
 * and is not built on its own.
 */

/* ---- an endpoint after an error ---- */

static uint32_t ep_state(usb_dev_t *d, uint32_t dci)
{
	return *(volatile uint32_t *)(d->dev_ctx + d->x->ctxsize * dci) & 7;
}

static uint32_t slot_state(usb_dev_t *d)
{
	return ((volatile uint32_t *)d->dev_ctx)[3] >> 27;
}

/* Take back what is queued on an endpoint and leave it stopped, its next TRB the
 * ring's next. Which command that needs is the endpoint's to say: any transfer error
 * halts it, not a stall alone, and a halted one refuses Stop Endpoint, as a running
 * one refuses Reset Endpoint. It may halt by itself just before the stop. 0 when it
 * can be used again. */
static int ep_quiesce(usb_dev_t *d, uint32_t dci, ring_t *r)
{
	xhci_t *x = d->x;
	uint32_t ids = (uint32_t)d->slot << 24 | dci << 16;
	for (int t = 0; t < 4; t++) {
		uint32_t st = ep_state(d, dci);
		if (!st) return -1;                      /* there is none */
		int cc = CC_SUCCESS;
		if (st == EP_HALTED || st == EP_RUNNING)
			cc = cmd_exec(x, 0, TRB_TYPE(st == EP_HALTED ? TRB_RESET_EP : TRB_STOP_EP) | ids, 0);
		if (cc == CC_SUCCESS)
			cc = cmd_exec(x, (r->phys + (uint64_t)r->idx * sizeof(trb_t)) | r->cycle,
			              TRB_TYPE(TRB_SET_TR_DEQ) | ids, 0);
		if (cc == CC_SUCCESS) return 0;
		if (cc != CC_CTX_STATE) return -1;       /* else it changed meanwhile: look again */
	}
	return -1;
}

/* ---- control transfer (default control pipe, EP0) ---- */

/* one SETUP/DATA/STATUS control transfer; data goes through d->dma. dir:
 * 1 = device-to-host (IN). returns 0 on success. */
static int ctrl_xfer(usb_dev_t *d, uint8_t rtype, uint8_t req, uint16_t val,
                     uint16_t idx, uint16_t len, int dir)
{
	xhci_t *x = d->x;
	uint64_t setup = (uint64_t)rtype | ((uint64_t)req << 8) |
	                 ((uint64_t)val << 16) | ((uint64_t)idx << 32) |
	                 ((uint64_t)len << 48);
	uint32_t trt = len ? (dir ? 3 : 2) : 0;     /* transfer type in status field */
	ring_push(&d->ep0, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (trt << 16));
	if (len)
		ring_push(&d->ep0, d->dma_phys, len,
		          TRB_TYPE(TRB_DATA) | (dir ? TRB_ISP : 0) | ((uint32_t)dir << 16));
	/* status stage: opposite direction, IOC */
	uint64_t last = ring_push(&d->ep0, 0, 0,
	                          TRB_TYPE(TRB_STATUS) | TRB_IOC | ((dir ? 0u : 1u) << 16));
	ring_doorbell(x, d->slot, 1);              /* EP0 = DCI 1 */

	d->ctrl_code = 0;
	d->ctrl_left = 0;
	event_t ev;
	while (evt_next(x, &ev, CTRL_MS)) {
		if (TRB_GET_TYPE(ev.control) != TRB_EVT_TRANSFER) continue;
		if ((ev.control >> 24) != d->slot || ((ev.control >> 16) & 0x1F) != 1) continue;
		uint32_t cc = TRB_GET_CC(ev.status);
		if (ev.ptr != last && cc == CC_SHORT) { d->ctrl_left = (uint16_t)(ev.status & 0xFFFF); continue; }  /* a short data stage, then status */
		if (cc == CC_SUCCESS || cc == CC_SHORT) {
			fault_ctrl(d, rtype, req, idx);
			return 0;
		}
		d->ctrl_code = (uint8_t)cc;
		break;
	}
	/* a stalled request, a transfer error or no answer: the pipe has to take the next one */
	ep_quiesce(d, 1, &d->ep0);
	return -1;
}

/* ---- bulk transfer (mass storage) ---- */

#define XFER_OK      0
#define XFER_STALL  (-1)
#define XFER_ERROR  (-2)   /* timeout or a transaction error: the endpoint needs a stop */

/* Queue one TD and wait for it, at most ms. A TRB may not cross a 64 KB boundary, so
 * a long buffer becomes a chain. *got is how many bytes moved. */
static int bulk_xfer_ms(usb_dev_t *d, int in, uint64_t phys, uint32_t len, uint32_t *got,
                        uint32_t ms)
{
	xhci_t *x = d->x;
	ring_t *r = in ? &d->ep_in : &d->ep_out;
	uint32_t mps = in ? d->mps_in : d->mps_out;
	int dci = in ? d->dci_in : d->dci_out;
	uint64_t td[4];
	int ntd = 0, fault = fault_bulk(d, dci);
	if (fault == 3 && !in && len == 31) len = 30;
	uint32_t left = len;
	uint64_t p = phys;
	/* the first TRB is handed over last: the controller never sees half a chain */
	trb_t *first = &r->trb[r->idx];
	do {
		uint32_t n = 0x10000u - (uint32_t)(p & 0xFFFF);
		if (n > left) n = left;
		left -= n;
		uint32_t tds = (left + mps - 1) / mps;       /* packets after this TRB */
		if (tds > 31) tds = 31;
		uint32_t ctrl = TRB_TYPE(TRB_NORMAL) | (in ? TRB_ISP : 0) | (left ? TRB_CH : TRB_IOC) | (ntd ? 0 : TRB_C);
		uint64_t at = ring_push(r, p, n | tds << 17, ctrl);
		if (ntd < 4) td[ntd++] = at;
		p += n;
	} while (left);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	first->control ^= TRB_C;
	if (fault == 1) ms = 50;
	else ring_doorbell(x, d->slot, (uint32_t)dci);
	if (fault == 2) return XFER_ERROR;

	uint32_t moved = 0;
	int short_seen = 0;
	d->lost_code = 0;
	event_t ev;
	/* A short packet is reported at the TRB it hit; the controller may then report the
	 * end of the TD too, or not. Wait briefly so a late event does not meet the next TD. */
	while (evt_next(x, &ev, short_seen ? 5 : ms)) {
		if (TRB_GET_TYPE(ev.control) != TRB_EVT_TRANSFER) continue;
		if ((ev.control >> 24) != d->slot || ((ev.control >> 16) & 0x1F) != (uint32_t)dci) continue;
		int mine = 0;
		for (int i = 0; i < ntd; i++) if (ev.ptr == td[i]) mine = 1;
		if (!mine) continue;
		uint32_t cc = TRB_GET_CC(ev.status), rem = ev.status & 0xFFFFFF;
		if (cc == CC_STALL) return fault == 3 ? XFER_ERROR : XFER_STALL;
		if (cc != CC_SUCCESS && cc != CC_SHORT) { d->lost_code = (uint8_t)cc; return XFER_ERROR; }
		if (ev.ptr != td[ntd - 1]) {                 /* short inside the chain */
			short_seen = 1;
			/* what the TRBs before it carried, less what this one lacked */
			uint32_t sum = 0;
			uint64_t q = phys;
			uint32_t l = len;
			for (int i = 0; i < ntd; i++) {
				uint32_t n = 0x10000u - (uint32_t)(q & 0xFFFF);
				if (n > l) n = l;
				if (ev.ptr == td[i]) { sum += n > rem ? n - rem : 0; break; }
				sum += n; q += n; l -= n;
			}
			moved = sum;
			continue;
		}
		if (!short_seen) moved = len > rem ? len - rem : 0;
		*got = moved;
		return XFER_OK;
	}
	if (short_seen) {
		*got = moved;
		return XFER_OK;
	}
	return XFER_ERROR;
}

/* After a failed transfer: the endpoint free of it, and its halt cleared at the
 * device. That sets the device's sequence back to its start, so the controller's has to
 * follow: Reset Endpoint does it, Stop Endpoint does not, and a transfer out of
 * sequence is acknowledged and thrown away. bulk_restart() sets both. */
#define BULK_OUT  1
#define BULK_IN   2
#define BULK_BOTH 3
static int bulk_restart(usb_dev_t *d, int which);

static void ep_recover(usb_dev_t *d, int in, int stalled)
{
	uint32_t dci = (uint32_t)(in ? d->dci_in : d->dci_out);
	(void)stalled;
	d->x->n_recover++;
	int halted = ep_state(d, dci) == EP_HALTED;
	ep_quiesce(d, dci, in ? &d->ep_in : &d->ep_out);
	ctrl_xfer(d, 0x02, 1, 0, in ? d->addr_in : d->addr_out, 0, 0);
	if (!halted) bulk_restart(d, in ? BULK_IN : BULK_OUT);
}

/* Bulk endpoints dropped and added again in one command: sequence at its start, the
 * ring from its next TRB, what was queued forgotten. The device's side is the
 * caller's. 0 on success. */
static int bulk_restart(usb_dev_t *d, int which)
{
	xhci_t *x = d->x;
	uint32_t *ic = ctx_ctrl(d), bits = 0, drop = 0;
	for (int in = 0; in < 2; in++) {
		int dci = in ? d->dci_in : d->dci_out;
		ring_t *r = in ? &d->ep_in : &d->ep_out;
		if (!dci || !r->trb || !(which & (in ? BULK_IN : BULK_OUT))) continue;
		uint32_t st = ep_state(d, (uint32_t)dci);
		if (st == EP_RUNNING || st == EP_HALTED) ep_quiesce(d, (uint32_t)dci, r);
		if (st) drop |= 1u << dci;               /* after a device reset there is none */
		uint32_t *ep = ctx_ep(d, dci);
		uint64_t at = (r->phys + (uint64_t)r->idx * sizeof(trb_t)) | r->cycle;
		ep[2] = (uint32_t)at;
		ep[3] = (uint32_t)(at >> 32);
		bits |= 1u << dci;
	}
	memset(ic, 0, x->ctxsize);
	ic[0] = drop;
	ic[1] = bits | 1u;
	return cmd_exec(x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | (uint32_t)d->slot << 24, 0)
	       == CC_SUCCESS ? 0 : -1;
}
