/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The terminal half of every serial port: see serial_line.h. Echo, canonical
 * editing and signal characters work as on Linux, and the port can be a
 * session's controlling terminal, so a getty or a shell can run on it.
 *
 * sl_input runs where a byte arrives (an interrupt, a finished transfer), where
 * nothing may be sent: echoed bytes wait in a small queue the driver writes out,
 * and a signal is returned to the caller to send once the lock is let go.
 */
#include <kernel/tty/serial_line.h>
#include <kernel/tty/tty_core.h>
#include <kernel/termios_abi.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <kernel/poll.h>

void sl_reset_input(serial_line_t *l)
{
	l->rh = l->rt = 0;
	l->llen = 0;
	l->lnext = 0;
	l->eh = l->et = 0;
}

void sl_disc_changed(serial_line_t *l, int num)
{
	uint64_t f = spin_lock_irq(&l->lock);
	l->line = (uint8_t)num;
	l->stopped &= (uint8_t)~SL_STOP_CHAR;     /* another discipline hears no ^Q */
	l->throttled = 0;
	sl_reset_input(l);
	spin_unlock_irq(&l->lock, f);
	wake_up(&l->rxq);
}

void sl_init(serial_line_t *l, const tty_line_ops_t *ops, void *tty)
{
	memset(l, 0, sizeof *l);
	l->lock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&l->rxq);
	tty_line_init(&l->disc, ops, tty, &l->rxq);
	l->hups = 1;
	sl_defaults(l, 9600);
}

void sl_defaults(serial_line_t *l, uint32_t baud)
{
	l->iflag = SL_ICRNL | SL_IXON;
	l->oflag = SL_OPOST | SL_ONLCR;
	l->cflag = sl_baud_code(baud) | 0x30 | SL_CREAD | SL_HUPCL | SL_CLOCAL;
	l->lflag = SL_ISIG | SL_ICANON | SL_ECHO | SL_ECHOE | SL_ECHOK | SL_ECHOCTL | SL_ECHOKE | SL_IEXTEN;
	l->ispeed = l->ospeed = baud;
	l->line = 0;
	memset(l->cc, 0, sizeof l->cc);
	l->cc[SL_VINTR] = 3;
	l->cc[SL_VQUIT] = 0x1C;
	l->cc[SL_VERASE] = 0x7F;
	l->cc[SL_VKILL] = 0x15;
	l->cc[SL_VEOF] = 4;
	l->cc[SL_VMIN] = 1;
	l->cc[SL_VSTART] = 0x11;
	l->cc[SL_VSTOP] = 0x13;
	l->cc[SL_VSUSP] = 0x1A;
	l->cc[SL_VREPRINT] = 0x12;
	l->cc[SL_VDISCARD] = 0x0F;
	l->cc[SL_VWERASE] = 0x17;
	l->cc[SL_VLNEXT] = 0x16;
	l->stopped = l->throttled = 0;
	sl_reset_input(l);
	memset(l->win, 0, sizeof l->win);
}

/* ---- a byte in ---- */

static void echo_raw(serial_line_t *l, uint8_t c)
{
	uint32_t next = (l->eh + 1) % SL_ECHOBUF;
	if (next == l->et) return;                 /* a full queue drops echo, never input */
	l->echo[l->eh] = c;
	l->eh = next;
}

/* A character as the terminal shows it: ^X for a control one (ECHOCTL), CR LF
 * for a newline (OPOST, ONLCR). */
static void echo_char(serial_line_t *l, uint8_t c)
{
	if ((l->lflag & SL_ECHOCTL) && (c < 32 || c == 127) && c != '\t' && c != '\n') {
		echo_raw(l, '^');
		echo_raw(l, c == 127 ? '?' : (uint8_t)(c + 64));
		return;
	}
	if (c == '\n' && (l->oflag & SL_OPOST) && (l->oflag & SL_ONLCR)) echo_raw(l, '\r');
	echo_raw(l, c);
}

static int is_cc(const serial_line_t *l, int i, uint8_t c) { return l->cc[i] && l->cc[i] == c; }

static int bit(const uint8_t *m, uint32_t i) { return m[i / 8] >> (i % 8) & 1; }
static void bit_set(uint8_t *m, uint32_t i, int on)
{
	m[i / 8] = (uint8_t)((m[i / 8] & ~(1u << (i % 8))) | ((unsigned)(on != 0) << (i % 8)));
}

static void ring_put(serial_line_t *l, uint8_t c)
{
	if (!sl_room(l)) return;
	l->rx[l->rh] = c;
	bit_set(l->ends, l->rh, 0);
	bit_set(l->eofs, l->rh, 0);
	l->rh = (l->rh + 1) % SL_RXBUF;
}

/* What the buffer holds last is where a line ends, whatever byte it is: a line
 * longer than the room left still ends. */
static void mark_end(serial_line_t *l)
{
	if (sl_avail(l)) bit_set(l->ends, (l->rh + SL_RXBUF - 1) % SL_RXBUF, 1);
}

/* The held line into the buffer readers see. */
static void line_commit(serial_line_t *l)
{
	for (uint32_t i = 0; i < l->llen; i++) ring_put(l, l->lbuf[i]);
	if (l->llen) mark_end(l);
	l->llen = 0;
}

static void put_eof(serial_line_t *l)
{
	if (!sl_room(l)) return;
	ring_put(l, 0);
	mark_end(l);
	bit_set(l->eofs, (l->rh + SL_RXBUF - 1) % SL_RXBUF, 1);
}

/* A signal character: the signal number, after flushing unless NOFLSH. */
static int signal_char(serial_line_t *l, uint8_t c)
{
	int sig = is_cc(l, SL_VINTR, c) ? SIGINT : is_cc(l, SL_VQUIT, c) ? SIGQUIT :
	          is_cc(l, SL_VSUSP, c) ? SIGTSTP : 0;
	if (!sig) return 0;
	if (l->iflag & SL_IXON) l->stopped &= (uint8_t)~SL_STOP_CHAR;   /* its answer is to be seen */
	if (!(l->lflag & SL_NOFLSH)) { l->llen = 0; l->rt = l->rh; }
	if (l->lflag & SL_ECHO) echo_char(l, c);
	return sig;
}

static void rub_out(serial_line_t *l)
{
	echo_raw(l, '\b');
	echo_raw(l, ' ');
	echo_raw(l, '\b');
}

/* The last character of the held line away: all its bytes with IUTF8 */
static void erase_one(serial_line_t *l)
{
	if (l->iflag & SL_IUTF8)
		while (l->llen > 1 && (l->lbuf[l->llen - 1] & 0xC0) == 0x80) l->llen--;
	l->llen--;
}

/* the columns the last character of the line took when it was echoed */
static void rub_out_char(serial_line_t *l, uint8_t c)
{
	if ((c < 32 || c == 127) && c != '\t' && (l->lflag & SL_ECHOCTL)) rub_out(l);
	rub_out(l);
}

static int is_word(uint8_t c)
{
	return c >= 0x80 || c == '_' || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/* ^W: the last word of the held line and what follows it that is none */
static void erase_word(serial_line_t *l)
{
	int show = (l->lflag & SL_ECHO) && (l->lflag & SL_ECHOE), in = 0;
	while (l->llen) {
		uint8_t c = l->lbuf[l->llen - 1];
		if (in && !is_word(c)) return;
		in |= is_word(c);
		erase_one(l);
		if (show) rub_out_char(l, c);
	}
}

/* a byte into the held line as it is, the way a line's last one always fits */
static void hold(serial_line_t *l, uint8_t c, int end)
{
	if (l->llen < SL_LINE - 1 || (end && l->llen < SL_LINE)) l->lbuf[l->llen++] = c;
}

/* A byte that is only itself: after ^V, or what stands for a damaged one */
static void literal(serial_line_t *l, uint8_t c)
{
	if (l->lflag & SL_ICANON) hold(l, c, 0);
	else ring_put(l, c);
}

/* Canonical input: edit the held line, or end it. */
static void canon(serial_line_t *l, uint8_t c)
{
	int echo = l->lflag & SL_ECHO, ext = l->lflag & SL_IEXTEN;
	if (is_cc(l, SL_VERASE, c)) {
		if (l->llen) {
			uint8_t last = l->lbuf[l->llen - 1];
			erase_one(l);
			if (echo && (l->lflag & SL_ECHOE)) rub_out_char(l, last);
			else if (echo) echo_char(l, c);
		}
		return;
	}
	if (is_cc(l, SL_VKILL, c)) {
		if (echo && (l->lflag & SL_ECHOKE))
			while (l->llen) {
				uint8_t last = l->lbuf[l->llen - 1];
				erase_one(l);
				rub_out_char(l, last);
			}
		else if (echo && (l->lflag & SL_ECHOK)) echo_char(l, '\n');
		l->llen = 0;
		return;
	}
	if (ext && is_cc(l, SL_VWERASE, c)) {
		erase_word(l);
		return;
	}
	if (ext && is_cc(l, SL_VLNEXT, c)) {
		l->lnext = 1;
		if (echo && (l->lflag & SL_ECHOCTL)) { echo_raw(l, '^'); echo_raw(l, '\b'); }
		return;
	}
	if (ext && echo && is_cc(l, SL_VREPRINT, c)) {
		echo_char(l, c);
		echo_char(l, '\n');
		for (uint32_t i = 0; i < l->llen; i++) echo_char(l, l->lbuf[i]);
		return;
	}
	if (is_cc(l, SL_VEOF, c)) {
		if (l->llen) line_commit(l);
		else put_eof(l);                       /* ^D on an empty line: a read returns 0 */
		return;
	}
	int end = c == '\n' || is_cc(l, SL_VEOL, c) || is_cc(l, SL_VEOL2, c);
	hold(l, c, end);
	if (echo || (c == '\n' && (l->lflag & SL_ECHONL))) echo_char(l, c);
	if (end) line_commit(l);
}

int sl_input(serial_line_t *l, uint8_t c)
{
	if (l->iflag & SL_ISTRIP) c &= 0x7F;
	if (l->lnext) {
		l->lnext = 0;
		literal(l, c);
		if (l->lflag & SL_ECHO) echo_char(l, c);
		return 0;
	}
	if (l->iflag & SL_IXON) {
		if (is_cc(l, SL_VSTART, c)) { l->stopped &= (uint8_t)~SL_STOP_CHAR; return 0; }
		if (is_cc(l, SL_VSTOP, c))  { l->stopped |= SL_STOP_CHAR; return 0; }
		if (l->iflag & SL_IXANY) l->stopped &= (uint8_t)~SL_STOP_CHAR;
	}
	if (c == '\r') {
		if (l->iflag & SL_IGNCR) return 0;
		if (l->iflag & SL_ICRNL) c = '\n';
	} else if (c == '\n' && (l->iflag & SL_INLCR)) {
		c = '\r';
	}
	if (l->lflag & SL_ISIG) {
		int sig = signal_char(l, c);
		if (sig) return sig;
	}
	if (l->lflag & SL_ICANON) {
		canon(l, c);
		return 0;
	}
	if (c == 0xFF && (l->iflag & SL_PARMRK) && !(l->iflag & SL_ISTRIP)) ring_put(l, c);   /* told from a mark */
	ring_put(l, c);
	if (l->lflag & SL_ECHO) echo_char(l, c);
	return 0;
}

int sl_input_bad(serial_line_t *l, uint8_t c, int how)
{
	if (how == SL_BAD_BREAK) {
		if (l->iflag & SL_IGNBRK) return 0;
		if (l->iflag & SL_BRKINT) {
			if (!(l->lflag & SL_NOFLSH)) { l->llen = 0; l->rt = l->rh; }
			return SIGINT;
		}
		c = 0;
	} else {
		if (!(l->iflag & SL_INPCK)) return sl_input(l, c);   /* not asked to look */
		if (l->iflag & SL_IGNPAR) return 0;
	}
	if (l->iflag & SL_PARMRK) {
		literal(l, 0xFF);
		literal(l, 0);
		literal(l, c);
	} else {
		literal(l, 0);
	}
	return 0;
}

/* ---- flow control by characters ---- */

uint8_t sl_flow_char(serial_line_t *l)
{
	uint8_t c = 0;
	uint64_t f = spin_lock_irq(&l->lock);
	if (!l->throttled && (l->iflag & SL_IXOFF) && sl_avail(l) > SL_RXBUF / 2) {
		l->throttled = 1;
		c = l->cc[SL_VSTOP];
	} else if (l->throttled && (!(l->iflag & SL_IXOFF) || sl_avail(l) < SL_RXBUF / 8)) {
		l->throttled = 0;
		c = l->cc[SL_VSTART];
	}
	spin_unlock_irq(&l->lock, f);
	return c;
}

int sl_flow_ioctl(serial_line_t *l, uint64_t arg, uint8_t *send)
{
	*send = 0;
	if (arg > 3) return -EINVAL;
	uint64_t f = spin_lock_irq(&l->lock);
	if (arg == 0) l->stopped |= SL_STOP_PROG;                       /* TCOOFF */
	else if (arg == 1) l->stopped &= (uint8_t)~SL_STOP_PROG;        /* TCOON */
	else *send = l->cc[arg == 2 ? SL_VSTOP : SL_VSTART];            /* TCIOFF, TCION */
	spin_unlock_irq(&l->lock, f);
	return 0;
}

uint32_t sl_echo_take(serial_line_t *l, uint8_t *b)
{
	uint32_t n = 0;
	uint64_t f = spin_lock_irq(&l->lock);
	while (l->et != l->eh) {
		b[n++] = l->echo[l->et];
		l->et = (l->et + 1) % SL_ECHOBUF;
	}
	spin_unlock_irq(&l->lock, f);
	return n;
}

uint32_t sl_output(const serial_line_t *l, const uint8_t *in, uint32_t n, uint8_t *out)
{
	uint32_t m = 0;
	int crlf = (l->oflag & SL_OPOST) && (l->oflag & SL_ONLCR);
	for (uint32_t i = 0; i < n; i++) {
		if (crlf && in[i] == '\n') out[m++] = '\r';
		out[m++] = in[i];
	}
	return m;
}

/* ---- read and poll ---- */

/* f was opened before the last hangup (a /dev/tty file has no count: 0) */
int sl_file_dead(const serial_line_t *l, const vfs_file_t *f)
{
	return f->hup_gen && f->hup_gen != l->hups;
}

/* Bytes a read may take now: what is left of the first line in canonical mode, at
 * a ^D its mark alone (*eof), else what is there once VMIN is met. 0 = wait. */
static uint32_t ready(const serial_line_t *l, size_t want, int *eof)
{
	uint32_t n = sl_avail(l);
	*eof = 0;
	if (l->lflag & SL_ICANON) {
		for (uint32_t i = 0, p = l->rt; i < n; i++, p = (p + 1) % SL_RXBUF)
			if (bit(l->ends, p)) {
				*eof = bit(l->eofs, p);
				return i + 1;
			}
		return 0;
	}
	uint32_t min = l->cc[SL_VMIN];
	if (min > want) min = (uint32_t)want;
	return n && n >= min ? n : 0;
}

/* Wait until a read can return; the lock is held on return. 0, or -errno. */
static int wait_ready(serial_line_t *l, vfs_file_t *f, size_t want, uint64_t *fl)
{
	uint64_t vt = (uint64_t)l->cc[SL_VTIME] * 100000000ULL, end = 0;
	uint32_t seen = 0;
	int raw = !(l->lflag & SL_ICANON), eof;
	if (raw && vt && !l->cc[SL_VMIN]) end = mono_ns() + vt;   /* overall timer */
	for (;;) {
		if (ready(l, want, &eof) || l->gone || sl_file_dead(l, f)) return 0;
		if (raw && !l->cc[SL_VMIN] && !vt) return 0;           /* polling read */
		uint32_t n = sl_avail(l);
		if (raw && vt && l->cc[SL_VMIN] && n > seen) {          /* gap timer */
			seen = n;
			end = mono_ns() + vt;
		}
		if (end && mono_ns() >= end) return 0;
		if (f->flags & O_NONBLOCK) return -EAGAIN;
		if (task_has_actionable_signal()) return -EINTR;
		if (end) sleep_on_locked_until_ns(&l->rxq, &l->lock, *fl, end);
		else     sleep_on_locked(&l->rxq, &l->lock, *fl);
		*fl = spin_lock_irq(&l->lock);
	}
}

/* A background job stops here (SIGTTIN, SIGTTOU) and goes on when it is brought
 * to the front. 0, or -EIO for one that nothing could bring there. */
static int jobctl(serial_line_t *l, void *tty, vfs_fops_t *fops, int sig)
{
	int r;
	while ((r = tty_jobctl_check(tty, fops, l->fg_pgrp, sig)) > 0) ;
	return r;
}

ssize_t sl_read(serial_line_t *l, vfs_file_t *f, void *tty, vfs_fops_t *fops, void *buf, size_t len)
{
	uint8_t k[512];
	size_t want = len > sizeof k ? sizeof k : len;
	if (!want || sl_file_dead(l, f)) return 0;
	ssize_t dr;
	if (tty_line_read(&l->disc, buf, len, &dr)) return dr;
	int r = jobctl(l, tty, fops, SIGTTIN);
	if (r < 0) return r;
	uint64_t fl = spin_lock_irq(&l->lock);
	r = wait_ready(l, f, want, &fl);
	if (r < 0 || sl_file_dead(l, f)) {
		spin_unlock_irq(&l->lock, fl);
		return r;                               /* hung up: end of file */
	}
	int eof;
	uint32_t n = ready(l, want, &eof);
	if (eof) {                                      /* the mark goes, this read is the end */
		l->rt = (l->rt + 1) % SL_RXBUF;
		spin_unlock_irq(&l->lock, fl);
		return 0;
	}
	if (!n && !(l->lflag & SL_ICANON)) n = sl_avail(l);   /* VTIME ran out, or gone */
	if (!n && l->gone) n = sl_avail(l);                    /* gone: what is left */
	if (n > want) n = (uint32_t)want;
	for (uint32_t i = 0; i < n; i++) {
		k[i] = l->rx[l->rt];
		l->rt = (l->rt + 1) % SL_RXBUF;
	}
	spin_unlock_irq(&l->lock, fl);
	if (n && fop_copy_to(buf, k, n)) return -EFAULT;
	return (ssize_t)n;
}

int sl_poll(serial_line_t *l, vfs_file_t *f, int room)
{
	int out = room ? POLLOUT_SET : 0, r;
	if (l->gone || sl_file_dead(l, f))      /* hung up: all of it, as on Linux; a call returns at once */
		return POLLIN_SET | POLLOUT_SET | POLLERR | POLLHUP;
	if (tty_line_poll(&l->disc, &r)) return r;
	uint64_t fl = spin_lock_irq(&l->lock);
	/* with VTIME a read returns on the first byte, so one byte is readable */
	int eof, in = (l->lflag & SL_ICANON) || !l->cc[SL_VTIME] ? ready(l, SL_RXBUF, &eof) != 0 : sl_avail(l) != 0;
	spin_unlock_irq(&l->lock, fl);
	return (in ? POLLIN_SET : 0) | out;
}

int sl_disc_write(serial_line_t *l, vfs_file_t *f, const void *buf, size_t len, ssize_t *ret)
{
	*ret = -EIO;
	return l->gone || sl_file_dead(l, f) || tty_line_write_file(&l->disc, buf, len, ret);
}

int sl_write_check(serial_line_t *l, vfs_file_t *f, void *tty, vfs_fops_t *fops)
{
	if (l->gone || sl_file_dead(l, f)) return -EIO;
	return (l->lflag & SL_TOSTOP) ? jobctl(l, tty, fops, SIGTTOU) : 0;
}

int sl_wait_go(serial_line_t *l, vfs_file_t *f)
{
	int r = 0;
	uint64_t fl = spin_lock_irq(&l->lock);
	while (l->stopped && !r) {
		if (l->gone || sl_file_dead(l, f)) r = -EIO;
		else if (f->flags & O_NONBLOCK) r = -EAGAIN;
		else if (task_has_actionable_signal()) r = -EINTR;
		else {
			sleep_on_locked(&l->rxq, &l->lock, fl);
			fl = spin_lock_irq(&l->lock);
		}
	}
	spin_unlock_irq(&l->lock, fl);
	return r;
}

/* ---- termios ---- */

static const uint32_t low[16]  = { 0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800,
                                   9600, 19200, 38400 };
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

uint32_t sl_baud(uint32_t cflag, uint32_t other)
{
	return (cflag & TERMIOS_CBAUD) == TERMIOS_BOTHER ? other : termios_cbaud_speed(cflag);
}

uint32_t sl_baud_code(uint32_t baud)
{
	for (uint32_t i = 0; i < 16; i++) {
		if (low[i] == baud) return i;
		if (i && termios_cbaud_speed(TERMIOS_BOTHER | i) == baud) return TERMIOS_BOTHER | i;
	}
	return TERMIOS_BOTHER;
}

/* termios (36 bytes) or termios2 (44: with the two speeds) */
void sl_pack(serial_line_t *l, uint8_t *t, int two)
{
	memset(t, 0, TERMIOS2_K_SIZE);
	uint64_t f = spin_lock_irq(&l->lock);
	put32(t, l->iflag);
	put32(t + 4, l->oflag);
	put32(t + 8, l->cflag);
	put32(t + 12, l->lflag);
	t[16] = l->line;
	memcpy(t + 17, l->cc, SL_NCCS);
	if (two) {
		put32(t + 36, l->ispeed);
		put32(t + 40, l->ospeed);
	}
	spin_unlock_irq(&l->lock, f);
}

uint32_t sl_cflag_of(const uint8_t *t) { return get32(t + 8); }

uint32_t sl_speed_of(serial_line_t *l, const uint8_t *t, int two)
{
	return sl_baud(get32(t + 8), two ? get32(t + 40) : l->ospeed);
}

/* Between canonical and raw: what is held becomes input, a ^D mark is no byte
 * of a raw read, and what a raw reader left is one line. */
static void mode_change(serial_line_t *l)
{
	line_commit(l);
	uint32_t w = l->rt;
	for (uint32_t r = l->rt; r != l->rh; r = (r + 1) % SL_RXBUF) {
		if (bit(l->eofs, r)) continue;
		l->rx[w] = l->rx[r];
		w = (w + 1) % SL_RXBUF;
	}
	l->rh = w;
	l->lnext = 0;
	memset(l->ends, 0, sizeof l->ends);
	memset(l->eofs, 0, sizeof l->eofs);
	mark_end(l);
}

void sl_set(serial_line_t *l, const uint8_t *t, uint32_t cflag, uint32_t speed, int flush)
{
	uint64_t f = spin_lock_irq(&l->lock);
	l->iflag = get32(t) & SL_IFLAGS;
	l->oflag = get32(t + 4) & SL_OFLAGS;
	uint32_t lflag = get32(t + 12) & SL_LFLAGS;
	if ((l->lflag ^ lflag) & SL_ICANON) mode_change(l);
	l->lflag = lflag;
	if (!(l->iflag & SL_IXON)) l->stopped &= (uint8_t)~SL_STOP_CHAR;   /* no ^Q would be heard now */
	l->line = t[16];
	memcpy(l->cc, t + 17, SL_NCCS);
	l->cflag = cflag & ~SL_CIBAUD;
	l->ispeed = l->ospeed = speed;
	if (flush) { l->rh = l->rt; l->llen = 0; l->lnext = 0; }
	spin_unlock_irq(&l->lock, f);
	wake_up(&l->rxq);                         /* a reader looks again under the new rules */
}

/* ---- the terminal's own ioctls ---- */

#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define FIONREAD   0x541B
#define TIOCNOTTY  0x5422
#define TIOCGSID   0x5429

static int put_int(uint64_t arg, int v)
{
	return copy_to_user((void *)(uintptr_t)arg, &v, sizeof v) ? -EFAULT : 0;
}

/* The checks every terminal has are kernel/signal.c's. */
static int ctty_ioctl(serial_line_t *l, void *tty, vfs_fops_t *fops, uint32_t cmd, uint64_t arg)
{
	process_t *cur = task_current();
	if (cmd == TIOCSCTTY) {
		int r = tty_acquire(tty, fops, arg == 1);
		if (r < 0) return -EPERM;
		if (r == 0 && cur->pgrp > 0) l->fg_pgrp = cur->pgrp;
		return 0;
	}
	if (cmd == TIOCNOTTY) {
		if (cur->ctty == tty) { cur->ctty = NULL; cur->ctty_fops = NULL; }
		return 0;
	}
	if (cmd == TIOCSPGRP) {
		pid_t pg, fg;
		if (copy_from_user(&pg, (const void *)(uintptr_t)arg, sizeof pg)) return -EFAULT;
		long r = tty_check_fg(tty, 1, pg, &fg);
		if (r == 0) l->fg_pgrp = fg;
		return (int)r;                     /* -1 EPERM, -3 ESRCH, as for a pty */
	}
	if (cur->ctty != tty) return -ENOTTY;
	return put_int(arg, pid_to_user(cmd == TIOCGSID ? cur->sid : l->fg_pgrp));
}

static int winsize_set(serial_line_t *l, uint64_t arg)
{
	uint16_t w[4];
	if (copy_from_user(w, (const void *)(uintptr_t)arg, sizeof w)) return -EFAULT;
	uint64_t f = spin_lock_irq(&l->lock);
	int same = memcmp(w, l->win, sizeof w) == 0;
	memcpy(l->win, w, sizeof w);
	pid_t pg = l->fg_pgrp;
	spin_unlock_irq(&l->lock, f);
	if (!same && pg > 0) task_signal_pgrp(pg, SIGWINCH);
	return 0;
}

int sl_ioctl(serial_line_t *l, void *tty, vfs_fops_t *fops, uint32_t cmd, uint64_t arg, int *ret)
{
	if (tty_line_ioctl(&l->disc, cmd, arg, ret)) return 1;
	switch (cmd) {
	case TIOCSCTTY: case TIOCGPGRP: case TIOCSPGRP: case TIOCNOTTY: case TIOCGSID:
		*ret = ctty_ioctl(l, tty, fops, cmd, arg);
		return 1;
	case TIOCGWINSZ:
		*ret = copy_to_user((void *)(uintptr_t)arg, l->win, sizeof l->win) ? -EFAULT : 0;
		return 1;
	case TIOCSWINSZ:
		*ret = winsize_set(l, arg);
		return 1;
	case FIONREAD: {
		uint64_t f = spin_lock_irq(&l->lock);
		int n = (int)sl_avail(l);
		for (uint32_t p = l->rt; (l->lflag & SL_ICANON) && p != l->rh; p = (p + 1) % SL_RXBUF) n -= bit(l->eofs, p);
		spin_unlock_irq(&l->lock, f);
		*ret = put_int(arg, n);
		return 1;
	}
	}
	return 0;
}

void sl_open_ctty(serial_line_t *l, void *tty, vfs_fops_t *fops, int flags)
{
	process_t *cur = task_current();
	if ((flags & O_NOCTTY) || !cur) return;
	if (tty_acquire(tty, fops, 0) == 0 && cur->pgrp > 0) l->fg_pgrp = cur->pgrp;
}

void sl_hangup(serial_line_t *l, void *tty, int signals)
{
	uint64_t f = spin_lock_irq(&l->lock);
	pid_t fg = l->fg_pgrp;
	l->fg_pgrp = 0;
	l->hups++;
	if (!l->hups) l->hups = 1;
	l->stopped = l->throttled = 0;
	sl_reset_input(l);
	spin_unlock_irq(&l->lock, f);
	tty_hangup(tty, signals ? fg : 0);
	poll_src_gone(&l->rxq);
}
