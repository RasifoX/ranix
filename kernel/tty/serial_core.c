/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Serial ports as terminals: see serial_core.h. The line discipline and termios
 * are serial_line.c's, the registers a driver's; this is what lies between.
 *
 * Locks: cfg (sleeps) covers everything a program sets; ln.lock the input side
 * and tx_lock the output queue, both also taken in the interrupt. */
#include <kernel/tty/serial_core.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/kout.h>
#include <kernel/termios_abi.h>
#include <kernel/capabilities.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/tick.h>
#include <kernel/poll.h>

#define CRTSCTS 0x80000000u

static uart_port_t *ports, *kport;      /* added in order, never removed; the kernel's */
static vfs_fops_t serial_fops;
static const tty_line_ops_t disc_ops;

/* ---- the names console= gives ---- */

/* The next console=NAME[,OPTIONS] of the command line at *s; 0 when there is no more */
static int next_console(const char **s, char *name, int size, uint32_t *baud)
{
	const char *p = *s;
	while (*p) {
		while (*p == ' ') p++;
		const char *w = p;
		while (*p && *p != ' ') p++;
		if (p - w <= 8 || memcmp(w, "console=", 8) != 0) continue;
		int n = 0;
		for (w += 8; w < p && *w != ',' && n < size - 1; w++) name[n++] = *w;
		name[n] = '\0';
		*baud = 0;
		if (w < p && *w == ',')
			for (w++; w < p && *w >= '0' && *w <= '9' && *baud < 10000000; w++) *baud = *baud * 10 + (uint32_t)(*w - '0');
		*s = p;
		return 1;
	}
	return 0;
}

static uart_port_t *port_named(const char *name)
{
	for (uart_port_t *p = ports; p; p = p->next)
		if (strcmp(p->name, name) == 0) return p;
	return NULL;
}

/* a virtual terminal's name: tty, tty0, tty1.. */
static int is_vt_name(const char *s)
{
	if (memcmp(s, "tty", 3) != 0) return 0;
	for (s += 3; *s; s++)
		if (*s < '0' || *s > '9') return 0;
	return 1;
}

/* The kernel's consoles in the order console= first names them, the screen when
 * it names none; the last is the preferred one, /dev/console. How many. */
#define CONSOLES_MAX 8
static int console_names(char names[CONSOLES_MAX][16])
{
	const char *s = cmdline_str();
	uint32_t baud;
	int n = 0;
	while (s && n < CONSOLES_MAX && next_console(&s, names[n], sizeof names[n], &baud)) {
		int i = 0;
		if ((!port_named(names[n]) && !is_vt_name(names[n])) || strcmp(names[n], "tty") == 0) continue;
		while (i < n && strcmp(names[i], names[n]) != 0) i++;
		if (i == n) n++;
	}
	if (!n) memcpy(names[n++], "tty0", 5);
	return n;
}

int serial_consoles(char *buf, int size)
{
	char names[CONSOLES_MAX][16];
	int count = console_names(names);
	kout_t o;
	kout_init(&o, buf, (size_t)size);
	for (int i = 0; i < count; i++) kout_f(&o, "%s%c", names[i], i + 1 < count ? ' ' : '\n');
	return (int)o.len;
}

/* As Linux writes them: what the console can do (never read by the kernel itself,
 * so "-W", and U: it can be written to in a panic), its state (E enabled, C the
 * preferred one, p gets the log) and the terminal behind it. Plymouth reads the C. */
int serial_proc_consoles(char *buf, int size)
{
	char names[CONSOLES_MAX][16];
	int count = console_names(names);
	kout_t o;
	kout_init(&o, buf, (size_t)size);
	for (int i = count - 1; i >= 0; i--) {
		const uart_port_t *p = port_named(names[i]);
		unsigned minor = p ? (unsigned)p->minor : 0;
		if (!p) {
			for (const char *d = names[i] + 3; *d; d++) minor = minor * 10 + (unsigned)(*d - '0');
			if (!minor) minor = (unsigned)fb_tty_active();
		}
		kout_f(&o, "%-20s -W%c (E%c p   ) %4u:%u\n", names[i], p ? '-' : 'U', i == count - 1 ? 'C' : ' ', p ? (unsigned)p->major : 4u, minor);
	}
	return (int)o.len;
}

/* ---- registration ---- */

void serial_port_add(uart_port_t *p)
{
	int n = 0;
	while (p->prefix[n]) { p->name[n] = p->prefix[n]; n++; }
	if (p->index >= 10) p->name[n++] = (char)('0' + p->index / 10);
	p->name[n++] = (char)('0' + p->index % 10);
	p->name[n] = '\0';
	sl_init(&p->ln, &disc_ops, p);
	wait_queue_init(&p->dcd_wq);
	p->cfg = (mutex_t)MUTEX_INIT;

	/* the speed: what the firmware or the kernel already runs it at (the first
	 * messages went out so), or what console= asks */
	uint32_t want = 0, baud;
	const char *s = cmdline_str();
	char name[16];
	while (s && next_console(&s, name, sizeof name, &baud))
		if (strcmp(name, p->name) == 0) { p->named = 1; want = baud; }
	uint32_t run = want ? want : p->boot_baud ? p->boot_baud : 9600;
	sl_defaults(&p->ln, run);
	if (run != p->boot_baud) p->ops->set_line(p, &p->ln.cflag, &run);
	p->ln.ispeed = p->ln.ospeed = run;
	if (p->console) p->mctrl = TIOCM_DTR | TIOCM_RTS;

	uart_port_t **at = &ports;
	while (*at) at = &(*at)->next;
	__atomic_store_n(at, p, __ATOMIC_RELEASE);
	if (p->console) __atomic_store_n(&kport, p, __ATOMIC_RELEASE);
	devfs_register_device_gid_priv(p->name, S_IFCHR | 0660, DEVFS_GID_DIALOUT,
	                               (dev_t)((p->major << 8) | p->minor), &serial_fops, p);
}

const uart_port_t *serial_port_nth(int i)
{
	uart_port_t *p = __atomic_load_n(&ports, __ATOMIC_ACQUIRE);
	while (p && i-- > 0) p = __atomic_load_n(&p->next, __ATOMIC_ACQUIRE);
	return p;
}

/* ---- output ---- */

/* As many of b's n bytes as the queue takes, all or none of them */
static int tx_put(uart_port_t *p, const uint8_t *b, uint32_t n)
{
	uint64_t f = spin_lock_irq(&p->tx_lock);
	int ok = UART_TXQ - (p->tx_head - p->tx_tail) >= n;
	if (ok) {
		for (uint32_t i = 0; i < n; i++) p->tx[p->tx_head++ % UART_TXQ] = b[i];
		p->txn += n;
		p->ops->tx_start(p);
	}
	spin_unlock_irq(&p->tx_lock, f);
	return ok;
}

/* Until n bytes fit. 0, or -EAGAIN, -EINTR, -EIO */
static int tx_wait(uart_port_t *p, vfs_file_t *f, uint32_t n)
{
	int r = 0;
	uint64_t fl = spin_lock_irq(&p->tx_lock);
	while (UART_TXQ - (p->tx_head - p->tx_tail) < n) {
		if (sl_file_dead(&p->ln, f)) r = -EIO;
		else if (f->flags & O_NONBLOCK) r = -EAGAIN;
		else if (task_has_actionable_signal()) r = -EINTR;
		if (r) break;
		p->ops->tx_start(p);
		sleep_on_locked(&p->tx_wq, &p->tx_lock, fl);
		fl = spin_lock_irq(&p->tx_lock);
	}
	spin_unlock_irq(&p->tx_lock, fl);
	return r;
}

/* tcdrain: until everything written has left. 0 or -EINTR */
static int tx_drain(uart_port_t *p, uint64_t max_ns)
{
	uint64_t end = max_ns ? mono_ns() + max_ns : 0;
	for (;;) {
		uint64_t fl = spin_lock_irq(&p->tx_lock);
		int idle = p->tx_head == p->tx_tail && p->ops->tx_idle(p);
		if (!idle) p->ops->tx_start(p);
		spin_unlock_irq(&p->tx_lock, fl);
		if (idle || (end && mono_ns() >= end)) return 0;
		if (task_has_actionable_signal()) return -EINTR;
		task_sleep_until(kernel_ticks + 1);
	}
}

/* Output goes on, c (if any) before it: something that may have held it changed */
static void tx_kick(uart_port_t *p, uint8_t c)
{
	uint64_t fl = spin_lock_irq(&p->tx_lock);
	if (c) p->xchar = c;
	if (uart_tx_any(p)) p->ops->tx_start(p);
	spin_unlock_irq(&p->tx_lock, fl);
}

void serial_tx_room(uart_port_t *p)
{
	wake_up(&p->tx_wq);
	poll_src_wake(&p->ln.rxq, POLLOUT_SET);
	tty_line_wakeup(&p->ln.disc);
}

static void tx_drop(uart_port_t *p)
{
	uint64_t fl = spin_lock_irq(&p->tx_lock);
	p->tx_tail = p->tx_head;
	spin_unlock_irq(&p->tx_lock, fl);
	serial_tx_room(p);
}

/* A line discipline's bytes, from anywhere: as many as the queue takes. A port
 * sent by polling empties it at once, so that one takes them all. */
static int disc_write(void *tty, const uint8_t *b, int n)
{
	uart_port_t *p = tty;
	int done = 0;
	uint64_t f = spin_lock_irq(&p->tx_lock);
	while (done < n && p->tx_head - p->tx_tail < UART_TXQ) {
		while (done < n && p->tx_head - p->tx_tail < UART_TXQ) p->tx[p->tx_head++ % UART_TXQ] = b[done++];
		p->ops->tx_start(p);
	}
	p->txn += (uint32_t)done;
	spin_unlock_irq(&p->tx_lock, f);
	return done;
}

static void disc_changed(void *tty, int num)
{
	uart_port_t *p = tty;
	sl_disc_changed(&p->ln, num);
	tx_kick(p, 0);
}

static const tty_line_ops_t disc_ops = { .write = disc_write, .changed = disc_changed };

static ssize_t serial_write(vfs_file_t *f, const void *buf, size_t len)
{
	uart_port_t *p = f->priv;
	uint8_t in[256], out[512];
	size_t done = 0;
	ssize_t dr;
	if (sl_disc_write(&p->ln, f, buf, len, &dr)) return dr;
	int r = sl_write_check(&p->ln, f, p, &serial_fops);
	while (r == 0 && done < len) {
		uint32_t n = len - done > sizeof in ? sizeof in : (uint32_t)(len - done);
		if (fop_copy_from(in, (const uint8_t *)buf + done, n)) { r = -EFAULT; break; }
		uint32_t m = sl_output(&p->ln, in, n, out);
		while (r == 0 && !tx_put(p, out, m)) r = tx_wait(p, f, m);
		if (r == 0) done += n;
		/* a line that takes every byte at once never sleeps in tx_wait */
		if (done < len) {
			if (task_has_actionable_signal()) break;
			cond_resched();
		}
	}
	return done ? (ssize_t)done : r;
}

/* ---- input ---- */

int serial_rx_begin(uart_port_t *p, uint64_t *flags)
{
	return p->console ? tty_rx_begin(flags) : spin_trylock_irq(&p->rx_lock, flags);
}

static int line_open(const uart_port_t *p) { return __atomic_load_n(&p->opens, __ATOMIC_ACQUIRE) > 0; }

static void disc_input_done(uart_port_t *p)
{
	if (p->dn) tty_line_receive(&p->ln.disc, p->dbuf, p->dn);
	p->dn = 0;
}

/* A byte for a line discipline other than N_TTY: they go there in pieces, not one
 * by one. That a byte is damaged is told only if termios asks to look. */
static void disc_input(uart_port_t *p, uint8_t c, int how)
{
	uint32_t i = p->ln.iflag;
	if (!(p->ln.cflag & SL_CREAD) || (how == UART_BREAK && (i & SL_IGNBRK))) return;
	if (how == UART_BREAK ? i & (SL_BRKINT | SL_PARMRK) : how && (i & SL_INPCK)) {
		disc_input_done(p);
		tty_line_damaged(&p->ln.disc);
		return;
	}
	p->dbuf[p->dn++] = c;
	if (p->dn == sizeof p->dbuf) disc_input_done(p);
}

/* a byte for the program that has the port */
static void line_input(uart_port_t *p, uint8_t c, int how)
{
	if (tty_line_taken(&p->ln.disc)) {
		disc_input(p, c, how);
		return;
	}
	uint64_t f = spin_lock_irq(&p->ln.lock);
	if (!(p->ln.cflag & SL_CREAD)) {
		spin_unlock_irq(&p->ln.lock, f);
		return;
	}
	if (!sl_room(&p->ln)) p->drops++;
	int sig = how ? sl_input_bad(&p->ln, c, how) : sl_input(&p->ln, c);
	pid_t fg = p->ln.fg_pgrp;
	int flush = sig && !(p->ln.lflag & SL_NOFLSH);
	spin_unlock_irq(&p->ln.lock, f);
	p->rx_took = 1;
	if (flush) tx_drop(p);              /* the rest of what it was printing */
	if (sig && fg > 0) task_signal_pgrp(fg, sig);
}

void serial_rx(uart_port_t *p, uint8_t c, int how)
{
	p->rxn++;
	if (how == UART_BREAK) p->brk++;
	else if (how == UART_FRAME) p->frame++;
	else if (how == UART_PARITY) p->parity++;
	if (line_open(p)) line_input(p, c, how);
	else if (p->console && how != UART_BREAK) tty_input_char((char)c);
}

/* the readers, and what they are shown of it */
static void line_input_done(uart_port_t *p)
{
	uint8_t e[SL_ECHOBUF];
	disc_input_done(p);
	if (!p->rx_took) return;
	p->rx_took = 0;
	uint32_t n = sl_echo_take(&p->ln, e);
	if (n) tx_put(p, e, n);             /* no room: the echo is lost, never the input */
	tx_kick(p, sl_flow_char(&p->ln));   /* a ^Q lets it go on */
	poll_src_wake(&p->ln.rxq, POLLIN_SET);
}

void serial_rx_end(uart_port_t *p, uint64_t flags)
{
	line_input_done(p);
	if (p->console) tty_rx_end(flags);
	else spin_unlock_irq(&p->rx_lock, flags);
}

int serial_console_input(char c)
{
	uart_port_t *p = __atomic_load_n(&kport, __ATOMIC_ACQUIRE);
	if (!p || !line_open(p)) return 0;
	p->rxn++;
	line_input(p, (uint8_t)c, 0);
	return 1;
}

void serial_console_input_done(void)
{
	uart_port_t *p = __atomic_load_n(&kport, __ATOMIC_ACQUIRE);
	if (p) line_input_done(p);
}

int serial_console_mirror(int cons)
{
	uart_port_t *p = __atomic_load_n(&kport, __ATOMIC_ACQUIRE);
	return !p || !line_open(p) || (cons && p->named);
}

/* ---- the modem lines ---- */

static void set_mctrl(uart_port_t *p, uint32_t m)
{
	p->mctrl = m;
	p->ops->set_mctrl(p, m);
}

/* From an interrupt too, when the carrier went */
static void hangup(uart_port_t *p, int signals)
{
	sl_hangup(&p->ln, p, signals);
	tty_line_hangup_soon(&p->ln.disc, 1);
	tx_drop(p);
}

/* The other end went: a session on the port is over, unless CLOCAL says the line
 * has no modem to watch */
void serial_dcd(uart_port_t *p, int on)
{
	p->dcd++;
	wake_up(&p->dcd_wq);
	if (!on && line_open(p) && !(p->ln.cflag & SL_CLOCAL)) hangup(p, 1);
}

int serial_vhangup(void *tty)
{
	for (uart_port_t *p = ports; p; p = p->next)
		if (p == tty) { hangup(p, 1); return 1; }
	return 0;
}

/* open(2) of a line with a modem waits for the carrier. cfg held, let go meanwhile */
static int wait_carrier(uart_port_t *p, int flags)
{
	if ((p->ln.cflag & SL_CLOCAL) || (flags & O_NONBLOCK)) return 0;
	while (!(p->ops->get_mctrl(p) & TIOCM_CAR)) {
		if (task_has_actionable_signal()) return -EINTR;
		mutex_unlock(&p->cfg);
		task_sleep_until(kernel_ticks + TIMER_HZ / 10);
		mutex_lock(&p->cfg);
	}
	return 0;
}

/* ---- open and close ---- */

static void last_close(uart_port_t *p)
{
	p->excl = 0;
	p->ln.stopped = p->ln.throttled = 0;
	p->ops->stop(p);
	if (!p->console && (p->ln.cflag & SL_HUPCL)) set_mctrl(p, p->mctrl & ~(uint32_t)(TIOCM_DTR | TIOCM_RTS));
}

static int serial_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	uart_port_t *p = in->priv;
	if (mutex_lock_killable(&p->cfg)) return -EINTR;
	int r = 0;
	if (p->excl && p->opens && !capable_task(task_current(), CAP_SYS_ADMIN)) {
		mutex_unlock(&p->cfg);
		return -EBUSY;
	}
	if (p->opens == 0) {
		uint64_t fl = spin_lock_irq(&p->ln.lock);
		sl_reset_input(&p->ln);
		spin_unlock_irq(&p->ln.lock, fl);
		r = p->ops->start(p);
		if (r == 0) set_mctrl(p, p->mctrl | (p->ln.ospeed ? TIOCM_DTR | TIOCM_RTS : 0));
	}
	if (r == 0) {
		__atomic_add_fetch(&p->opens, 1, __ATOMIC_RELEASE);
		r = wait_carrier(p, flags);
		if (r && __atomic_sub_fetch(&p->opens, 1, __ATOMIC_RELEASE) == 0) last_close(p);
	}
	mutex_unlock(&p->cfg);
	if (r) return r;
	f->priv = p;
	f->hup_gen = p->ln.hups;
	sl_open_ctty(&p->ln, p, &serial_fops, flags);
	return 0;
}

static int serial_close(vfs_file_t *f)
{
	uart_port_t *p = f->priv;
	if (!p) return 0;
	mutex_lock(&p->cfg);
	if (p->opens == 1) tty_line_release(&p->ln.disc);
	if (p->opens == 1 && p->ln.stopped) tx_drop(p);          /* nobody is left to let it go */
	if (p->opens == 1) tx_drain(p, 30ULL * 1000000000ULL);   /* what was written still goes out */
	if (__atomic_sub_fetch(&p->opens, 1, __ATOMIC_RELEASE) == 0) last_close(p);
	mutex_unlock(&p->cfg);
	f->priv = NULL;
	return 0;
}

static ssize_t serial_read(vfs_file_t *f, void *buf, size_t len)
{
	uart_port_t *p = f->priv;
	ssize_t n = sl_read(&p->ln, f, p, &serial_fops, buf, len);
	uint8_t c = p->ln.throttled ? sl_flow_char(&p->ln) : 0;
	if (c) tx_kick(p, c);
	return n;
}

static int serial_poll(vfs_file_t *f)
{
	uart_port_t *p = f->priv;
	return sl_poll(&p->ln, f, UART_TXQ - (p->tx_head - p->tx_tail) >= 512);   /* a chunk of any write */
}
static struct poll_src *serial_poll_src(vfs_file_t *f) { return &((uart_port_t *)f->priv)->ln.rxq; }

/* ---- ioctl ---- */

#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TCSBRK     0x5409
#define TCXONC     0x540A
#define TCFLSH     0x540B
#define TIOCEXCL   0x540C
#define TIOCNXCL   0x540D
#define TIOCOUTQ   0x5411
#define TIOCSTI    0x5412
#define TIOCMGET   0x5415
#define TIOCMBIS   0x5416
#define TIOCMBIC   0x5417
#define TIOCMSET   0x5418
#define TIOCGSOFTCAR 0x5419
#define TIOCSSOFTCAR 0x541A
#define TIOCGSERIAL 0x541E
#define TIOCSSERIAL 0x541F
#define TCSBRKP    0x5425
#define TIOCSBRK   0x5427
#define TIOCCBRK   0x5428
#define TIOCGEXCL  0x80045440
#define TIOCGICOUNT 0x545D

static int put_int(uint64_t arg, int v)
{
	return copy_to_user((void *)(uintptr_t)arg, &v, sizeof v) ? -EFAULT : 0;
}

/* termios t takes effect. wait: after what is written so far has gone (TCSETSW) */
static int set_termios(uart_port_t *p, const uint8_t *t, int two, int wait, int flush)
{
	if (wait && tx_drain(p, 0)) return -EINTR;
	if (mutex_lock_killable(&p->cfg)) return -EINTR;
	/* hardware flow control is not done: the bit reads back clear */
	uint32_t cflag = sl_cflag_of(t) & ~CRTSCTS, was = p->ln.ospeed;
	uint32_t speed = sl_speed_of(&p->ln, t, two);
	if (speed == 0) {                  /* B0: hang up the line, keep its speed */
		set_mctrl(p, p->mctrl & ~(uint32_t)(TIOCM_DTR | TIOCM_RTS));
	} else {
		uint32_t got = speed;
		p->ops->set_line(p, &cflag, &got);
		if (got != speed) {
			speed = got;
			cflag = (cflag & ~(uint32_t)TERMIOS_CBAUD) | sl_baud_code(got);
		}
		if (was == 0) set_mctrl(p, p->mctrl | TIOCM_DTR | TIOCM_RTS);
	}
	sl_set(&p->ln, t, cflag, speed, flush);
	tx_kick(p, 0);                     /* IXON off lets it go on */
	mutex_unlock(&p->cfg);
	wake_up(&p->dcd_wq);
	return 0;
}

static int termios_ioctl(uart_port_t *p, uint32_t cmd, uint64_t arg, int *ret)
{
	void *ua = (void *)(uintptr_t)arg;
	uint8_t t[TERMIOS2_K_SIZE];
	int two = cmd == TCGETS2 || cmd == TCSETS2 || cmd == TCSETSW2 || cmd == TCSETSF2;
	int flush = cmd == TCSETSF || cmd == TCSETSF2 || cmd == TCSETAF, bad;
	sl_pack(&p->ln, t, 1);
	switch (cmd) {
	case TCGETS: case TCGETS2:
		*ret = termios_to_user(ua, t, two);
		return 1;
	case TCGETA:
		*ret = termio_to_user(ua, t);
		return 1;
	case TCSETA: case TCSETAW: case TCSETAF:
		bad = termio_from_user(t, ua);
		break;
	case TCSETS: case TCSETSW: case TCSETSF: case TCSETS2: case TCSETSW2: case TCSETSF2:
		bad = termios_from_user(t, ua, two);
		break;
	default:
		return 0;
	}
	*ret = bad ? -EFAULT : set_termios(p, t, two, flush || cmd == TCSETSW || cmd == TCSETSW2 || cmd == TCSETAW, flush);
	return 1;
}

static int mctrl_ioctl(uart_port_t *p, uint32_t cmd, uint64_t arg)
{
	const uint32_t outs = TIOCM_DTR | TIOCM_RTS | TIOCM_OUT1 | TIOCM_OUT2 | TIOCM_LOOP;
	uint32_t v;
	if (cmd == TIOCMGET) return put_int(arg, (int)(p->mctrl | p->ops->get_mctrl(p)));
	if (copy_from_user(&v, (const void *)(uintptr_t)arg, sizeof v)) return -EFAULT;
	if (mutex_lock_killable(&p->cfg)) return -EINTR;
	v &= outs;
	set_mctrl(p, cmd == TIOCMBIS ? p->mctrl | v : cmd == TIOCMBIC ? p->mctrl & ~v : (p->mctrl & ~outs) | v);
	mutex_unlock(&p->cfg);
	return 0;
}

static int send_break(uart_port_t *p, uint32_t ms)
{
	int r = tx_drain(p, 0);
	if (r) return r;
	p->ops->set_break(p, 1);
	task_sleep_until(kernel_ticks + (uint64_t)ms * TIMER_HZ / 1000 + 1);
	p->ops->set_break(p, 0);
	return 0;
}

/* struct serial_struct, as setserial and pyserial read it */
typedef struct {
	int32_t  type, line;
	uint32_t port;
	int32_t  irq, flags, xmit_fifo_size, custom_divisor, baud_base;
	uint16_t close_delay;
	char     io_type, reserved_char;
	int32_t  hub6;
	uint16_t closing_wait, closing_wait2;
	void    *iomem_base;
	uint16_t iomem_reg_shift;
	uint32_t port_high;
	unsigned long iomap_base;
} serial_struct_t;

static void serial_info(uart_port_t *p, serial_struct_t *s)
{
	memset(s, 0, sizeof *s);
	int io = p->base < 0x10000;
	s->type = p->type;
	s->line = p->index;
	s->port = io ? (uint32_t)p->base : 0;
	s->irq = p->irq;
	s->xmit_fifo_size = (int32_t)p->fifo;
	s->baud_base = (int32_t)p->clock;
	s->close_delay = 50;               /* hundredths of a second, Linux's defaults */
	s->closing_wait = 3000;
	s->io_type = io ? 0 : 2;           /* SERIAL_IO_PORT, SERIAL_IO_MEM */
}

/* What the hardware is cannot be told to it: the same values are taken, others refused */
static int serial_info_set(uart_port_t *p, uint64_t arg)
{
	serial_struct_t s, now;
	if (copy_from_user(&s, (const void *)(uintptr_t)arg, sizeof s)) return -EFAULT;
	serial_info(p, &now);
	if (s.type != now.type || s.port != now.port || s.irq != now.irq || s.baud_base != now.baud_base ||
	    s.custom_divisor || s.hub6)
		return capable_task(task_current(), CAP_SYS_ADMIN) ? -EINVAL : -EPERM;
	return 0;
}

static int icount(uart_port_t *p, uint64_t arg)
{
	int32_t v[20] = { 0, 0, 0, (int32_t)p->dcd, (int32_t)p->rxn, (int32_t)p->txn, (int32_t)p->frame, 0,
	                  (int32_t)p->parity, (int32_t)p->brk, (int32_t)p->drops };
	return copy_to_user((void *)(uintptr_t)arg, v, sizeof v) ? -EFAULT : 0;
}

static int flush_queues(uart_port_t *p, uint64_t which)
{
	if (which > 2) return -EINVAL;
	if (which != 1) {
		uint64_t fl = spin_lock_irq(&p->ln.lock);
		sl_reset_input(&p->ln);
		spin_unlock_irq(&p->ln.lock, fl);
	}
	if (which != 0) tx_drop(p);
	return 0;
}

static int type_in(uart_port_t *p, uint64_t arg)
{
	process_t *cur = task_current();
	char c;
	if ((!cur || cur->ctty != p) && !capable_task(cur, CAP_SYS_ADMIN)) return -EPERM;
	if (copy_from_user(&c, (const void *)(uintptr_t)arg, 1)) return -EFAULT;
	uint64_t fl;
	while (!serial_rx_begin(p, &fl)) cpu_relax();
	line_input(p, (uint8_t)c, 0);
	serial_rx_end(p, fl);
	return 0;
}

static int serial_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	uart_port_t *p = f->priv;
	uint8_t c;
	int r;
	if (sl_file_dead(&p->ln, f)) return cmd == 0x5410 /* TIOCSPGRP */ ? -ENOTTY : -EIO;
	if (sl_ioctl(&p->ln, p, &serial_fops, cmd, arg, &r) || termios_ioctl(p, cmd, arg, &r)) return r;
	switch (cmd) {
	case TIOCMGET: case TIOCMBIS: case TIOCMBIC: case TIOCMSET:
		return mctrl_ioctl(p, cmd, arg);
	case TCSBRK:
		return arg ? tx_drain(p, 0) : send_break(p, 250);   /* nonzero: tcdrain */
	case TCSBRKP:
		return send_break(p, arg ? (uint32_t)(arg > 100 ? 100 : arg) * 100 : 250);
	case TIOCSBRK: case TIOCCBRK:
		p->ops->set_break(p, cmd == TIOCSBRK);
		return 0;
	case TCFLSH:
		return flush_queues(p, arg);
	case TCXONC:
		r = sl_flow_ioctl(&p->ln, arg, &c);
		if (r == 0) tx_kick(p, c);
		return r;
	case TIOCEXCL: case TIOCNXCL:
		p->excl = cmd == TIOCEXCL;
		return 0;
	case TIOCGEXCL:
		return put_int(arg, p->excl);
	case TIOCOUTQ: {
		uint64_t fl = spin_lock_irq(&p->tx_lock);
		int n = (int)(p->tx_head - p->tx_tail) + !p->ops->tx_idle(p);
		spin_unlock_irq(&p->tx_lock, fl);
		return put_int(arg, n);
	}
	case TIOCSTI:
		return type_in(p, arg);
	case TIOCGSOFTCAR:
		return put_int(arg, (p->ln.cflag & SL_CLOCAL) != 0);
	case TIOCSSOFTCAR: {
		int v;
		if (copy_from_user(&v, (const void *)(uintptr_t)arg, sizeof v)) return -EFAULT;
		uint64_t fl = spin_lock_irq(&p->ln.lock);
		p->ln.cflag = (p->ln.cflag & ~SL_CLOCAL) | (v ? SL_CLOCAL : 0);
		spin_unlock_irq(&p->ln.lock, fl);
		return 0;
	}
	case TIOCGSERIAL: {
		serial_struct_t s;
		serial_info(p, &s);
		return copy_to_user((void *)(uintptr_t)arg, &s, sizeof s) ? -EFAULT : 0;
	}
	case TIOCSSERIAL:
		return serial_info_set(p, arg);
	case TIOCGICOUNT:
		return icount(p, arg);
	}
	return -ENOTTY;
}

static void serial_ctty_info(void *tty, uint32_t *dev, pid_t *fg)
{
	uart_port_t *p = tty;
	*dev = (uint32_t)p->major << 8 | (uint32_t)p->minor;
	*fg = p->ln.fg_pgrp;
}

static vfs_fops_t serial_fops = {
	.open  = serial_open,
	.close = serial_close,
	.read  = serial_read,
	.write = serial_write,
	.poll  = serial_poll,
	.poll_src = serial_poll_src,
	.ioctl = serial_ioctl,
	.ctty_info = serial_ctty_info,
};

/* ---- /proc/tty/drivers ---- */

static int put(char *b, int n, int size, const char *s, int width)
{
	int l = 0;
	for (; s[l]; l++) if (n + l < size) b[n + l] = s[l];
	n += l;
	for (; l < width; l++, n++) if (n < size) b[n] = ' ';
	return n < size ? n : size;
}

static int put_num(char *b, int n, int size, unsigned v)
{
	char t[12];
	int i = (int)sizeof t - 1;
	t[i] = '\0';
	do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
	return put(b, n, size, t + i, 0);
}

/* One line a driver: its name, node, major, minors, type. The terminals every
 * machine has, and each kind of serial port by its lowest and highest. */
int serial_drivers(char *b, int size)
{
	static const char fixed[] =
		"/dev/tty             /dev/tty        5       0 system:/dev/tty\n"
		"/dev/console         /dev/console    5       1 system:console\n"
		"/dev/ptmx            /dev/ptmx       5       2 system\n"
		"/dev/vc/0            /dev/vc/0       4       0 system:vtmaster\n";
	int n = put(b, 0, size, fixed, 0);
	for (const uart_port_t *p = ports; p; p = p->next) {
		const uart_port_t *q;
		unsigned lo = p->minor, hi = p->minor;
		for (q = ports; q != p && strcmp(q->prefix, p->prefix) != 0; q = q->next) ;
		if (q != p) continue;                  /* its kind is listed */
		for (q = p; q; q = q->next) {
			if (strcmp(q->prefix, p->prefix) != 0) continue;
			if (q->minor < lo) lo = q->minor;
			if (q->minor > hi) hi = q->minor;
		}
		n = put(b, n, size, p->driver, 20);
		n = put(b, n, size, " /dev/", 0);
		n = put(b, n, size, p->prefix, 8);
		n = put(b, n, size, p->major < 10 ? "   " : p->major < 100 ? "  " : " ", 0);
		n = put_num(b, n, size, p->major);
		n = put(b, n, size, " ", 0);
		n = put_num(b, n, size, lo);
		if (hi != lo) { n = put(b, n, size, "-", 0); n = put_num(b, n, size, hi); }
		n = put(b, n, size, " serial\n", 0);
	}
	static const char rest[] =
		"pty_slave            /dev/pts      136 0-1048575 pty:slave\n"
		"pty_master           /dev/ptm      128 0-1048575 pty:master\n"
		"unknown              /dev/tty        4 1-63 console\n";
	return put(b, n, size, rest, 0);
}
