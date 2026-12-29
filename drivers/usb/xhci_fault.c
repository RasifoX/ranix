/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Test kernels only, make CC_LEVEL="-O2 -DXHCI_FAULT=n": of every n bulk transfers one is
 * lost, given up while it runs, or refused by the device, in turn, and every seventh time
 * the device is dead until its port is reset. userspace/test_usbfault.c then has to find
 * its data right. QEMU's controller takes commands and transfers that
 * real ones do not, so what the specifications say about those is asked here:
 * - Stop Endpoint wants a running endpoint, Reset Endpoint a halted one, Reset Device a
 *   slot with an address (xHCI 4.6.8, 4.6.9, 4.6.11);
 * - both ends count the packets of a pipe, and one that is out of step is acknowledged and
 *   dropped (USB 2.0 8.6). The controller's count starts again with Reset Endpoint or when
 *   the endpoint is added, the device's when its halt is cleared or it is reset.
 * Part of xhci.c: included there.
 */
#ifdef XHCI_FAULT
static uint32_t fault_n, fault_done[4];
static uint8_t  fault_host[256][32], fault_dev[256][32], fault_dead[256];

/* A bulk transfer begins: 0, or what is to go wrong with it (1 lost, 2 given up, 3 refused). */
static int fault_bulk(usb_dev_t *d, int dci)
{
	uint8_t *h = &fault_host[d->slot % 256][dci], *v = &fault_dev[d->slot % 256][dci];
	uint32_t k = ++fault_n;
	if (*h != *v || fault_dead[d->slot % 256]) { fault_done[0]++; return 1; }
	*h = *v = 1;
	int what = k > 200 && k % XHCI_FAULT == 0 ? (int)(k / XHCI_FAULT % 3) + 1 : 0;
	if (what) {
		if (k / XHCI_FAULT % 7 == 0) fault_dead[d->slot % 256] = 1;
		fault_done[what]++;
		kprintf("usbfault: %u lost, %u given up, %u refused; out of step or dead %u\n",
		        fault_done[1], fault_done[2], fault_done[3], fault_done[0]);
	}
	return what;
}

/* A controller command: the completion code a real controller gives at once, or 0. */
static int fault_cmd(xhci_t *x, uint32_t ctrl)
{
	uint32_t type = TRB_GET_TYPE(ctrl), slot = ctrl >> 24, dci = ctrl >> 16 & 31;
	for (int i = 0; i < MAX_DEVS; i++) {
		usb_dev_t *d = &g_devs[i];
		if (!d->used || d->x != x || (uint32_t)d->slot != slot || !d->dev_ctx) continue;
		uint32_t st = *(volatile uint32_t *)(d->dev_ctx + x->ctxsize * dci) & 7;
		uint8_t *h = fault_host[slot % 256];
		if (type == TRB_STOP_EP && st != EP_RUNNING) return CC_CTX_STATE;
		if (type == TRB_RESET_EP && st != EP_HALTED) return CC_CTX_STATE;
		if (type == TRB_RESET_DEVICE && ((volatile uint32_t *)d->dev_ctx)[3] >> 27 <= SLOT_DEFAULT) return CC_CTX_STATE;
		if (type == TRB_RESET_EP) h[dci] = 0;
		if (type == TRB_CONFIGURE_EP)
			for (int k = 0; k < 32; k++) if (((uint32_t *)d->in_ctx)[1] >> k & 1) h[k] = 0;
		if (type == TRB_RESET_DEVICE) memset(h, 0, 32);
		if (type == TRB_RESET_DEVICE) {
			memset(fault_dev[slot % 256], 0, 32);
			fault_dead[slot % 256] = 0;
		}
	}
	return 0;
}

/* The controller's first two starts leave it deaf. */
static int fault_start(void) { static int n; return n++ < 2; }

/* A control request went through. */
static void fault_ctrl(usb_dev_t *d, uint8_t rtype, uint8_t req, uint16_t idx)
{
	if (rtype == 0x02 && req == 1) fault_dev[d->slot % 256][(idx & 15) * 2 + (idx >> 7 & 1)] = 0;
}
#else
static inline int  fault_bulk(usb_dev_t *d, int dci) { (void)d; (void)dci; return 0; }
static inline int  fault_cmd(xhci_t *x, uint32_t ctrl) { (void)x; (void)ctrl; return 0; }
static inline int  fault_start(void) { return 0; }
static inline void fault_ctrl(usb_dev_t *d, uint8_t t, uint8_t r, uint16_t i) { (void)d; (void)t; (void)r; (void)i; }
#endif
