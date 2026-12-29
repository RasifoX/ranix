/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * USB serial ports: /dev/ttyACM0.. for CDC-ACM boards (Arduino, RP2040, STM32),
 * /dev/ttyUSB0.. for CH340/CH341, CP210x and FTDI adapters. Nodes are 0660
 * root:dialout (gid 20): only root and members of dialout reach a board.
 *
 * The bytes: one bulk IN transfer stays queued, like a keyboard's interrupt
 * endpoint; evt_next hands its completion to ser_rx_event, which moves the bytes
 * into the port's buffer and queues the next one. A full buffer leaves the
 * transfer unqueued, so the device waits (it is told NAK) until a reader makes
 * room. A write is a bulk OUT transfer under the controller lock, in pieces of
 * about half a second of line time so a slow line cannot hold the lock for long.
 *
 * The line: termios (TCSETS, TCSETS2 for any speed) becomes the chip's control
 * requests (userial_proto.c). The first open raises DTR and RTS, which resets an
 * Arduino; the last close drops them when HUPCL is set. TIOCMGET/TIOCMSET and
 * friends move the wires by hand.
 *
 * The terminal: echo, canonical editing and signal characters work as on Linux
 * (kernel/tty/serial_line.c, the same for every serial port), and the port can be
 * a session's controlling terminal, so a getty or a shell can run on a board's
 * console. Bits that are not done are cleared, so TCGETS shows what the port
 * really does. Another line discipline (kernel/tty/ldisc.c: KISS for a packet
 * radio modem) gets the received bytes itself; what it sends waits in a queue of
 * its own that the usbd thread writes out.
 *
 * Plug and pull: a node, once made, stays registered (like usb0); it is hidden
 * while nothing is behind it, and a new board takes the first free name of its
 * kind. A board pulled while open leaves its readers at end of file and its
 * writers with EIO, and hangs up its session (SIGHUP); its name is free again
 * after the last close.
 *
 * Part of the xHCI driver: compiled inside drivers/usb/xhci.c (a textual include,
 * like kernel/sys/syscall_*.c), so it shares that file's static types and state
 * and is not built on its own.
 */

#define US_PORTS  8
#define US_RXOFF  2048          /* in d->dma: the bulk IN buffer */
#define US_RXLEN  512
#define US_TXOFF  3072          /* in d->dma: the bulk OUT buffer */
#define US_TXLEN  1024
#define US_TXQ    4096          /* a line discipline's bytes on their way out; a power of two */

typedef struct userial {
	char       name[12];        /* "ttyACM0": devfs keeps a pointer to it */
	uint8_t    acm;
	usb_dev_t *dev;             /* NULL while nothing is plugged in; under the controller lock */
	us_desc_t  desc;
	uint8_t    rx_started;      /* the first open queued the IN transfer */
	uint8_t    rx_paused;       /* the buffer was full: no transfer queued */
	uint8_t    dtr, rts, excl;
	int        opens;
	uint32_t   msr;             /* TIOCM_CTS/DSR/RNG/CAR as the chip last told */

	uint8_t      xchar;         /* a ^S or ^Q usbd sends the other end */
	serial_line_t ln;           /* the terminal: buffer, termios, session */
	uint8_t     *txq;           /* US_TXQ bytes, NULL when there was no memory; ln.lock */
	uint32_t     txh, txt;      /* free-running; txt goes out next */
	mutex_t      open_lock;     /* open and close as a whole; taken before usb_lock */
} userial_t;

static userial_t *g_ser[US_PORTS];   /* made with the port's name, then kept: NULL is free */
static vfs_fops_t ser_fops;

static int ser_xmit(userial_t *s, const uint8_t *p, uint32_t n);

static volatile int ser_kick;   /* echoed bytes wait for usbd */

/* What s's line discipline sends: a twentieth of a second a round, so that the
 * controller is free in between; the kick brings the next. */
static void ser_disc_out(userial_t *s)
{
	uint8_t b[SL_ECHOBUF];
	uint32_t n = 0, most = (s->ln.ospeed ? s->ln.ospeed : 9600) / 200;
	if (most < 16) most = 16;
	if (most > sizeof b) most = sizeof b;
	uint64_t f = spin_lock_irq(&s->ln.lock);
	while (n < most && s->txt != s->txh) b[n++] = s->txq[s->txt++ % US_TXQ];
	if (s->txt != s->txh) ser_kick = 1;
	spin_unlock_irq(&s->ln.lock, f);
	if (!n) return;
	if (s->dev) ser_xmit(s, b, n);
	tty_line_wakeup(&s->ln.disc);
}

/* From usbd, controller lock held: what each port has to echo and what its line
 * discipline sends, onto the wire. */
static void ser_echo_out(void)
{
	for (int i = 0; i < US_PORTS; i++) {
		userial_t *s = g_ser[i];
		uint8_t b[SL_ECHOBUF];
		if (!s) continue;
		ser_disc_out(s);
		uint8_t x = __atomic_exchange_n(&s->xchar, 0, __ATOMIC_ACQ_REL);
		if (x && s->dev) ser_xmit(s, &x, 1);
		uint32_t n = sl_echo_take(&s->ln, b);
		if (n && s->dev) ser_xmit(s, b, n);
	}
}

/* ---- the chip ---- */

/* Send requests in order; 0 when every one went through. Controller lock held. */
static int ser_send(usb_dev_t *d, const us_req_t *r, int n)
{
	int bad = 0;
	for (int i = 0; i < n; i++) {
		int in = r[i].rtype & 0x80;
		if (!in && r[i].len) memcpy(d->dma, r[i].data, r[i].len);
		if (ctrl_xfer(d, r[i].rtype, r[i].req, r[i].val, r[i].idx, r[i].len, in ? 1 : 0) != 0)
			bad++;
	}
	return bad;
}

static int ser_modem(userial_t *s)
{
	us_req_t r[US_MAXREQ];
	return ser_send(s->dev, r, us_modem_reqs(&s->desc, s->dtr, s->rts, r));
}

static int ser_line(userial_t *s)
{
	us_req_t r[US_MAXREQ];
	us_line_t l;
	us_line_from_cflag(s->ln.cflag, s->ln.ospeed, &l);
	return ser_send(s->dev, r, us_line_reqs(&s->desc, &l, r));
}

static void ser_queue_rx(usb_dev_t *d)
{
	ring_push(&d->ep_in, d->dma_phys + US_RXOFF, US_RXLEN, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
	ring_doorbell(d->x, d->slot, (uint32_t)d->dci_in);
}

/* c, if any, goes to the other end soon */
static void ser_xchar(userial_t *s, uint8_t c)
{
	if (!c) return;
	__atomic_store_n(&s->xchar, c, __ATOMIC_RELEASE);
	ser_kick = 1;
}

/* Received bytes through N_TTY. The last signal they raised, or 0. */
static int ser_put(userial_t *s, const uint8_t *p, uint32_t n)
{
	int sig = 0;
	for (uint32_t i = 0; i < n && sl_room(&s->ln); i++) {
		int g = sl_input(&s->ln, p[i]);
		if (g) sig = g;
	}
	if (s->ln.eh != s->ln.et) ser_kick = 1;
	return sig;
}

/* From evt_next, controller lock held: the IN transfer finished. */
static void ser_rx_event(usb_dev_t *d, uint32_t status)
{
	userial_t *s = d->ser;
	uint32_t cc = TRB_GET_CC(status);
	if (cc != CC_SUCCESS && cc != CC_SHORT) {
		d->ser_reset = 1;                  /* usbd clears the halt, outside this wait */
		return;
	}
	d->ser_resets = 0;
	uint32_t got = US_RXLEN - (status & 0xFFFFFF);
	if (got > US_RXLEN) got = 0;
	uint32_t msr = s->msr;
	uint32_t n = us_rx_payload(s->desc.kind, s->desc.mps_in, d->dma + US_RXOFF, got, &msr);
	uint64_t f = spin_lock_irq(&s->ln.lock);
	s->msr = msr;
	int taken = tty_line_taken(&s->ln.disc);
	int sig = s->opens && !taken ? ser_put(s, d->dma + US_RXOFF, n) : 0;   /* nobody listening: dropped */
	int more = sl_room(&s->ln) >= US_RXLEN;
	if (!more) s->rx_paused = 1;
	pid_t fg = s->ln.fg_pgrp;
	spin_unlock_irq(&s->ln.lock, f);
	if (sig && fg > 0) task_signal_pgrp(fg, sig);
	ser_xchar(s, sl_flow_char(&s->ln));
	if (taken) tty_line_receive(&s->ln.disc, d->dma + US_RXOFF, n);
	if (more) ser_queue_rx(d);
	if (n && !taken) poll_src_wake(&s->ln.rxq, POLLIN_SET);
}

/* From the usbd thread: an IN endpoint that failed, still plugged in. */
static void ser_recover(usb_dev_t *d)
{
	d->ser_reset = 0;
	if (++d->ser_resets > 8) return;
	ep_recover(d, 1, 1);
	ser_queue_rx(d);
}

/* ---- plug and pull (controller lock held) ---- */

/* A free name of the kind: one that nothing holds, or a new one. */
static const tty_line_ops_t ser_disc_ops;

static userial_t *ser_slot(int acm)
{
	int count = 0;
	for (int i = 0; i < US_PORTS; i++) {
		userial_t *s = g_ser[i];
		if (!s || s->acm != acm) continue;
		count++;
		if (!s->dev && !s->opens) return s;
	}
	for (int i = 0; i < US_PORTS; i++) {
		if (g_ser[i]) continue;
		userial_t *s = pages_zalloc(sizeof(*s));   /* 13 KB, its buffers inside */
		if (!s) return 0;
		const char *base = acm ? "ttyACM" : "ttyUSB";
		memcpy(s->name, base, 6);
		s->name[6] = (char)('0' + count);
		s->name[7] = 0;
		s->acm = (uint8_t)acm;
		sl_init(&s->ln, &ser_disc_ops, s);
		s->open_lock = (mutex_t)MUTEX_INIT;
		s->txq = kmalloc(US_TXQ);
		dev_t rdev = (dev_t)((acm ? 166u : 188u) << 8 | (uint32_t)count);
		devfs_register_device_gid_priv(s->name, S_IFCHR | 0660, DEVFS_GID_DIALOUT, rdev, &ser_fops, s);
		devfs_node_can_go(s->name);        /* pulled: a path that was looked up before finds nothing */
		__atomic_store_n(&g_ser[i], s, __ATOMIC_RELEASE);
		return s;
	}
	return 0;
}

static int serial_attach(usb_dev_t *d, const us_desc_t *u, uint8_t cfgval)
{
	xhci_t *x = d->x;
	userial_t *s = ser_slot(u->kind == US_ACM);
	if (!s) return -1;
	if (ctrl_xfer(d, 0x00, 9, cfgval, 0, 0, 0) != 0) return -1;   /* SET_CONFIGURATION */
	uint32_t *ic = ctx_ctrl(d), *sc = ctx_slot(d);
	memset(ic, 0, x->ctxsize);
	int dci_in = setup_bulk_ep(d, u->ep_in, u->mps_in, 0, &d->ep_in);
	int dci_out = setup_bulk_ep(d, u->ep_out, u->mps_out, 0, &d->ep_out);
	if (dci_in < 0 || dci_out < 0) return -1;
	int maxdci = dci_in > dci_out ? dci_in : dci_out;
	ic[1] = 1u | 1u << dci_in | 1u << dci_out;
	sc[0] = (sc[0] & ~(0x1Fu << 27)) | (uint32_t)maxdci << 27;
	if (cmd_exec(x, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0)
	    != CC_SUCCESS) {
		kprintf(KERN_ERR "xhci: configure serial failed\n");
		return -1;
	}
	d->dci_in = dci_in;
	d->dci_out = dci_out;
	d->addr_in = u->ep_in;
	d->addr_out = u->ep_out;
	d->mps_in = u->mps_in;
	d->mps_out = u->mps_out;
	d->iface = u->data_iface;
	d->ser = s;

	uint64_t f = spin_lock_irq(&s->ln.lock);
	sl_defaults(&s->ln, 9600);
	s->ln.gone = 0;
	s->txh = s->txt = 0;
	spin_unlock_irq(&s->ln.lock, f);
	tty_line_revive(&s->ln.disc);
	s->desc = *u;
	s->dtr = s->rts = 0;
	s->excl = 0;
	s->msr = 0;
	s->rx_started = s->rx_paused = 0;
	s->dev = d;
	devfs_set_hidden(s->name, 0);
	static const char *const kind[] = { "", "cdc-acm", "ch341", "cp210x", "ftdi" };
	kprintf(KERN_INFO "xhci: port %d %s is /dev/%s\n", d->port + 1, kind[u->kind], s->name);
	return 0;
}

static void ser_unplug(usb_dev_t *d)
{
	userial_t *s = d->ser;
	s->dev = NULL;
	d->ser = NULL;
	devfs_set_hidden(s->name, 1);
	kprintf(KERN_INFO "xhci: /dev/%s pulled%s\n", s->name, s->opens ? ", still open" : "");
	s->ln.gone = 1;                        /* readers get what is left, then the end */
	pid_t fg = s->ln.fg_pgrp;
	s->ln.fg_pgrp = 0;
	tty_hangup(s, fg);                     /* its session loses its terminal: SIGHUP */
	tty_line_hangup_soon(&s->ln.disc, 0);  /* its close may wait for those who wait for usb_lock */
	poll_src_gone(&s->ln.rxq);
}

/* ---- open and close ---- */

static int ser_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	userial_t *s = in->priv;
	if (mutex_lock_killable(&s->open_lock)) return -EINTR;
	if (mutex_lock_killable(&usb_lock)) {
		mutex_unlock(&s->open_lock);
		return -EINTR;
	}
	usb_dev_t *d = s->dev;
	int r = 0;
	if (!d) {
		r = -ENXIO;
	} else if (s->excl && s->opens && !capable_task(task_current(), CAP_SYS_ADMIN)) {
		r = -EBUSY;
	} else if (s->opens++ == 0) {
		us_req_t q[US_MAXREQ];
		uint64_t fl = spin_lock_irq(&s->ln.lock);
		sl_reset_input(&s->ln);
		spin_unlock_irq(&s->ln.lock, fl);
		ser_send(d, q, us_open_reqs(&s->desc, q));
		ser_line(s);
		s->dtr = s->rts = us_cflag_baud(s->ln.cflag, s->ln.ospeed) != 0;
		ser_modem(s);
		if (!s->rx_started) {
			s->rx_started = 1;
			ser_queue_rx(d);
		}
	}
	mutex_unlock(&usb_lock);
	mutex_unlock(&s->open_lock);
	if (r) return r;
	f->priv = s;
	f->hup_gen = s->ln.hups;
	sl_open_ctty(&s->ln, s, &ser_fops, flags);
	return 0;
}

static int ser_close(vfs_file_t *f)
{
	userial_t *s = f->priv;
	if (!s) return 0;
	mutex_lock(&s->open_lock);
	if (s->opens == 1) tty_line_release(&s->ln.disc);
	mutex_lock(&usb_lock);
	if (--s->opens == 0) {
		s->excl = 0;
		s->ln.stopped = s->ln.throttled = 0;
		if (s->dev) {
			us_req_t q[US_MAXREQ];
			if (s->ln.cflag & US_HUPCL) {
				s->dtr = s->rts = 0;
				ser_modem(s);
			}
			ser_send(s->dev, q, us_close_reqs(&s->desc, q));
		}
	}
	mutex_unlock(&usb_lock);
	mutex_unlock(&s->open_lock);
	f->priv = 0;
	return 0;
}

/* ---- read, write, poll ---- */

static ssize_t ser_read(vfs_file_t *f, void *buf, size_t len)
{
	userial_t *s = f->priv;
	ssize_t n = sl_read(&s->ln, f, s, &ser_fops, buf, len);
	if (s->ln.throttled) ser_xchar(s, sl_flow_char(&s->ln));
	if (s->rx_paused && sl_room(&s->ln) >= US_RXLEN) {   /* room again: the device may go on */
		mutex_lock(&usb_lock);
		if (s->dev && s->rx_paused) {
			s->rx_paused = 0;
			ser_queue_rx(s->dev);
		}
		mutex_unlock(&usb_lock);
	}
	return n;
}

/* One piece on the wire. Controller lock held. 0 or -EIO. */
static int ser_xmit(userial_t *s, const uint8_t *p, uint32_t n)
{
	usb_dev_t *d = s->dev;
	if (!d) return -EIO;
	memcpy(d->dma + US_TXOFF, p, n);
	uint32_t baud = s->ln.ospeed ? s->ln.ospeed : 9600, got = 0;
	uint32_t ms = 2000 + (uint32_t)((uint64_t)n * 10000 / baud);
	int rc = bulk_xfer_ms(d, 0, d->dma_phys + US_TXOFF, n, &got, ms);
	if (rc == XFER_OK && got == n) return 0;
	ep_recover(d, 0, rc == XFER_STALL);
	return -EIO;
}

static ssize_t ser_write(vfs_file_t *f, const void *buf, size_t len)
{
	userial_t *s = f->priv;
	const uint8_t *u = buf;
	uint8_t in[US_TXLEN / 2], out[US_TXLEN];
	size_t done = 0;
	ssize_t dr;
	if (sl_disc_write(&s->ln, f, buf, len, &dr)) return dr;
	int w = sl_write_check(&s->ln, f, s, &ser_fops);
	if (w) return w;
	while (done < len) {
		/* about half a second of line time, so the lock is never held for long */
		uint32_t chunk = (s->ln.ospeed ? s->ln.ospeed : 9600) / 20;
		if (chunk < 16) chunk = 16;
		if (chunk > sizeof in) chunk = sizeof in;
		uint32_t n = len - done < chunk ? (uint32_t)(len - done) : chunk;
		if (fop_copy_from(in, u + done, n)) return done ? (ssize_t)done : -EFAULT;
		uint32_t m = sl_output(&s->ln, in, n, out);
		if ((w = sl_wait_go(&s->ln, f)) != 0) return done ? (ssize_t)done : w;
		if (mutex_lock_killable(&usb_lock)) return done ? (ssize_t)done : -EINTR;
		int r = ser_xmit(s, out, m);
		mutex_unlock(&usb_lock);
		if (r < 0) return done ? (ssize_t)done : r;
		done += n;
		if (done < len && task_has_actionable_signal()) break;
	}
	return (ssize_t)done;
}

static int ser_poll(vfs_file_t *f)
{
	userial_t *s = f->priv;
	return sl_poll(&s->ln, f, s->dev != NULL);              /* a write waits its own turn */
}
static struct poll_src *ser_poll_src(vfs_file_t *f) { return &((userial_t *)f->priv)->ln.rxq; }

/* A line discipline's bytes, from anywhere: queued for the usbd thread */
static int ser_disc_write(void *tty, const uint8_t *b, int n)
{
	userial_t *s = tty;
	if (!s->dev || !s->txq) return -EIO;
	uint64_t f = spin_lock_irq(&s->ln.lock);
	int done = 0;
	while (done < n && s->txh - s->txt < US_TXQ) s->txq[s->txh++ % US_TXQ] = b[done++];
	spin_unlock_irq(&s->ln.lock, f);
	if (done) ser_kick = 1;
	return done;
}

static void ser_disc_changed(void *tty, int num) { sl_disc_changed(&((userial_t *)tty)->ln, num); }

static const tty_line_ops_t ser_disc_ops = { .write = ser_disc_write, .changed = ser_disc_changed };

#include "usb_serial_ioctl.c"

static vfs_fops_t ser_fops = {
	.open = ser_open, .close = ser_close, .read = ser_read, .write = ser_write,
	.poll = ser_poll, .poll_src = ser_poll_src, .ioctl = ser_ioctl,
};
