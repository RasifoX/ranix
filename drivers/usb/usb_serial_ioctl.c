/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * USB serial ports: the terminal ioctls. termios in and out (TCGETS, TCSETS*,
 * and TCGETS2/TCSETS2 for a speed with no Bxxx name, such as 250000), the modem
 * wires (TIOCM*), break, flush and exclusive use. The rest (window size, the
 * controlling terminal, bytes waiting) is kernel/tty/serial_line.c's.
 *
 * Part of the xHCI driver: included by drivers/usb/usb_serial.c, which is itself
 * compiled inside drivers/usb/xhci.c, and not built on its own.
 */

#define US_TCGETS   0x5401
#define US_TCSETS   0x5402
#define US_TCSETSW  0x5403
#define US_TCSETSF  0x5404
#define US_TCSBRK   0x5409
#define US_TCXONC   0x540A
#define US_TCFLSH   0x540B
#define US_TIOCEXCL 0x540C
#define US_TIOCNXCL 0x540D
#define US_TIOCOUTQ 0x5411
#define US_TIOCMGET 0x5415
#define US_TIOCMBIS 0x5416
#define US_TIOCMBIC 0x5417
#define US_TIOCMSET 0x5418
#define US_TCSBRKP  0x5425
#define US_TIOCSBRK 0x5427
#define US_TIOCCBRK 0x5428
#define US_TCGETS2  0x802C542Au
#define US_TCSETS2  0x402C542Bu
#define US_TCSETSW2 0x402C542Cu
#define US_TCSETSF2 0x402C542Du

/* A new termios: keep what the port does, tell the chip, move the wires on B0. */
static int ser_set(userial_t *s, const uint8_t *t, int two, int flush)
{
	if (mutex_lock_killable(&usb_lock)) return -EINTR;
	if (!s->dev) {
		mutex_unlock(&usb_lock);
		return -EIO;
	}
	uint32_t was = us_cflag_baud(s->ln.cflag, s->ln.ospeed);
	uint32_t cflag = us_cflag_fix(s->desc.kind, sl_cflag_of(t));
	sl_set(&s->ln, t, cflag, sl_speed_of(&s->ln, t, two), flush);
	if (flush && s->rx_paused) {
		s->rx_paused = 0;
		ser_queue_rx(s->dev);
	}
	int bad = ser_line(s);
	if (!s->ln.ospeed || !was) {
		s->dtr = s->rts = s->ln.ospeed != 0;
		bad += ser_modem(s);
	}
	mutex_unlock(&usb_lock);
	return bad ? -EIO : 0;
}

/* The input wires, asked of the chips that answer; ACM and FTDI keep what they sent. */
static uint32_t ser_mget(userial_t *s)
{
	usb_dev_t *d = s->dev;
	if (d && s->desc.kind == US_CP210X &&
	    ctrl_xfer(d, 0xC1, 0x08, 0, s->desc.ctrl_iface, 1, 1) == 0) {
		uint8_t b = d->dma[0];
		s->msr = (b & 0x10 ? US_TIOCM_CTS : 0) | (b & 0x20 ? US_TIOCM_DSR : 0) |
		         (b & 0x40 ? US_TIOCM_RNG : 0) | (b & 0x80 ? US_TIOCM_CAR : 0);
	} else if (d && s->desc.kind == US_CH341 && ctrl_xfer(d, 0xC0, 0x95, 0x0706, 0, 2, 1) == 0) {
		uint8_t b = (uint8_t)~d->dma[0];      /* active low */
		s->msr = (b & 0x01 ? US_TIOCM_CTS : 0) | (b & 0x02 ? US_TIOCM_DSR : 0) |
		         (b & 0x04 ? US_TIOCM_RNG : 0) | (b & 0x08 ? US_TIOCM_CAR : 0);
	}
	return s->msr | (s->dtr ? US_TIOCM_DTR : 0) | (s->rts ? US_TIOCM_RTS : 0);
}

static int ser_wires(userial_t *s, uint32_t cmd, uint64_t arg)
{
	uint32_t v = 0;
	if (cmd != US_TIOCMGET && copy_from_user(&v, (const void *)(uintptr_t)arg, 4)) return -EFAULT;
	if (mutex_lock_killable(&usb_lock)) return -EINTR;
	int r = 0;
	if (!s->dev) {
		r = -EIO;
	} else if (cmd == US_TIOCMGET) {
		v = ser_mget(s);
	} else {
		uint32_t m = (s->dtr ? US_TIOCM_DTR : 0) | (s->rts ? US_TIOCM_RTS : 0);
		if (cmd == US_TIOCMBIS) m |= v;
		else if (cmd == US_TIOCMBIC) m &= ~v;
		else m = v;
		s->dtr = !!(m & US_TIOCM_DTR);
		s->rts = !!(m & US_TIOCM_RTS);
		r = ser_modem(s) ? -EIO : 0;
	}
	mutex_unlock(&usb_lock);
	if (r == 0 && cmd == US_TIOCMGET && copy_to_user((void *)(uintptr_t)arg, &v, 4)) return -EFAULT;
	return r;
}

/* CH341: its break bit shares two registers with the transmitter; read, change, write. */
static int ch341_break(usb_dev_t *d, int on)
{
	if (ctrl_xfer(d, 0xC0, 0x95, 0x1805, 0, 2, 1) != 0) return -EIO;
	uint16_t v = us_ch341_break(d->dma[0], d->dma[1], on);
	return ctrl_xfer(d, 0x40, 0x9A, 0x1805, v, 0, 0) ? -EIO : 0;
}

static int ser_break(userial_t *s, int on)
{
	us_req_t r[US_MAXREQ];
	us_line_t l;
	if (mutex_lock_killable(&usb_lock)) return -EINTR;
	us_line_from_cflag(s->ln.cflag, s->ln.ospeed, &l);
	int n = s->dev ? us_break_reqs(&s->desc, &l, on, r) : 0;
	int rc = !s->dev ? -EIO : n == US_BREAK_RMW ? ch341_break(s->dev, on) :
	         n < 0 ? -EOPNOTSUPP : ser_send(s->dev, r, n) ? -EIO : 0;
	mutex_unlock(&usb_lock);
	return rc;
}

/* A break of ms milliseconds; the sleep is outside the controller lock. */
static int ser_break_for(userial_t *s, uint32_t ms)
{
	int r = ser_break(s, 1);
	if (r) return r;
	task_sleep_until(kernel_ticks + (uint64_t)ms * TIMER_HZ / 1000);
	return ser_break(s, 0);
}

static int ser_flush(userial_t *s, uint64_t which)
{
	if (which > 2) return -EINVAL;
	if (which == 1) return 0;                 /* output: writes are already on the wire */
	if (mutex_lock_killable(&usb_lock)) return -EINTR;
	uint64_t f = spin_lock_irq(&s->ln.lock);
	sl_reset_input(&s->ln);
	spin_unlock_irq(&s->ln.lock, f);
	if (s->dev && s->rx_paused) {
		s->rx_paused = 0;
		ser_queue_rx(s->dev);
	}
	mutex_unlock(&usb_lock);
	return 0;
}

static int ser_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	userial_t *s = f->priv;
	void *ua = (void *)(uintptr_t)arg;
	uint8_t t[44], c;
	int two = cmd == US_TCGETS2 || cmd == US_TCSETS2 || cmd == US_TCSETSW2 || cmd == US_TCSETSF2;
	int r;
	if (sl_file_dead(&s->ln, f)) return -EIO;
	if (sl_ioctl(&s->ln, s, &ser_fops, cmd, arg, &r)) return r;
	switch (cmd) {
	case US_TCGETS: case US_TCGETS2:
		sl_pack(&s->ln, t, two);
		return termios_to_user(ua, t, two);
	case US_TCSETS: case US_TCSETSW: case US_TCSETSF:
	case US_TCSETS2: case US_TCSETSW2: case US_TCSETSF2:
		if (termios_from_user(t, ua, two)) return -EFAULT;
		return ser_set(s, t, two, cmd == US_TCSETSF || cmd == US_TCSETSF2);
	case US_TIOCMGET: case US_TIOCMBIS: case US_TIOCMBIC: case US_TIOCMSET:
		return ser_wires(s, cmd, arg);
	case US_TCSBRK:
		return arg ? 0 : ser_break_for(s, 250);  /* nonzero: drain, and writes never wait */
	case US_TCSBRKP:
		return ser_break_for(s, arg ? (uint32_t)(arg > 100 ? 100 : arg) * 100 : 250);
	case US_TIOCSBRK: case US_TIOCCBRK:
		return ser_break(s, cmd == US_TIOCSBRK);
	case US_TCFLSH:
		return ser_flush(s, arg);
	case US_TCXONC:
		r = sl_flow_ioctl(&s->ln, arg, &c);
		if (r == 0) ser_xchar(s, c);
		wake_up(&s->ln.rxq);                      /* a writer sl_wait_go holds */
		return r;
	case US_TIOCEXCL: case US_TIOCNXCL:
		s->excl = cmd == US_TIOCEXCL;
		return 0;
	case US_TIOCOUTQ: {                       /* writes are on the wire when they return */
		int n = 0;
		return copy_to_user(ua, &n, 4) ? -EFAULT : 0;
	}
	}
	return -ENOTTY;
}
